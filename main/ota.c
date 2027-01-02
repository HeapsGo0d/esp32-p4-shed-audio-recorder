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

// A short name for this exact firmware (the start of its checksum). Two builds can carry
// the same date and time, so this is what tells one from another.
const char *ota_id(void)
{
    static char id[9];
    const esp_app_desc_t *d = esp_app_get_description();
    snprintf(id, sizeof(id), "%02x%02x%02x%02x", d->app_elf_sha256[0], d->app_elf_sha256[1], d->app_elf_sha256[2], d->app_elf_sha256[3]);
    return id;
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
    xTaskCreate(restart_task, "restart", 6144, NULL, 5, NULL);   // restarting shuts the Wi-Fi link down on this stack
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

void ota_register(httpd_handle_t srv)
{
    const httpd_uri_t uri = { .uri = "/api/update", .method = HTTP_POST, .handler = h_update };
    httpd_register_uri_handler(srv, &uri);
}
