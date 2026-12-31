// Host tests of the firmware-update check: the real main/ota_confirm.c with stand-ins for
// the chip (stubs/). Time is pretend: waiting advances a counter. See tools/host_tests.sh.
#define _GNU_SOURCE
#include <setjmp.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

int host_verbose;

#include OTA_C

static struct {
    // the situation
    bool mounted, worked_before, running, paused;
    int open_at_s, sync_at_s;            // when the first recording opens and when audio is first saved; 0 = never
    uint32_t write_errors;
    bool rollback_fails, valid_fails;
    // what happened
    int rollback_asked, valid_asked, card_noted, card_value;
    int64_t now_us, decided_us;
    TaskFunction_t task;
    void *arg;
    char events[1000];
} t;
static jmp_buf t_end;

void recorder_get_status(recorder_status_t *r)
{
    int now_s = t.now_us / 1000000;
    memset(r, 0, sizeof(*r));
    r->running = t.running;
    r->paused = t.paused;
    r->files_started = t.open_at_s && now_s >= t.open_at_s;
    bool saved = t.sync_at_s && now_s >= t.sync_at_s;
    r->last_sync_us = saved ? (int64_t)t.sync_at_s * 1000000 : 0;
    r->total_bytes = saved ? (uint64_t)(now_s - t.open_at_s) * REC_BYTES_PER_SECOND : 0;
    r->current_bytes = r->total_bytes;
    r->write_errors = t.write_errors;
    r->storage_fault = t.write_errors && !saved;
}
const esp_partition_t *esp_ota_get_running_partition(void) { return NULL; }
esp_err_t esp_ota_get_state_partition(const esp_partition_t *p, esp_ota_img_states_t *state)
{
    (void)p;
    *state = ESP_OTA_IMG_PENDING_VERIFY;
    return ESP_OK;
}
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void)
{
    t.valid_asked++;
    t.decided_us = t.now_us;
    return t.valid_fails ? ESP_FAIL : ESP_OK;
}
esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot(void)
{
    t.rollback_asked++;
    t.decided_us = t.now_us;
    if (t.rollback_fails) {
        return ESP_FAIL;
    }
    longjmp(t_end, 1);                                        // the board restarts: nothing after this runs
}
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out) { (void)ns; (void)mode; *out = 1; return ESP_OK; }
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_commit(nvs_handle_t h) { (void)h; return ESP_OK; }
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out) { (void)h; (void)key; *out = t.worked_before; return ESP_OK; }
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v) { (void)h; (void)key; t.card_noted++; t.card_value = v; return ESP_OK; }
void vTaskDelay(TickType_t ms) { t.now_us += (int64_t)ms * 1000; }
void vTaskDelete(TaskHandle_t h) { (void)h; longjmp(t_end, 2); }
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out)
{
    (void)name; (void)stack; (void)prio; (void)out;
    t.task = fn;
    t.arg = arg;
    return pdPASS;
}
void event_note(const char *text) { strncat(t.events, text, sizeof(t.events) - strlen(t.events) - 2); strcat(t.events, "\n"); }
void event_notef(const char *fmt, ...)
{
    char line[200];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(line, sizeof(line), fmt, ap);
    va_end(ap);
    event_note(line);
}
void events_flush(void) { }

static int g_bad, g_failed;
#define CHECK(cond, ...) do { if (!(cond)) { g_bad++; printf("      not as it should be: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static void run(void)
{
    t.now_us = 5 * 1000000LL;                                 // start-up takes a few seconds
    t.running = t.running || false;
    ota_confirm_when_healthy(t.mounted);
    if (t.task && setjmp(t_end) == 0) {
        t.task(t.arg);
    }
}
static void done(const char *id, const char *what)
{
    printf("%s %s  %s\n", g_bad ? "FAIL" : "pass", id, what);
    g_failed += g_bad != 0;
    g_bad = 0;
    memset(&t, 0, sizeof(t));
}
#define KEPT     (t.valid_asked == 1 && t.rollback_asked == 0)
#define SENT_BACK (t.rollback_asked == 1 && t.valid_asked == 0)
#define WHAT "(asked to go back %d time(s), approved %d time(s), %.0f s after start-up)", t.rollback_asked, t.valid_asked, t.decided_us / 1e6

int main(void)
{
    host_verbose = 0;
    t = (typeof(t)){ .mounted = true, .worked_before = true, .running = true, .open_at_s = 6, .sync_at_s = 12 };
    run();
    CHECK(KEPT, "healthy firmware was not kept " WHAT);
    CHECK(t.card_noted == 0 || t.card_value == 1, "the card was noted as not working");
    done("4a", "recording and saving audio within seconds: kept");

    t = (typeof(t)){ .mounted = true, .worked_before = true, .running = true, .open_at_s = 6, .sync_at_s = 0 };
    run();
    CHECK(SENT_BACK, "firmware that opened a file but never saved any audio was approved " WHAT);
    done("4b", "a file opened but no audio ever saved: goes back");

    t = (typeof(t)){ .mounted = true, .worked_before = true, .running = true, .open_at_s = 6, .sync_at_s = 0, .write_errors = 1, .rollback_fails = true };
    run();
    CHECK(t.rollback_asked >= 1 && t.valid_asked == 0, "the firmware was approved after going back had failed " WHAT);
    CHECK(strstr(t.events, "could not go back") != NULL, "nothing in the event history about the failure to go back");
    done("4c", "not recording and going back fails: not approved, and it says so");

    t = (typeof(t)){ .mounted = false, .worked_before = true, .running = false };
    run();
    CHECK(SENT_BACK, "firmware that cannot use a card which worked before was not sent back " WHAT);
    done("4d", "card worked before and does not mount now: goes back");

    t = (typeof(t)){ .mounted = false, .worked_before = true, .running = false, .rollback_fails = true };
    run();
    CHECK(t.rollback_asked >= 1 && t.valid_asked == 0, "the firmware was approved after going back had failed " WHAT);
    CHECK(t.card_noted == 0, "the card was noted as not working, which would stop this check next time");
    done("4e", "the same, and going back fails: not approved, card memory left alone");

    t = (typeof(t)){ .mounted = false, .worked_before = false, .running = false };
    run();
    CHECK(KEPT, "a board that has never had a working card should keep its firmware " WHAT);
    done("4f", "no card, and none before: kept");

    t = (typeof(t)){ .mounted = true, .worked_before = true, .running = true, .open_at_s = 30, .sync_at_s = 42 };
    run();
    CHECK(KEPT, "firmware that was slow to open its first file (30 s) but then recorded was sent back " WHAT);
    done("4g", "slow first card operations (first file after 30 s), then healthy: kept");

    t = (typeof(t)){ .mounted = true, .worked_before = true, .running = true, .paused = true };
    run();
    CHECK(KEPT, "a deliberate pause was taken for a fault " WHAT);
    done("4h", "recording paused on purpose: kept");

    t = (typeof(t)){ .mounted = true, .worked_before = true, .running = true };
    run();
    CHECK(SENT_BACK, "firmware that never opened a recording was not sent back " WHAT);
    CHECK(t.decided_us <= 200 * 1000000LL, "it took %.0f s to decide", t.decided_us / 1e6);
    done("4i", "never records at all: goes back, within a bounded time");

    t = (typeof(t)){ .mounted = true, .worked_before = true, .running = false };
    run();
    CHECK(SENT_BACK, "firmware whose recorder did not start was not sent back " WHAT);
    done("4j", "the recorder did not start: goes back");

    t = (typeof(t)){ .mounted = true, .worked_before = true, .running = true, .open_at_s = 6, .sync_at_s = 12, .write_errors = 2 };
    run();
    CHECK(KEPT, "an early card error that recording recovered from sent the firmware back " WHAT);
    done("4k", "card errors early on, then audio saved: kept");

    t = (typeof(t)){ .mounted = true, .worked_before = false, .running = true, .open_at_s = 6, .sync_at_s = 12, .valid_fails = true };
    run();
    CHECK(t.card_noted == 0, "approval failed, yet the card state was recorded as if it had succeeded");
    CHECK(strstr(t.events, "confirm") != NULL || strstr(t.events, "approv") != NULL, "nothing in the event history about the failed approval");
    done("4l", "approval itself fails: said, and nothing recorded as healthy");

    printf("%d failed\n", g_failed);
    return g_failed != 0;
}
