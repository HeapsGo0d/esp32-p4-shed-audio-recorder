#include "events.h"
#include "ota.h"
#include "recorder.h"
#include "web.h"

#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include "esp_app_desc.h"
#include "esp_app_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_system.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ota";

#define APP_DESC_OFFSET (sizeof(esp_image_header_t) + sizeof(esp_image_segment_header_t))

const char *ota_build(void)
{
    static char build[40];
    const esp_app_desc_t *d = esp_app_get_description();
    snprintf(build, sizeof(build), "%s %s", d->date, d->time);
    return build;
}

static void restart_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(1500));
    esp_restart();
}

static esp_err_t fail(httpd_req_t *req, esp_ota_handle_t h, const char *why)
{
    if (h) {
        esp_ota_abort(h);
    }
    ESP_LOGE(TAG, "update refused: %s", why);
    httpd_resp_set_status(req, "400 Bad Request");
    return httpd_resp_sendstr(req, why);
}

static esp_err_t h_update(httpd_req_t *req)
{
    if (!web_authed(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        return httpd_resp_sendstr(req, "login required\n");
    }
    const esp_partition_t *part = esp_ota_get_next_update_partition(NULL);
    if (!part || req->content_len < 64 * 1024 || req->content_len > part->size) {
        return fail(req, 0, "that does not look like a firmware file for this recorder");
    }
    // An upload can pause for several seconds at the sending end; allow for that on this connection only.
    struct timeval patient = { .tv_sec = 15 };
    setsockopt(httpd_req_to_sockfd(req), SOL_SOCKET, SO_RCVTIMEO, &patient, sizeof(patient));
    char *buf = malloc(4096);
    esp_ota_handle_t h = 0;
    size_t done = 0, have = 0;
    esp_err_t err = ESP_OK;
    const char *why = NULL;

    // Fill the first block completely: it holds the header that says what the file is.
    while (have < 4096) {
        int r = httpd_req_recv(req, buf + have, 4096 - have);
        if (r <= 0) {
            free(buf);
            return fail(req, 0, "upload interrupted");
        }
        have += r;
    }
    const esp_app_desc_t *mine = esp_app_get_description();
    const esp_app_desc_t *theirs = (const esp_app_desc_t *)(buf + APP_DESC_OFFSET);
    if ((uint8_t)buf[0] != ESP_IMAGE_HEADER_MAGIC || theirs->magic_word != ESP_APP_DESC_MAGIC_WORD ||
        strncmp(theirs->project_name, mine->project_name, sizeof(theirs->project_name)) != 0) {
        free(buf);
        return fail(req, 0, "that is not shed recorder firmware");
    }
    ESP_LOGW(TAG, "update started: %u bytes, built %s %s", (unsigned)req->content_len, theirs->date, theirs->time);
    err = esp_ota_begin(part, OTA_WITH_SEQUENTIAL_WRITES, &h);
    while (err == ESP_OK) {
        err = esp_ota_write(h, buf, have);
        done += have;
        if (err != ESP_OK || done >= req->content_len) {
            break;
        }
        int r = httpd_req_recv(req, buf, 4096);
        if (r <= 0) {
            why = "upload interrupted";
            break;
        }
        have = r;
    }
    free(buf);
    if (why || err != ESP_OK) {
        return fail(req, h, why ? why : esp_err_to_name(err));
    }
    err = esp_ota_end(h);                              // checks the image is complete and intact
    if (err == ESP_OK) {
        err = esp_ota_set_boot_partition(part);
    }
    if (err != ESP_OK) {
        return fail(req, 0, "the firmware file is damaged or for a different chip");
    }
    ESP_LOGW(TAG, "RESULT update written, restarting into it");
    event_note("firmware update received over Wi-Fi; restarting into it");
    events_flush();
    xTaskCreate(restart_task, "restart", 2048, NULL, 5, NULL);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// Whether the card mounted the last time confirmed firmware started.
static bool card_worked_before(void)
{
    nvs_handle_t nvs;
    uint8_t worked = 0;
    if (nvs_open("ota", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "card_ok", &worked);
        nvs_close(nvs);
    }
    return worked;
}

static void remember_card(bool mounted)
{
    nvs_handle_t nvs;
    if (card_worked_before() != mounted && nvs_open("ota", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "card_ok", mounted);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static void confirm_task(void *arg)
{
    bool card_mounted = (bool)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(20000));
    // The card worked under the old firmware and does not under this one: the
    // new firmware is the likeliest cause, and going back is the only cure.
    if (!card_mounted && card_worked_before()) {
        ESP_LOGE(TAG, "RESULT new firmware cannot use the card: going back to the previous one");
        event_note("new firmware could not use the card: going back to the previous one");
        events_flush();
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
    recorder_status_t r;
    recorder_get_status(&r);
    // Healthy means: still running after 20 s, and recording if there is a card to
    // record to. Wi-Fi is not required, so a router outage cannot undo an update.
    if (card_mounted && (!r.running || r.write_errors || (r.files_started == 0 && !r.paused))) {
        ESP_LOGE(TAG, "RESULT new firmware is not recording: going back to the previous one");
        event_note("new firmware was not recording: going back to the previous one");
        events_flush();
        esp_ota_mark_app_invalid_rollback_and_reboot();
    }
    ESP_LOGI(TAG, "RESULT firmware confirmed good");
    esp_ota_mark_app_valid_cancel_rollback();
    remember_card(card_mounted);
    vTaskDelete(NULL);
}

void ota_confirm_when_healthy(bool card_mounted)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "new firmware on trial for 20 s");
        xTaskCreate(confirm_task, "ota_confirm", 4096, (void *)(uintptr_t)card_mounted, 3, NULL);
    } else {
        remember_card(card_mounted);
    }
}

void ota_register(httpd_handle_t srv)
{
    const httpd_uri_t uri = { .uri = "/api/update", .method = HTTP_POST, .handler = h_update };
    httpd_register_uri_handler(srv, &uri);
}
