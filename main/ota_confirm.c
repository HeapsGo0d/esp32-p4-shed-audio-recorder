// Deciding whether newly installed firmware is good enough to keep. Kept apart from the
// upload code in ota.c so that it can be built and tested on a PC (test/host).
#include "ota_confirm.h"
#include "events.h"
#include "recorder.h"

#include <stdint.h>
#include "esp_err.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "nvs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "ota";

static volatile bool s_on_trial;

bool ota_on_trial(void)
{
    return s_on_trial;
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

// How long new firmware is watched before it is judged. It is never judged before
// TRIAL_MIN_S. If it is expected to be recording, it is then given until TRIAL_MAX_S
// to show audio safely on the card: the first card operations after start-up can take
// a quarter of a minute by themselves (finding space on a full card).
#define TRIAL_MIN_S 20
#define TRIAL_MAX_S 120

// Go back to the previous firmware. Does not return if that works (the board restarts).
// If it cannot be done, this firmware is left on trial, never approved: the bootloader
// then goes back by itself at the next restart.
static void go_back(const char *log_line, const char *event)
{
    ESP_LOGE(TAG, "RESULT %s", log_line);
    event_note(event);
    events_flush();
    esp_err_t err = esp_ota_mark_app_invalid_rollback_and_reboot();
    ESP_LOGE(TAG, "RESULT could not go back to the previous firmware (%s); this one stays on trial", esp_err_to_name(err));
    event_note("could not go back to the previous firmware; this one is not approved");
    events_flush();
}

// Whether the recorder has shown that it works under this firmware.
// 1 yes, 0 not yet, -1 it cannot (so there is no point waiting).
static int recording_proved(void)
{
    recorder_status_t r;
    recorder_get_status(&r);
    if (!r.running) {
        return -1;
    }
    if (r.paused) {
        return 1;                                             // switched off on purpose (by hand or by the hours set): nothing to prove
    }
    // Audio written, saved to the card, and the journal saved with it, in this start-up,
    // with the card answering at the last attempt. An opened file alone proves nothing.
    return r.last_sync_us > 0 && r.total_bytes > 0 && !r.storage_fault;
}

static void confirm_task(void *arg)
{
    bool card_mounted = (bool)(uintptr_t)arg;
    vTaskDelay(pdMS_TO_TICKS(TRIAL_MIN_S * 1000));
    // The card worked under the old firmware and does not under this one: the
    // new firmware is the likeliest cause, and going back is the only cure.
    if (!card_mounted && card_worked_before()) {
        go_back("new firmware cannot use the card: going back to the previous one",
                "new firmware could not use the card: going back to the previous one");
        vTaskDelete(NULL);
        return;
    }
    // Healthy means: recording, if there is a card to record to. Wi-Fi is not required,
    // so a router outage cannot undo an update.
    if (card_mounted) {
        int proved = recording_proved();
        for (int waited = TRIAL_MIN_S; proved == 0 && waited < TRIAL_MAX_S; waited += 2) {
            vTaskDelay(pdMS_TO_TICKS(2000));
            proved = recording_proved();
        }
        if (proved != 1) {
            go_back("new firmware is not recording: going back to the previous one",
                    "new firmware was not recording: going back to the previous one");
            vTaskDelete(NULL);
            return;
        }
    }
    esp_err_t err = esp_ota_mark_app_valid_cancel_rollback();
    if (err != ESP_OK) {
        // Not recorded as healthy: nothing here may claim the update was approved.
        ESP_LOGE(TAG, "RESULT the firmware could not be confirmed (%s); it stays on trial", esp_err_to_name(err));
        event_note("new firmware works but could not be confirmed; it stays on trial");
        vTaskDelete(NULL);
        return;
    }
    s_on_trial = false;
    ESP_LOGI(TAG, "RESULT firmware confirmed good");
    event_note("new firmware is recording: kept");
    remember_card(card_mounted);
    vTaskDelete(NULL);
}

void ota_confirm_when_healthy(bool card_mounted)
{
    esp_ota_img_states_t state;
    if (esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
        state == ESP_OTA_IMG_PENDING_VERIFY) {
        ESP_LOGW(TAG, "new firmware on trial: judged between %d and %d s from now", TRIAL_MIN_S, TRIAL_MAX_S);
        s_on_trial = true;
        xTaskCreate(confirm_task, "ota_confirm", 6144, (void *)(uintptr_t)card_mounted, 3, NULL);
    } else {
        remember_card(card_mounted);
    }
}
