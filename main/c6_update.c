#include "c6_update.h"
#include "sdkconfig.h"
#include <stdio.h>
#include <string.h>

#if CONFIG_SHED_C6_UPDATE
#include <stdint.h>
#include "eh_common_fw_version.h"
#include "esp_app_format.h"
#include "esp_hosted.h"
#include "esp_hosted_api_types.h"
#include "esp_hosted_ota.h"
#include "esp_log.h"
#include "esp_system.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "c6_update";

extern const uint8_t c6_fw_start[] asm("_binary_eh_cp_transport_sdcard_bin_start");
extern const uint8_t c6_fw_end[] asm("_binary_eh_cp_transport_sdcard_bin_end");

#define CHUNK 1400

void c6_update_if_needed(void)
{
    size_t len = c6_fw_end - c6_fw_start;
    // Host and C6 firmware are built from the same ESP-Hosted release, so the
    // version the C6 should report is the host library's own version.
    char want_str[32];
    snprintf(want_str, sizeof(want_str), "%d.%d.%d",
             PROJECT_VERSION_MAJOR_1, PROJECT_VERSION_MINOR_1, PROJECT_VERSION_PATCH_1);

    esp_hosted_coprocessor_fwver_t cur = { 0 };
    esp_hosted_get_coprocessor_fwversion(&cur);
    char cur_str[32];
    snprintf(cur_str, sizeof(cur_str), "%u.%u.%u",
             (unsigned)cur.major1, (unsigned)cur.minor1, (unsigned)cur.patch1);
    ESP_LOGI(TAG, "C6 running %s, embedded image is %s (%u bytes)", cur_str, want_str, (unsigned)len);

    if (strcmp(cur_str, want_str) == 0) {
        ESP_LOGI(TAG, "RESULT c6 firmware: up to date");
        return;
    }
    if (c6_fw_start[0] != ESP_IMAGE_HEADER_MAGIC) {
        ESP_LOGE(TAG, "embedded image is not a firmware image, not updating");
        return;
    }

    // Give up after two attempts so a C6 that will not take the update cannot
    // put the board into an update-and-restart loop.
    nvs_handle_t nvs;
    uint8_t attempts = 0;
    if (nvs_open("c6_update", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "attempts", &attempts);
        if (attempts >= 2) {
            ESP_LOGE(TAG, "RESULT c6 firmware: still %s after %u update attempts, giving up", cur_str, attempts);
            nvs_close(nvs);
            return;
        }
        nvs_set_u8(nvs, "attempts", attempts + 1);
        nvs_commit(nvs);
        nvs_close(nvs);
    }

    ESP_LOGW(TAG, "updating C6 firmware, do not unplug");
    esp_err_t err = esp_hosted_slave_ota_begin();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RESULT c6 firmware: OTA begin failed (%s), C6 left unchanged", esp_err_to_name(err));
        return;
    }
    for (size_t off = 0; off < len; off += CHUNK) {
        size_t n = len - off < CHUNK ? len - off : CHUNK;
        err = esp_hosted_slave_ota_write(c6_fw_start + off, n);
        if (err != ESP_OK) {
            ESP_LOGE(TAG, "RESULT c6 firmware: write failed at %u (%s), C6 keeps its old firmware",
                     (unsigned)off, esp_err_to_name(err));
            return;
        }
        if ((off / CHUNK) % 100 == 0) {
            ESP_LOGI(TAG, "  %u%%", (unsigned)(off * 100 / len));
        }
    }
    err = esp_hosted_slave_ota_end();
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "RESULT c6 firmware: OTA end failed (%s), C6 keeps its old firmware", esp_err_to_name(err));
        return;
    }
    ESP_LOGI(TAG, "image sent and accepted");

    // Firmware 2.6.0 and later needs an explicit activate; older firmware reboots itself.
    if (cur.major1 > 2 || (cur.major1 == 2 && cur.minor1 >= 6)) {
        err = esp_hosted_slave_ota_activate();
        ESP_LOGI(TAG, "activate: %s", esp_err_to_name(err));
    }
    ESP_LOGW(TAG, "restarting to reconnect to the updated C6");
    vTaskDelay(pdMS_TO_TICKS(5000));
    esp_restart();
}

#else
void c6_update_if_needed(void) {}
#endif
