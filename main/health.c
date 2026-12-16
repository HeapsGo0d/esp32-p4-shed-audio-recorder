#include "health.h"

#include "driver/temperature_sensor.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

static const char *TAG = "health";

#define SAMPLE_MS 5000

static health_t s_h = { .temp_c = -273, .temp_max_c = -273, .cpu_pct = { -1, -1 } };

// Memory requests that were refused: counted here, logged from the health task.
static volatile unsigned s_alloc_fails, s_alloc_fail_size, s_alloc_fail_caps;

static void alloc_failed(size_t size, uint32_t caps, const char *function_name)
{
    s_alloc_fails++;
    s_alloc_fail_size = size;
    s_alloc_fail_caps = caps;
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
        if (s_alloc_fails != fails_logged) {
            fails_logged = s_alloc_fails;
            ESP_LOGW(TAG, "RESULT memory request refused (%u so far): last was %u bytes, caps 0x%x; internal free %u",
                     fails_logged, s_alloc_fail_size, s_alloc_fail_caps, (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL));
        }
        if (s_h.cpu_pct[0] >= 0 && t < 20 * 1000000) {
            ESP_LOGI(TAG, "RESULT chip %.1f C, cpu %d%% and %d%%", s_h.temp_c, s_h.cpu_pct[0], s_h.cpu_pct[1]);
        }
        vTaskDelay(pdMS_TO_TICKS(SAMPLE_MS));
    }
}

void health_start(void)
{
    heap_caps_register_failed_alloc_callback(alloc_failed);
    xTaskCreatePinnedToCore(health_task, "health", 4096, NULL, 2, NULL, 0);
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
