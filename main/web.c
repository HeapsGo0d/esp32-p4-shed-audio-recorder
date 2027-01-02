// Local web interface.
//
// Everything except the page shell and the login/setup calls needs a session
// cookie. Recordings are served with HTTP Range support (iPhone Safari will not
// play audio without it) from worker tasks, so a long download never blocks the
// rest of the interface.
#include "web.h"
#include "board.h"
#include "clock.h"
#include "live.h"
#include "audio_src.h"
#include "net.h"
#include "ota.h"
#include "tls.h"
#include "health.h"
#include "enhance.h"
#include "speech.h"
#include "events.h"
#include "esp_https_server.h"
#include "recorder.h"
#include "stress.h"

#include <ctype.h>
#include <math.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <sys/socket.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "freertos/idf_additions.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "mbedtls/sha256.h"
#include "nvs.h"

static const char *TAG = "web";

#define REC_ROOT       SD_MOUNT_POINT "/rec"
#define ENH_ROOT       SD_MOUNT_POINT "/enh"
#define MAX_SESSIONS   4
#define TOKEN_LEN      32                     // hex characters
#define MAX_DOWNLOADS  3
#define SEND_CHUNK     (32 * 1024)

extern const char index_html_start[] asm("_binary_index_html_start");
extern const char index_html_end[] asm("_binary_index_html_end");

// ---- password and sessions (kept in NVS so a restart does not log anyone out) ----

static struct {
    bool has_password;
    uint8_t salt[16], hash[32];
    char sessions[MAX_SESSIONS][TOKEN_LEN + 1];
    uint8_t next;
} s_auth;

static SemaphoreHandle_t s_download_slots;

static void auth_save(void)
{
    nvs_handle_t nvs;
    if (nvs_open("web", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_blob(nvs, "auth", &s_auth, sizeof(s_auth));
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

static void auth_load(void)
{
    nvs_handle_t nvs;
    size_t len = sizeof(s_auth);
    if (nvs_open("web", NVS_READONLY, &nvs) == ESP_OK) {
        if (nvs_get_blob(nvs, "auth", &s_auth, &len) != ESP_OK || len != sizeof(s_auth)) {
            memset(&s_auth, 0, sizeof(s_auth));
        }
        nvs_close(nvs);
    }
}

static void hash_password(const char *pw, const uint8_t *salt, uint8_t *out)
{
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    mbedtls_sha256_starts(&c, 0);
    mbedtls_sha256_update(&c, salt, 16);
    mbedtls_sha256_update(&c, (const uint8_t *)pw, strlen(pw));
    mbedtls_sha256_finish(&c, out);
    mbedtls_sha256_free(&c);
}

static bool authed(httpd_req_t *req)
{
    char sid[TOKEN_LEN + 1];
    size_t len = sizeof(sid);
    if (httpd_req_get_cookie_val(req, "sid", sid, &len) != ESP_OK || strlen(sid) != TOKEN_LEN) {
        return false;
    }
    for (int i = 0; i < MAX_SESSIONS; i++) {
        if (strcmp(sid, s_auth.sessions[i]) == 0) {
            return true;
        }
    }
#ifdef CONFIG_SHED_TEST_SESSION
    // Test builds only: a fixed session so automated checks need no password.
    if (strlen(CONFIG_SHED_TEST_SESSION) == TOKEN_LEN && strcmp(sid, CONFIG_SHED_TEST_SESSION) == 0) {
        return true;
    }
#endif
    return false;
}

static esp_err_t deny(httpd_req_t *req)
{
    httpd_resp_set_status(req, "401 Unauthorized");
    return httpd_resp_sendstr(req, "login required\n");
}

#define REQUIRE_AUTH(req) do { if (!authed(req)) { return deny(req); } } while (0)

static esp_err_t start_session(httpd_req_t *req)
{
    uint8_t raw[TOKEN_LEN / 2];
    esp_fill_random(raw, sizeof(raw));
    char *tok = s_auth.sessions[s_auth.next];
    for (size_t i = 0; i < sizeof(raw); i++) {
        sprintf(tok + i * 2, "%02x", raw[i]);
    }
    s_auth.next = (s_auth.next + 1) % MAX_SESSIONS;
    auth_save();
    char cookie[112];
    snprintf(cookie, sizeof(cookie), "sid=%s; Path=/; HttpOnly; Secure; SameSite=Strict; Max-Age=31536000", tok);
    httpd_resp_set_hdr(req, "Set-Cookie", cookie);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// Put a keep-marker beside a recording. False if the card refused.
static bool protect_file(const char *wav_path)
{
    char keep[640];
    snprintf(keep, sizeof(keep), "%s.keep", wav_path);
    int fd = open(keep, O_WRONLY | O_CREAT, 0664);
    if (fd < 0) {
        return false;
    }
    bool ok = fsync(fd) == 0;                              // as durable as the audio it protects
    return close(fd) == 0 && ok;
}

static void json_str(char *out, size_t len, const char *in);

static int read_body(httpd_req_t *req, char *buf, size_t len)
{
    if (req->content_len == 0 || req->content_len >= len) {
        return -1;
    }
    int got = 0;
    while (got < (int)req->content_len) {
        int r = httpd_req_recv(req, buf + got, req->content_len - got);
        if (r <= 0) {
            return -1;
        }
        got += r;
    }
    buf[got] = 0;
    return got;
}

// POST /api/setup (first visit only) and POST /api/login: body is the password as plain text.
static esp_err_t h_setup(httpd_req_t *req)
{
    char pw[80];
    if (s_auth.has_password) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "a password is already set");
    }
    if (read_body(req, pw, sizeof(pw)) < 8) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "password must be 8 to 79 characters");
    }
    esp_fill_random(s_auth.salt, sizeof(s_auth.salt));
    hash_password(pw, s_auth.salt, s_auth.hash);
    s_auth.has_password = true;
    ESP_LOGW(TAG, "web password set");
    return start_session(req);
}

static esp_err_t h_login(httpd_req_t *req)
{
    char pw[80];
    uint8_t h[32];
    if (!s_auth.has_password || read_body(req, pw, sizeof(pw)) < 1) {
        return deny(req);
    }
    hash_password(pw, s_auth.salt, h);
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) {
        diff |= h[i] ^ s_auth.hash[i];
    }
    if (diff) {
        vTaskDelay(pdMS_TO_TICKS(1500));                      // slow down guessing
        return deny(req);
    }
    return start_session(req);
}

// POST /api/password with two lines: the current password, then the new one.
// Signs out every other device; this one gets a fresh session.
static esp_err_t h_password(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char body[170];
    uint8_t h[32];
    if (read_body(req, body, sizeof(body)) < 1) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    char *fresh = strchr(body, '\n');
    if (!fresh) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    *fresh++ = 0;
    hash_password(body, s_auth.salt, h);
    uint8_t diff = 0;
    for (int i = 0; i < 32; i++) {
        diff |= h[i] ^ s_auth.hash[i];
    }
    if (diff) {
        vTaskDelay(pdMS_TO_TICKS(1500));                      // slow down guessing
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "the current password is not right");
    }
    size_t len = strlen(fresh);
    if (len < 8 || len > 79) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "the new password must be 8 to 79 characters");
    }
    esp_fill_random(s_auth.salt, sizeof(s_auth.salt));
    hash_password(fresh, s_auth.salt, s_auth.hash);
    memset(s_auth.sessions, 0, sizeof(s_auth.sessions));
    ESP_LOGW(TAG, "web password changed");
    event_note("page password changed");
    return start_session(req);                                // saves the new password and session together
}

static esp_err_t h_logout(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    memset(s_auth.sessions, 0, sizeof(s_auth.sessions));      // signs out every device
    auth_save();
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// GET /api/session: tells the page which screen to show.
static esp_err_t h_session(httpd_req_t *req)
{
    char out[64];
    snprintf(out, sizeof(out), "{\"setup\":%s,\"authed\":%s}",
             s_auth.has_password ? "false" : "true", authed(req) ? "true" : "false");
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// GET /cert: the recorder's HTTPS certificate, for telling a phone or PC to trust it.
// It is public by nature (every visitor is shown it), so no sign-in is needed.
static esp_err_t h_cert(httpd_req_t *req)
{
    const char *cert, *key;
    size_t cert_len, key_len;
    if (tls_identity(&cert, &cert_len, &key, &key_len) != ESP_OK) {
        return httpd_resp_send_500(req);
    }
    httpd_resp_set_type(req, "application/x-x509-ca-cert");
    httpd_resp_set_hdr(req, "Content-Disposition", "attachment; filename=\"sound-recorder.crt\"");
    return httpd_resp_send(req, cert, cert_len - 1);
}

static esp_err_t h_index(httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html; charset=utf-8");
    httpd_resp_set_hdr(req, "Cache-Control", "no-cache");
    return httpd_resp_send(req, index_html_start, index_html_end - index_html_start - 1);   // minus the trailing NUL
}

// ---- status -------------------------------------------------------------------



static esp_err_t h_status(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    recorder_status_t r;
    recorder_get_status(&r);
    char now[40] = "";
    if (clock_is_synced()) {
        time_t t = time(NULL);
        struct tm tm;
        localtime_r(&t, &tm);
        strftime(now, sizeof(now), "%Y-%m-%d %H:%M:%S %z", &tm);
    }
    const char *cur = r.current_file[0] ? r.current_file + strlen(REC_ROOT) + 1 : "";
    health_t hl;
    health_get(&hl);
    char fault[160];
    json_str(fault, sizeof(fault), r.last_fault);
    char *out = malloc(1900);
    if (!out) {
        return httpd_resp_send_500(req);
    }
    snprintf(out, 1900,
        "{\"uptime_s\":%lld,\"time\":\"%s\",\"recording\":%s,\"paused\":%s,\"pause_reason\":%d,\"pause_end\":%lld,\"mic_fault\":%d,"
        "\"current_file\":\"%s\",\"current_file_s\":%.1f,\"captured_s\":%u,"
        "\"written_mb\":%.1f,\"files_started\":%u,\"files_completed\":%u,\"files_deleted\":%u,"
        "\"overrun_frames\":%u,\"write_errors\":%u,\"storage_fault\":%s,\"max_write_ms\":%u,\"max_change_ms\":%u,\"sync_age_s\":%d,"
        "\"buffer_used_kb\":%u,\"buffer_high_water_kb\":%u,\"buffer_size_kb\":%u,"
        "\"card_free_mb\":%u,\"card_total_mb\":%u,\"file_seconds\":%d,\"fw_trial\":%s,\"fw_id\":\"%s\","
        "\"wifi_drops\":%u,\"wifi_rssi\":%d,\"ip\":\"%s\",\"hotspot\":%s,\"wifi_trial\":%d,"
        "\"build\":\"%s\",\"restart_reason\":\"%s\",\"free_heap_kb\":%u,\"min_free_heap_kb\":%u,\"internal_free_kb\":%u,\"internal_min_kb\":%u,\"internal_block_kb\":%u,\"alloc_fails\":%u,"
        "\"lost_buffer_frames\":%u,\"lost_card_frames\":%u,\"last_fault\":\"%s\",\"last_fault_age_s\":%d,"
        "\"temp_c\":%.1f,\"temp_max_c\":%.1f,\"cpu\":[%d,%d]}",
        esp_timer_get_time() / 1000000, now, r.running && !r.paused ? "true" : "false",
        r.paused ? "true" : "false", r.pause_reason, (long long)r.pause_end, r.mic_fault,
        cur, r.current_bytes / (double)REC_BYTES_PER_SECOND, (unsigned)r.seconds_captured,
        r.total_bytes / 1048576.0, (unsigned)r.files_started, (unsigned)r.files_completed, (unsigned)r.files_deleted,
        (unsigned)(r.overrun_frames + r.unsaved_frames), (unsigned)r.write_errors, r.storage_fault ? "true" : "false",
        (unsigned)r.max_write_ms, (unsigned)r.max_change_ms, r.last_sync_us ? (int)((esp_timer_get_time() - r.last_sync_us) / 1000000) : -1,
        (unsigned)(r.ring_used / 1024), (unsigned)(r.ring_high_water / 1024), (unsigned)(r.ring_size / 1024),
        (unsigned)r.card_free_mb, (unsigned)r.card_total_mb, CONFIG_SHED_FILE_SECONDS, ota_on_trial() ? "true" : "false", ota_id(),
        net_disconnect_count(), net_rssi(), net_ip(), net_hotspot_open() ? "true" : "false", (int)net_trial(),
        ota_build(), web_restart_reason(), hl.free_kb, hl.min_free_kb, hl.internal_free_kb, hl.internal_min_kb, hl.internal_block_kb, hl.alloc_fails,
        (unsigned)r.overrun_frames, (unsigned)r.unsaved_frames, fault,
        r.last_fault[0] ? (int)((esp_timer_get_time() - r.last_fault_us) / 1000000) : -1,
        hl.temp_c, hl.temp_max_c, hl.cpu_pct[0], hl.cpu_pct[1]);
    httpd_resp_set_type(req, "application/json");
    esp_err_t err = httpd_resp_sendstr(req, out);
    free(out);
    return err;
}

// Why the recorder last started, in plain words.
const char *web_restart_reason(void)
{
    if (health_restart_note()) {
        return health_restart_note();
    }
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:  return "power was connected";
    case ESP_RST_SW:       return "restart requested";
    case ESP_RST_PANIC:    return "software crash";
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:      return "watchdog (the software hung)";
    case ESP_RST_BROWNOUT: return "power dipped too low";
    case ESP_RST_USB:
    case ESP_RST_JTAG:     return "reset over USB";
    case ESP_RST_EXT:      return "reset button";
    default:               return "unknown";
    }
}

static float to_db(int v) { return v > 0 ? 20.0f * log10f(v / 32768.0f) : -96.0f; }

// GET /api/level: small and quick, polled a few times a second for the meter.
static esp_err_t h_level(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    recorder_status_t r;
    recorder_get_status(&r);
    char out[120];
    snprintf(out, sizeof(out), "{\"stereo\":%s,\"peak_db\":[%.1f,%.1f],\"rms_db\":[%.1f,%.1f]}",
             audio_src_external() ? "true" : "false", to_db(r.level_peak[0]), to_db(r.level_peak[1]),
             to_db(r.level_rms[0]), to_db(r.level_rms[1]));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// ---- recordings: listing ----------------------------------------------------------

static bool is_wav(const char *name)
{
    size_t n = strlen(name);
    return n > 4 && strcmp(name + n - 4, ".wav") == 0;
}

// Only names the recorder itself creates are accepted: no "..", no odd characters.
static bool safe_name(const char *s)
{
    if (!*s || strstr(s, "..")) {
        return false;
    }
    for (; *s; s++) {
        if (!isalnum((unsigned char)*s) && !strchr("_+-.", *s)) {
            return false;
        }
    }
    return true;
}

// GET /api/days -> [{"day":"2026-12-15","files":12}, ...]
static esp_err_t h_days(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    recorder_status_t r;
    recorder_get_status(&r);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "[");
    DIR *root = opendir(REC_ROOT);
    struct dirent *d;
    bool first = true;
    while (root && (d = readdir(root)) != NULL) {
        if (d->d_type != DT_DIR) {
            continue;
        }
        char path[300], item[200], first_name[40] = "";
        int files = 0, kept = 0;
        uint64_t bytes = 0, kept_bytes = 0;
        snprintf(path, sizeof(path), REC_ROOT "/%s", d->d_name);
        DIR *sub = opendir(path);
        struct dirent *f;
        while (sub && (f = readdir(sub)) != NULL) {
            if (!is_wav(f->d_name)) {
                continue;
            }
            char file[600], keep[610];
            struct stat st = { 0 }, ks;
            snprintf(file, sizeof(file), "%s/%s", path, f->d_name);
            snprintf(keep, sizeof(keep), "%s.keep", file);
            stat(file, &st);
            // The file being recorded is preallocated at full size; count only what it holds so far.
            uint64_t data = strcmp(file, r.current_file) == 0 ? r.current_bytes
                            : (st.st_size > REC_WAV_HEADER ? st.st_size - REC_WAV_HEADER : 0);
            files++;
            bytes += data;
            if (stat(keep, &ks) == 0) {
                kept++;
                kept_bytes += data;
            }
            if (!first_name[0] || strcmp(f->d_name, first_name) < 0) {
                strlcpy(first_name, f->d_name, sizeof(first_name));
            }
        }
        if (sub) {
            closedir(sub);
        }
        if (files == 0 || !safe_name(d->d_name)) {
            continue;
        }
        snprintf(item, sizeof(item),
                 "%s{\"day\":\"%.20s\",\"files\":%d,\"seconds\":%.0f,\"mb\":%.0f,\"protected\":%d,\"protected_mb\":%.0f,\"first\":\"%.36s\"}",
                 first ? "" : ",", d->d_name, files, bytes / (double)REC_BYTES_PER_SECOND, bytes / 1048576.0, kept,
                 kept_bytes / 1048576.0, first_name);
        httpd_resp_sendstr_chunk(req, item);
        first = false;
    }
    if (root) {
        closedir(root);
    }
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

// GET /api/list?day=2026-12-15 -> [{"name":..,"seconds":..,"mb":..,"protected":..,"recording":..}, ...]
static esp_err_t h_list(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[64], day[24] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "day", day, sizeof(day)) != ESP_OK || !safe_name(day)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad day");
    }
    recorder_status_t r;
    recorder_get_status(&r);
    char dir[64];
    snprintf(dir, sizeof(dir), REC_ROOT "/%s", day);
    DIR *d = opendir(dir);
    if (!d) {
        return httpd_resp_send_404(req);
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "[");
    struct dirent *f;
    bool first = true;
    while ((f = readdir(d)) != NULL) {
        if (!is_wav(f->d_name) || !safe_name(f->d_name)) {
            continue;
        }
        char path[400], keep[410], item[200];
        struct stat st = { 0 }, ks;
        snprintf(path, sizeof(path), "%s/%s", dir, f->d_name);
        snprintf(keep, sizeof(keep), "%s.keep", path);
        stat(path, &st);
        bool recording = strcmp(path, r.current_file) == 0;
        uint32_t data = recording ? r.current_bytes : (st.st_size > REC_WAV_HEADER ? st.st_size - REC_WAV_HEADER : 0);
        snprintf(item, sizeof(item), "%s{\"name\":\"%.60s\",\"seconds\":%.1f,\"mb\":%.1f,\"protected\":%s,\"recording\":%s}",
                 first ? "" : ",", f->d_name, data / (double)REC_BYTES_PER_SECOND, data / 1048576.0,
                 stat(keep, &ks) == 0 ? "true" : "false", recording ? "true" : "false");
        httpd_resp_sendstr_chunk(req, item);
        first = false;
    }
    closedir(d);
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

// Turn /rec/<day>/<file>[?...] into a card path, refusing anything unexpected.
static bool rec_path(const char *uri, char *out, size_t len)
{
    char tmp[128];
    strlcpy(tmp, uri, sizeof(tmp));
    char *q = strchr(tmp, '?');
    if (q) {
        *q = 0;
    }
    // /rec/<day>/<file> is a recording; /enh/<set>/<file> is a processed version of a clip.
    bool enh = strncmp(tmp, "/enh/", 5) == 0;
    if (!enh && strncmp(tmp, "/rec/", 5) != 0) {
        return false;
    }
    char *day = tmp + 5, *slash = strchr(day, '/');
    if (!slash) {
        return false;
    }
    *slash = 0;
    size_t flen = strlen(slash + 1);
    bool text = enh && flen > 4 && strcmp(slash + 1 + flen - 4, ".txt") == 0;   // a set's notes
    if (!safe_name(day) || !safe_name(slash + 1) || !(is_wav(slash + 1) || text)) {
        return false;
    }
    snprintf(out, len, "%s/%s/%s", enh ? ENH_ROOT : REC_ROOT, day, slash + 1);
    return true;
}

// POST /rec/<day>/<file>?protect=1|0  or  ?delete=1
static esp_err_t h_rec_post(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char path[160], keep[170], q[32], v[4];
    if (!rec_path(req->uri, path, sizeof(path)) || httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    snprintf(keep, sizeof(keep), "%s.keep", path);
    recorder_status_t r;
    recorder_get_status(&r);
    struct stat st;
    if (stat(path, &st) != 0) {
        return httpd_resp_send_404(req);
    }
    if (httpd_query_key_value(q, "protect", v, sizeof(v)) == ESP_OK) {
        if (v[0] == '1' ? !protect_file(path) : (unlink(keep) != 0 && errno != ENOENT)) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the card refused the change");
        }
    } else if (httpd_query_key_value(q, "delete", v, sizeof(v)) == ESP_OK) {
        if (strcmp(path, r.current_file) == 0) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "that file is being recorded");
        }
        if (recorder_is_protected(path)) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "unprotect it first");
        }
        if (unlink(path) != 0) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the card refused to delete it");
        }
        *strrchr(path, '/') = 0;
        recorder_tidy_day(path);
    } else {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// POST /api/bulk?day=2026-12-15&action=delete|protect|unprotect, body: file names, one per line.
// Protected recordings and the one being recorded are never deleted here; they are counted as skipped.
static esp_err_t h_bulk(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[64], day[24] = "", action[12] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "day", day, sizeof(day)) != ESP_OK || !safe_name(day) ||
        httpd_query_key_value(q, "action", action, sizeof(action)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    int act = strcmp(action, "delete") == 0 ? 'd' : strcmp(action, "protect") == 0 ? 'p'
              : strcmp(action, "unprotect") == 0 ? 'u' : 0;
    if (!act || req->content_len < 1 || req->content_len > 8000) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    char *body = malloc(req->content_len + 1);
    if (!body) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    }
    size_t have = 0;
    while (have < req->content_len) {
        int n = httpd_req_recv(req, body + have, req->content_len - have);
        if (n <= 0) {
            free(body);
            return ESP_FAIL;
        }
        have += n;
    }
    body[have] = 0;
    recorder_status_t r;
    recorder_get_status(&r);
    int done = 0, skipped = 0;
    char *save = NULL;
    for (char *name = strtok_r(body, "\r\n", &save); name; name = strtok_r(NULL, "\r\n", &save)) {
        char path[160], keep[170];
        struct stat st;
        if (!safe_name(name) || !is_wav(name) || strlen(name) > 60) {
            skipped++;
            continue;
        }
        snprintf(path, sizeof(path), REC_ROOT "/%s/%s", day, name);
        snprintf(keep, sizeof(keep), "%s.keep", path);
        if (stat(path, &st) != 0) {
            skipped++;
        } else if (act == 'p') {
            bool ok = protect_file(path);
            done += ok;
            skipped += !ok;
        } else if (act == 'u') {
            bool ok = unlink(keep) == 0 || errno == ENOENT;
            done += ok;
            skipped += !ok;
        } else if (strcmp(path, r.current_file) == 0 || recorder_is_protected(path) || unlink(path) != 0) {
            skipped++;
        } else {
            done++;
        }
    }
    free(body);
    if (act == 'd') {
        char dir[64];
        snprintf(dir, sizeof(dir), REC_ROOT "/%s", day);
        recorder_tidy_day(dir);
    }
    char out[64];
    snprintf(out, sizeof(out), "{\"done\":%d,\"skipped\":%d}", done, skipped);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// GET /api/speech?day=2026-12-15 -> 8640 bytes, one per 10 seconds of the day:
// 0 = not listened to, otherwise 1 + the percentage of it that was speech.
static esp_err_t h_speech(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[64], day[24] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "day", day, sizeof(day)) != ESP_OK || !safe_name(day)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad day");
    }
    uint8_t *out = malloc(REC_SPEECH_BYTES);
    if (!out) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    }
    speech_read_day(day, out);
    httpd_resp_set_type(req, "application/octet-stream");
    esp_err_t err = httpd_resp_send(req, (const char *)out, REC_SPEECH_BYTES);
    free(out);
    return err;
}

// GET /api/events -> the recent history, newest first: [{"t":"2026-12-17 12:27:30","e":"Wi-Fi connection lost"},...]
static esp_err_t h_events(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    const size_t cap = 6000;
    char *text = malloc(cap), item[420], esc[200];
    if (!text) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    }
    size_t n = events_recent(text, cap);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "[");
    bool first = true;
    while (n > 0) {
        // Take lines off the end, so the newest comes first.
        text[--n] = 0;                                        // the newline that ends the last line
        char *line = n ? memrchr(text, '\n', n) : NULL;
        line = line ? line + 1 : text;
        char *tab = strchr(line, '\t');
        if (tab) {
            *tab = 0;
            int len = snprintf(item, sizeof(item), "%s{\"t\":\"", first ? "" : ",");
            json_str(item + len, 60, line);
            len += strlen(item + len);
            json_str(esc, sizeof(esc), tab + 1);
            snprintf(item + len, sizeof(item) - len, "\",\"e\":\"%s\"}", esc);
            httpd_resp_sendstr_chunk(req, item);
            first = false;
        }
        n = line - text;
    }
    free(text);
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

// GET /api/speechscan                 -> whether a scan of earlier recordings is running, and how far it is
// POST /api/speechscan?day=2026-12-15 -> mark that day's recordings that have no speech marks yet
// POST /api/speechscan?stop=1         -> stop the scan (what it has done is kept)
static esp_err_t h_scan(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[64], day[24] = "", out[200], esc[80];
    if (req->method == HTTP_POST) {
        if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "which day?");
        }
        if (strstr(q, "stop=1")) {
            speech_scan_stop();
        } else if (httpd_query_key_value(q, "day", day, sizeof(day)) != ESP_OK || !safe_name(day) ||
                   strlen(day) != 10 || !isdigit((unsigned char)day[0])) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "which day?");
        } else {
            esp_err_t err = speech_scan_start(day);
            if (err == ESP_ERR_INVALID_STATE) {
                httpd_resp_set_status(req, "409 Conflict");
                return httpd_resp_sendstr(req, "a scan is already running");
            }
            if (err != ESP_OK) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR,
                                           err == ESP_ERR_NOT_SUPPORTED ? "speech marking is not available on this board" : "could not start");
            }
        }
    }
    bool busy;
    const char *sday, *note;
    int done, total;
    speech_scan_status(&busy, &sday, &done, &total, &note);
    json_str(esc, sizeof(esc), note);
    snprintf(out, sizeof(out), "{\"available\":%s,\"busy\":%s,\"day\":\"%s\",\"done\":%d,\"total\":%d,\"note\":\"%s\",\"missed_s\":%u}",
             speech_running() ? "true" : "false", busy ? "true" : "false", sday, done, total, esc,
             (unsigned)(recorder_speech_missed_ms() / 1000));
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// GET /api/levels?day=2026-12-15 -> 8640 pairs of bytes, one pair per 10 seconds of the day:
// loudest moment, then average. 0 = nothing recorded; otherwise -(value - 1) / 2 dB.
static esp_err_t h_levels(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[64], day[24] = "", path[96];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "day", day, sizeof(day)) != ESP_OK || !safe_name(day)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad day");
    }
    snprintf(path, sizeof(path), REC_ROOT "/%s/" REC_LEVELS_FILE, day);
    const int out_len = 8640 * 2, chunk = 20 * 360;             // read an hour at a time
    uint8_t *out = calloc(1, out_len), *in = malloc(chunk);
    int fd = open(path, O_RDONLY);
    if (!out || !in) {
        free(out);
        free(in);
        if (fd >= 0) {
            close(fd);
        }
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
    }
    for (int hour = 0; fd >= 0 && hour < 24; hour++) {
        if (read(fd, in, chunk) != chunk) {
            break;
        }
        for (int slot = 0; slot < 360; slot++) {
            // Smaller codes are louder, so the loudest second in the slot is the smallest non-zero peak.
            int peak = 0, sum = 0, n = 0;
            for (int s = 0; s < 10; s++) {
                int p = in[(slot * 10 + s) * 2], a = in[(slot * 10 + s) * 2 + 1];
                if (p) {
                    peak = !peak || p < peak ? p : peak;
                    sum += a;
                    n++;
                }
            }
            out[(hour * 360 + slot) * 2] = peak;
            out[(hour * 360 + slot) * 2 + 1] = n ? sum / n : 0;
        }
    }
    if (fd >= 0) {
        close(fd);
    }
    httpd_resp_set_type(req, "application/octet-stream");
    httpd_resp_set_hdr(req, "Cache-Control", "no-store");
    esp_err_t err = httpd_resp_send(req, (const char *)out, out_len);
    free(out);
    free(in);
    return err;
}

// POST /api/pause?minutes=60 (timed), ?minutes=-1 (until resumed), ?minutes=0 (resume now)
static esp_err_t h_pause(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[32], v[8];
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "minutes", v, sizeof(v)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    int minutes = atoi(v);
    if (minutes > 7 * 24 * 60) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "a timed pause can be a week at most");
    }
    if (recorder_pause(minutes) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   "the recorder does not know the time yet, so only \"until I resume\" is possible");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// ---- recordings: download and playback --------------------------------------------

// A download that cannot be finished: shut the connection, so the browser sees
// a broken download instead of waiting forever for the rest. The web server then
// notices the dead connection and tidies it up itself. (Asking the server to close
// it by number is not safe from here: by the time it acts, that number can belong
// to a newer connection, and closing that one mid-download crashed the recorder.)
static void cut_connection(httpd_req_t *req)
{
    shutdown(httpd_req_to_sockfd(req), SHUT_RDWR);
}

// Working buffer for a download or clip. It lives in external memory: the chip's
// internal memory is scarce and fragmented, and the card driver can read straight
// into external memory when the buffer is aligned like this.
static uint8_t *download_buffer(void)
{
    uint8_t *buf = heap_caps_aligned_alloc(64, SEND_CHUNK, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    return buf ? buf : heap_caps_aligned_alloc(64, SEND_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
}

// Send a whole piece of a download. A send that times out because the network is
// briefly stuck is retried for up to half a minute before giving up.
static bool send_all(httpd_req_t *req, const char *buf, size_t len)
{
    int stuck = 0;
    while (len > 0) {
        errno = 0;
        int n = httpd_send(req, buf, len);
        if (n > 0) {
            buf += n;
            len -= n;
            stuck = 0;
        } else if (errno == EAGAIN && ++stuck < 6) {
            ESP_LOGW(TAG, "download send stalled, retrying (%d)", stuck);
        } else {
            ESP_LOGW(TAG, "RESULT download send failed: %d (errno %d)", n, errno);
            cut_connection(req);
            return false;
        }
    }
    return true;
}

static void serve_recording(httpd_req_t *req)
{
    char path[160];
    struct stat st;
    if (!rec_path(req->uri, path, sizeof(path)) || stat(path, &st) != 0) {
        httpd_resp_send_404(req);
        return;
    }
    // The file being recorded is preallocated at full size; serve only the audio
    // written so far, behind a header that describes exactly that much.
    recorder_status_t r;
    recorder_get_status(&r);
    bool live = strcmp(path, r.current_file) == 0;
    uint8_t live_header[REC_WAV_HEADER];
    int64_t total = st.st_size;
    if (live) {
        uint32_t data = r.current_bytes - r.current_bytes % REC_BYTES_PER_FRAME;
        recorder_wav_header(live_header, data);
        total = REC_WAV_HEADER + data;
    }

    int64_t first = 0, last = total - 1;
    char range[64];
    bool partial = httpd_req_get_hdr_value_str(req, "Range", range, sizeof(range)) == ESP_OK &&
                   strncmp(range, "bytes=", 6) == 0;
    if (partial) {
        char *spec = range + 6, *dash = strchr(spec, '-');
        if (!dash) {
            partial = false;
        } else if (dash == spec) {                            // "-N": the last N bytes
            first = total - atoll(dash + 1);
        } else {
            first = atoll(spec);
            if (dash[1]) {
                last = atoll(dash + 1);
            }
        }
        if (last >= total) {
            last = total - 1;
        }
        if (first < 0) {
            first = 0;
        }
        if (partial && first > last) {
            char h[160];
            int n = snprintf(h, sizeof(h), "HTTP/1.1 416 Range Not Satisfiable\r\nContent-Range: bytes */%lld\r\n"
                             "Content-Length: 0\r\n\r\n", (long long)total);
            send_all(req, h, n);
            return;
        }
    }

    const char *name = strrchr(path, '/') + 1;
    char q[16], hdr[420];
    bool download = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && strstr(q, "dl=1");
    int n = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 %s\r\nContent-Type: audio/wav\r\nAccept-Ranges: bytes\r\nContent-Length: %lld\r\n",
        partial ? "206 Partial Content" : "200 OK", (long long)(last - first + 1));
    if (partial) {
        n += snprintf(hdr + n, sizeof(hdr) - n, "Content-Range: bytes %lld-%lld/%lld\r\n",
                      (long long)first, (long long)last, (long long)total);
    }
    if (download) {
        n += snprintf(hdr + n, sizeof(hdr) - n, "Content-Disposition: attachment; filename=\"%s\"\r\n", name);
    }
    n += snprintf(hdr + n, sizeof(hdr) - n, "Cache-Control: private, max-age=%d\r\n\r\n", live ? 0 : 86400);

    int fd = open(path, O_RDONLY);
    uint8_t *buf = download_buffer();
    if (fd < 0 || !buf) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        httpd_resp_sendstr(req, "the recorder is too busy to send that just now\n");
        goto done;
    }
    if (!send_all(req, hdr, n)) {
        goto done;
    }
    // Read from a sector boundary so card reads stay aligned whatever the range asks for.
    int64_t pos = first - first % 512;
    lseek(fd, pos, SEEK_SET);
    while (pos <= last) {
        ssize_t got = read(fd, buf, SEND_CHUNK);
        if (got <= 0) {
            ESP_LOGW(TAG, "RESULT download cut short: card read failed (errno %d)", errno);
            cut_connection(req);
            break;
        }
        if (live && pos < REC_WAV_HEADER) {
            memcpy(buf, live_header + pos, REC_WAV_HEADER - pos);
        }
        int64_t from = first > pos ? first - pos : 0;
        int64_t to = (last + 1 - pos) < got ? (last + 1 - pos) : got;
        if (to > from && !send_all(req, (char *)buf + from, to - from)) {
            break;                                            // browser closed the connection
        }
        pos += got;
    }
done:
    if (fd >= 0) {
        close(fd);
    }
    free(buf);
}

// ---- recordings: a clip cut from one or more files ---------------------------------------

#define MAX_CLIP_SECONDS 3600
#define MAX_CLIP_PARTS   48

typedef struct {
    char name[40];
    int start_s;                               // seconds after midnight, from the file name
    uint32_t data_bytes;
} clip_file_t;

static int by_start(const void *a, const void *b)
{
    return ((const clip_file_t *)a)->start_s - ((const clip_file_t *)b)->start_s;
}

// GET /api/clip?day=2026-12-15&start=52320&len=480 (start: seconds after midnight)
// Sends one WAV holding whatever was recorded in that window. Gaps between files
// (a restart, say) are simply closed up.
static void serve_clip(httpd_req_t *req)
{
    char q[96], day[24] = "", v[12];
    int start = -1, len = 0;
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "day", day, sizeof(day));
        if (httpd_query_key_value(q, "start", v, sizeof(v)) == ESP_OK) {
            start = atoi(v);
        }
        if (httpd_query_key_value(q, "len", v, sizeof(v)) == ESP_OK) {
            len = atoi(v);
        }
    }
    if (!safe_name(day) || !isdigit((unsigned char)day[0]) || start < 0 || start >= 86400 ||
        len < 1 || len > MAX_CLIP_SECONDS) {
        httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "clips are 1 second to 1 hour within one day");
        return;
    }
    recorder_status_t r;
    recorder_get_status(&r);
    char dir[64];
    snprintf(dir, sizeof(dir), REC_ROOT "/%s", day);
    clip_file_t *files = calloc(MAX_CLIP_PARTS, sizeof(clip_file_t));
    uint8_t *buf = download_buffer();
    DIR *d = opendir(dir);
    int n = 0;
    struct dirent *f;
    while (files && d && (f = readdir(d)) != NULL && n < MAX_CLIP_PARTS) {
        // Names look like 20261215T143200+1030.wav: the clock time is at offset 9.
        if (!is_wav(f->d_name) || strlen(f->d_name) < 15 || f->d_name[8] != 'T') {
            continue;
        }
        int hh = 0, mm = 0, ss = 0;
        if (sscanf(f->d_name + 9, "%2d%2d%2d", &hh, &mm, &ss) != 3) {
            continue;
        }
        char path[400];
        struct stat st;
        snprintf(path, sizeof(path), "%s/%s", dir, f->d_name);
        if (stat(path, &st) != 0) {
            continue;
        }
        uint32_t data = strcmp(path, r.current_file) == 0 ? r.current_bytes
                        : (st.st_size > REC_WAV_HEADER ? st.st_size - REC_WAV_HEADER : 0);
        int begin = hh * 3600 + mm * 60 + ss;
        if (begin >= start + len || begin + (int)(data / REC_BYTES_PER_SECOND) <= start) {
            continue;                           // entirely outside the window
        }
        strlcpy(files[n].name, f->d_name, sizeof(files[n].name));
        files[n].start_s = begin;
        files[n++].data_bytes = data - data % REC_BYTES_PER_FRAME;
    }
    if (d) {
        closedir(d);
    }
    if (!files || !buf) {
        httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "out of memory");
        goto done;
    }
    qsort(files, n, sizeof(clip_file_t), by_start);

    // Work out which bytes of each file fall in the window. Whole seconds keep every
    // read on a sector boundary (one second is 375 sectors).
    uint32_t total = 0;
    int64_t from[MAX_CLIP_PARTS], count[MAX_CLIP_PARTS];
    for (int i = 0; i < n; i++) {
        int skip = start > files[i].start_s ? start - files[i].start_s : 0;
        int64_t a = (int64_t)skip * REC_BYTES_PER_SECOND;
        int64_t b = (int64_t)(start + len - files[i].start_s) * REC_BYTES_PER_SECOND;
        if (b > files[i].data_bytes) {
            b = files[i].data_bytes;
        }
        from[i] = a;
        count[i] = b > a ? b - a : 0;
        total += count[i];
    }
    if (total == 0) {
        httpd_resp_send_err(req, HTTPD_404_NOT_FOUND, "nothing was recorded in that time");
        goto done;
    }

    uint8_t wav[REC_WAV_HEADER];
    recorder_wav_header(wav, total);
    char hdr[300];
    int h = snprintf(hdr, sizeof(hdr),
        "HTTP/1.1 200 OK\r\nContent-Type: audio/wav\r\nContent-Length: %u\r\n"
        "Content-Disposition: attachment; filename=\"sound_%s_%02d%02d%02d_%ds.wav\"\r\n\r\n",
        (unsigned)(REC_WAV_HEADER + total), day, start / 3600, start / 60 % 60, start % 60, len);
    bool ok = send_all(req, hdr, h) && send_all(req, (char *)wav, sizeof(wav));
    for (int i = 0; ok && i < n; i++) {
        char path[120];
        snprintf(path, sizeof(path), "%s/%s", dir, files[i].name);
        int fd = open(path, O_RDONLY);
        if (fd < 0) {
            ok = false;
            break;
        }
        lseek(fd, REC_WAV_HEADER + from[i], SEEK_SET);
        int64_t left = count[i];
        while (ok && left > 0) {
            ssize_t got = read(fd, buf, left < SEND_CHUNK ? left : SEND_CHUNK);
            ok = got > 0 && send_all(req, (char *)buf, got);
            left -= got;
        }
        close(fd);
    }
    if (!ok) {
        // The length was already promised, so the only honest way to fail is to drop the connection.
        cut_connection(req);
    }
done:
    free(files);
    free(buf);
}

void web_hold_downloads(bool hold)
{
    for (int i = 0; s_download_slots && i < MAX_DOWNLOADS; i++) {
        if (hold) {
            xSemaphoreTake(s_download_slots, portMAX_DELAY);
        } else {
            xSemaphoreGive(s_download_slots);
        }
    }
}

static void download_task(void *arg)
{
    httpd_req_t *req = arg;
    if (strncmp(req->uri, "/api/clip", 9) == 0) {
        serve_clip(req);
    } else {
        serve_recording(req);
    }
    httpd_req_async_handler_complete(req);
    xSemaphoreGive(s_download_slots);
    vTaskDeleteWithCaps(NULL);                                // its stack is in external memory
}

// GET /rec/<day>/<file> and GET /api/clip: handed to a worker so the server stays responsive.
static esp_err_t h_rec_get(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    if (xSemaphoreTake(s_download_slots, 0) != pdTRUE) {
        httpd_resp_set_status(req, "503 Service Unavailable");
        return httpd_resp_sendstr(req, "too many downloads at once, or speech enhancement is using the memory; try again shortly\n");
    }
    httpd_req_t *copy = NULL;
    if (httpd_req_async_handler_begin(req, &copy) != ESP_OK ||
        // The stack goes in external memory: three downloads would otherwise take 30 KB of
        // the internal memory that the Wi-Fi link needs for its packets at that very moment.
        xTaskCreatePinnedToCoreWithCaps(download_task, "download", 10240, copy, 5, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        if (copy) {
            httpd_req_async_handler_complete(copy);
        }
        xSemaphoreGive(s_download_slots);
        return ESP_FAIL;
    }
    return ESP_OK;
}

// ---- speech-enhancement experiment -------------------------------------------------------

// GET /api/enhance -> what the experiment is doing, and the sets of versions already made
static esp_err_t h_enh_get(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    bool busy;
    const char *step, *set;
    int percent, left_s;
    enhance_status(&busy, &step, &set, &percent, &left_s);
    char out[520], esc[200], line[200], path[160];
    httpd_resp_set_type(req, "application/json");
    json_str(esc, sizeof(esc), step);
    snprintf(out, sizeof(out), "{\"busy\":%s,\"step\":\"%s\",\"percent\":%d,\"left_s\":%d,\"max_seconds\":%d,\"sets\":[",
             busy ? "true" : "false", esc, percent, left_s, ENHANCE_MAX_SECONDS);
    httpd_resp_sendstr_chunk(req, out);
    DIR *d = opendir(ENH_ROOT);
    struct dirent *f;
    int n = 0;
    while (d && (f = readdir(d)) != NULL && n < 40) {
        if (f->d_name[0] == '.' || !safe_name(f->d_name) || strlen(f->d_name) > 40 ||
            (busy && strcmp(f->d_name, set) == 0)) {          // the one being made is not ready to show
            continue;
        }
        snprintf(out, sizeof(out), "%s{\"name\":\"%.40s\",\"versions\":[", n++ ? "," : "", f->d_name);
        httpd_resp_sendstr_chunk(req, out);
        snprintf(path, sizeof(path), ENH_ROOT "/%.40s/info.txt", f->d_name);
        FILE *info = fopen(path, "r");
        int v = 0;
        while (info && fgets(line, sizeof(line), info)) {
            // file <tab> what it is <tab> how long it took <tab> gain applied
            line[strcspn(line, "\r\n")] = 0;
            char *label = strchr(line, '\t'), *note = label ? strchr(label + 1, '\t') : NULL;
            if (!note) {
                continue;
            }
            *label++ = 0;
            *note++ = 0;
            for (char *t = note; *t; t++) {
                *t = *t == '\t' ? ',' : *t;
            }
            struct stat st;
            snprintf(path, sizeof(path), ENH_ROOT "/%.40s/%.40s.wav", f->d_name, line);
            int len = snprintf(out, sizeof(out), "%s{\"file\":\"", v++ ? "," : "");
            json_str(out + len, 60, line);
            len += strlen(out + len);
            len += snprintf(out + len, sizeof(out) - len, "\",\"ok\":%s,\"label\":\"", safe_name(line) && stat(path, &st) == 0 ? "true" : "false");
            json_str(out + len, 120, label);
            len += strlen(out + len);
            len += snprintf(out + len, sizeof(out) - len, "\",\"note\":\"");
            json_str(out + len, 160, note);
            strlcat(out, "\"}", sizeof(out));
            httpd_resp_sendstr_chunk(req, out);
        }
        if (info) {
            fclose(info);
        }
        httpd_resp_sendstr_chunk(req, "]}");
    }
    if (d) {
        closedir(d);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

// POST /api/enhance?day=2026-12-17&start=34200&len=60 -> make a set of versions
// POST /api/enhance?delete=<set>                       -> remove a set
static esp_err_t h_enh_post(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[96], day[16] = "", v[48] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "nothing asked for");
    }
    if (httpd_query_key_value(q, "delete", v, sizeof(v)) == ESP_OK) {
        bool busy;
        const char *step, *set;
        int percent, left_s;
        enhance_status(&busy, &step, &set, &percent, &left_s);
        if (!safe_name(v) || v[0] == '.' || (busy && strcmp(v, set) == 0)) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "that set cannot be removed");
        }
        char dir[80], path[400];
        snprintf(dir, sizeof(dir), ENH_ROOT "/%s", v);
        DIR *d = opendir(dir);
        struct dirent *f;
        while (d && (f = readdir(d)) != NULL) {
            if (f->d_name[0] != '.') {
                snprintf(path, sizeof(path), "%s/%s", dir, f->d_name);
                unlink(path);
            }
        }
        if (d) {
            closedir(d);
        }
        if (rmdir(dir) != 0) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not remove it");
        }
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    int start = -1, len = 0;
    httpd_query_key_value(q, "day", day, sizeof(day));
    if (httpd_query_key_value(q, "start", v, sizeof(v)) == ESP_OK) {
        start = atoi(v);
    }
    if (httpd_query_key_value(q, "len", v, sizeof(v)) == ESP_OK) {
        len = atoi(v);
    }
    if (!safe_name(day) || !isdigit((unsigned char)day[0])) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "which day?");
    }
    esp_err_t err = enhance_start(day, start, len);
    if (err == ESP_ERR_INVALID_STATE) {
        httpd_resp_set_status(req, "409 Conflict");
        return httpd_resp_sendstr(req, "it is still working on the last one");
    }
    if (err == ESP_ERR_INVALID_ARG) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "choose between 5 seconds and 2 minutes");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "could not start");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// ---- microphone settings ---------------------------------------------------------------

// GET /api/mic -> which microphones are in use, the gain, and what the external mics are delivering
static esp_err_t h_mic_get(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    audio_raw_stats_t a;
    audio_src_raw_stats(&a);
    char out[420];
    snprintf(out, sizeof(out),
        "{\"external\":%s,\"gain_db\":%d,\"peak\":[%d,%d],\"rms\":[%d,%d],\"mean\":[%d,%d],"
        "\"zero_permille\":[%u,%u],\"low8_nonzero_permille\":%u,\"clipped\":%u}",
        audio_src_external() ? "true" : "false", audio_src_gain_db(),
        (int)a.peak[0], (int)a.peak[1], (int)a.rms[0], (int)a.rms[1], (int)a.mean[0], (int)a.mean[1],
        (unsigned)a.zero_permille[0], (unsigned)a.zero_permille[1], (unsigned)a.low8_nonzero_permille,
        (unsigned)a.clipped);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// The restart task writes the event history to the card before restarting, which needs
// far more stack than the 2048 bytes it first had (that overflowed: a crash, not a restart).
#define RESTART_STACK 6144
static void restart_task(void *arg);

// POST /api/mic?external=1&gain=24 -> save and restart to apply
static esp_err_t h_mic_post(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[48], v[8];
    int external = audio_src_external(), gain = audio_src_gain_db();
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        if (httpd_query_key_value(q, "external", v, sizeof(v)) == ESP_OK) {
            external = atoi(v) != 0;
        }
        if (httpd_query_key_value(q, "gain", v, sizeof(v)) == ESP_OK) {
            gain = atoi(v);
        }
    }
    if (audio_src_save(external, gain) != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "gain must be 0 to 48 in steps of 6");
    }
    xTaskCreate(restart_task, "restart", RESTART_STACK, NULL, 5, NULL);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// ---- Wi-Fi settings -------------------------------------------------------------------

// Escape a string for JSON (network names can contain quotes and backslashes).
static void json_str(char *out, size_t len, const char *in)
{
    size_t n = 0;
    for (; *in && n + 7 < len; in++) {
        unsigned char c = *in;
        if (c == '"' || c == '\\') {
            out[n++] = '\\';
            out[n++] = c;
        } else if (c < 0x20) {
            n += snprintf(out + n, len - n, "\\u%04x", c);
        } else {
            out[n++] = c;
        }
    }
    out[n] = 0;
}

// GET /api/wifi -> current network, hotspot details, and networks in range
static esp_err_t h_wifi_get(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[16], esc[80], esc_pw[140], item[340];
    bool scan = httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && strstr(q, "scan=1");
    httpd_resp_set_type(req, "application/json");
    json_str(esc, sizeof(esc), net_ssid());
    snprintf(item, sizeof(item), "{\"ssid\":\"%s\",\"hotspot_name\":\"" NET_HOTSPOT_NAME "\",\"hotspot_password\":\"%s\",\"networks\":[",
             esc, (json_str(esc_pw, sizeof(esc_pw), net_hotspot_password()), esc_pw));
    httpd_resp_sendstr_chunk(req, item);
    if (scan) {
        net_ap_t *aps = calloc(16, sizeof(net_ap_t));
        int n = aps ? net_scan(aps, 16) : 0;
        for (int i = 0; i < n; i++) {
            json_str(esc, sizeof(esc), aps[i].ssid);
            snprintf(item, sizeof(item), "%s{\"ssid\":\"%s\",\"rssi\":%d}", i ? "," : "", esc, aps[i].rssi);
            httpd_resp_sendstr_chunk(req, item);
        }
        free(aps);
    }
    httpd_resp_sendstr_chunk(req, "]}");
    return httpd_resp_sendstr_chunk(req, NULL);
}

// POST /api/wifi with two lines: network name, then password.
// POST /api/wifi?hotspot=1 with one line: the new hotspot password.
static esp_err_t h_wifi_post(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char body[128], q[16];
    if (read_body(req, body, sizeof(body)) < 1) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    char *nl = strchr(body, '\n');
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK && strstr(q, "hotspot=1")) {
        if (nl) {
            *nl = 0;
        }
        if (net_set_hotspot_password(body) != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "the hotspot password must be 8 to 15 characters");
        }
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    if (!nl) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
    }
    *nl = 0;
    esp_err_t err = net_set_wifi(body, nl + 1);
    if (err == ESP_ERR_INVALID_STATE) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "already trying new details, wait a moment");
    }
    if (err != ESP_OK) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "check the network name, and that the password is 8 characters or more");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// ---- marked moments --------------------------------------------------------------------
// One line per mark in rec/marks.txt: "<seconds since 1970>\t<note>".

#define MARKS_PATH REC_ROOT "/marks.txt"


// A power cut (or a card fault) while a mark was being removed can leave only the
// rewritten list; put it in place. False if the list cannot be trusted right now: the
// rewritten copy may then be the only one, so nothing may write to either file.
static bool marks_recover(void)
{
    struct stat st;
    if (stat(MARKS_PATH, &st) == 0) {
        return true;
    }
    if (errno != ENOENT) {
        return false;                                         // the card is not answering properly
    }
    if (stat(MARKS_PATH ".new", &st) != 0) {
        return errno == ENOENT;                               // no list yet: fine
    }
    if (rename(MARKS_PATH ".new", MARKS_PATH) != 0) {
        ESP_LOGE(TAG, "RESULT could not finish replacing the marks list (errno %d)", errno);
        return false;
    }
    return true;
}

// POST /api/mark with an optional note as the body: remember this moment and protect its recording.
// POST /api/mark?delete=<seconds since 1970>: forget a mark (the recording stays protected).
static esp_err_t h_mark(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[40] = "", v[16], note[100] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK &&
        httpd_query_key_value(q, "delete", v, sizeof(v)) == ESP_OK) {
        long long target = atoll(v);
        if (!marks_recover()) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the card is not answering properly; nothing was changed");
        }
        FILE *in = fopen(MARKS_PATH, "r"), *out = in ? fopen(MARKS_PATH ".new", "w") : NULL;
        char line[160];
        bool ok = in && out;
        while (ok && fgets(line, sizeof(line), in)) {
            if (atoll(line) != target) {
                ok = fputs(line, out) >= 0;
            }
        }
        if (in) {
            ok = ok && !ferror(in);                           // a read that failed part-way is not the end of the list
            fclose(in);
        }
        if (out) {
            ok = fflush(out) == 0 && fsync(fileno(out)) == 0 && ok;
            ok = fclose(out) == 0 && ok;
        }
        // The new list is complete and on the card before the old one goes. If power
        // fails between the two steps below, marks_recover() finishes the job.
        if (ok) {
            unlink(MARKS_PATH);
            ok = rename(MARKS_PATH ".new", MARKS_PATH) == 0;
        } else {
            unlink(MARKS_PATH ".new");
        }
        if (!ok) {
            return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the card refused the change; the mark is still there");
        }
        return httpd_resp_sendstr(req, "{\"ok\":true}");
    }
    recorder_status_t r;
    recorder_get_status(&r);
    if (!clock_is_synced() || !r.current_file[0]) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST,
                                   r.current_file[0] ? "the recorder does not know the time yet" : "nothing is being recorded right now");
    }
    if (req->content_len > 0) {
        int n = httpd_req_recv(req, note, req->content_len < sizeof(note) - 1 ? req->content_len : sizeof(note) - 1);
        note[n > 0 ? n : 0] = 0;
        char spill[64];
        for (int left = req->content_len - (n > 0 ? n : 0), got = 1; left > 0 && got > 0; left -= got) {
            got = httpd_req_recv(req, spill, left < (int)sizeof(spill) ? left : sizeof(spill));
        }
        for (char *c = note; *c; c++) {
            if ((unsigned char)*c < 0x20) {
                *c = ' ';                               // keep each mark on one line
            }
        }
    }
    // The page says how long ago the button was pressed, so time spent typing the note does not move the mark.
    int ago = httpd_query_key_value(q, "ago", v, sizeof(v)) == ESP_OK ? atoi(v) : 0;
    ago = ago < 0 ? 0 : ago > 900 ? 900 : ago;

    // Protect first: a mark must never claim a recording is safe when it is not.
    // If the recording had only just started when the button was pressed, whatever
    // prompted the mark is probably in the one before it, so protect that too.
    if (!protect_file(r.current_file)) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the card refused to protect the recording; mark not saved");
    }
    if (r.current_bytes < (uint64_t)(60 + ago) * REC_BYTES_PER_SECOND) {
        char dir[96], prev[64] = "";
        strlcpy(dir, r.current_file, sizeof(dir));
        char *slash = strrchr(dir, '/');
        *slash = 0;
        DIR *d = opendir(dir);
        struct dirent *e;
        while (d && (e = readdir(d)) != NULL) {
            if (is_wav(e->d_name) && strcmp(e->d_name, slash + 1) < 0 && strcmp(e->d_name, prev) > 0) {
                strlcpy(prev, e->d_name, sizeof(prev));
            }
        }
        if (d) {
            closedir(d);
        }
        if (prev[0]) {
            char path[200];
            snprintf(path, sizeof(path), "%s/%s", dir, prev);
            if (!protect_file(path)) {
                return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the card refused to protect the recording; mark not saved");
            }
        }
    }
    if (!marks_recover()) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the card is not answering properly; mark not saved");
    }
    FILE *f = fopen(MARKS_PATH, "a");
    bool saved = f && fprintf(f, "%lld\t%s\n", (long long)time(NULL) - ago, note) > 0;
    saved = saved && fflush(f) == 0 && fsync(fileno(f)) == 0;
    if (f && fclose(f) != 0) {
        saved = false;
    }
    if (!saved) {
        return httpd_resp_send_err(req, HTTPD_500_INTERNAL_SERVER_ERROR, "the recording is protected but the mark could not be saved");
    }
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// GET /api/marks?day=2026-12-16 -> [{"at":1797371840,"second":30320,"note":"..."}, ...]
static esp_err_t h_marks(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[64], day[24] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "day", day, sizeof(day)) != ESP_OK || !safe_name(day)) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad day");
    }
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr_chunk(req, "[");
    marks_recover();
    FILE *f = fopen(MARKS_PATH, "r");
    char line[160];
    bool first = true;
    while (f && fgets(line, sizeof(line), f)) {
        time_t at = atoll(line);
        struct tm tm;
        char its_day[16], esc[240], item[330];
        localtime_r(&at, &tm);
        strftime(its_day, sizeof(its_day), "%Y-%m-%d", &tm);
        if (strcmp(its_day, day) != 0) {
            continue;
        }
        char *note = strchr(line, '\t');
        note = note ? note + 1 : "";
        note[strcspn(note, "\r\n")] = 0;
        json_str(esc, sizeof(esc), note);
        snprintf(item, sizeof(item), "%s{\"at\":%lld,\"second\":%d,\"note\":\"%s\"}", first ? "" : ",", (long long)at,
                 tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec, esc);
        httpd_resp_sendstr_chunk(req, item);
        first = false;
    }
    if (f) {
        fclose(f);
    }
    httpd_resp_sendstr_chunk(req, "]");
    return httpd_resp_sendstr_chunk(req, NULL);
}

// ---- recording hours ---------------------------------------------------------------------

// "0700" or "07:00" -> minutes after midnight, or -1 if it is not a time of day.
static int clock_minutes(const char *text)
{
    int digits = 0, value = 0;
    for (; *text; text++) {
        if (isdigit((unsigned char)*text)) {
            value = value * 10 + (*text - '0');
            digits++;
        }
    }
    return digits == 4 && value / 100 < 24 && value % 100 < 60 ? value / 100 * 60 + value % 100 : -1;
}

// GET /api/schedule -> {"on":false,"start":"07:00","end":"19:00"}
// POST /api/schedule?on=1&start=07:00&end=19:00
static esp_err_t h_schedule(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    bool on;
    int start, end;
    recorder_get_schedule(&on, &start, &end);
    if (req->method == HTTP_POST) {
        char q[64], v[12];
        if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "bad request");
        }
        if (httpd_query_key_value(q, "on", v, sizeof(v)) == ESP_OK) {
            on = v[0] == '1';
        }
        if (httpd_query_key_value(q, "start", v, sizeof(v)) == ESP_OK && clock_minutes(v) >= 0) {
            start = clock_minutes(v);
        }
        if (httpd_query_key_value(q, "end", v, sizeof(v)) == ESP_OK && clock_minutes(v) >= 0) {
            end = clock_minutes(v);
        }
        if (recorder_set_schedule(on, start, end) != ESP_OK) {
            return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "the start and end times must be different times of day");
        }
    }
    char out[80];
    snprintf(out, sizeof(out), "{\"on\":%s,\"start\":\"%02d:%02d\",\"end\":\"%02d:%02d\"}", on ? "true" : "false",
             start / 60, start % 60, end / 60, end % 60);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// GET /api/more -> details that take a moment to work out
static esp_err_t h_more(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char oldest[128] = "", out[200];
    recorder_oldest(oldest, sizeof(oldest));
    const char *name = oldest[0] ? oldest + strlen(REC_ROOT) + 1 : "";
    snprintf(out, sizeof(out), "{\"next_delete\":\"%s\"}", name);
    httpd_resp_set_type(req, "application/json");
    return httpd_resp_sendstr(req, out);
}

// ---- maintenance --------------------------------------------------------------------

// GET /api/log?which=events|crash: the whole event history, or the crash details, as a
// text file to keep (Recent events shows only the latest part).
static esp_err_t h_log(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[32], which[8] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) == ESP_OK) {
        httpd_query_key_value(q, "which", which, sizeof(which));
    }
    bool crash = strcmp(which, "crash") == 0;
    if (!crash && strcmp(which, "events") != 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "which=events or which=crash");
    }
    if (!crash) {
        events_flush();                                       // so the file holds everything up to now
    }
    int fd = open(crash ? SD_MOUNT_POINT "/crash.log" : SD_MOUNT_POINT "/events.log", O_RDONLY);
    httpd_resp_set_type(req, "text/plain; charset=utf-8");
    httpd_resp_set_hdr(req, "Content-Disposition", crash ? "attachment; filename=\"shed-crash.log\"" : "attachment; filename=\"shed-events.log\"");
    if (fd < 0) {
        return httpd_resp_sendstr(req, errno == ENOENT ? "" : "the card could not be read\n");
    }
    char *buf = malloc(2048);
    ssize_t got;
    esp_err_t err = buf ? ESP_OK : ESP_ERR_NO_MEM;
    while (err == ESP_OK && (got = read(fd, buf, 2048)) > 0) {
        err = httpd_resp_send_chunk(req, buf, got);
    }
    free(buf);
    close(fd);
    return err == ESP_OK ? httpd_resp_send_chunk(req, NULL, 0) : ESP_FAIL;
}

static void restart_task(void *arg)
{
    event_note("restart asked for from the page");
    events_flush();
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}

// POST /api/restart
static esp_err_t h_restart(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    ESP_LOGW(TAG, "restart requested from the web page");
    xTaskCreate(restart_task, "restart", RESTART_STACK, NULL, 5, NULL);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

// POST /api/format?confirm=ERASE: erase the card on the next boot.
static esp_err_t h_format(httpd_req_t *req)
{
    REQUIRE_AUTH(req);
    char q[48], v[16] = "";
    if (httpd_req_get_url_query_str(req, q, sizeof(q)) != ESP_OK ||
        httpd_query_key_value(q, "confirm", v, sizeof(v)) != ESP_OK || strcmp(v, "ERASE") != 0) {
        return httpd_resp_send_err(req, HTTPD_400_BAD_REQUEST, "add ?confirm=ERASE to erase the whole card");
    }
    nvs_handle_t nvs;
    if (nvs_open("web", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "format", 1);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGW(TAG, "card format requested, restarting");
    xTaskCreate(restart_task, "restart", RESTART_STACK, NULL, 5, NULL);
    return httpd_resp_sendstr(req, "{\"ok\":true}");
}

bool web_take_format_request(void)
{
    nvs_handle_t nvs;
    uint8_t flag = 0;
    if (nvs_open("web", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "format", &flag);
        if (flag) {
            nvs_erase_key(nvs, "format");
            nvs_commit(nvs);
        }
        nvs_close(nvs);
    }
    return flag;
}

bool web_authed(httpd_req_t *req) { return authed(req); }

static void register_all(httpd_handle_t srv);

// Plain HTTP only points visitors at the HTTPS address, so the password and
// recordings never cross the network unencrypted.
static esp_err_t h_to_https(httpd_req_t *req)
{
    char host[64] = NET_HOSTNAME ".local", to[640];
    httpd_req_get_hdr_value_str(req, "Host", host, sizeof(host));
    char *port = strrchr(host, ':');
    if (port && !strchr(port, ']')) {
        *port = 0;
    }
    snprintf(to, sizeof(to), "https://%s%.500s", host, req->uri);
    httpd_resp_set_status(req, req->method == HTTP_GET ? "301 Moved Permanently" : "308 Permanent Redirect");
    httpd_resp_set_hdr(req, "Location", to);
    httpd_resp_set_hdr(req, "Connection", "close");
    return httpd_resp_send(req, NULL, 0);
}

void web_start(void)
{
    auth_load();
    s_download_slots = xSemaphoreCreateCounting(MAX_DOWNLOADS, MAX_DOWNLOADS);

    httpd_config_t cfg = HTTPD_DEFAULT_CONFIG();
    cfg.stack_size = 8192;
    cfg.max_uri_handlers = 56;
    cfg.recv_wait_timeout = 15;                       // firmware uploads pause while flash is erased
    cfg.lru_purge_enable = true;
    cfg.uri_match_fn = httpd_uri_match_wildcard;
    cfg.max_open_sockets = 4;
    httpd_handle_t srv;
    if (httpd_start(&srv, &cfg) == ESP_OK) {
        // The certificate stays reachable over HTTP so a new device can be told to trust it.
        const httpd_uri_t plain[] = {
            { .uri = "/cert", .method = HTTP_GET, .handler = h_cert },
            { .uri = "/*", .method = HTTP_GET, .handler = h_to_https },
            { .uri = "/*", .method = HTTP_POST, .handler = h_to_https },
        };
        for (size_t i = 0; i < sizeof(plain) / sizeof(plain[0]); i++) {
            httpd_register_uri_handler(srv, &plain[i]);
        }
    } else {
        ESP_LOGE(TAG, "http server failed to start");
    }
    cfg.max_open_sockets = 10;

    // The same pages over HTTPS, with the recorder's own certificate.
    const char *cert, *key;
    size_t cert_len, key_len;
    httpd_ssl_config_t ssl = HTTPD_SSL_CONFIG_DEFAULT();
    uint16_t ctrl_port = ssl.httpd.ctrl_port;
    ssl.httpd = cfg;
    ssl.httpd.ctrl_port = ctrl_port;                  // each server needs its own
    ssl.httpd.stack_size = 12288;
    // A device that opens a connection and then says nothing holds up every other
    // visitor until it times out, so keep that wait short. Firmware uploads ask for longer.
    ssl.httpd.recv_wait_timeout = 5;
    ssl.tls_handshake_timeout_ms = 5000;
    httpd_handle_t secure;
    if (tls_identity(&cert, &cert_len, &key, &key_len) == ESP_OK) {
        ssl.servercert = (const uint8_t *)cert;
        ssl.servercert_len = cert_len;
        ssl.prvtkey_pem = (const uint8_t *)key;
        ssl.prvtkey_len = key_len;
        if (httpd_ssl_start(&secure, &ssl) == ESP_OK) {
            register_all(secure);
            ESP_LOGI(TAG, "RESULT https ready on port 443");
        } else {
            ESP_LOGE(TAG, "https server failed to start");
        }
    }
    ESP_LOGI(TAG, "web interface ready (%s)", s_auth.has_password ? "password set" : "waiting for first-time setup");
}

static void register_all(httpd_handle_t srv)
{
    const httpd_uri_t uris[] = {
        { .uri = "/cert", .method = HTTP_GET, .handler = h_cert },
        { .uri = "/api/password", .method = HTTP_POST, .handler = h_password },
        { .uri = "/", .method = HTTP_GET, .handler = h_index },
        { .uri = "/api/session", .method = HTTP_GET, .handler = h_session },
        { .uri = "/api/setup", .method = HTTP_POST, .handler = h_setup },
        { .uri = "/api/login", .method = HTTP_POST, .handler = h_login },
        { .uri = "/api/logout", .method = HTTP_POST, .handler = h_logout },
        { .uri = "/api/status", .method = HTTP_GET, .handler = h_status },
        { .uri = "/api/days", .method = HTTP_GET, .handler = h_days },
        { .uri = "/api/list", .method = HTTP_GET, .handler = h_list },
        { .uri = "/api/level", .method = HTTP_GET, .handler = h_level },
        { .uri = "/api/levels", .method = HTTP_GET, .handler = h_levels },
        { .uri = "/api/speech", .method = HTTP_GET, .handler = h_speech },
        { .uri = "/api/events", .method = HTTP_GET, .handler = h_events },
        { .uri = "/api/speechscan", .method = HTTP_GET, .handler = h_scan },
        { .uri = "/api/speechscan", .method = HTTP_POST, .handler = h_scan },
        { .uri = "/api/bulk", .method = HTTP_POST, .handler = h_bulk },
        { .uri = "/api/pause", .method = HTTP_POST, .handler = h_pause },
        { .uri = "/api/mark", .method = HTTP_POST, .handler = h_mark },
        { .uri = "/api/marks", .method = HTTP_GET, .handler = h_marks },
        { .uri = "/api/schedule", .method = HTTP_GET, .handler = h_schedule },
        { .uri = "/api/schedule", .method = HTTP_POST, .handler = h_schedule },
        { .uri = "/api/more", .method = HTTP_GET, .handler = h_more },
        { .uri = "/api/clip", .method = HTTP_GET, .handler = h_rec_get },
        { .uri = "/enh/*", .method = HTTP_GET, .handler = h_rec_get },
        { .uri = "/api/enhance", .method = HTTP_GET, .handler = h_enh_get },
        { .uri = "/api/enhance", .method = HTTP_POST, .handler = h_enh_post },
        { .uri = "/api/log", .method = HTTP_GET, .handler = h_log },
        { .uri = "/api/format", .method = HTTP_POST, .handler = h_format },
        { .uri = "/api/restart", .method = HTTP_POST, .handler = h_restart },
        { .uri = "/api/mic", .method = HTTP_GET, .handler = h_mic_get },
        { .uri = "/api/mic", .method = HTTP_POST, .handler = h_mic_post },
        { .uri = "/api/wifi", .method = HTTP_GET, .handler = h_wifi_get },
        { .uri = "/api/wifi", .method = HTTP_POST, .handler = h_wifi_post },
        { .uri = "/rec/*", .method = HTTP_GET, .handler = h_rec_get },
        { .uri = "/rec/*", .method = HTTP_POST, .handler = h_rec_post },
    };
    for (size_t i = 0; i < sizeof(uris) / sizeof(uris[0]); i++) {
        httpd_register_uri_handler(srv, &uris[i]);
    }
    live_register(srv);
    ota_register(srv);
    stress_register(srv);
}
