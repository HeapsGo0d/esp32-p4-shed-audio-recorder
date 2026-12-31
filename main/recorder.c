// Continuous recorder.
//
//   capture task -> 8 MB ring in PSRAM -> writer task -> preallocated WAV files
//
// Files are fixed length (CONFIG_SHED_FILE_SECONDS) and rotate on an exact sample
// count, so consecutive files join without a gap. Each file is created at its full
// size with a complete header; a small journal records how much real audio it
// holds so an interrupted file can be cut to length on the next boot.
#include "events.h"
#include "recorder.h"
#include "audio_src.h"
#include "board.h"
#include "clock.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <time.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_rom_crc.h"
#include "esp_timer.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"

static const char *TAG = "recorder";

#define REC_DIR        SD_MOUNT_POINT "/rec"
#define UNSYNCED_DIR   REC_DIR "/unsynced"
#define JOURNAL_PATH   REC_DIR "/journal.bin"

#define WAV_HEADER     REC_WAV_HEADER         // one sector, so audio writes stay sector-aligned
#define SLOW_WRITE_MS  2000                   // a card write this long is noted in the event history
#define NO_SEARCH_HOURS 6                     // after failing to find unbroken space, wait this long to look again
#define SLOW_CHANGE_MS 10000                  // and so is a change of recording file this long
#define RING_BYTES     (8 * 1024 * 1024)      // about 43 s of audio
#define WRITE_CHUNK    (64 * 1024)            // one FAT cluster
#define CAPTURE_FRAMES 960                    // 20 ms
#define SYNC_US        (5 * 1000 * 1000)
#define FILE_DATA_BYTES ((uint32_t)CONFIG_SHED_FILE_SECONDS * AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME)
#define MAX_PENDING    128                 // undated files remembered for naming: 32 hours without a clock

// ---- ring buffer (single producer, single consumer) -------------------------

static uint8_t *s_ring;
static volatile size_t s_head, s_tail;       // head: capture writes, tail: writer reads

static size_t ring_used(void) { return (s_head - s_tail + RING_BYTES) % RING_BYTES; }

static bool ring_put(const uint8_t *src, size_t len)
{
    if (RING_BYTES - 1 - ring_used() < len) {
        return false;
    }
    size_t head = s_head, first = RING_BYTES - head;
    if (first > len) {
        first = len;
    }
    memcpy(s_ring + head, src, first);
    memcpy(s_ring, src + first, len - first);
    s_head = (head + len) % RING_BYTES;
    return true;
}

static void ring_get(uint8_t *dst, size_t len)
{
    size_t tail = s_tail, first = RING_BYTES - tail;
    if (first > len) {
        first = len;
    }
    memcpy(dst, s_ring + tail, first);
    memcpy(dst + first, s_ring, len - first);
    s_tail = (tail + len) % RING_BYTES;
}

// ---- state ------------------------------------------------------------------

typedef struct {
    char path[96];
    int64_t start_us;                         // monotonic time of the file's first sample
    int64_t wall_s;                           // or, if not 0, the clock time it started (known from the journal)
} pending_t;

static recorder_status_t s_st;
static int64_t s_capture_start_us;
static volatile uint64_t s_frames_captured;  // includes dropped frames, so it tracks real time
static uint64_t s_frames_written;
static uint32_t s_boot_count, s_file_seq;
static pending_t *s_pending;                 // MAX_PENDING entries, in external memory (13 KB that internal memory cannot spare)
static int s_n_pending;
static uint8_t *s_write_buf;                  // one card write's worth: internal memory, or external if that is short
static float s_mean_square[AUDIO_CHANNELS];
static volatile StreamBufferHandle_t s_live_sink, s_speech_sink;
static volatile uint32_t s_speech_missed;         // frames the speech marker was too far behind to take

// Pause state. The writer task decides; the capture task only reads s_paused.
enum { PAUSE_OFF, PAUSE_TIMED, PAUSE_UNTIL_RESUMED };
static volatile uint8_t s_pause_mode;
static volatile int64_t s_pause_end;         // wall-clock second a timed pause ends
static volatile bool s_paused;
static volatile bool s_sched_on;
static volatile int s_sched_start = 7 * 60, s_sched_end = 19 * 60;

// Loudness, one entry per second, handed from the capture task to the writer task.
typedef struct {
    int64_t end_us;                           // monotonic time at the end of the second
    uint8_t peak, average;                    // encoded as in recorder.h
} level_t;
#define LEVEL_QUEUE 64
static level_t s_levels[LEVEL_QUEUE];
static volatile unsigned s_level_head, s_level_tail;

// ---- deliberate failures, for testing only ---------------------------------------------

#ifdef CONFIG_SHED_TEST_HOOKS
static volatile int s_fail_write, s_fail_info, s_fail_unlink, s_fail_sync, s_fail_rename;

void recorder_test_fail(char kind, int count)
{
    *(kind == 'w' ? &s_fail_write : kind == 'i' ? &s_fail_info : kind == 'u' ? &s_fail_unlink : kind == 'r' ? &s_fail_rename : &s_fail_sync) = count;
}
#define TEST_FAILS(counter) ((counter) > 0 && (counter)-- > 0 && (errno = EIO))
#else
#define TEST_FAILS(counter) false
#endif

// ---- WAV header -------------------------------------------------------------

static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static void put16(uint8_t *p, uint16_t v) { memcpy(p, &v, 2); }

static void wav_header(uint8_t *h, uint32_t data_bytes)
{
    memset(h, 0, WAV_HEADER);
    memcpy(h, "RIFF", 4);
    put32(h + 4, WAV_HEADER - 8 + data_bytes);
    memcpy(h + 8, "WAVEfmt ", 8);
    put32(h + 16, 16);
    put16(h + 20, 1);                                         // PCM
    put16(h + 22, AUDIO_CHANNELS);
    put32(h + 24, AUDIO_RATE_HZ);
    put32(h + 28, AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME);
    put16(h + 32, AUDIO_BYTES_PER_FRAME);
    put16(h + 34, 16);
    memcpy(h + 36, "JUNK", 4);                                // padding up to the sector boundary
    put32(h + 40, WAV_HEADER - 44 - 8);
    memcpy(h + WAV_HEADER - 8, "data", 4);
    put32(h + WAV_HEADER - 4, data_bytes);
}

// ---- journal: which file is open and how much audio is safely on the card ----

typedef struct {
    uint32_t magic, seq, open, data_bytes;
    int64_t start_wall_s;                     // local-clock start of the file, 0 while unknown
    char path[96];
    uint32_t crc;
} journal_t;

#define JOURNAL_MAGIC 0x4A524E4C
#define JOURNAL_SLOT  512

static int s_journal_fd = -1;
static uint32_t s_journal_seq;

static uint32_t journal_crc(const journal_t *j)
{
    return esp_rom_crc32_le(0, (const uint8_t *)j, offsetof(journal_t, crc));
}

// Returns false if the entry could not be saved; the previous entry is still intact then.
static bool journal_write(bool open, const char *path, uint32_t data_bytes, int64_t start_wall_s)
{
    if (s_journal_fd < 0) {
        return false;
    }
    uint8_t slot[JOURNAL_SLOT] = { 0 };
    journal_t j = { .magic = JOURNAL_MAGIC, .seq = ++s_journal_seq, .open = open, .data_bytes = data_bytes,
                  .start_wall_s = start_wall_s };
    strlcpy(j.path, path, sizeof(j.path));
    j.crc = journal_crc(&j);
    memcpy(slot, &j, sizeof(j));
    // Two alternating slots, so a write cut short by power loss leaves the other intact.
    bool ok = lseek(s_journal_fd, (s_journal_seq % 2) * JOURNAL_SLOT, SEEK_SET) >= 0 &&
              write(s_journal_fd, slot, sizeof(slot)) == sizeof(slot) && fsync(s_journal_fd) == 0;
    if (!ok) {
        ESP_LOGE(TAG, "journal save failed: errno %d", errno);
    }
    return ok;
}

// Record that a card operation failed. Shown on the web page until the card works again.
static void storage_failed(const char *what)
{
    s_st.write_errors++;
    s_st.storage_fault = true;
    strlcpy(s_st.last_fault, what, sizeof(s_st.last_fault));
    s_st.last_fault_us = esp_timer_get_time();
    ESP_LOGE(TAG, "RESULT storage fault: %s (errno %d)", what, errno);
    event_notef("card fault: %s", what);
}

static bool journal_read(journal_t *out)
{
    bool found = false;
    for (int i = 0; i < 2; i++) {
        journal_t j;
        lseek(s_journal_fd, i * JOURNAL_SLOT, SEEK_SET);
        if (read(s_journal_fd, &j, sizeof(j)) == sizeof(j) && j.magic == JOURNAL_MAGIC &&
            j.crc == journal_crc(&j) && (!found || j.seq > out->seq)) {
            *out = j;
            found = true;
        }
    }
    return found;
}

// Cut a file down to the audio it really holds and make its header agree.
// False if the card refused any step, in which case the file may still be full
// length with a header that claims too much.
static bool finalize_partial(const char *path, uint32_t data_bytes)
{
    data_bytes -= data_bytes % AUDIO_BYTES_PER_FRAME;
    if (data_bytes == 0) {
        if (unlink(path) != 0 && errno != ENOENT) {
            ESP_LOGE(TAG, "could not remove empty file %s: errno %d", path, errno);
            return false;
        }
        ESP_LOGW(TAG, "removed empty file %s", path);
        return true;
    }
    if (truncate(path, WAV_HEADER + data_bytes) != 0) {
        ESP_LOGE(TAG, "truncate %s failed: errno %d", path, errno);
        return false;
    }
    int fd = open(path, O_WRONLY);
    if (fd < 0) {
        ESP_LOGE(TAG, "could not open %s to fix its header: errno %d", path, errno);
        return false;
    }
    uint8_t h[WAV_HEADER];
    wav_header(h, data_bytes);
    bool ok = write(fd, h, sizeof(h)) == sizeof(h);
    ok = fsync(fd) == 0 && ok;
    ok = close(fd) == 0 && ok;
    if (!ok) {
        ESP_LOGE(TAG, "could not fix the header of %s: errno %d", path, errno);
        return false;
    }
    ESP_LOGW(TAG, "RESULT repaired %s: kept %.1f s of audio", path,
             (double)data_bytes / (AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME));
    return true;
}

// ---- recordings still to be repaired ------------------------------------------
//
// The journal describes one recording, the current one. A recording whose length could
// not be put right when it was closed would be forgotten as soon as the next one
// started, and would then claim its full preallocated 15 minutes. So such recordings
// are noted until a repair succeeds: in the board's own settings memory (not on the
// card that has just refused a write); if that will not take the note, in a small file
// on the card; and if neither will, in memory, which lasts until the next restart and
// is said plainly in the event history with the recording's name and true length.

#define MAX_REPAIRS 4
#define REPAIR_FILE REC_DIR "/repairs.txt"
typedef struct {
    uint32_t data_bytes;
    char path[96];
    uint32_t card;                       // serial number of the card it is on; 0 = not recorded
} repair_t;
#define REPAIR_OLD_SIZE offsetof(repair_t, card)   // notes written before the card was recorded
static uint8_t s_repairs_waiting;        // something may be noted; saves looking when nothing is
static repair_t s_ram_fix[MAX_REPAIRS];  // notes that could be kept nowhere else

uint32_t card_serial(void);              // sdcard.c: 0 if the card does not say

// 1 it is there, 0 the card says there is no such file, -1 the card would not say.
// Only a clear "no such file" may ever be treated as absence.
static int path_state(const char *path)
{
    struct stat st;
    if (stat(path, &st) == 0) {
        return 1;
    }
    return errno == ENOENT ? 0 : -1;
}

// One slot of the settings memory. ESP_ERR_NVS_NOT_FOUND means the slot is empty; any
// other failure means it could not be read, which is not the same thing: a slot that
// cannot be read may hold a note and must be neither reused nor cleared.
static esp_err_t repair_slot_read(nvs_handle_t nvs, int i, repair_t *r)
{
    char key[16];
    size_t len = sizeof(*r);
    snprintf(key, sizeof(key), "fix%d", i);
    memset(r, 0, sizeof(*r));
    esp_err_t err = nvs_get_blob(nvs, key, r, &len);
    if (err != ESP_OK) {
        return err;
    }
    if (len != sizeof(*r) && len != REPAIR_OLD_SIZE) {
        return ESP_FAIL;
    }
    if (len == REPAIR_OLD_SIZE) {
        r->card = 0;
    }
    r->path[sizeof(r->path) - 1] = 0;
    return ESP_OK;
}

// Note that a recording really holds data_bytes of audio. True if the note is somewhere
// that survives a restart.
static bool repair_remember(const char *path, uint32_t data_bytes)
{
    repair_t r = { .data_bytes = data_bytes, .card = card_serial() }, old;
    strlcpy(r.path, path, sizeof(r.path));
    s_repairs_waiting = 1;
    nvs_handle_t nvs;
    if (nvs_open("recorder", NVS_READWRITE, &nvs) == ESP_OK) {
        int slot = -1;
        for (int i = 0; i < MAX_REPAIRS; i++) {
            esp_err_t err = repair_slot_read(nvs, i, &old);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                slot = slot < 0 ? i : slot;
            } else if (err == ESP_OK && strcmp(old.path, path) == 0 && (!old.card || old.card == r.card)) {
                slot = i;                                     // already noted: refresh it
                break;
            }
        }
        bool saved = false;
        if (slot >= 0) {
            char key[16];
            snprintf(key, sizeof(key), "fix%d", slot);
            saved = nvs_set_blob(nvs, key, &r, sizeof(r)) == ESP_OK && nvs_commit(nvs) == ESP_OK;
        }
        nvs_close(nvs);
        if (saved) {
            return true;
        }
    }
    // The settings memory is full or would not take it: a line in a file on the card.
    int fd = open(REPAIR_FILE, O_WRONLY | O_APPEND | O_CREAT, 0664);
    if (fd >= 0) {
        char line[128];
        int n = snprintf(line, sizeof(line), "%u\t%s\n", (unsigned)data_bytes, path);
        bool ok = write(fd, line, n) == n;
        ok = fsync(fd) == 0 && ok;
        ok = close(fd) == 0 && ok;
        if (ok) {
            ESP_LOGW(TAG, "RESULT %s is noted for repair in " REPAIR_FILE, path);
            return true;
        }
    }
    // Neither: keep it in memory and say so, with what would be needed to repair it by hand.
    for (int i = 0; i < MAX_REPAIRS; i++) {
        if (!s_ram_fix[i].path[0] || strcmp(s_ram_fix[i].path, path) == 0) {
            s_ram_fix[i] = r;
            break;
        }
    }
    const char *name = strncmp(path, REC_DIR "/", strlen(REC_DIR) + 1) == 0 ? path + strlen(REC_DIR) + 1 : path;
    ESP_LOGE(TAG, "RESULT the repair of %s could not be noted anywhere lasting: it holds %u bytes of audio", path, (unsigned)data_bytes);
    event_notef("not repaired, not listed: %s holds %u bytes", name, (unsigned)data_bytes);
    return false;
}

// Carry out one note. 1: done, or nothing left to do, so the note can go. 0: keep it.
static int repair_try(const repair_t *r)
{
    struct stat st;
    if (stat(r->path, &st) != 0) {
        return errno == ENOENT ? 1 : 0;                       // removed since; or the card would not say
    }
    if (st.st_size < (off_t)(WAV_HEADER + r->data_bytes)) {
        // Shorter than the audio the note speaks of: not the recording the note was
        // written about, or already cut further. Either way it is not to be touched.
        ESP_LOGW(TAG, "%s is shorter than the %u bytes noted for it: left alone", r->path, (unsigned)r->data_bytes);
        return 1;
    }
    if (!finalize_partial(r->path, r->data_bytes)) {
        return 0;
    }
    event_notef("repaired a recording left unfinished earlier: kept %.0f s",
                (double)r->data_bytes / (AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME));
    return 1;
}

// The notes in the file on the card: "bytes<TAB>path" a line. Returns how many remain.
#define REPAIR_FILE_MAX 2048
static int repair_file_pass(bool only_look, const char *look_for)
{
    int fd = open(REPAIR_FILE, O_RDONLY);
    if (fd < 0) {
        return errno == ENOENT ? 0 : 1;                       // the usual case: there is no such file
    }
    char *text = heap_caps_malloc(2 * (REPAIR_FILE_MAX + 1), MALLOC_CAP_SPIRAM), *kept = text + REPAIR_FILE_MAX + 1;
    ssize_t got = text ? read(fd, text, REPAIR_FILE_MAX) : -1;
    close(fd);
    if (got < 0) {
        free(text);
        return 1;
    }
    text[got] = 0;
    int left = 0;
    size_t n_kept = 0;
    for (char *line = text, *next; line && *line; line = next) {
        next = strchr(line, '\n');
        if (next) {
            *next++ = 0;
        }
        repair_t r = { 0 };
        char *tab = strchr(line, '\t');
        if (!tab || strlen(tab + 1) >= sizeof(r.path)) {
            continue;
        }
        r.data_bytes = strtoul(line, NULL, 10);
        strlcpy(r.path, tab + 1, sizeof(r.path));
        if (only_look) {
            left += strcmp(r.path, look_for) == 0;
        } else if (!repair_try(&r)) {
            left++;
            if (n_kept + 128 < REPAIR_FILE_MAX) {
                n_kept += snprintf(kept + n_kept, REPAIR_FILE_MAX - n_kept, "%u\t%s\n", (unsigned)r.data_bytes, r.path);
            }
        }
    }
    if (only_look || !left) {
        if (!only_look) {
            unlink(REPAIR_FILE);
        }
        free(text);
        return left;
    }
    // Rewrite it with what remains. If that fails the old file stands, and the repairs
    // already done are simply found done next time.
    fd = open(REPAIR_FILE, O_WRONLY | O_CREAT | O_TRUNC, 0664);
    if (fd >= 0) {
        if (write(fd, kept, n_kept) != (ssize_t)n_kept) {
            ESP_LOGW(TAG, "could not rewrite " REPAIR_FILE);
        }
        fsync(fd);
        close(fd);
    }
    free(text);
    return left;
}

// Whether a recording is still waiting to be repaired. While it is, it is not renamed:
// a note that names a file which has since moved would be dropped as "gone".
static bool repair_is_listed(const char *path)
{
    if (!s_repairs_waiting) {
        return false;
    }
    for (int i = 0; i < MAX_REPAIRS; i++) {
        if (strcmp(s_ram_fix[i].path, path) == 0) {
            return true;
        }
    }
    bool listed = false;
    nvs_handle_t nvs;
    if (nvs_open("recorder", NVS_READONLY, &nvs) == ESP_OK) {
        repair_t r;
        for (int i = 0; i < MAX_REPAIRS && !listed; i++) {
            listed = repair_slot_read(nvs, i, &r) == ESP_OK && strcmp(r.path, path) == 0 &&
                     (!r.card || r.card == card_serial());
        }
        nvs_close(nvs);
    }
    return listed || repair_file_pass(true, path) > 0;
}

// Try the noted repairs again. Called at start-up and before each new recording.
static void repair_listed(void)
{
    if (!s_repairs_waiting) {
        return;
    }
    int left = 0;
    nvs_handle_t nvs;
    if (nvs_open("recorder", NVS_READWRITE, &nvs) != ESP_OK) {
        left++;                                               // cannot tell: look again next time
    } else {
        for (int i = 0; i < MAX_REPAIRS; i++) {
            repair_t r;
            esp_err_t err = repair_slot_read(nvs, i, &r);
            if (err == ESP_ERR_NVS_NOT_FOUND) {
                continue;
            }
            if (err != ESP_OK) {
                left++;                                       // unreadable is not empty
                continue;
            }
            if (r.card && card_serial() && r.card != card_serial()) {
                continue;                                     // about a recording on another card: kept for when it returns
            }
            if (repair_try(&r)) {
                char key[16];
                snprintf(key, sizeof(key), "fix%d", i);
                nvs_erase_key(nvs, key);
            } else {
                left++;
            }
        }
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    left += repair_file_pass(false, NULL);
    for (int i = 0; i < MAX_REPAIRS; i++) {
        if (s_ram_fix[i].path[0]) {
            if (repair_try(&s_ram_fix[i])) {
                s_ram_fix[i].path[0] = 0;
            } else {
                left++;
            }
        }
    }
    s_repairs_waiting = left > 0;
}

// Close off a recording that stops early (a pause, or a write the card refused) and
// tell the journal. If its header cannot be put right now, it is listed for repair.
static void close_early(const char *path, uint32_t data_bytes, int64_t start_wall_s)
{
    bool fixed = false;
    for (int attempt = 0; attempt < 3 && !fixed; attempt++) {
        if (attempt) {
            vTaskDelay(pdMS_TO_TICKS(300));
        }
        fixed = finalize_partial(path, data_bytes);
    }
    if (!fixed) {
        storage_failed("could not close a recording properly; it will be repaired when the card allows");
        ESP_LOGE(TAG, "RESULT %s is unrepaired: it holds %u bytes of audio after a %d-byte header",
                 path, (unsigned)data_bytes, WAV_HEADER);
        repair_remember(path, data_bytes);
    }
    journal_write(!fixed, path, data_bytes, start_wall_s);
}

// ---- naming -----------------------------------------------------------------

// Wall-clock second at which a sample captured at monotonic time start_us was taken.
static time_t wall_time_of(int64_t start_us)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    return ((int64_t)now.tv_sec * 1000000 + now.tv_usec - (esp_timer_get_time() - start_us)) / 1000000;
}

// The dated name for a recording that started at t. Two recordings can start in the same
// second (the clock stepping back, a restart within the second); the later ones get
// "-1", "-2"... before ".wav", which sorts after the plain name and reads the same
// everywhere a start time is taken from a name.
#define MAX_SAME_SECOND 9
static void dated_name(time_t t, int n, char *out, size_t len)
{
    struct tm tm;
    localtime_r(&t, &tm);
    char day[16], stamp[32], extra[8] = "";
    strftime(day, sizeof(day), "%Y-%m-%d", &tm);
    strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%S%z", &tm);   // offset in the name: unique across DST changes
    snprintf(out, len, REC_DIR "/%s", day);
    mkdir(out, 0775);
    if (n) {
        snprintf(extra, sizeof(extra), "-%d", n);
    }
    snprintf(out, len, REC_DIR "/%s/%s%s.wav", day, stamp, extra);
}

// A dated name that is free, for renaming a recording to. False if every candidate is
// taken or the card would not say: a name is free only when the card says clearly that
// there is no such file.
static bool dated_path(time_t t, char *out, size_t len)
{
    for (int n = 0; n <= MAX_SAME_SECOND; n++) {
        dated_name(t, n, out, len);
        int state = path_state(out);
        if (state == 0) {
            return true;
        }
        if (state < 0) {
            return false;
        }
    }
    return false;
}

// Rename a recording, taking its "protected" marker with it.
static int rename_recording(const char *from, const char *to)
{
    // A protected recording gets a second marker under its new name before it moves,
    // and loses the old one only afterwards. Whatever fails or loses power part-way,
    // the recording has a marker under the name it has at that moment; the worst left
    // behind is a marker with no recording, which protects nothing and harms nothing.
    char keep_from[112], keep_to[112];
    struct stat st;
    if (repair_is_listed(from)) {
        return -1;                                            // repaired first, renamed afterwards
    }
    snprintf(keep_from, sizeof(keep_from), "%s.keep", from);
    snprintf(keep_to, sizeof(keep_to), "%s.keep", to);
    bool is_protected = stat(keep_from, &st) == 0;
    if (!is_protected && errno != ENOENT) {
        return -1;                                            // cannot tell: leave it where it is for now
    }
    if (is_protected) {
        int fd = open(keep_to, O_WRONLY | O_CREAT, 0664);
        bool ok = fd >= 0 && fsync(fd) == 0;
        ok = (fd < 0 || close(fd) == 0) && ok;
        if (!ok) {
            unlink(keep_to);
            return -1;
        }
    }
    if (TEST_FAILS(s_fail_rename) || rename(from, to) != 0) {
        if (is_protected) {
            unlink(keep_to);
        }
        return -1;
    }
    if (is_protected) {
        unlink(keep_from);
    }
    return 0;
}

// Give files recorded before the clock was known their proper names.
static void rename_pending(void)
{
    static int64_t retry_after_us;
    if (!clock_is_synced() || s_n_pending == 0 || esp_timer_get_time() < retry_after_us) {
        return;
    }
    int kept = 0;
    for (int i = 0; i < s_n_pending; i++) {
        char to[96];
        struct stat st;
        time_t began = s_pending[i].wall_s ? (time_t)s_pending[i].wall_s : wall_time_of(s_pending[i].start_us);
        if (dated_path(began, to, sizeof(to)) && rename_recording(s_pending[i].path, to) == 0) {
            ESP_LOGI(TAG, "renamed %s -> %s", s_pending[i].path, to);
        } else if (stat(s_pending[i].path, &st) != 0 && errno == ENOENT) {
            ESP_LOGW(TAG, "%s is gone, nothing to rename", s_pending[i].path);
        } else {
            // This list is the only record of when the file started, so keep it and try again later.
            ESP_LOGW(TAG, "could not rename %s yet, will try again", s_pending[i].path);
            s_pending[kept++] = s_pending[i];
        }
    }
    s_n_pending = kept;
    retry_after_us = kept ? esp_timer_get_time() + 60 * 1000000LL : 0;
}

// After a power cut: cut the interrupted file to length and, if the time it
// started was known before the cut, give it its proper dated name.
static void recover(void)
{
    journal_t j;
    if (!journal_read(&j)) {
        return;
    }
    s_journal_seq = j.seq;
    if (!j.open) {
        return;
    }
    int state = path_state(j.path);
    bool repaired = false;
    if (state < 0) {
        // The card would not say whether the file is there. Only "no such file" means
        // there is nothing to repair; anything else is noted, to be tried again.
        ESP_LOGE(TAG, "RESULT could not look at %s (errno %d): it holds %u bytes of audio", j.path, errno, (unsigned)j.data_bytes);
        storage_failed("could not look at the recording interrupted by the last power cut");
        repair_remember(j.path, j.data_bytes);
    }
    if (state == 1) {
        // The journal is about to be reused by the next recording, so this is the
        // one chance to repair the interrupted file from it: try hard before giving up.
        for (int attempt = 0; attempt < 3 && !repaired; attempt++) {
            if (attempt) {
                vTaskDelay(pdMS_TO_TICKS(500));
            }
            repaired = finalize_partial(j.path, j.data_bytes);
        }
        if (repaired && j.data_bytes >= AUDIO_BYTES_PER_FRAME) {
            event_notef("repaired the recording cut short by the restart: kept %.0f s",
                        (double)j.data_bytes / (AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME));
        }
        if (!repaired) {
            storage_failed("could not repair the recording interrupted by the last power cut");
            ESP_LOGE(TAG, "RESULT %s is unrepaired: it holds %u bytes of audio after a %d-byte header",
                     j.path, (unsigned)j.data_bytes, WAV_HEADER);
            snprintf(s_st.last_fault, sizeof(s_st.last_fault), "not repaired after a power cut: %.38s", j.path + strlen(REC_DIR) + 1);
            repair_remember(j.path, j.data_bytes);
        }
    }
    // Made before the clock was known, but the journal has when it started: give it its
    // dated name. One still waiting for repair is renamed once that is done, as is one
    // that cannot be renamed now; the start time goes with it, since the journal moves on.
    bool unsynced = strncmp(j.path, UNSYNCED_DIR, strlen(UNSYNCED_DIR)) == 0;
    if (state != 0 && unsynced && j.start_wall_s && j.data_bytes >= AUDIO_BYTES_PER_FRAME) {
        char to[96] = "";
        if (repaired && dated_path(j.start_wall_s, to, sizeof(to)) && rename_recording(j.path, to) == 0) {
            ESP_LOGI(TAG, "renamed %s -> %s", j.path, to);
        } else if (s_n_pending < MAX_PENDING) {
            ESP_LOGW(TAG, "%s will be given its dated name later", j.path);
            strlcpy(s_pending[s_n_pending].path, j.path, sizeof(s_pending[0].path));
            s_pending[s_n_pending].start_us = 0;
            s_pending[s_n_pending++].wall_s = j.start_wall_s;
        }
    }
    journal_write(false, j.path, j.data_bytes, j.start_wall_s);
}

// ---- retention --------------------------------------------------------------

// A recording counts as unprotected only when the card says clearly that its
// keep-marker is absent. If the card cannot answer, it is left alone.
bool recorder_is_protected(const char *wav_path)
{
    char keep[640];
    struct stat st;
    snprintf(keep, sizeof(keep), "%s.keep", wav_path);
    if (stat(keep, &st) == 0) {
        return true;
    }
    if (errno != ENOENT) {
        storage_failed("could not check whether a recording is protected; it was left alone");
    }
    return errno != ENOENT;
}

static bool is_pending(const char *path)
{
    for (int i = 0; i < s_n_pending; i++) {
        if (strcmp(s_pending[i].path, path) == 0) {
            return true;
        }
    }
    return false;
}

// Oldest deletable recording. Returns 0 (with out empty if there is none), or -1 if the
// card could not be read.
// Day folders sort by date. "unsynced" holds files from boots that never learned
// the time; their age is unknown, so they are treated as oldest.
//
// This runs at the change from one recording to the next, while audio waits in the
// buffer, so it must stay quick however many recordings the card holds. It therefore
// reads only as many day folders as it needs, oldest first, and learns which
// recordings are protected from the folder listing itself instead of asking the card
// about each one. (Asking about each of 700 recordings took 7 seconds.)
#define MAX_KEEPS 256
typedef char keep_name_t[48];

static int oldest_in_day(const char *dir, char *out, size_t len)
{
    static keep_name_t *keeps;                                // names of this folder's protected recordings
    if (!keeps) {
        keeps = heap_caps_malloc(MAX_KEEPS * sizeof(keep_name_t), MALLOC_CAP_SPIRAM);
    }
    out[0] = 0;
    DIR *sub = opendir(dir);
    if (!sub) {
        return -1;                                            // an unreadable day might hold the oldest file
    }
    // First the markers ("<recording>.wav.keep")...
    int n_keeps = 0;
    bool listed = keeps != NULL;                              // false: too many to list, ask the card instead
    struct dirent *f;
    bool failed = false;
    for (;;) {
        // errno is cleared before each call and read only when the call returns nothing:
        // other calls in these loops (a marker that is not there) set it too.
        errno = 0;
        if ((f = readdir(sub)) == NULL) {
            failed = errno != 0;
            break;
        }
        size_t n = strlen(f->d_name);
        if (n > 9 && strcmp(f->d_name + n - 9, ".wav.keep") == 0) {
            if (n - 5 >= sizeof(keep_name_t) || n_keeps >= MAX_KEEPS) {
                listed = false;
            } else if (listed) {
                memcpy(keeps[n_keeps], f->d_name, n - 5);
                keeps[n_keeps++][n - 5] = 0;
            }
        }
    }
    if (failed) {
        closedir(sub);
        return -1;                                            // the listing stopped early: do not guess
    }
    // ...then the earliest recording without one.
    char best[64] = "";
    rewinddir(sub);
    for (;;) {
        errno = 0;
        if ((f = readdir(sub)) == NULL) {
            failed = errno != 0;
            break;
        }
        size_t n = strlen(f->d_name);
        if (n < 5 || n >= sizeof(best) || strcmp(f->d_name + n - 4, ".wav") != 0 ||
            (best[0] && strcmp(f->d_name, best) >= 0)) {
            continue;
        }
        char path[600];
        snprintf(path, sizeof(path), "%s/%s", dir, f->d_name);
        if (strcmp(path, s_st.current_file) == 0 || is_pending(path)) {
            continue;
        }
        bool kept = false;
        for (int k = 0; listed && k < n_keeps && !kept; k++) {
            kept = strcmp(keeps[k], f->d_name) == 0;
        }
        if (kept || (!listed && recorder_is_protected(path))) {
            continue;
        }
        strlcpy(best, f->d_name, sizeof(best));
    }
    closedir(sub);
    if (failed) {
        return -1;
    }
    if (best[0]) {
        snprintf(out, len, "%s/%s", dir, best);
        // The listing said it has no marker; the card is asked once more, about this one
        // recording, before it can be deleted. A marker added a moment ago still counts.
        if (recorder_is_protected(out)) {
            out[0] = 0;
            return -1;
        }
    }
    return 0;
}

static int find_oldest(char *out, size_t len)
{
    char after[32] = "";                                      // day folders up to this one have nothing deletable
    bool started = false;
    out[0] = 0;
    for (;;) {
        // The earliest day folder later than `after` ("unsynced" ranks before every date).
        char next[32] = "";
        bool found = false;
        DIR *root = opendir(REC_DIR);
        if (!root) {
            return -1;                                        // the card could not be read
        }
        struct dirent *d;
        errno = 0;
        while ((d = readdir(root)) != NULL) {
            if (d->d_type != DT_DIR || strlen(d->d_name) >= sizeof(next)) {
                continue;
            }
            const char *rank = strcmp(d->d_name, "unsynced") == 0 ? "" : d->d_name;
            if (started && strcmp(rank, after) <= 0) {
                continue;
            }
            if (!found || strcmp(rank, next) < 0) {
                found = true;
                strlcpy(next, rank, sizeof(next));
            }
        }
        bool failed = errno != 0;
        closedir(root);
        if (failed) {
            return -1;
        }
        if (!found) {
            return 0;                                         // every day looked at: nothing can be deleted
        }
        char dir[96];
        snprintf(dir, sizeof(dir), REC_DIR "/%s", next[0] ? next : "unsynced");
        if (oldest_in_day(dir, out, len) != 0) {
            return -1;
        }
        if (out[0]) {
            return 0;
        }
        started = true;
        strlcpy(after, next, sizeof(after));
    }
}

#if CONFIG_SHED_TEST_MAX_FILES > 0
// Test builds only: how many recordings the card holds (slow; it visits every folder).
static int count_recordings(void)
{
    int count = 0;
    DIR *root = opendir(REC_DIR);
    struct dirent *d;
    while (root && (d = readdir(root)) != NULL) {
        char dir[300];
        snprintf(dir, sizeof(dir), REC_DIR "/%s", d->d_name);
        DIR *sub = d->d_type == DT_DIR ? opendir(dir) : NULL;
        struct dirent *f;
        while (sub && (f = readdir(sub)) != NULL) {
            size_t n = strlen(f->d_name);
            count += n > 4 && strcmp(f->d_name + n - 4, ".wav") == 0;
        }
        if (sub) {
            closedir(sub);
        }
    }
    if (root) {
        closedir(root);
    }
    return count;
}
#endif

// A day folder with no recordings left: remove the loudness file and the folder.
void recorder_tidy_day(const char *day_dir)
{
    DIR *d = opendir(day_dir);
    if (!d) {
        return;
    }
    struct dirent *f;
    bool any = false;
    while ((f = readdir(d)) != NULL && !any) {
        size_t n = strlen(f->d_name);
        any = n > 4 && strcmp(f->d_name + n - 4, ".wav") == 0;
    }
    closedir(d);
    if (!any) {
        char path[160];
        snprintf(path, sizeof(path), "%s/" REC_LEVELS_FILE, day_dir);
        unlink(path);
        snprintf(path, sizeof(path), "%s/" REC_SPEECH_FILE, day_dir);
        unlink(path);
        rmdir(day_dir);                                       // fails harmlessly if anything else is there
    }
}

void recorder_oldest(char *out, size_t len)
{
    out[0] = 0;
    find_oldest(out, len);
}

// Removes the oldest unprotected recordings, but only while a fresh reading from the
// card says there is not room for two more. Nothing is ever removed on a guess: not on
// a reading that failed, and not because space could not be reserved in one piece.
static void make_room(void)
{
    // Keep room for the new file plus one more, so preallocation always finds contiguous space.
    const uint64_t need = 2ULL * (WAV_HEADER + FILE_DATA_BYTES) + 64ULL * 1024 * 1024;
    for (int guard = 0; guard < 500; guard++) {
        uint64_t total = 0, free_bytes = 0;
        int64_t t0 = esp_timer_get_time();
        // Never delete on a doubtful reading: a card that cannot say how full it is
        // must not be treated as full.
        if (TEST_FAILS(s_fail_info) || esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free_bytes) != ESP_OK ||
            total == 0 || free_bytes > total) {
            storage_failed("card did not report its free space; nothing deleted");
            return;
        }
        s_st.card_total_mb = total >> 20;
        s_st.card_free_mb = free_bytes >> 20;
        bool over_limit = false;
#if CONFIG_SHED_TEST_MAX_FILES > 0
        over_limit = count_recordings() >= CONFIG_SHED_TEST_MAX_FILES;
#endif
        if (free_bytes >= need && !over_limit) {
            return;                                           // the usual case: nothing to look for
        }
        char oldest[128];
        int64_t t1 = esp_timer_get_time();
        if (find_oldest(oldest, sizeof(oldest)) < 0) {
            storage_failed("could not list the recordings; nothing deleted");
            return;
        }
        int64_t t2 = esp_timer_get_time();
        if (!oldest[0]) {
            storage_failed("the card is full of protected recordings; nothing can be deleted to make room");
            return;
        }
        if (TEST_FAILS(s_fail_unlink) || unlink(oldest) != 0) {
            storage_failed("could not delete the oldest recording");
            return;                                           // do not move on to newer files
        }
        s_st.files_deleted++;
        ESP_LOGW(TAG, "retention: deleted %s (free space %d ms, find oldest %d ms, delete %d ms)", oldest,
                 (int)((t1 - t0) / 1000), (int)((t2 - t1) / 1000), (int)((esp_timer_get_time() - t2) / 1000));
        *strrchr(oldest, '/') = 0;
        recorder_tidy_day(oldest);
    }
}

// ---- tasks ------------------------------------------------------------------

// 16-bit sample magnitude -> one byte: 1 is full scale, each step is half a dB quieter.
static uint8_t level_code(double magnitude)
{
    if (magnitude < 1) {
        return 255;
    }
    int code = 1 + (int)lround(-40.0 * log10(magnitude / 32768.0));
    return code < 1 ? 1 : code > 255 ? 255 : code;
}

static void capture_task(void *arg)
{
    static int16_t block[CAPTURE_FRAMES * AUDIO_CHANNELS];
    int32_t sec_peak = 0, sec_frames = 0;
    int fault_blocks = 0, fault_kind = 0, fault_seconds = 0;
    uint64_t sec_squares = 0;
    s_capture_start_us = esp_timer_get_time();
    while (true) {
        if (audio_src_read(block, CAPTURE_FRAMES) != ESP_OK) {
            vTaskDelay(pdMS_TO_TICKS(10));
            continue;
        }
        // Sound level for the meters, one per channel: the peak falls back slowly,
        // the average is smoothed over about a second.
        for (int ch = 0; ch < AUDIO_CHANNELS; ch++) {
            int32_t peak = 0;
            uint64_t sum = 0;
            for (int i = ch; i < CAPTURE_FRAMES * AUDIO_CHANNELS; i += AUDIO_CHANNELS) {
                int32_t a = block[i] < 0 ? -block[i] : block[i];
                if (a > peak) {
                    peak = a;
                }
                sum += (uint64_t)(a * a);
            }
            s_mean_square[ch] = s_mean_square[ch] * 0.95f + (float)(sum / CAPTURE_FRAMES) * 0.05f;
            int32_t held = s_st.level_peak[ch] * 97 / 100;
            s_st.level_peak[ch] = peak > held ? (peak > 32767 ? 32767 : peak) : held;
            s_st.level_rms[ch] = (int16_t)sqrtf(s_mean_square[ch]);
        }
        // Once a second, with the two external mics: is one silent or far quieter than the other?
        if (++fault_blocks >= AUDIO_RATE_HZ / CAPTURE_FRAMES) {
            fault_blocks = 0;
            float l = s_mean_square[0], r = s_mean_square[1];
            int bad = !audio_src_external() ? 0
                      : (l < 1 && r < 1) ? 3                  // below one step of the scale: no signal at all
                      : (l < 1 || l * 31.6f < r) ? 1          // 15 dB quieter than the other
                      : (r < 1 || r * 31.6f < l) ? 2 : 0;
            if (bad && bad == fault_kind) {
                if (++fault_seconds >= 30) {
                    s_st.mic_fault = bad;                     // sustained: not just a sound close to one mic
                }
            } else {
                fault_kind = bad;
                fault_seconds = 0;
                if (!bad) {
                    s_st.mic_fault = 0;
                }
            }
        }
        if (s_paused) {
            // Paused: the microphones are still read (so the meters work and nothing
            // backs up), but no audio is kept, saved or sent to live listeners.
            sec_peak = sec_frames = 0;
            sec_squares = 0;
            continue;
        }
        // Loudness for the day's timeline: loudest sample and average over each second.
        for (int i = 0; i < CAPTURE_FRAMES * AUDIO_CHANNELS; i++) {
            int32_t a = block[i] < 0 ? -block[i] : block[i];
            if (a > sec_peak) {
                sec_peak = a;
            }
            sec_squares += (uint64_t)(a * a);
        }
        sec_frames += CAPTURE_FRAMES;
        if (sec_frames >= AUDIO_RATE_HZ) {
            unsigned head = s_level_head;
            if ((head + 1) % LEVEL_QUEUE != s_level_tail) {
                s_levels[head] = (level_t){
                    .end_us = esp_timer_get_time(),
                    .peak = level_code(sec_peak),
                    .average = level_code(sqrt((double)sec_squares / (sec_frames * AUDIO_CHANNELS))),
                };
                s_level_head = (head + 1) % LEVEL_QUEUE;
            }
            sec_peak = sec_frames = 0;
            sec_squares = 0;
        }
        StreamBufferHandle_t sink = s_live_sink, speech = s_speech_sink;
        if (sink || speech) {
            static int16_t mono[CAPTURE_FRAMES];
            for (int i = 0; i < CAPTURE_FRAMES; i++) {
                mono[i] = block[i * AUDIO_CHANNELS];
            }
            // Live listeners get both microphones (the live task drops one for those who
            // asked for mono). Whole blocks or nothing, so the channels never slip.
            if (sink && xStreamBufferSpacesAvailable(sink) >= CAPTURE_FRAMES * AUDIO_CHANNELS * sizeof(int16_t)) {
                xStreamBufferSend(sink, block, CAPTURE_FRAMES * AUDIO_CHANNELS * sizeof(int16_t), 0);
            }
            if (speech && xStreamBufferSpacesAvailable(speech) >= sizeof(mono)) {
                xStreamBufferSend(speech, mono, sizeof(mono), 0);   // whole blocks or nothing; never waits
            } else if (speech) {
                s_speech_missed += CAPTURE_FRAMES;                  // the marker is behind: it misses this, the recording does not
            }
        }
        if (!ring_put((const uint8_t *)block, sizeof(block))) {
            s_st.overrun_frames += CAPTURE_FRAMES;            // writer fell 43 s behind: audio lost
            event_note("audio lost: the card could not keep up");
        }
        s_frames_captured += CAPTURE_FRAMES;
        size_t used = ring_used();
        if (used > s_st.ring_high_water) {
            s_st.ring_high_water = used;
        }
    }
}

static int open_next_file(char *path, size_t len, int64_t *start_us, bool *unsynced_name)
{
    int64_t t0 = esp_timer_get_time();
    // Reserving an unbroken stretch for the whole recording keeps it in one piece, but
    // when the free space is in pieces the search fails, and takes about 7 seconds to
    // do so. That state lasts for days (recordings written in pieces leave pieces behind
    // when they are removed), so after a failure the search is left alone for a while
    // and recordings are written as ordinary growing files in the meantime. Nothing is
    // deleted to help the search: a refusal can mean other things than "no unbroken
    // space", and recordings go only when the card is measurably short of room.
    static int64_t no_search_until;
    bool search = t0 >= no_search_until;
    make_room();
    int64_t t1 = esp_timer_get_time();
    // The next sample to be written was captured this long ago: whatever is still
    // waiting in the buffer. Working back from now, rather than counting samples
    // from start-up, keeps names right even if audio was ever lost.
    *start_us = esp_timer_get_time() - (int64_t)(ring_used() / AUDIO_BYTES_PER_FRAME) * 1000000 / AUDIO_RATE_HZ;
    time_t began = wall_time_of(*start_us);
    bool dated = clock_is_synced();
    // The file is made here and only here, and only if no file of that name exists: the
    // card itself refuses otherwise (O_EXCL), so an existing recording cannot be opened,
    // overwritten or later tidied away, whatever a look at the card beforehand said.
    // A name already taken moves on to the next; any other refusal ends this attempt
    // with nothing touched, to be tried again shortly.
    int made = -1;
    for (int n = 0; n <= MAX_SAME_SECOND && made < 0; n++) {
        if (dated) {
            dated_name(began, n, path, len);
        } else {
            mkdir(UNSYNCED_DIR, 0775);
            snprintf(path, len, UNSYNCED_DIR "/b%04u_%04u.wav", (unsigned)s_boot_count, (unsigned)++s_file_seq);
        }
        made = open(path, O_WRONLY | O_CREAT | O_EXCL, 0664);
        if (made < 0 && errno != EEXIST) {
            break;
        }
    }
    if (made < 0) {
        storage_failed("could not create a new recording");
        return -1;
    }
    close(made);
    bool reserved = true;
    if (search) {
        errno = 0;
        reserved = esp_vfs_fat_create_contiguous_file(SD_MOUNT_POINT, path, WAV_HEADER + FILE_DATA_BYTES, true) == ESP_OK;
        if (!reserved) {
            int why = errno;                                  // EACCES is the usual one: no unbroken stretch that long
            ESP_LOGW(TAG, "space not reserved (errno %d), using growing files for the next %d hours", why, NO_SEARCH_HOURS);
            if (no_search_until == 0) {
                if (why == EACCES) {
                    event_note("no unbroken space on the card: recordings are being written in pieces");
                } else {
                    event_notef("could not reserve space on the card (error %d): recordings are being written in pieces", why);
                }
            }
            no_search_until = esp_timer_get_time() + NO_SEARCH_HOURS * 3600LL * 1000000;
        } else if (no_search_until != 0) {
            event_note("unbroken space on the card again: recordings are whole once more");
            no_search_until = 0;
        }
    }
    int64_t t2 = esp_timer_get_time();
    int fd = open(path, O_WRONLY);                            // no O_CREAT: it must be the file made above
    if (fd < 0) {
        storage_failed("a new recording could not be opened for writing");
        // Ours, and holding no audio. If it cannot be removed now it is noted, so that it
        // does not stay behind as a full-length recording of nothing.
        if (unlink(path) != 0 && errno != ENOENT) {
            repair_remember(path, 0);
        }
        return -1;
    }
    repair_listed();
    uint8_t h[WAV_HEADER];
    wav_header(h, FILE_DATA_BYTES);
    if (write(fd, h, sizeof(h)) != sizeof(h) || !journal_write(true, path, 0, dated ? wall_time_of(*start_us) : 0)) {
        storage_failed("could not start a new recording");
        close(fd);
        if (unlink(path) != 0 && errno != ENOENT) {           // made by this attempt, so it is ours to remove
            repair_remember(path, 0);
        }
        return -1;
    }
    strlcpy(s_st.current_file, path, sizeof(s_st.current_file));
    s_st.current_bytes = 0;
    s_st.files_started++;
    ESP_LOGI(TAG, "recording to %s", path);
    int change_ms = (esp_timer_get_time() - t0) / 1000;
    s_st.max_change_ms = change_ms > s_st.max_change_ms ? change_ms : s_st.max_change_ms;
    if (change_ms >= SLOW_CHANGE_MS) {
        event_notef("slow change to a new recording: %.1f s (making room %.1f, finding space %.1f)%s", change_ms / 1000.0,
                    (t1 - t0) / 1e6, (t2 - t1) / 1e6, search && !reserved ? ", none found" : "");
    }
    ESP_LOGW(TAG, "RESULT file change took %d ms: making room %d, reserving space %d, opening %d; %u KB waiting in the buffer",
             (int)((esp_timer_get_time() - t0) / 1000), (int)((t1 - t0) / 1000), (int)((t2 - t1) / 1000),
             (int)((esp_timer_get_time() - t2) / 1000), (unsigned)(ring_used() / 1024));
    *unsynced_name = !dated;                                  // needs a proper name once the time is known
    return fd;
}

// Write all of buf, coping with short writes and retrying a failed write a few
// times. Returns how many bytes really went to the card.
static uint32_t write_fully(int fd, const uint8_t *buf, uint32_t len)
{
    uint32_t done = 0;
    for (int failures = 0; done < len && failures < 3;) {
        ssize_t w = TEST_FAILS(s_fail_write) ? -1 : write(fd, buf + done, len - done);
        if (w > 0) {
            done += w;
        } else {
            failures++;
            ESP_LOGW(TAG, "write returned %d (errno %d), attempt %d of 3", (int)w, errno, failures);
            vTaskDelay(pdMS_TO_TICKS(100));
        }
    }
    return done;
}

// ---- loudness file -------------------------------------------------------------

static int s_levels_fd = -1;
static char s_levels_day[16];

// Save queued loudness values into the file for the day each second belongs to.
static void save_levels(void)
{
    while (s_level_tail != s_level_head) {
        level_t lv = s_levels[s_level_tail];
        s_level_tail = (s_level_tail + 1) % LEVEL_QUEUE;
        if (!clock_is_synced()) {
            continue;                                         // time of day unknown: nothing to file it under
        }
        time_t t = wall_time_of(lv.end_us) - 1;               // the second that just ended
        struct tm tm;
        localtime_r(&t, &tm);
        char day[16];
        strftime(day, sizeof(day), "%Y-%m-%d", &tm);
        if (strcmp(day, s_levels_day) != 0) {
            if (s_levels_fd >= 0) {
                close(s_levels_fd);
            }
            char path[96];
            snprintf(path, sizeof(path), REC_DIR "/%s", day);
            mkdir(path, 0775);
            snprintf(path, sizeof(path), REC_DIR "/%s/" REC_LEVELS_FILE, day);
            struct stat st;
            bool fresh = stat(path, &st) != 0 || st.st_size != REC_LEVELS_BYTES;
            s_levels_fd = open(path, O_RDWR | O_CREAT, 0664);
            if (s_levels_fd >= 0 && fresh) {
                // A whole day of "nothing recorded", so any second can be filled in later.
                static const uint8_t zeros[4096];
                for (int left = REC_LEVELS_BYTES; left > 0; left -= sizeof(zeros)) {
                    write(s_levels_fd, zeros, left < (int)sizeof(zeros) ? left : (int)sizeof(zeros));
                }
            }
            strlcpy(s_levels_day, day, sizeof(s_levels_day));
        }
        if (s_levels_fd >= 0) {
            uint8_t pair[2] = { lv.peak, lv.average };
            lseek(s_levels_fd, (tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec) * 2, SEEK_SET);
            write(s_levels_fd, pair, sizeof(pair));
        }
    }
}

// ---- pause ---------------------------------------------------------------------

static void pause_store(void)
{
    nvs_handle_t nvs;
    if (nvs_open("recorder", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "pause", s_pause_mode);
        nvs_set_i64(nvs, "pause_end", s_pause_end);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
}

// Work out whether recording should be paused right now, ending a timed pause when it is over.
static void pause_update(void)
{
    bool paused = s_pause_mode == PAUSE_UNTIL_RESUMED;
    if (s_pause_mode == PAUSE_TIMED) {
        // After a power cut the time is unknown for a few seconds: stay paused until it is known.
        paused = !clock_is_synced() || time(NULL) < s_pause_end;
        if (!paused) {
            s_pause_mode = PAUSE_OFF;
            pause_store();
            ESP_LOGW(TAG, "RESULT pause ended, recording again");
            event_note("pause ended, recording again");
        }
    }
    uint8_t reason = paused ? 1 : 0;
    if (!paused && s_sched_on && clock_is_synced()) {
        time_t now = time(NULL);
        struct tm tm;
        localtime_r(&now, &tm);
        int minute = tm.tm_hour * 60 + tm.tm_min, a = s_sched_start, b = s_sched_end;
        bool inside = a < b ? (minute >= a && minute < b) : (minute >= a || minute < b);
        if (!inside) {
            paused = true;
            reason = 2;
        }
    }
    s_paused = paused;
    s_st.pause_reason = reason;
    s_st.paused = paused;
    s_st.pause_end = s_pause_mode == PAUSE_TIMED ? s_pause_end : 0;
}

esp_err_t recorder_set_schedule(bool on, int start_min, int end_min)
{
    if (start_min < 0 || start_min >= 1440 || end_min < 0 || end_min >= 1440 || start_min == end_min) {
        return ESP_ERR_INVALID_ARG;
    }
    s_sched_start = start_min;
    s_sched_end = end_min;
    s_sched_on = on;
    nvs_handle_t nvs;
    if (nvs_open("recorder", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_u8(nvs, "sched_on", on);
        nvs_set_u16(nvs, "sched_start", start_min);
        nvs_set_u16(nvs, "sched_end", end_min);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    ESP_LOGW(TAG, "RESULT recording hours %s (%02d:%02d to %02d:%02d)", on ? "on" : "off", start_min / 60, start_min % 60,
             end_min / 60, end_min % 60);
    event_notef("recording hours %s (%02d:%02d to %02d:%02d)", on ? "on" : "off", start_min / 60, start_min % 60,
             end_min / 60, end_min % 60);
    return ESP_OK;
}

void recorder_get_schedule(bool *on, int *start_min, int *end_min)
{
    *on = s_sched_on;
    *start_min = s_sched_start;
    *end_min = s_sched_end;
}

esp_err_t recorder_pause(int minutes)
{
    if (minutes > 0 && !clock_is_synced()) {
        return ESP_ERR_INVALID_STATE;
    }
    s_pause_end = minutes > 0 ? time(NULL) + (int64_t)minutes * 60 : 0;
    s_pause_mode = minutes > 0 ? PAUSE_TIMED : minutes < 0 ? PAUSE_UNTIL_RESUMED : PAUSE_OFF;
    pause_store();
    ESP_LOGW(TAG, "RESULT %s", minutes > 0 ? "recording paused for a set time" : minutes < 0 ? "recording paused until resumed"
                                                                                   : "recording resumed");
    event_note(minutes > 0 ? "recording paused for a set time" : minutes < 0 ? "recording paused until resumed"
                                                                                   : "recording resumed");
    return ESP_OK;
}

static void writer_task(void *arg)
{
    uint8_t *buf = s_write_buf;                               // made in recorder_start, which does not start without it
    char path[96] = "";
    int fd = -1;
    bool unsynced_name = false;
    int64_t file_start_us = 0, last_sync = 0;
    uint32_t in_file = 0;

    while (true) {
        rename_pending();
        pause_update();
        save_levels();

        uint32_t want = WRITE_CHUNK;
        if (fd >= 0 && FILE_DATA_BYTES - in_file < want) {
            want = FILE_DATA_BYTES - in_file;                 // last write of the file: exact sample count
        }
        if (s_paused && ring_used() < want) {
            // Pausing: write out what is left, then close the file where it stands.
            want = ring_used() - ring_used() % AUDIO_BYTES_PER_FRAME;
            if (want == 0) {
                if (fd >= 0) {
                    fsync(fd);
                    close(fd);
                    fd = -1;
                    close_early(path, in_file, clock_is_synced() ? wall_time_of(file_start_us) : 0);
                    if (unsynced_name && in_file >= AUDIO_BYTES_PER_FRAME && s_n_pending < MAX_PENDING) {
                        strlcpy(s_pending[s_n_pending].path, path, sizeof(s_pending[0].path));
                        s_pending[s_n_pending].wall_s = 0;
                        s_pending[s_n_pending++].start_us = file_start_us;
                    }
                    s_st.current_file[0] = 0;
                    if (s_levels_fd >= 0) {
                        fsync(s_levels_fd);
                    }
                }
                vTaskDelay(pdMS_TO_TICKS(100));
                continue;
            }
        }
        if (ring_used() < want) {
            vTaskDelay(pdMS_TO_TICKS(20));
            continue;
        }
        if (fd < 0) {
            fd = open_next_file(path, sizeof(path), &file_start_us, &unsynced_name);
            if (fd < 0) {
                vTaskDelay(pdMS_TO_TICKS(2000));
                continue;
            }
            in_file = 0;
            last_sync = esp_timer_get_time();
            continue;
        }

        ring_get(buf, want);
        int64_t a = esp_timer_get_time();
        uint32_t done = write_fully(fd, buf, want);
        int64_t ms = (esp_timer_get_time() - a) / 1000;
        if (ms > s_st.max_write_ms) {
            s_st.max_write_ms = ms;
        }
        if (ms >= SLOW_WRITE_MS) {
            // Worth knowing when: the card's own pauses, or something else using it.
            event_notef("slow card write: %.1f s (%u s of audio waiting)", ms / 1000.0,
                        (unsigned)(ring_used() / (AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME)));
        }
        // Only audio that really reached the card is counted.
        in_file += done;
        s_frames_written += done / AUDIO_BYTES_PER_FRAME;
        s_st.current_bytes = in_file;
        s_st.total_bytes += done;

        if (done != want) {
            // The card refused the write even after retries. Close this file at the
            // last good sample, count the audio that could not be saved, and start
            // a fresh file once the card answers again.
            storage_failed("card write failed");
            s_st.unsaved_frames += (want - done) / AUDIO_BYTES_PER_FRAME;
            close(fd);
            fd = -1;
            close_early(path, in_file, clock_is_synced() ? wall_time_of(file_start_us) : 0);
            if (unsynced_name && in_file >= AUDIO_BYTES_PER_FRAME && s_n_pending < MAX_PENDING) {
                strlcpy(s_pending[s_n_pending].path, path, sizeof(s_pending[0].path));
                s_pending[s_n_pending].wall_s = 0;
                s_pending[s_n_pending++].start_us = file_start_us;
            }
            s_st.current_file[0] = 0;
            vTaskDelay(pdMS_TO_TICKS(2000));
            continue;
        }

        bool full = in_file >= FILE_DATA_BYTES;
        if (full || a - last_sync >= SYNC_US) {
            // The journal may only claim audio that is safely on the card.
            if (TEST_FAILS(s_fail_sync) || fsync(fd) != 0) {
                storage_failed("could not save recording to card");
            } else if (!journal_write(!full, path, in_file, clock_is_synced() ? wall_time_of(file_start_us) : 0)) {
                storage_failed("could not save the recovery journal");
            } else {
                s_st.storage_fault = false;                   // the card is working
                s_st.last_sync_us = esp_timer_get_time();
            }
            if (s_levels_fd >= 0) {
                fsync(s_levels_fd);
            }
            last_sync = esp_timer_get_time();
        }
        if (full) {
            close(fd);
            fd = -1;
            s_st.files_completed++;
            if (unsynced_name && s_n_pending < MAX_PENDING) {
                strlcpy(s_pending[s_n_pending].path, path, sizeof(s_pending[0].path));
                s_pending[s_n_pending].wall_s = 0;
                s_pending[s_n_pending++].start_us = file_start_us;
            }
            s_st.current_file[0] = 0;
        }
    }
}

// ---- public -----------------------------------------------------------------

void recorder_set_live_sink(StreamBufferHandle_t sink) { s_live_sink = sink; }
void recorder_set_speech_sink(StreamBufferHandle_t sink) { s_speech_sink = sink; }
uint32_t recorder_speech_missed_ms(void) { return s_speech_missed / (AUDIO_RATE_HZ / 1000); }

void recorder_wav_header(uint8_t *header, uint32_t data_bytes) { wav_header(header, data_bytes); }

esp_err_t recorder_start(void)
{
    if (!s_pending) {
        s_pending = heap_caps_calloc_prefer(MAX_PENDING, sizeof(pending_t), 2, MALLOC_CAP_SPIRAM, MALLOC_CAP_INTERNAL);
        if (!s_pending) {
            return ESP_ERR_NO_MEM;
        }
    }
    nvs_handle_t nvs;
    if (nvs_open("recorder", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_get_u32(nvs, "boots", &s_boot_count);
        nvs_set_u32(nvs, "boots", ++s_boot_count);
        uint8_t mode = PAUSE_OFF;
        int64_t end = 0;
        nvs_get_u8(nvs, "pause", &mode);
        nvs_get_i64(nvs, "pause_end", &end);
        s_pause_mode = mode;
        s_pause_end = end;
        uint8_t sched_on = 0;
        uint16_t sched_start = s_sched_start, sched_end = s_sched_end;
        nvs_get_u8(nvs, "sched_on", &sched_on);
        nvs_get_u16(nvs, "sched_start", &sched_start);
        nvs_get_u16(nvs, "sched_end", &sched_end);
        s_sched_on = sched_on;
        s_sched_start = sched_start;
        s_sched_end = sched_end;
        s_paused = s_st.paused = mode != PAUSE_OFF;           // settled properly once the writer task runs
        nvs_commit(nvs);
        nvs_close(nvs);
    }

    mkdir(REC_DIR, 0775);
    s_journal_fd = open(JOURNAL_PATH, O_RDWR | O_CREAT, 0664);
    if (s_journal_fd < 0) {
        ESP_LOGE(TAG, "cannot open journal: errno %d", errno);
        return ESP_FAIL;
    }
    s_repairs_waiting = 1;                                    // look once: the list survives restarts
    repair_listed();
    recover();

    // Everything the two tasks need is made, and checked, before either is started:
    // a recorder that reports itself running must be able to record.
    if (!s_ring) {
        s_ring = heap_caps_malloc(RING_BYTES, MALLOC_CAP_SPIRAM);
    }
    if (!s_write_buf) {
        s_write_buf = heap_caps_aligned_alloc(64, WRITE_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    }
    if (!s_write_buf) {
        // The card can be written from the external memory too (measured: about 3 ms slower
        // for each 64 KB), so a shortage of internal memory need not stop the recording.
        // 64 is that memory's cache line, which the card driver insists on.
        s_write_buf = heap_caps_aligned_alloc(64, WRITE_CHUNK, MALLOC_CAP_SPIRAM);
        if (s_write_buf) {
            event_note("short of internal memory: the card is being written from the external memory");
        }
    }
    if (!s_ring || !s_write_buf) {
        ESP_LOGE(TAG, "RESULT not enough memory to record (buffer %s, card-write buffer %s)", s_ring ? "ok" : "missing", s_write_buf ? "ok" : "missing");
        event_note("recording could not start: not enough memory");
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = audio_src_start();
    if (err != ESP_OK) {
        return err;
    }
    ESP_LOGI(TAG, "boot %u, source: %s, %d s files", (unsigned)s_boot_count, audio_src_name(), CONFIG_SHED_FILE_SECONDS);
    TaskHandle_t writer = NULL;
    if (xTaskCreatePinnedToCore(writer_task, "rec_write", 8192, NULL, 10, &writer, 1) != pdPASS) {
        ESP_LOGE(TAG, "RESULT the card-writing task could not be created");
        event_note("recording could not start: not enough memory for its tasks");
        return ESP_ERR_NO_MEM;
    }
    if (xTaskCreatePinnedToCore(capture_task, "rec_capture", 4096, NULL, 20, NULL, 1) != pdPASS) {
        vTaskDelete(writer);                                  // nothing has been captured, so it has written nothing
        ESP_LOGE(TAG, "RESULT the capture task could not be created");
        event_note("recording could not start: not enough memory for its tasks");
        return ESP_ERR_NO_MEM;
    }
    s_st.running = true;
    return ESP_OK;
}

void recorder_get_status(recorder_status_t *out)
{
    *out = s_st;
    out->ring_used = s_ring ? ring_used() : 0;
    out->ring_size = RING_BYTES;
    out->seconds_captured = s_frames_captured / AUDIO_RATE_HZ;
}
