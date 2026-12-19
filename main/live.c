#include "live.h"
#include "recorder.h"
#include "web.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/idf_additions.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"

static const char *TAG = "live";

#define MAX_LISTENERS 2
#define FRAME_SAMPLES 4800                         // 100 ms at 48 kHz
#define FRAME_BYTES   (FRAME_SAMPLES * 2 * sizeof(int16_t))   // as it arrives: both microphones

static StreamBufferHandle_t s_audio;
static int s_fds[MAX_LISTENERS] = { -1, -1 };
static bool s_stereo[MAX_LISTENERS];                     // this listener asked for both microphones
static httpd_handle_t s_servers[MAX_LISTENERS];          // which server (http or https) each listener is on
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;

static int listeners(void)
{
    int n = 0;
    for (int i = 0; i < MAX_LISTENERS; i++) {
        n += s_fds[i] >= 0;
    }
    return n;
}

static void drop(int i)
{
    ESP_LOGI(TAG, "listener left");
    portENTER_CRITICAL(&s_lock);
    s_fds[i] = -1;
    portEXIT_CRITICAL(&s_lock);
    if (listeners() == 0) {
        recorder_set_live_sink(NULL);                  // stop copying audio nobody hears
    }
}

static void live_task(void *arg)
{
    // In external memory, like the buffer they are filled from: nothing here is in a hurry.
    int16_t *frame = heap_caps_malloc(FRAME_BYTES, MALLOC_CAP_SPIRAM);
    int16_t *mono = heap_caps_malloc(FRAME_BYTES / 2, MALLOC_CAP_SPIRAM);
    if (!frame || !mono) {
        ESP_LOGE(TAG, "RESULT live listening is off: not enough memory");
        vTaskDelete(NULL);
    }
    while (true) {
        size_t got = 0;
        while (got < FRAME_BYTES) {
            got += xStreamBufferReceive(s_audio, (uint8_t *)frame + got, FRAME_BYTES - got, pdMS_TO_TICKS(500));
            if (listeners() == 0) {
                got = 0;
                xStreamBufferReset(s_audio);
            }
        }
        for (int i = 0; i < FRAME_SAMPLES; i++) {
            mono[i] = frame[i * 2];                        // the left microphone, for listeners who want half the data
        }
        httpd_ws_frame_t both = { .type = HTTPD_WS_TYPE_BINARY, .payload = (uint8_t *)frame, .len = FRAME_BYTES };
        httpd_ws_frame_t one = { .type = HTTPD_WS_TYPE_BINARY, .payload = (uint8_t *)mono, .len = FRAME_BYTES / 2 };
        for (int i = 0; i < MAX_LISTENERS; i++) {
            int fd = s_fds[i];
            if (fd >= 0 && (httpd_ws_get_fd_info(s_servers[i], fd) != HTTPD_WS_CLIENT_WEBSOCKET ||
                            httpd_ws_send_data(s_servers[i], fd, s_stereo[i] ? &both : &one) != ESP_OK)) {
                drop(i);
            }
        }
    }
}

// Frames from the browser are read and ignored: the stream is one-way.
static esp_err_t h_live(httpd_req_t *req)
{
    httpd_ws_frame_t f = { 0 };
    uint8_t scratch[64];
    f.payload = scratch;
    return httpd_ws_recv_frame(req, &f, sizeof(scratch));
}

// Before the handshake: refuse anyone who is not signed in.
static esp_err_t on_pre_handshake(httpd_req_t *req)
{
    return web_authed(req) ? ESP_OK : ESP_FAIL;
}

// After the handshake: start sending audio to this browser.
static esp_err_t on_post_handshake(httpd_req_t *req)
{
    int fd = httpd_req_to_sockfd(req), slot = -1;
    char q[24] = "", v[4] = "";
    bool stereo = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
                  httpd_query_key_value(q, "stereo", v, sizeof(v)) == ESP_OK && v[0] == '1';   // /live?stereo=1
    portENTER_CRITICAL(&s_lock);
    for (int i = 0; i < MAX_LISTENERS && slot < 0; i++) {
        if (s_fds[i] < 0) {
            s_servers[i] = req->handle;
            s_stereo[i] = stereo;
            s_fds[i] = fd;
            slot = i;
        }
    }
    portEXIT_CRITICAL(&s_lock);
    if (slot < 0) {
        return ESP_FAIL;                               // both listening slots are in use
    }
    ESP_LOGI(TAG, "listener joined (%s)", stereo ? "both microphones" : "one microphone");
    recorder_set_live_sink(s_audio);
    return ESP_OK;
}

void live_register(httpd_handle_t srv)
{
    if (!s_audio) {                                    // once, however many servers register
        s_audio = xStreamBufferCreateWithCaps(FRAME_BYTES * 5, 1, MALLOC_CAP_SPIRAM);   // half a second
        xTaskCreatePinnedToCore(live_task, "live", 8192, NULL, 6, NULL, 0);
    }
    const httpd_uri_t uri = {
        .uri = "/live", .method = HTTP_GET, .handler = h_live, .is_websocket = true,
        .ws_pre_handshake_cb = on_pre_handshake, .ws_post_handshake_cb = on_post_handshake,
    };
    httpd_register_uri_handler(srv, &uri);
}
