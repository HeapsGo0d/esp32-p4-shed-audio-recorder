#include "clock.h"
#include "events.h"
#include "speech.h"
#include "health.h"
#include "recorder.h"

#include "driver/temperature_sensor.h"
#include <stdio.h>
#include "esp_attr.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "health";

#define SAMPLE_MS 5000

// Recording watchdog. If the recorder should be saving audio and nothing reaches the
// card, a restart often cures it (it remounts the card and restarts the microphones).
// If it does not, restarting every few minutes for ever would only make the web page
// hard to reach, so each failed attempt waits longer: 3 min, 5 min, 15 min, then
// every 6 hours. Ten minutes of recording that is being saved wipes the slate.
static const int STUCK_RESTART_S[] = { 180, 300, 900, 6 * 3600 };
#define STUCK_STEPS     (sizeof(STUCK_RESTART_S) / sizeof(STUCK_RESTART_S[0]))
#define HEALTHY_RESET_S 600
#define WATCH_MAGIC     0x57444F47u

// Kept through a software restart (not a power cut), so the next boot knows why it happened.
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint32_t attempts;           // watchdog restarts in a row without a healthy spell between
    uint32_t stuck_s;            // how long nothing had been saved when it last acted
    uint32_t fired;              // 1 if the restart that led to this boot was the watchdog's
} s_watch;
static char s_restart_note[96];

static health_t s_h = { .temp_c = -273, .temp_max_c = -273, .cpu_pct = { -1, -1 } };

// Memory requests that were refused: counted here, logged from the health task.
static volatile unsigned s_alloc_fails, s_alloc_fail_size, s_alloc_fail_caps, s_alloc_fail_free;
static const char *volatile s_alloc_fail_who = "";

static void alloc_failed(size_t size, uint32_t caps, const char *function_name)
{
    s_alloc_fails++;
    s_alloc_fail_size = size;
    s_alloc_fail_caps = caps;
    s_alloc_fail_who = function_name ? function_name : "";
    s_alloc_fail_free = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);   // at that moment, not when it is logged
}

static void health_task(void *arg)
{
    // The 20 to 100 C range suits a board that warms itself in a shed.
    temperature_sensor_handle_t sensor = NULL;
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(20, 100);
    if (temperature_sensor_install(&cfg, &sensor) != ESP_OK || temperature_sensor_enable(sensor) != ESP_OK) {
        ESP_LOGW(TAG, "no temperature sensor");
        sensor = NULL;
    }
    uint32_t idle_before[2] = { 0 };
    unsigned fails_logged = 0;
    int64_t progress_us = 0, seen_sync_us = 0, healthy_since_us = 0;
    int64_t t_before = 0;
    for (;;) {
        float c;
        if (sensor && temperature_sensor_get_celsius(sensor, &c) == ESP_OK) {
            s_h.temp_c = c;
            if (c > s_h.temp_max_c) {
                s_h.temp_max_c = c;
            }
        }
        // Busy time is whatever the idle task did not get. The counters are in
        // microseconds and wrap every 71 minutes, which unsigned subtraction absorbs.
        int64_t t = esp_timer_get_time();
        for (int core = 0; core < 2; core++) {
            uint32_t idle = ulTaskGetIdleRunTimeCounterForCore(core);
            if (t_before) {
                int pct = 100 - (int)((uint64_t)(uint32_t)(idle - idle_before[core]) * 100 / (t - t_before));
                s_h.cpu_pct[core] = pct < 0 ? 0 : pct > 100 ? 100 : pct;
            }
            idle_before[core] = idle;
        }
        t_before = t;

        recorder_status_t r;
        recorder_get_status(&r);
        bool expected = r.running && !r.paused;           // paused, outside its hours, or no card: nothing to watch
        if (!expected || !progress_us) {
            progress_us = t;
            seen_sync_us = r.last_sync_us;
            healthy_since_us = 0;
        } else if (r.last_sync_us != seen_sync_us) {
            progress_us = t;
            seen_sync_us = r.last_sync_us;
            healthy_since_us = healthy_since_us ? healthy_since_us : t;
            if (s_watch.attempts && t - healthy_since_us > HEALTHY_RESET_S * 1000000LL) {
                ESP_LOGW(TAG, "RESULT recording has been saving normally for %d s; watchdog count cleared", HEALTHY_RESET_S);
                s_watch.attempts = 0;
            }
        } else {
            // No new save since the last look. Saves come about every five seconds and
            // so do these looks, so one look without a save is normal; the healthy spell
            // only ends when a save is properly overdue.
            if (t - progress_us > 20 * 1000000LL) {
                healthy_since_us = 0;
            }
            unsigned step = s_watch.attempts < STUCK_STEPS ? s_watch.attempts : STUCK_STEPS - 1;
            int stuck_s = (int)((t - progress_us) / 1000000);
            if (stuck_s > STUCK_RESTART_S[step]) {
                ESP_LOGE(TAG, "RESULT nothing saved to the card for %d s while recording: restarting (attempt %u)",
                         stuck_s, (unsigned)s_watch.attempts + 1);
                s_watch.magic = WATCH_MAGIC;
                s_watch.attempts++;
                s_watch.stuck_s = stuck_s;
                s_watch.fired = 1;
                // No history entry here: writing one means waiting on the very card that
                // has stopped answering. The next start-up notes why it restarted.
                vTaskDelay(pdMS_TO_TICKS(200));
                esp_restart();
            }
        }
        speech_housekeeping();
        clock_checkpoint();
        if (s_alloc_fails != fails_logged) {
            fails_logged = s_alloc_fails;
            event_note("memory requests were refused (internal memory ran short)");
            ESP_LOGW(TAG, "RESULT memory request refused (%u so far): last was %u bytes, caps 0x%x, from %s; internal free then %u",
                     fails_logged, s_alloc_fail_size, s_alloc_fail_caps, s_alloc_fail_who, s_alloc_fail_free);
        }
        if (s_h.cpu_pct[0] >= 0 && t < 20 * 1000000) {
            ESP_LOGI(TAG, "RESULT chip %.1f C, cpu %d%% and %d%%", s_h.temp_c, s_h.cpu_pct[0], s_h.cpu_pct[1]);
        }
        vTaskDelay(pdMS_TO_TICKS(SAMPLE_MS));
    }
}

#ifdef CONFIG_SHED_TEST_HOOKS
// Test builds: pretend the watchdog has already restarted the board this many times.
void health_test_set_attempts(unsigned n) { s_watch.attempts = n; }
#endif

const char *health_restart_note(void)
{
    return s_restart_note[0] ? s_restart_note : NULL;
}

void health_start(void)
{
    // What the watchdog left behind is only meaningful straight after its own restart.
    if (esp_reset_reason() != ESP_RST_SW || s_watch.magic != WATCH_MAGIC) {
        s_watch.magic = WATCH_MAGIC;
        s_watch.attempts = 0;
        s_watch.fired = 0;
    }
    if (s_watch.fired) {
        snprintf(s_restart_note, sizeof(s_restart_note), "recording watchdog (nothing saved to the card for %u s; attempt %u)",
                 (unsigned)s_watch.stuck_s, (unsigned)s_watch.attempts);
        ESP_LOGW(TAG, "RESULT last restart: %s", s_restart_note);
    } else {
        s_watch.attempts = 0;                             // an ordinary requested restart starts afresh
    }
    s_watch.fired = 0;
    heap_caps_register_failed_alloc_callback(alloc_failed);
    // 8 KB: besides its own work it writes the event history and settings for others.
    xTaskCreatePinnedToCore(health_task, "health", 8192, NULL, 2, NULL, 0);
}

void health_get(health_t *out)
{
    *out = s_h;
    out->free_kb = esp_get_free_heap_size() / 1024;
    out->min_free_kb = esp_get_minimum_free_heap_size() / 1024;
    out->internal_free_kb = heap_caps_get_free_size(MALLOC_CAP_INTERNAL) / 1024;
    out->internal_min_kb = heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024;
    out->alloc_fails = s_alloc_fails;
    out->internal_block_kb = heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL) / 1024;
}
