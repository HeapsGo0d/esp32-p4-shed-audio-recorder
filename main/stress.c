#include "health.h"
#include "stress.h"
#include "board.h"
#include "net.h"
#include "recorder.h"
#include "web.h"
#include "speech.h"

#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"

#ifdef CONFIG_SHED_TEST_HOOKS

static const char *TAG = "stress";

#define TEST_DIR   SD_MOUNT_POINT "/shedtest"
#define TEST_FILE  TEST_DIR "/stress.bin"
#define CHUNK      (64 * 1024)
#define SYNC_US    (5 * 1000 * 1000)

static const int s_bucket_ms[] = { 10, 25, 50, 100, 250, 500, 1000, 2000 };
#define N_BUCKETS (sizeof(s_bucket_ms) / sizeof(s_bucket_ms[0]) + 1)

static struct {
    volatile bool running;
    int secs, kbps;
    char report[1400];
} s;

static uint32_t next_rand(uint32_t *st)
{
    uint32_t x = *st;
    x ^= x << 13; x ^= x >> 17; x ^= x << 5;
    return *st = x;
}

static void fill(uint8_t *buf, size_t len, uint32_t *st)
{
    uint32_t *p = (uint32_t *)buf;
    for (size_t i = 0; i < len / 4; i++) {
        p[i] = next_rand(st);
    }
}

// GET /dev/offline?s=90: stay off Wi-Fi for that long, to rehearse an outage.
static void offline_task(void *arg)
{
    net_drop_for((int)(intptr_t)arg * 1000);
    vTaskDelete(NULL);
}

static esp_err_t h_offline(httpd_req_t *req)
{
    if (!web_authed(req)) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "login required");
    }
    char q[24], v[8];
    int s = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && httpd_query_key_value(q, "s", v, sizeof(v)) == ESP_OK) {
        s = atoi(v);
    }
    if (s < 1 || s > 300) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "s must be 1 to 300 seconds");
    }
    httpd_resp_sendstr(req, "going offline\n");
    xTaskCreate(offline_task, "offline", 4096, (void *)(intptr_t)s, 5, NULL);
    return ESP_OK;
}

#ifdef CONFIG_SHED_TEST_HOOKS
// GET /dev/fail?kind=w&count=3: make card operations fail on purpose (test builds only).
static esp_err_t h_fail(httpd_req_t *req)
{
    if (!web_authed(req)) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "login required");
    }
    char q[32], kind[4] = "", count[8] = "1";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "kind", kind, sizeof(kind));
        httpd_query_key_value(q, "count", count, sizeof(count));
    }
    if (kind[0] == 'd') {                                     // pretend the watchdog has acted this many times
        health_test_set_attempts(atoi(count));
        return httpd_resp_sendstr(req, "watchdog count set\n");
    }
    if (!kind[0] || !strchr("wiusr", kind[0])) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "kind is w, i, u, s or r");
    }
    recorder_test_fail(kind[0], atoi(count));
    return httpd_resp_sendstr(req, "armed\n");
}
#endif

static void drop_task(void *arg)
{
    net_drop_for(10000);
    vTaskDelete(NULL);
}

static void run_task(void *arg)
{
    uint8_t *buf = heap_caps_aligned_alloc(64, CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    uint8_t *ref = heap_caps_malloc(CHUNK, MALLOC_CAP_SPIRAM);
    int64_t total = (int64_t)s.secs * s.kbps * 1000;
    int chunks = total / CHUNK;
    int64_t period_us = (int64_t)CHUNK * 1000000 / (s.kbps * 1000);
    unsigned hist[N_BUCKETS] = { 0 };
    int64_t max_write = 0, max_sync = 0, max_late = 0, sum_write = 0;
    int errors = 0;
    unsigned disc0 = net_disconnect_count();

    mkdir(TEST_DIR, 0775);
    int fd = open(TEST_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (fd < 0 || !buf || !ref) {
        snprintf(s.report, sizeof(s.report), "FAILED to start: fd=%d buf=%p ref=%p\n", fd, buf, ref);
        goto out;
    }
    ESP_LOGI(TAG, "run: %d s at %d kB/s = %d chunks of %d bytes", s.secs, s.kbps, chunks, CHUNK);
    snprintf(s.report, sizeof(s.report), "running\n");

    uint32_t st = 0x5EED1234;
    int64_t t0 = esp_timer_get_time(), last_sync = t0;
    bool dropped = false;
    for (int i = 0; i < chunks; i++) {
        int64_t due = t0 + i * period_us, now = esp_timer_get_time();
        if (now < due) {
            vTaskDelay(pdMS_TO_TICKS((due - now) / 1000));
        } else if (now - due > max_late) {
            max_late = now - due;
        }
        // One third of the way in, drop Wi-Fi for 10 s from another task.
        if (!dropped && i >= chunks / 3) {
            dropped = true;
            xTaskCreate(drop_task, "drop", 4096, NULL, 5, NULL);
        }
        fill(buf, CHUNK, &st);
        int64_t a = esp_timer_get_time();
        ssize_t w = write(fd, buf, CHUNK);
        int64_t d = esp_timer_get_time() - a;
        if (w != CHUNK) {
            errors++;
        }
        sum_write += d;
        if (d > max_write) {
            max_write = d;
        }
        size_t b = 0;
        while (b < N_BUCKETS - 1 && d / 1000 >= s_bucket_ms[b]) {
            b++;
        }
        hist[b]++;
        if (a - last_sync >= SYNC_US) {
            int64_t sa = esp_timer_get_time();
            fsync(fd);
            int64_t sd = esp_timer_get_time() - sa;
            if (sd > max_sync) {
                max_sync = sd;
            }
            last_sync = esp_timer_get_time();
        }
    }
    int64_t write_secs_us = esp_timer_get_time() - t0;
    fsync(fd);
    close(fd);

    // Read back, compare with the generator, and hash for an end-to-end check from the PC.
    mbedtls_sha256_context sha;
    mbedtls_sha256_init(&sha);
    mbedtls_sha256_starts(&sha, 0);
    int bad_chunks = 0, read_chunks = 0;
    st = 0x5EED1234;
    int64_t r0 = esp_timer_get_time();
    fd = open(TEST_FILE, O_RDONLY);
    for (int i = 0; fd >= 0 && i < chunks; i++) {
        if (read(fd, buf, CHUNK) != CHUNK) {
            break;
        }
        fill(ref, CHUNK, &st);
        if (memcmp(buf, ref, CHUNK) != 0) {
            bad_chunks++;
        }
        mbedtls_sha256_update(&sha, buf, CHUNK);
        read_chunks++;
    }
    if (fd >= 0) {
        close(fd);
    }
    int64_t read_us = esp_timer_get_time() - r0;
    uint8_t dig[32];
    mbedtls_sha256_finish(&sha, dig);
    mbedtls_sha256_free(&sha);
    char hex[65];
    for (int i = 0; i < 32; i++) {
        sprintf(hex + i * 2, "%02x", dig[i]);
    }

    bool pass = errors == 0 && bad_chunks == 0 && read_chunks == chunks;
    int n = snprintf(s.report, sizeof(s.report),
        "RESULT stress: %s\n"
        "target rate        : %d kB/s for %d s\n"
        "written            : %lld bytes in %.1f s (%.0f kB/s achieved)\n"
        "write errors       : %d\n"
        "verify             : %d of %d chunks read back, %d mismatched\n"
        "sha256             : %s\n"
        "write latency      : mean %.1f ms, max %lld ms per 64 KB\n"
        "fsync latency      : max %lld ms (every 5 s)\n"
        "worst lateness     : %lld ms behind schedule (= %.0f KB of buffer needed)\n"
        "read-back speed    : %.0f kB/s\n"
        "wifi drops in run  : %u (1 deliberate), connected now: %s\n"
        "write latency histogram (64 KB writes):\n",
        pass ? "PASS" : "FAIL", s.kbps, s.secs,
        (long long)chunks * CHUNK, write_secs_us / 1e6, (double)chunks * CHUNK / 1000 / (write_secs_us / 1e6),
        errors, read_chunks, chunks, bad_chunks, hex,
        sum_write / 1000.0 / (chunks ? chunks : 1), max_write / 1000, max_sync / 1000,
        max_late / 1000, max_late / 1e6 * s.kbps,
        (double)read_chunks * CHUNK / 1000 / (read_us / 1e6),
        net_disconnect_count() - disc0, net_has_ip() ? "yes" : "no");
    for (size_t b = 0; b < N_BUCKETS && n < (int)sizeof(s.report); b++) {
        if (b < N_BUCKETS - 1) {
            n += snprintf(s.report + n, sizeof(s.report) - n, "  < %4d ms : %u\n", s_bucket_ms[b], hist[b]);
        } else {
            n += snprintf(s.report + n, sizeof(s.report) - n, "  >=%4d ms : %u\n", s_bucket_ms[b - 1], hist[b]);
        }
    }
out:
    printf("%s", s.report);
    free(buf);
    free(ref);
    s.running = false;
    vTaskDelete(NULL);
}

static int query_int(httpd_req_t *req, const char *key, int def)
{
    char q[64], v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, key, v, sizeof(v)) == ESP_OK) {
        return atoi(v);
    }
    return def;
}

static esp_err_t h_start(httpd_req_t *req)
{
    if (!web_authed(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        return httpd_resp_sendstr(req, "login required\n");
    }
    if (s.running) {
        return httpd_resp_sendstr(req, "already running\n");
    }
    s.secs = query_int(req, "secs", 180);
    s.kbps = query_int(req, "kbps", 1000);
    s.running = true;
    xTaskCreatePinnedToCore(run_task, "stress", 8192, NULL, 10, NULL, 1);
    return httpd_resp_sendstr(req, "started\n");
}

static esp_err_t h_result(httpd_req_t *req)
{
    if (!web_authed(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        return httpd_resp_sendstr(req, "login required\n");
    }
    httpd_resp_set_type(req, "text/plain");
    return httpd_resp_sendstr(req, s.report[0] ? s.report : "no run yet\n");
}

static esp_err_t h_stream(httpd_req_t *req)
{
    if (!web_authed(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        return httpd_resp_sendstr(req, "login required\n");
    }
    int mb = query_int(req, "mb", 20);
    static uint8_t block[16 * 1024];
    uint32_t st = 1;
    fill(block, sizeof(block), &st);
    httpd_resp_set_type(req, "application/octet-stream");
    for (int i = 0; i < mb * 64; i++) {
        if (httpd_resp_send_chunk(req, (char *)block, sizeof(block)) != ESP_OK) {
            return ESP_FAIL;
        }
    }
    return httpd_resp_send_chunk(req, NULL, 0);
}

static esp_err_t h_file(httpd_req_t *req)
{
    if (!web_authed(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        return httpd_resp_sendstr(req, "login required\n");
    }
    int fd = open(TEST_FILE, O_RDONLY);
    if (fd < 0) {
        return httpd_resp_send_404(req);
    }
    uint8_t *buf = heap_caps_aligned_alloc(64, 32 * 1024, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    httpd_resp_set_type(req, "application/octet-stream");
    esp_err_t err = ESP_OK;
    ssize_t n;
    while (buf && (n = read(fd, buf, 32 * 1024)) > 0) {
        if ((err = httpd_resp_send_chunk(req, (char *)buf, n)) != ESP_OK) {
            break;
        }
    }
    close(fd);
    free(buf);
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
}

static esp_err_t h_cleanup(httpd_req_t *req)
{
    if (!web_authed(req)) {
        httpd_resp_set_status(req, "401 Unauthorized");
        return httpd_resp_sendstr(req, "login required\n");
    }
    if (s.running) {
        return httpd_resp_sendstr(req, "busy\n");
    }
    int a = unlink(TEST_FILE), b = rmdir(TEST_DIR);
    char msg[64];
    snprintf(msg, sizeof(msg), "unlink=%d rmdir=%d\n", a, b);
    return httpd_resp_sendstr(req, msg);
}

#ifdef CONFIG_SHED_TEST_HOOKS
// GET /dev/tasks: every task with where its stack lives, its priority, core and share of processor time.
// Stack addresses: 0x4ff... is fast internal memory, 0x48... external memory, 0x5010... slow low-power memory.
static esp_err_t h_tasks(httpd_req_t *req)
{
    if (!web_authed(req)) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "login required");
    }
    UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *t = malloc(n * sizeof(TaskStatus_t));
    size_t cap = n * 96 + 64;
    char *out = malloc(cap);
    if (!t || !out) {
        free(t);
        free(out);
        return httpd_resp_send_500(req);
    }
    uint32_t total = 0;
    n = uxTaskGetSystemState(t, n, &total);
    int len = 0;
    for (UBaseType_t i = 0; i < n && len < (int)cap - 96; i++) {
        len += snprintf(out + len, cap - len, "%-18.16s stack %p prio %2u free %5u time %5.1f%%\n", t[i].pcTaskName,
                       t[i].pxStackBase, (unsigned)t[i].uxCurrentPriority,
                       (unsigned)t[i].usStackHighWaterMark, total ? t[i].ulRunTimeCounter * 100.0 / total : 0.0);
    }
    httpd_resp_set_type(req, "text/plain");
    esp_err_t err = httpd_resp_send(req, out, len);
    free(t);
    free(out);
    return err;
}

// GET /dev/crash?kind=stack|null: crash on purpose, to check the crash record.
static void crash_stack_task(void *arg)
{
    volatile char big[4096];                                  // far more than this task's stack
    memset((char *)big, 1, sizeof(big));
    vTaskDelay(pdMS_TO_TICKS(100));
    vTaskDelete(NULL);
}
static esp_err_t h_crash(httpd_req_t *req)
{
    if (!web_authed(req)) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "login required");
    }
    char q[24] = "";
    httpd_req_get_url_query_str(req, q, sizeof(q));
    httpd_resp_sendstr(req, "crashing\n");
    vTaskDelay(pdMS_TO_TICKS(300));
    if (strstr(q, "stack")) {
        xTaskCreate(crash_stack_task, "crashtest", 2048, NULL, 5, NULL);
    } else {
        volatile int *p = NULL;
        *p = 1;
    }
    return ESP_OK;
}

// GET /dev/vad?file=rec/2026-12-31/x.wav&ms=96&noise=320&mode=0&thr=0&energy=0&gain=1 starts a trial of
// detector settings on one recording; GET /dev/vad alone reports how it went.
static esp_err_t h_vad(httpd_req_t *req)
{
    if (!web_authed(req)) {
        return httpd_resp_send_err(req, HTTPD_401_UNAUTHORIZED, "login required");
    }
    char q[256] = "", file[96] = "", v[16];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && httpd_query_key_value(q, "file", file, sizeof(file)) == ESP_OK) {
        int ms = 96, noise = 320, mode = 0, gain = 1;
        float thr = 0, energy = 0;
        if (httpd_query_key_value(q, "ms", v, sizeof(v)) == ESP_OK) ms = atoi(v);
        if (httpd_query_key_value(q, "noise", v, sizeof(v)) == ESP_OK) noise = atoi(v);
        if (httpd_query_key_value(q, "mode", v, sizeof(v)) == ESP_OK) mode = atoi(v);
        if (httpd_query_key_value(q, "gain", v, sizeof(v)) == ESP_OK) gain = atoi(v);
        if (httpd_query_key_value(q, "thr", v, sizeof(v)) == ESP_OK) thr = atof(v);
        if (httpd_query_key_value(q, "energy", v, sizeof(v)) == ESP_OK) energy = atof(v);
        char path[128];
        snprintf(path, sizeof(path), "/sdcard/%s", file);
        if (strstr(file, "..") || !speech_try_start(path, mode, ms, noise, thr, energy, gain)) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "busy or bad file");
        }
    }
    char *out = malloc(1024);
    if (!out) {
        return httpd_resp_send_500(req);
    }
    size_t n = speech_try_result(out, 1024);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_send(req, out, n);
    free(out);
    return err;
}
#endif

#endif // CONFIG_SHED_TEST_HOOKS

// Developer endpoints (/dev/...) can drop Wi-Fi and write test data to the card,
// so they exist only in test builds.
void stress_register(httpd_handle_t srv)
{
#ifdef CONFIG_SHED_TEST_HOOKS
    const httpd_uri_t uris[] = {
        { .uri = "/dev/stress/start", .method = HTTP_GET, .handler = h_start },
        { .uri = "/dev/stress/result", .method = HTTP_GET, .handler = h_result },
        { .uri = "/dev/stress/stream", .method = HTTP_GET, .handler = h_stream },
        { .uri = "/dev/stress/file", .method = HTTP_GET, .handler = h_file },
        { .uri = "/dev/stress/cleanup", .method = HTTP_GET, .handler = h_cleanup },
        { .uri = "/dev/offline", .method = HTTP_GET, .handler = h_offline },
        { .uri = "/dev/fail", .method = HTTP_GET, .handler = h_fail },
        { .uri = "/dev/tasks", .method = HTTP_GET, .handler = h_tasks },
        { .uri = "/dev/crash", .method = HTTP_GET, .handler = h_crash },
        { .uri = "/dev/vad", .method = HTTP_GET, .handler = h_vad },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(srv, &uris[i]);
    }
#endif
}
