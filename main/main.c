// Shed recorder. Recording starts first and never depends on Wi-Fi.
#include "events.h"
#include "esp_chip_info.h"
#include "esp_log.h"
#include "esp_psram.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs_flash.h"

#include "c6_update.h"
#include "clock.h"
#include "crash.h"
#include "net.h"
#include "ota.h"
#include "recorder.h"
#include "sdcard.h"
#include "web.h"
#include "health.h"
#include "speech.h"

static const char *TAG = "main";

void app_main(void)
{
    esp_chip_info_t chip;
    esp_chip_info(&chip);
    ESP_LOGI(TAG, "ESP32-P4 rev v%d.%d, CPU %d MHz, PSRAM %u MB",
             chip.revision / 100, chip.revision % 100, CONFIG_ESP_DEFAULT_CPU_FREQ_MHZ,
             (unsigned)(esp_psram_get_size() >> 20));

    clock_set_timezone();
    events_start();
    esp_err_t err = nvs_flash_init();
    if (err == ESP_ERR_NVS_NO_FREE_PAGES || err == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        nvs_flash_init();
    }

    esp_err_t sd = sdcard_mount();
    ESP_LOGI(TAG, "RESULT sd card: %s", sd == ESP_OK ? "OK" : esp_err_to_name(sd));
    if (sd == ESP_OK) {
        if (web_take_format_request()) {
            sdcard_format();
        }
        err = recorder_start();
        ESP_LOGI(TAG, "RESULT recorder: %s", err == ESP_OK ? "recording" : esp_err_to_name(err));
    }

    esp_err_t net = net_init();
    ESP_LOGI(TAG, "RESULT wifi co-processor: %s", net == ESP_OK ? "OK" : esp_err_to_name(net));
    if (net == ESP_OK) {
        c6_update_if_needed();
        if (net_start() == ESP_OK) {
            clock_start();
            web_start();
        }
    }
    health_start();
    crash_report();
    event_notef("started: %s (build %s)", web_restart_reason(), ota_build());
    speech_start();
    ota_confirm_when_healthy(sd == ESP_OK);
}
