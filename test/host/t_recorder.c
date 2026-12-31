// Host tests of the recorder's file handling: the real main/recorder.c, built for the PC
// with stand-ins for the chip's libraries (stubs/) and for the card (a temporary folder).
// Nothing here touches a real card or a board. Each "boot" runs in its own process, so
// what survives from one to the next is exactly what would survive a restart: the files
// in the folder and the settings memory (kept in a file there).
//
// Build and run with tools/host_tests.sh. RECORDER_C names the source under test.
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int host_verbose;

#include RECORDER_C

// ---- the pretend card ---------------------------------------------------------------------

static char g_root[200];                 // stands in for /sdcard
#define MiB (1024ULL * 1024)
static struct {
    uint64_t total, free;                // what the card says about its space
    int info_fail;                       // the next N space questions fail
    int pre_fail, pre_errno;             // the next N reservations fail with this errno
    char stat_eio[160];                  // stat() of this path fails with EIO...
    int stat_eio_n;                      // ...this many times
    int truncate_fail, unlink_fail, rename_fail, journal_fail, append_fail;
    bool vanish;                         // a new recording disappears before it is opened for writing
    int deleted;                         // recordings removed
    char last_deleted[160];
    int nvs_set_fail, nvs_commit_fail, nvs_read_fail;
    int alloc_fail_aligned, task_fail;   // the Nth task creation fails (1 = first)
    int tasks;
    int64_t now_us;
    time_t wall;
    bool synced;
    uint32_t card;                       // the card's serial number
    char events[4000];
} g = { .total = 122055 * MiB, .free = 8192 * MiB, .now_us = 60 * 1000000LL, .wall = 1798761600, .synced = true, .card = 0xC0FFEE };

static const char *real(const char *p, char *buf, size_t len)
{
    if (strncmp(p, "/sdcard", 7) == 0) {
        snprintf(buf, len, "%s%s", g_root, p + 7);
        return buf;
    }
    return p;
}

int __real_stat(const char *p, struct stat *st);
int __wrap_stat(const char *p, struct stat *st)
{
    char b[400];
    if (g.stat_eio_n > 0 && strcmp(p, g.stat_eio) == 0) {
        g.stat_eio_n--;
        errno = EIO;
        return -1;
    }
    return __real_stat(real(p, b, sizeof(b)), st);
}
int __real_unlink(const char *p);
int __real_open(const char *p, int flags, ...);
int __wrap_open(const char *p, int flags, ...)
{
    char b[400];
    mode_t mode = 0;
    if (flags & O_CREAT) {
        va_list ap;
        va_start(ap, flags);
        mode = va_arg(ap, int);
        va_end(ap);
    }
    size_t n = strlen(p);
    bool wav = n > 4 && strcmp(p + n - 4, ".wav") == 0;
    if (g.append_fail > 0 && (flags & O_APPEND) && !wav) {
        g.append_fail--;
        errno = EIO;
        return -1;
    }
    if (g.vanish && wav && (flags & O_ACCMODE) == O_WRONLY && !(flags & O_EXCL)) {
        g.vanish = false;
        __real_unlink(real(p, b, sizeof(b)));
    }
    return __real_open(real(p, b, sizeof(b)), flags, mode);
}
int __wrap_unlink(const char *p)
{
    char b[400];
    size_t n = strlen(p);
    bool wav = n > 4 && strcmp(p + n - 4, ".wav") == 0;
    if (g.unlink_fail > 0 && wav) {
        g.unlink_fail--;
        errno = EIO;
        return -1;
    }
    struct stat st;
    bool there = __real_stat(real(p, b, sizeof(b)), &st) == 0;
    int r = __real_unlink(real(p, b, sizeof(b)));
    if (r == 0 && wav && there) {
        g.free += st.st_size;
        g.deleted++;
        strlcpy(g.last_deleted, p, sizeof(g.last_deleted));
    }
    return r;
}
int __real_rename(const char *a, const char *b);
int __wrap_rename(const char *a, const char *b)
{
    char x[400], y[400];
    if (g.rename_fail > 0) {
        g.rename_fail--;
        errno = EIO;
        return -1;
    }
    struct stat st;
    if (__real_stat(real(b, y, sizeof(y)), &st) == 0) {
        errno = EEXIST;                                       // as on the card: never onto an existing file
        return -1;
    }
    return __real_rename(real(a, x, sizeof(x)), real(b, y, sizeof(y)));
}
int __real_truncate(const char *p, off_t len);
int __wrap_truncate(const char *p, off_t len)
{
    char b[400];
    if (g.truncate_fail > 0) {
        g.truncate_fail--;
        errno = EIO;
        return -1;
    }
    return __real_truncate(real(p, b, sizeof(b)), len);
}
int __real_mkdir(const char *p, mode_t m);
int __wrap_mkdir(const char *p, mode_t m)
{
    char b[400];
    return __real_mkdir(real(p, b, sizeof(b)), m);
}
DIR *__real_opendir(const char *p);
DIR *__wrap_opendir(const char *p)
{
    char b[400];
    return __real_opendir(real(p, b, sizeof(b)));
}
ssize_t __real_write(int fd, const void *buf, size_t n);
ssize_t __wrap_write(int fd, const void *buf, size_t n)
{
    if (g.journal_fail > 0 && fd == s_journal_fd && fd >= 0) {
        g.journal_fail--;
        errno = EIO;
        return -1;
    }
    return __real_write(fd, buf, n);
}
int __real_gettimeofday(struct timeval *tv, void *tz);
int __wrap_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    tv->tv_sec = g.wall;
    tv->tv_usec = 0;
    return 0;
}

// The card's own calls. Reserving space behaves as the card library does: it opens the
// file (making it if need be), refuses one that already holds something, and otherwise
// gives it its full length.
esp_err_t esp_vfs_fat_info(const char *base, uint64_t *total, uint64_t *free_bytes)
{
    (void)base;
    if (g.info_fail > 0) {
        g.info_fail--;
        return ESP_FAIL;
    }
    *total = g.total;
    *free_bytes = g.free;
    return ESP_OK;
}
esp_err_t esp_vfs_fat_create_contiguous_file(const char *base, const char *path, uint64_t size, bool now)
{
    (void)base;
    (void)now;
    char b[400];
    int fd = __real_open(real(path, b, sizeof(b)), O_WRONLY | O_CREAT, 0664);
    if (fd < 0) {
        return -1;
    }
    struct stat st;
    fstat(fd, &st);
    if (st.st_size > 0) {
        close(fd);
        errno = EACCES;                                       // what the card library answers for a file with content
        return -1;
    }
    if (g.pre_fail > 0) {
        g.pre_fail--;
        close(fd);
        errno = g.pre_errno;
        return -1;
    }
    int r = ftruncate(fd, size);
    close(fd);
    if (r == 0) {
        g.free -= size < g.free ? size : g.free;
    }
    return r == 0 ? 0 : -1;
}

// ---- settings memory (NVS), kept in a file so that it survives a "restart" ---------------

typedef struct { char ns[16], key[16]; size_t len; uint8_t data[160]; } nv_t;
static nv_t g_nv[40];
static const char *g_ns[8];

static void nvs_file(char *out, size_t len) { snprintf(out, len, "%s/../nvs.bin", g_root); }
static void nvs_save(void)
{
    char p[300];
    nvs_file(p, sizeof(p));
    int fd = __real_open(p, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    __real_write(fd, g_nv, sizeof(g_nv));
    close(fd);
}
static void nvs_load(void)
{
    char p[300];
    nvs_file(p, sizeof(p));
    int fd = __real_open(p, O_RDONLY);
    memset(g_nv, 0, sizeof(g_nv));
    if (fd >= 0) {
        if (read(fd, g_nv, sizeof(g_nv)) < 0) {
            memset(g_nv, 0, sizeof(g_nv));
        }
        close(fd);
    }
}
static nv_t *nv_find(nvs_handle_t h, const char *key, bool make)
{
    nv_t *spare = NULL;
    for (int i = 0; i < 40; i++) {
        if (g_nv[i].key[0] && strcmp(g_nv[i].ns, g_ns[h]) == 0 && strcmp(g_nv[i].key, key) == 0) {
            return &g_nv[i];
        }
        if (!g_nv[i].key[0] && !spare) {
            spare = &g_nv[i];
        }
    }
    if (make && spare) {
        strlcpy(spare->ns, g_ns[h], sizeof(spare->ns));
        strlcpy(spare->key, key, sizeof(spare->key));
    }
    return make ? spare : NULL;
}
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    (void)mode;
    for (int i = 0; i < 8; i++) {
        if (!g_ns[i] || strcmp(g_ns[i], ns) == 0) {
            g_ns[i] = ns;
            *out = i;
            return ESP_OK;
        }
    }
    return ESP_FAIL;
}
void nvs_close(nvs_handle_t h) { (void)h; }
esp_err_t nvs_commit(nvs_handle_t h)
{
    (void)h;
    if (g.nvs_commit_fail > 0) {
        g.nvs_commit_fail--;
        nvs_load();                                           // what was set but not committed is gone
        return ESP_FAIL;
    }
    nvs_save();
    return ESP_OK;
}
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key)
{
    nv_t *e = nv_find(h, key, false);
    if (!e) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    memset(e, 0, sizeof(*e));
    return ESP_OK;
}
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len)
{
    if (g.nvs_read_fail > 0 && strncmp(key, "fix", 3) == 0) {
        g.nvs_read_fail--;
        return ESP_FAIL;                                      // a read error, not "no such key"
    }
    nv_t *e = nv_find(h, key, false);
    if (!e) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    if (e->len > *len) {
        return ESP_FAIL;
    }
    memcpy(out, e->data, e->len);
    *len = e->len;
    return ESP_OK;
}
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *in, size_t len)
{
    if (g.nvs_set_fail > 0 && strncmp(key, "fix", 3) == 0) {
        g.nvs_set_fail--;
        return ESP_FAIL;
    }
    nv_t *e = nv_find(h, key, true);
    if (!e || len > sizeof(e->data)) {
        return ESP_FAIL;
    }
    memcpy(e->data, in, len);
    e->len = len;
    return ESP_OK;
}
#define NV_NUM(T, name) \
    esp_err_t nvs_get_##name(nvs_handle_t h, const char *key, T *out) { nv_t *e = nv_find(h, key, false); if (!e) return ESP_ERR_NVS_NOT_FOUND; memcpy(out, e->data, sizeof(T)); return ESP_OK; } \
    esp_err_t nvs_set_##name(nvs_handle_t h, const char *key, T v) { nv_t *e = nv_find(h, key, true); if (!e) return ESP_FAIL; memcpy(e->data, &v, sizeof(T)); e->len = sizeof(T); return ESP_OK; }
NV_NUM(uint8_t, u8) NV_NUM(uint16_t, u16) NV_NUM(uint32_t, u32) NV_NUM(int64_t, i64)

// ---- the rest of the chip ------------------------------------------------------------------

int64_t esp_timer_get_time(void) { return g.now_us; }
void vTaskDelay(TickType_t ms) { g.now_us += (int64_t)ms * 1000; }
void vTaskDelete(TaskHandle_t t) { (void)t; }
BaseType_t xTaskCreatePinnedToCore(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out, int core)
{
    (void)fn; (void)name; (void)stack; (void)arg; (void)prio; (void)core;
    if (++g.tasks == g.task_fail) {
        return pdFAIL;
    }
    if (out) {
        *out = (TaskHandle_t)(intptr_t)g.tasks;
    }
    return pdPASS;
}
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out)
{
    return xTaskCreatePinnedToCore(fn, name, stack, arg, prio, out, 0);
}
void *heap_caps_malloc(size_t size, uint32_t caps) { (void)caps; return malloc(size); }
void *heap_caps_calloc(size_t n, size_t size, uint32_t caps) { (void)caps; return calloc(n, size); }
void *heap_caps_calloc_prefer(size_t n, size_t size, size_t num, ...) { (void)num; return calloc(n, size); }
void *heap_caps_aligned_alloc(size_t align, size_t size, uint32_t caps)
{
    (void)caps;
    if (g.alloc_fail_aligned > 0) {
        g.alloc_fail_aligned--;
        return NULL;
    }
    return aligned_alloc(align, size);
}
size_t heap_caps_get_free_size(uint32_t caps) { (void)caps; return 1 << 20; }
uint32_t esp_rom_crc32_le(uint32_t crc, const uint8_t *buf, uint32_t len)
{
    crc = ~crc;
    while (len--) {
        crc ^= *buf++;
        for (int k = 0; k < 8; k++) {
            crc = (crc >> 1) ^ (0xEDB88320u & -(crc & 1));
        }
    }
    return ~crc;
}
size_t xStreamBufferSend(StreamBufferHandle_t b, const void *d, size_t len, TickType_t w) { (void)b; (void)d; (void)w; return len; }
size_t xStreamBufferSpacesAvailable(StreamBufferHandle_t b) { (void)b; return 0; }
void event_note(const char *text)
{
    strlcat(g.events, text, sizeof(g.events));
    strlcat(g.events, "\n", sizeof(g.events));
    if (host_verbose) {
        fprintf(stderr, "    event: %s\n", text);
    }
}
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
bool clock_is_synced(void) { return g.synced; }
esp_err_t audio_src_start(void) { return ESP_OK; }
esp_err_t audio_src_read(int16_t *out, size_t frames) { memset(out, 0, frames * 4); return ESP_OK; }
const char *audio_src_name(void) { return "host"; }
bool audio_src_external(void) { return true; }
uint32_t card_serial(void) { return g.card; }

// ---- helpers ---------------------------------------------------------------------------------

static int g_bad;                        // checks that failed in this process
#define CHECK(cond, ...) do { if (!(cond)) { g_bad++; printf("      not as it should be: "); printf(__VA_ARGS__); printf("\n"); } } while (0)

static off_t size_of(const char *p)
{
    char b[400];
    struct stat st;
    return __real_stat(real(p, b, sizeof(b)), &st) == 0 ? st.st_size : -1;
}
static bool exists(const char *p) { return size_of(p) >= 0; }
static uint32_t header_data(const char *p)
{
    char b[400];
    uint8_t h[WAV_HEADER] = { 0 };
    uint32_t v = 0;
    int fd = __real_open(real(p, b, sizeof(b)), O_RDONLY);
    if (fd >= 0) {
        if (read(fd, h, sizeof(h)) == sizeof(h)) {
            memcpy(&v, h + WAV_HEADER - 4, 4);
        }
        close(fd);
    }
    return v;
}
// A finished recording of this many seconds, each byte of audio a known value.
static void make_wav(const char *p, int seconds, bool keep)
{
    char b[400], dir[400];
    strlcpy(dir, real(p, b, sizeof(b)), sizeof(dir));
    *strrchr(dir, '/') = 0;
    __real_mkdir(dir, 0775);
    uint32_t bytes = (uint32_t)seconds * AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME;
    uint8_t h[WAV_HEADER];
    wav_header(h, bytes);
    int fd = __real_open(real(p, b, sizeof(b)), O_WRONLY | O_CREAT | O_TRUNC, 0664);
    __real_write(fd, h, sizeof(h));
    uint8_t *audio = malloc(bytes);
    for (uint32_t i = 0; i < bytes; i++) {
        audio[i] = (uint8_t)(i * 7 + seconds);
    }
    __real_write(fd, audio, bytes);
    free(audio);
    close(fd);
    if (keep) {
        char k[420];
        snprintf(k, sizeof(k), "%s.keep", real(p, b, sizeof(b)));
        close(__real_open(k, O_WRONLY | O_CREAT, 0664));
    }
}
// A full-length recording as the card holds it (sparse here, so it costs the PC nothing).
static void make_full(const char *p)
{
    char b[400], dir[400];
    strlcpy(dir, real(p, b, sizeof(b)), sizeof(dir));
    *strrchr(dir, '/') = 0;
    __real_mkdir(dir, 0775);
    uint8_t h[WAV_HEADER];
    wav_header(h, FILE_DATA_BYTES);
    int fd = __real_open(real(p, b, sizeof(b)), O_WRONLY | O_CREAT | O_TRUNC, 0664);
    __real_write(fd, h, sizeof(h));
    if (ftruncate(fd, WAV_HEADER + FILE_DATA_BYTES) != 0) {
        g_bad++;
    }
    close(fd);
}
static uint32_t sum_of(const char *p)
{
    char b[400];
    uint8_t buf[65536];
    uint32_t s = 0;
    ssize_t n;
    int fd = __real_open(real(p, b, sizeof(b)), O_RDONLY);
    while (fd >= 0 && (n = read(fd, buf, sizeof(buf))) > 0) {
        s = esp_rom_crc32_le(s, buf, n);
    }
    if (fd >= 0) {
        close(fd);
    }
    return s;
}
static int count_wavs(const char *dir)
{
    char b[400];
    int n = 0;
    DIR *d = __real_opendir(real(dir, b, sizeof(b)));
    struct dirent *e;
    while (d && (e = readdir(d)) != NULL) {
        size_t l = strlen(e->d_name);
        n += l > 4 && strcmp(e->d_name + l - 4, ".wav") == 0;
    }
    if (d) {
        closedir(d);
    }
    return n;
}
// The name the recorder will give a recording that starts now.
static void name_now(char *out, size_t len)
{
    struct tm tm;
    char day[16], stamp[32];
    localtime_r(&g.wall, &tm);
    strftime(day, sizeof(day), "%Y-%m-%d", &tm);
    strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%S%z", &tm);
    snprintf(out, len, "/sdcard/rec/%s/%s.wav", day, stamp);
}
// Start a recording and put one second of audio in it, journal and all, as the writer does.
static int record_one_second(char *path, size_t len, int64_t *start)
{
    bool unsynced;
    int fd = open_next_file(path, len, start, &unsynced);
    if (fd < 0) {
        return -1;
    }
    uint8_t *audio = calloc(1, REC_BYTES_PER_SECOND);
    bool ok = write(fd, audio, REC_BYTES_PER_SECOND) == REC_BYTES_PER_SECOND && fsync(fd) == 0 &&
              journal_write(true, path, REC_BYTES_PER_SECOND, g.wall);
    free(audio);
    close(fd);
    return ok ? 0 : -1;
}

// ---- running the cases ---------------------------------------------------------------------

typedef void (*boot_fn)(void);
// One "boot": a fresh process with nothing in memory but what the card and settings hold.
static int boot(boot_fn fn)
{
    fflush(stdout);
    pid_t pid = fork();
    if (pid == 0) {
        nvs_load();
        fn();
        fflush(stdout);
        _exit(g_bad ? 1 : 0);
    }
    int status = 0;
    waitpid(pid, &status, 0);
    return WIFEXITED(status) ? WEXITSTATUS(status) : 2;      // 2: it crashed
}
static void fresh_card(const char *name)
{
    char cmd[400];
    snprintf(g_root, sizeof(g_root), "%s/%s/card", getenv("HOST_TMP"), name);
    snprintf(cmd, sizeof(cmd), "rm -rf '%s/%s' && mkdir -p '%s/rec'", getenv("HOST_TMP"), name, g_root);
    if (system(cmd) != 0) {
        exit(3);
    }
}

// ============ 1. an existing recording must never be overwritten or removed ==================

static char t_old[160];
static uint32_t t_sum;

static void b_stat_error_journal_ok(void)
{
    name_now(t_old, sizeof(t_old));
    make_wav(t_old, 2, true);
    uint32_t before = sum_of(t_old);
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    strlcpy(g.stat_eio, t_old, sizeof(g.stat_eio));
    g.stat_eio_n = 1;                                         // the card cannot say whether that name is taken
    char path[96];
    int64_t start;
    bool unsynced;
    int fd = open_next_file(path, sizeof(path), &start, &unsynced);
    CHECK(sum_of(t_old) == before, "the existing 2-second recording was changed (its header now says %.0f s)",
          header_data(t_old) / (double)REC_BYTES_PER_SECOND);
    CHECK(size_of(t_old) == WAV_HEADER + 2 * REC_BYTES_PER_SECOND, "the existing recording is now %ld bytes", (long)size_of(t_old));
    CHECK(fd < 0 || strcmp(path, t_old) != 0, "the new recording was opened on top of the existing one");
    char keep[200];
    snprintf(keep, sizeof(keep), "%s.keep", t_old);
    CHECK(exists(keep), "the protection marker is gone");
}
static void b_stat_error_journal_fails(void)
{
    name_now(t_old, sizeof(t_old));
    make_wav(t_old, 2, true);
    uint32_t before = sum_of(t_old);
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    strlcpy(g.stat_eio, t_old, sizeof(g.stat_eio));
    g.stat_eio_n = 1;
    g.journal_fail = 5;
    char path[96];
    int64_t start;
    bool unsynced;
    open_next_file(path, sizeof(path), &start, &unsynced);
    CHECK(exists(t_old), "the existing 2-second recording was deleted");
    CHECK(sum_of(t_old) == before, "the existing recording was changed");
}
static void b_same_second_twice(void)
{
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    char a[96], b[96];
    int64_t start;
    bool unsynced;
    int fd = open_next_file(a, sizeof(a), &start, &unsynced);
    CHECK(fd >= 0, "first recording did not open");
    uint8_t one[4096] = { 1 };
    CHECK(write(fd, one, sizeof(one)) == sizeof(one), "write failed");
    close(fd);
    uint32_t before = sum_of(a);
    fd = open_next_file(b, sizeof(b), &start, &unsynced);     // the clock has not moved on
    CHECK(fd >= 0, "a second recording in the same second did not open");
    CHECK(strcmp(a, b) != 0, "the second recording took the first one's name (%s)", a);
    CHECK(sum_of(a) == before, "the first recording was changed by the second");
    CHECK(strncmp(a, b, 43) == 0 && strlen(b) < 60, "unexpected name for the second: %s", b);
    if (fd >= 0) {
        close(fd);
    }
}
static void b_undated_name_reused(void)
{
    // The boot counter was lost (settings erased), so the counter-based name comes round again.
    make_wav("/sdcard/rec/unsynced/b0001_0001.wav", 2, false);
    uint32_t before = sum_of("/sdcard/rec/unsynced/b0001_0001.wav");
    g.synced = false;
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    char path[96];
    int64_t start;
    bool unsynced;
    int fd = open_next_file(path, sizeof(path), &start, &unsynced);
    CHECK(fd >= 0, "no recording opened");
    CHECK(strcmp(path, "/sdcard/rec/unsynced/b0001_0001.wav") != 0, "the new recording took the old one's name");
    CHECK(sum_of("/sdcard/rec/unsynced/b0001_0001.wav") == before, "the earlier undated recording was changed");
}
static void b_new_file_vanishes(void)
{
    make_wav("/sdcard/rec/2026-12-01/20261201T000000+1030.wav", 2, false);
    uint32_t before = sum_of("/sdcard/rec/2026-12-01/20261201T000000+1030.wav");
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    g.vanish = true;
    char path[96];
    int64_t start;
    bool unsynced;
    int fd = open_next_file(path, sizeof(path), &start, &unsynced);
    CHECK(sum_of("/sdcard/rec/2026-12-01/20261201T000000+1030.wav") == before, "another recording was changed");
    CHECK(g.deleted == 0, "%d recording(s) removed", g.deleted);
    if (fd < 0) {
        g.wall += 2;
        fd = open_next_file(path, sizeof(path), &start, &unsynced);
    }
    CHECK(fd >= 0, "recording did not carry on, even at the next try");
}

// ============ 2. deletion only on measured shortage of space ===================================

static void old_days(int n)
{
    for (int i = 0; i < n; i++) {
        char p[160];
        snprintf(p, sizeof(p), "/sdcard/rec/2026-12-0%d/2026120%dT%02d0000+1030.wav", 1 + i / 4, 1 + i / 4, i % 4);
        make_full(p);
    }
}
static int rotate(void)
{
    char path[96];
    int64_t start;
    bool unsynced;
    g.wall += 900;
    g.now_us += 900 * 1000000LL;
    int fd = open_next_file(path, sizeof(path), &start, &unsynced);
    if (fd >= 0) {
        close(fd);
    }
    return fd;
}
static void b_failed_reservation_roomy(void)
{
    old_days(8);
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    g.free = 1024 * MiB;                                      // room for six recordings: no shortage
    g.pre_fail = 1;
    g.pre_errno = EACCES;
    CHECK(rotate() >= 0, "no recording opened");
    CHECK(g.deleted == 0, "%d recording(s) removed with 1 GiB free (%s)", g.deleted, g.last_deleted);
    CHECK(rotate() >= 0, "no recording opened");
    CHECK(g.deleted == 0, "%d recording(s) removed by the second change with 1 GiB free", g.deleted);
}
static void b_stale_space_reading(void)
{
    old_days(8);
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    g.free = 1024 * MiB;
    g.pre_fail = 1;
    g.pre_errno = EACCES;
    CHECK(rotate() >= 0, "no recording opened");
    int first = g.deleted;
    g.free = 8192 * MiB;                                      // 8 GiB freed by hand
    g.info_fail = 1;                                          // and the card fails to answer once
    CHECK(rotate() >= 0, "no recording opened");
    CHECK(g.deleted == first, "a recording was removed with 8 GiB free (%s)", g.last_deleted);
    CHECK(rotate() >= 0, "no recording opened");
    CHECK(g.deleted == first, "a recording was removed with 8 GiB free, at the change after");
}
static void b_locked_target(void)
{
    // The card library answers EACCES for several things besides "no unbroken space".
    old_days(8);
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    g.free = 600 * MiB;
    g.pre_fail = 3;
    g.pre_errno = EACCES;
    CHECK(rotate() >= 0, "no recording opened");
    CHECK(g.deleted == 0, "%d recording(s) removed on the strength of one refusal", g.deleted);
}
static void b_really_short_of_space(void)
{
    old_days(8);
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    g.free = 100 * MiB;
    CHECK(rotate() >= 0, "no recording opened");
    CHECK(g.deleted == 2, "%d recording(s) removed; two make room for this one and the next", g.deleted);
    CHECK(!exists("/sdcard/rec/2026-12-01/20261201T000000+1030.wav") && !exists("/sdcard/rec/2026-12-01/20261201T010000+1030.wav"),
          "the two oldest are not the ones that went");
    CHECK(exists("/sdcard/rec/2026-12-01/20261201T020000+1030.wav"), "a newer recording went instead");
}
static void b_only_protected(void)
{
    old_days(4);
    for (int i = 0; i < 4; i++) {
        char k[300];
        snprintf(k, sizeof(k), "%s/rec/2026-12-01/20261201T%02d0000+1030.wav.keep", g_root, i);
        close(__real_open(k, O_WRONLY | O_CREAT, 0664));
    }
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    g.free = 100 * MiB;
    CHECK(rotate() >= 0, "recording stopped although there was still some room");
    CHECK(g.deleted == 0, "a protected recording was removed");
    CHECK(strstr(g.events, "protected") != NULL, "nothing was said about the card being full of protected recordings");
}
static void b_oldest_cannot_be_deleted(void)
{
    old_days(8);
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    g.free = 100 * MiB;
    g.unlink_fail = 50;
    CHECK(rotate() >= 0, "recording stopped");
    CHECK(g.deleted == 0, "something was removed");
    CHECK(count_wavs("/sdcard/rec/2026-12-01") == 4 && count_wavs("/sdcard/rec/2026-12-02") == 4, "a newer recording went instead of the oldest");
    CHECK(s_st.write_errors > 0, "the failure was not reported");
}

// ============ 3. the true length of a recording that could not be closed must survive ==========

static char t_path[96];
#define ONE_SECOND_FILE (WAV_HEADER + REC_BYTES_PER_SECOND)

static void check_repaired(const char *what)
{
    CHECK(size_of(t_path) == ONE_SECOND_FILE, "%s: the file is %ld bytes, not %d", what, (long)size_of(t_path), ONE_SECOND_FILE);
    CHECK(header_data(t_path) == REC_BYTES_PER_SECOND, "%s: the header claims %u bytes of audio, not %d", what,
          (unsigned)header_data(t_path), REC_BYTES_PER_SECOND);
}
static void save_path(void)
{
    char p[300];
    snprintf(p, sizeof(p), "%s/../path.txt", g_root);
    int fd = __real_open(p, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    __real_write(fd, t_path, sizeof(t_path));
    close(fd);
}
static void load_path(void)
{
    char p[300];
    snprintf(p, sizeof(p), "%s/../path.txt", g_root);
    int fd = __real_open(p, O_RDONLY);
    if (fd < 0 || read(fd, t_path, sizeof(t_path)) != sizeof(t_path)) {
        g_bad++;
    }
    close(fd);
}
// A recording stops early after one second and the card refuses to cut it to length;
// then recording carries on in a new file (which reuses the journal), and the board restarts.
static void early_close_then_carry_on(void)
{
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    int64_t start;
    CHECK(record_one_second(t_path, sizeof(t_path), &start) == 0, "could not record a second");
    save_path();
    g.truncate_fail = 1000;
    close_early(t_path, REC_BYTES_PER_SECOND, g.wall);
    CHECK(rotate() >= 0, "recording did not carry on after the failed close");
}
static void b_close_fails(void) { early_close_then_carry_on(); }
static void b_close_fails_nvs_set(void) { g.nvs_set_fail = 1000; early_close_then_carry_on(); }
static void b_close_fails_nvs_commit(void) { g.nvs_commit_fail = 1000; early_close_then_carry_on(); }
static void b_close_fails_slots_full(void)
{
    for (int i = 0; i < 4; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/sdcard/rec/2026-11-0%d/2026110%dT000000+1030.wav", i + 1, i + 1);
        make_full(p);
    }
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    g.truncate_fail = 1000;
    for (int i = 0; i < 4; i++) {
        char p[96];
        snprintf(p, sizeof(p), "/sdcard/rec/2026-11-0%d/2026110%dT000000+1030.wav", i + 1, i + 1);
        close_early(p, 2 * REC_BYTES_PER_SECOND, 0);          // four others already waiting
    }
    g.truncate_fail = 0;
    g.now_us += 1000000;
    int64_t start;
    g.truncate_fail = 0;
    // (the four are not repaired yet: nothing has asked for the list to be gone through)
    g.truncate_fail = 1000;
    CHECK(record_one_second(t_path, sizeof(t_path), &start) == 0, "could not record a second");
    save_path();
    close_early(t_path, REC_BYTES_PER_SECOND, g.wall);
    CHECK(rotate() >= 0, "recording did not carry on");
}
static void b_after_restart(void)
{
    load_path();
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    check_repaired("after the restart");
}
// Nothing at all can hold the note (settings and card both refuse): it must at least be said.
static void b_close_fails_nowhere_to_note(void)
{
    g.nvs_set_fail = 1000;
    g.append_fail = 1000;
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    int64_t start;
    CHECK(record_one_second(t_path, sizeof(t_path), &start) == 0, "could not record a second");
    g.truncate_fail = 1000;
    g.events[0] = 0;
    close_early(t_path, REC_BYTES_PER_SECOND, g.wall);
    const char *name = strrchr(t_path, '/') + 1;
    CHECK(strstr(g.events, name) && strstr(g.events, "192000"), "the event history does not give the recording and its true length:\n%s", g.events);
    CHECK(!strstr(g.events, "listed for repair") || strstr(g.events, "not"), "it claims the repair was listed");
    g.truncate_fail = 0;
    CHECK(rotate() >= 0, "recording did not carry on");       // the card works again, same boot
    check_repaired("later in the same run");
}
// The repair cannot be done at start-up either, and the settings memory refuses the note.
static void b_power_cut(void)
{
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    int64_t start;
    CHECK(record_one_second(t_path, sizeof(t_path), &start) == 0, "could not record a second");
    save_path();                                              // and the power goes
}
static void b_recover_fails_nvs(void)
{
    load_path();
    g.truncate_fail = 3;                                      // start-up tries three times
    g.nvs_set_fail = 1000;
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    CHECK(rotate() >= 0, "recording did not carry on");
}
// A recording waiting for repair is renamed (it was made before the clock was known) while
// the settings memory refuses changes: the repair must still find it.
static void b_rename_while_waiting(void)
{
    g.synced = false;
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    int64_t start;
    CHECK(record_one_second(t_path, sizeof(t_path), &start) == 0, "could not record a second");
    g.truncate_fail = 1000;
    close_early(t_path, REC_BYTES_PER_SECOND, 0);
    g.synced = true;
    g.nvs_set_fail = 1000;
    char to[96];
    name_now(to, sizeof(to));
    char day[96];
    strlcpy(day, to, sizeof(day));
    *strrchr(day, '/') = 0;
    mkdir(day, 0775);
    int r = rename_recording(t_path, to);
    g.truncate_fail = 0;
    g.nvs_set_fail = 0;
    if (r == 0) {
        strlcpy(t_path, to, sizeof(t_path));
    }
    save_path();
    CHECK(rotate() >= 0, "recording did not carry on");
}
static void b_nvs_read_error(void)
{
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    int64_t start;
    CHECK(record_one_second(t_path, sizeof(t_path), &start) == 0, "could not record a second");
    save_path();
    g.truncate_fail = 1000;
    close_early(t_path, REC_BYTES_PER_SECOND, g.wall);        // listed in slot 0
    // Another recording fails the same way while the settings memory cannot be read:
    // the slot it cannot read must not be taken for an empty one.
    char other[96] = "/sdcard/rec/2026-11-01/20261101T000000+1030.wav";
    make_full(other);
    g.nvs_read_fail = 1;
    close_early(other, 2 * REC_BYTES_PER_SECOND, 0);
    g.truncate_fail = 0;
}
static void b_other_card(void)
{
    // The same settings memory, a different card, and by chance a recording of the same name.
    load_path();
    make_full(t_path);
    uint32_t before = sum_of(t_path);
    g.card = 0xBEEF;
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    CHECK(size_of(t_path) == WAV_HEADER + (off_t)FILE_DATA_BYTES && sum_of(t_path) == before,
          "a repair meant for another card was applied to this one's recording (now %ld bytes)", (long)size_of(t_path));
}
static void b_wipe_card_keep_path(void)
{
    load_path();
    char b[400];
    __real_unlink(real(t_path, b, sizeof(b)));
}

// ============ 5. starting without the memory or the tasks it needs ============================

static void b_internal_memory_short(void)
{
    g.alloc_fail_aligned = 1;                                 // the internal memory refuses, the external does not
    esp_err_t err = recorder_start();
    CHECK(err == ESP_OK, "start-up failed although the external memory could hold the card-write buffer");
    recorder_status_t r;
    recorder_get_status(&r);
    CHECK(r.running, "the recorder is not running");
    CHECK(strstr(g.events, "external memory") != NULL, "nothing in the event history about it");
}
static void b_no_writer_buffer(void)
{
    g.alloc_fail_aligned = 2;
    esp_err_t err = recorder_start();
    CHECK(err != ESP_OK, "start-up reported success without the card-write buffer");
    recorder_status_t r;
    recorder_get_status(&r);
    CHECK(!r.running, "the recorder says it is running");
}
static void b_no_writer_task(void)
{
    g.task_fail = 1;
    esp_err_t err = recorder_start();
    CHECK(err != ESP_OK, "start-up reported success although a task could not be created");
    recorder_status_t r;
    recorder_get_status(&r);
    CHECK(!r.running, "the recorder says it is running");
}
static void b_no_capture_task(void)
{
    g.task_fail = 2;
    esp_err_t err = recorder_start();
    CHECK(err != ESP_OK, "start-up reported success although a task could not be created");
    recorder_status_t r;
    recorder_get_status(&r);
    CHECK(!r.running, "the recorder says it is running");
}
static void b_normal_start(void)
{
    CHECK(recorder_start() == ESP_OK, "recorder did not start");
    recorder_status_t r;
    recorder_get_status(&r);
    CHECK(r.running && g.tasks == 2, "not running with its two tasks");
    CHECK(rotate() >= 0, "no recording opened");
    CHECK(g.deleted == 0, "something was removed");
}

// ---- the list ----------------------------------------------------------------------------------

static const struct { const char *id, *what; boot_fn boots[3]; } cases[] = {
    { "1a", "existing protected recording, card cannot say if the name is taken", { b_stat_error_journal_ok } },
    { "1b", "the same, and the journal cannot be written", { b_stat_error_journal_fails } },
    { "1c", "two recordings starting in the same second", { b_same_second_twice } },
    { "1d", "an undated name coming round again after the boot counter is lost", { b_undated_name_reused } },
    { "1e", "a new recording disappearing before it is written to", { b_new_file_vanishes } },
    { "2a", "reservation refused once with 1 GiB free: nothing removed", { b_failed_reservation_roomy } },
    { "2b", "then 8 GiB freed and one failed space reading: nothing removed", { b_stale_space_reading } },
    { "2c", "reservation refused (locked or write-protected target): nothing removed", { b_locked_target } },
    { "2d", "really short of space: exactly the two oldest go", { b_really_short_of_space } },
    { "2e", "only protected recordings left: none removed, and it says so", { b_only_protected } },
    { "2f", "the oldest cannot be deleted: nothing newer goes instead", { b_oldest_cannot_be_deleted } },
    { "3a", "recording cannot be cut to length; repaired after a restart", { b_close_fails, b_after_restart } },
    { "3b", "the same, settings memory refuses the note", { b_close_fails_nvs_set, b_after_restart } },
    { "3c", "the same, settings memory fails to commit", { b_close_fails_nvs_commit, b_after_restart } },
    { "3d", "the same, with four repairs already waiting", { b_close_fails_slots_full, b_after_restart } },
    { "3e", "nowhere to note it: said plainly, and repaired once the card allows", { b_close_fails_nowhere_to_note } },
    { "3f", "repair fails at start-up and settings memory refuses the note", { b_power_cut, b_recover_fails_nvs, b_after_restart } },
    { "3g", "renamed while waiting for repair, settings memory refusing changes", { b_rename_while_waiting, b_after_restart } },
    { "3h", "settings memory unreadable when a second repair is noted", { b_nvs_read_error, b_after_restart } },
    { "3i", "a repair noted for one card is not applied to another", { b_close_fails, b_wipe_card_keep_path, b_other_card } },
    { "5a", "no memory for the card-write buffer: start-up fails cleanly", { b_no_writer_buffer } },
    { "5b", "the writer task cannot be created", { b_no_writer_task } },
    { "5c", "the capture task cannot be created", { b_no_capture_task } },
    { "5d", "a normal start, for comparison", { b_normal_start } },
    { "5e", "internal memory short: the card-write buffer goes in the external memory", { b_internal_memory_short } },
};

int main(int argc, char **argv)
{
    host_verbose = getenv("HOST_VERBOSE") != NULL;
    setenv("TZ", "ACST-9:30ACDT,M10.1.0,M4.1.0/3", 1);
    tzset();
    int failed = 0;
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        if (argc > 1 && strcmp(argv[1], cases[i].id) != 0) {
            continue;
        }
        fresh_card(cases[i].id);
        int bad = 0;
        for (int b = 0; b < 3 && cases[i].boots[b]; b++) {
            int r = boot(cases[i].boots[b]);
            if (r == 2) {
                printf("      the recorder crashed\n");
            }
            bad += r;
        }
        printf("%s %s  %s\n", bad ? "FAIL" : "pass", cases[i].id, cases[i].what);
        failed += bad != 0;
    }
    printf("%d failed\n", failed);
    return failed != 0;
}
