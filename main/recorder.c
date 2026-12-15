// Continuous recorder.
//
//   capture task -> 4 MB ring in PSRAM -> writer task -> preallocated WAV files
//
// Files are fixed length (CONFIG_SHED_FILE_SECONDS) and rotate on an exact sample
// count, so consecutive files join without a gap. Each file is created at its full
// size with a complete header; a small journal records how much real audio it
// holds so an interrupted file can be cut to length on the next boot.
#include "recorder.h"
#include "audio_src.h"
#include "board.h"
#include "clock.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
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
#define RING_BYTES     (4 * 1024 * 1024)      // about 20 s of audio
#define WRITE_CHUNK    (64 * 1024)            // one FAT cluster
#define CAPTURE_FRAMES 960                    // 20 ms
#define SYNC_US        (5 * 1000 * 1000)
#define FILE_DATA_BYTES ((uint32_t)CONFIG_SHED_FILE_SECONDS * AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME)
#define MAX_PENDING    32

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
} pending_t;

static recorder_status_t s_st;
static int64_t s_capture_start_us;
static volatile uint64_t s_frames_captured;  // includes dropped frames, so it tracks real time
static uint64_t s_frames_written;
static uint32_t s_boot_count, s_file_seq;
static pending_t s_pending[MAX_PENDING];
static int s_n_pending;
static float s_mean_square[AUDIO_CHANNELS];
static volatile StreamBufferHandle_t s_live_sink;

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

static void journal_write(bool open, const char *path, uint32_t data_bytes, int64_t start_wall_s)
{
    if (s_journal_fd < 0) {
        return;
    }
    uint8_t slot[JOURNAL_SLOT] = { 0 };
    journal_t j = { .magic = JOURNAL_MAGIC, .seq = ++s_journal_seq, .open = open, .data_bytes = data_bytes,
                  .start_wall_s = start_wall_s };
    strlcpy(j.path, path, sizeof(j.path));
    j.crc = journal_crc(&j);
    memcpy(slot, &j, sizeof(j));
    // Two alternating slots, so a write cut short by power loss leaves the other intact.
    lseek(s_journal_fd, (s_journal_seq % 2) * JOURNAL_SLOT, SEEK_SET);
    write(s_journal_fd, slot, sizeof(slot));
    fsync(s_journal_fd);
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
static void finalize_partial(const char *path, uint32_t data_bytes)
{
    data_bytes -= data_bytes % AUDIO_BYTES_PER_FRAME;
    if (data_bytes == 0) {
        unlink(path);
        ESP_LOGW(TAG, "removed empty file %s", path);
        return;
    }
    if (truncate(path, WAV_HEADER + data_bytes) != 0) {
        ESP_LOGE(TAG, "truncate %s failed: errno %d", path, errno);
        return;
    }
    int fd = open(path, O_WRONLY);
    if (fd >= 0) {
        uint8_t h[WAV_HEADER];
        wav_header(h, data_bytes);
        write(fd, h, sizeof(h));
        fsync(fd);
        close(fd);
    }
    ESP_LOGW(TAG, "RESULT repaired %s: kept %.1f s of audio", path,
             (double)data_bytes / (AUDIO_RATE_HZ * AUDIO_BYTES_PER_FRAME));
}

// ---- naming -----------------------------------------------------------------

// Wall-clock second at which a sample captured at monotonic time start_us was taken.
static time_t wall_time_of(int64_t start_us)
{
    struct timeval now;
    gettimeofday(&now, NULL);
    return ((int64_t)now.tv_sec * 1000000 + now.tv_usec - (esp_timer_get_time() - start_us)) / 1000000;
}

static bool dated_path(time_t t, char *out, size_t len)
{
    struct tm tm;
    localtime_r(&t, &tm);
    char day[16], stamp[32];
    strftime(day, sizeof(day), "%Y-%m-%d", &tm);
    strftime(stamp, sizeof(stamp), "%Y%m%dT%H%M%S%z", &tm);   // offset in the name: unique across DST changes
    snprintf(out, len, REC_DIR "/%s", day);
    mkdir(out, 0775);
    snprintf(out, len, REC_DIR "/%s/%s.wav", day, stamp);
    struct stat st;
    return stat(out, &st) != 0;                               // never overwrite an existing recording
}

// Give files recorded before the clock was known their proper names.
static void rename_pending(void)
{
    if (!clock_is_synced()) {
        return;
    }
    for (int i = 0; i < s_n_pending; i++) {
        char to[96];
        if (dated_path(wall_time_of(s_pending[i].start_us), to, sizeof(to)) && rename(s_pending[i].path, to) == 0) {
            ESP_LOGI(TAG, "renamed %s -> %s", s_pending[i].path, to);
        } else {
            ESP_LOGW(TAG, "left %s in place", s_pending[i].path);
        }
    }
    s_n_pending = 0;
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
    struct stat st;
    if (stat(j.path, &st) == 0) {
        finalize_partial(j.path, j.data_bytes);
        char to[96] = "";
        bool unsynced = strncmp(j.path, UNSYNCED_DIR, strlen(UNSYNCED_DIR)) == 0;
        if (stat(j.path, &st) == 0 && unsynced) {
            if (j.start_wall_s && dated_path(j.start_wall_s, to, sizeof(to)) && rename(j.path, to) == 0) {
                ESP_LOGI(TAG, "renamed %s -> %s", j.path, to);
            } else {
                ESP_LOGW(TAG, "could not date %s (start %lld, target '%s', errno %d)",
                         j.path, (long long)j.start_wall_s, to, errno);
            }
        }
    }
    journal_write(false, j.path, j.data_bytes, j.start_wall_s);
}

// ---- retention --------------------------------------------------------------

static bool is_protected(const char *wav_path)
{
    char keep[112];
    struct stat st;
    snprintf(keep, sizeof(keep), "%s.keep", wav_path);
    return stat(keep, &st) == 0;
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

// Oldest deletable recording, and the number of recordings on the card.
// Day folders sort by date. "unsynced" holds files from boots that never learned
// the time; their age is unknown, so they are treated as oldest.
static int find_oldest(char *out, size_t len)
{
    char best_dir[32] = "", best_rank[32] = "", best_file[64] = "";
    bool have_best = false;
    int count = 0;
    DIR *root = opendir(REC_DIR);
    if (!root) {
        return 0;
    }
    struct dirent *d;
    while ((d = readdir(root)) != NULL) {
        if (d->d_type != DT_DIR) {
            continue;
        }
        char dir[300];
        snprintf(dir, sizeof(dir), REC_DIR "/%s", d->d_name);
        bool unsynced = strcmp(d->d_name, "unsynced") == 0;
        const char *rank = unsynced ? "" : d->d_name;        // "" sorts before any date
        DIR *sub = opendir(dir);
        if (!sub) {
            continue;
        }
        struct dirent *f;
        while ((f = readdir(sub)) != NULL) {
            size_t n = strlen(f->d_name);
            if (n < 5 || strcmp(f->d_name + n - 4, ".wav") != 0) {
                continue;
            }
            count++;
            char path[600];
            snprintf(path, sizeof(path), "%s/%s", dir, f->d_name);
            if (strcmp(path, s_st.current_file) == 0 || is_pending(path) || is_protected(path)) {
                continue;
            }
            int c = have_best ? strcmp(rank, best_rank) : -1;
            if (c < 0 || (c == 0 && strcmp(f->d_name, best_file) < 0)) {
                have_best = true;
                strlcpy(best_rank, rank, sizeof(best_rank));
                strlcpy(best_dir, d->d_name, sizeof(best_dir));
                strlcpy(best_file, f->d_name, sizeof(best_file));
            }
        }
        closedir(sub);
    }
    closedir(root);
    if (have_best) {
        snprintf(out, len, REC_DIR "/%s/%s", best_dir, best_file);
    } else {
        out[0] = 0;
    }
    return count;
}

static void make_room(void)
{
    // Keep room for the new file plus one more, so preallocation always finds contiguous space.
    const uint64_t need = 2ULL * (WAV_HEADER + FILE_DATA_BYTES) + 64ULL * 1024 * 1024;
    for (int guard = 0; guard < 500; guard++) {
        uint64_t total = 0, free_bytes = 0;
        esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free_bytes);
        s_st.card_total_mb = total >> 20;
        s_st.card_free_mb = free_bytes >> 20;
        char oldest[128];
        int count = find_oldest(oldest, sizeof(oldest));
        bool over_limit = CONFIG_SHED_TEST_MAX_FILES > 0 && count >= CONFIG_SHED_TEST_MAX_FILES;
        if (free_bytes >= need && !over_limit) {
            return;
        }
        if (!oldest[0]) {
            ESP_LOGE(TAG, "card is full and nothing can be deleted");
            return;
        }
        unlink(oldest);
        s_st.files_deleted++;
        ESP_LOGW(TAG, "retention: deleted %s", oldest);
        *strrchr(oldest, '/') = 0;
        rmdir(oldest);                                        // only succeeds once the day folder is empty
    }
}

// ---- tasks ------------------------------------------------------------------

static void capture_task(void *arg)
{
    static int16_t block[CAPTURE_FRAMES * AUDIO_CHANNELS];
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
        StreamBufferHandle_t sink = s_live_sink;
        if (sink) {
            static int16_t mono[CAPTURE_FRAMES];
            for (int i = 0; i < CAPTURE_FRAMES; i++) {
                mono[i] = block[i * AUDIO_CHANNELS];
            }
            xStreamBufferSend(sink, mono, sizeof(mono), 0);
        }
        if (!ring_put((const uint8_t *)block, sizeof(block))) {
            s_st.overrun_frames += CAPTURE_FRAMES;            // writer fell 20 s behind: audio lost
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
    make_room();
    *start_us = s_capture_start_us + (int64_t)(s_frames_written * 1000000 / AUDIO_RATE_HZ);
    bool dated = clock_is_synced() && dated_path(wall_time_of(*start_us), path, len);
    if (!dated) {
        mkdir(UNSYNCED_DIR, 0775);
        snprintf(path, len, UNSYNCED_DIR "/b%04u_%04u.wav", (unsigned)s_boot_count, (unsigned)++s_file_seq);
    }
    esp_err_t err = esp_vfs_fat_create_contiguous_file(SD_MOUNT_POINT, path, WAV_HEADER + FILE_DATA_BYTES, true);
    if (err != ESP_OK) {
        // No contiguous run available: fall back to an ordinary growing file.
        ESP_LOGW(TAG, "preallocation failed (%s), using a growing file", esp_err_to_name(err));
    }
    int fd = open(path, O_WRONLY | O_CREAT, 0664);
    if (fd < 0) {
        ESP_LOGE(TAG, "cannot open %s: errno %d", path, errno);
        return -1;
    }
    uint8_t h[WAV_HEADER];
    wav_header(h, FILE_DATA_BYTES);
    write(fd, h, sizeof(h));
    journal_write(true, path, 0, dated ? wall_time_of(*start_us) : 0);
    strlcpy(s_st.current_file, path, sizeof(s_st.current_file));
    s_st.current_bytes = 0;
    s_st.files_started++;
    ESP_LOGI(TAG, "recording to %s", path);
    *unsynced_name = !dated;                                  // needs a proper name once the time is known
    return fd;
}

static void writer_task(void *arg)
{
    uint8_t *buf = heap_caps_aligned_alloc(64, WRITE_CHUNK, MALLOC_CAP_DMA | MALLOC_CAP_INTERNAL);
    char path[96] = "";
    int fd = -1;
    bool unsynced_name = false;
    int64_t file_start_us = 0, last_sync = 0;
    uint32_t in_file = 0;

    while (true) {
        rename_pending();

        uint32_t want = WRITE_CHUNK;
        if (fd >= 0 && FILE_DATA_BYTES - in_file < want) {
            want = FILE_DATA_BYTES - in_file;                 // last write of the file: exact sample count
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
        ssize_t w = write(fd, buf, want);
        int64_t ms = (esp_timer_get_time() - a) / 1000;
        if (ms > s_st.max_write_ms) {
            s_st.max_write_ms = ms;
        }
        if (w != (ssize_t)want) {
            s_st.write_errors++;
            ESP_LOGE(TAG, "write failed: errno %d", errno);
        }
        in_file += want;
        s_frames_written += want / AUDIO_BYTES_PER_FRAME;
        s_st.current_bytes = in_file;
        s_st.total_bytes += want;

        bool full = in_file >= FILE_DATA_BYTES;
        if (full || a - last_sync >= SYNC_US) {
            fsync(fd);
            journal_write(!full, path, in_file, clock_is_synced() ? wall_time_of(file_start_us) : 0);
            last_sync = esp_timer_get_time();
        }
        if (full) {
            close(fd);
            fd = -1;
            s_st.files_completed++;
            if (unsynced_name && s_n_pending < MAX_PENDING) {
                strlcpy(s_pending[s_n_pending].path, path, sizeof(s_pending[0].path));
                s_pending[s_n_pending++].start_us = file_start_us;
            }
            s_st.current_file[0] = 0;
        }
    }
}

// ---- public -----------------------------------------------------------------

void recorder_set_live_sink(StreamBufferHandle_t sink) { s_live_sink = sink; }

void recorder_wav_header(uint8_t *header, uint32_t data_bytes) { wav_header(header, data_bytes); }

esp_err_t recorder_start(void)
{
    nvs_handle_t nvs;
    if (nvs_open("recorder", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_get_u32(nvs, "boots", &s_boot_count);
        nvs_set_u32(nvs, "boots", ++s_boot_count);
        nvs_commit(nvs);
        nvs_close(nvs);
    }

    mkdir(REC_DIR, 0775);
    s_journal_fd = open(JOURNAL_PATH, O_RDWR | O_CREAT, 0664);
    if (s_journal_fd < 0) {
        ESP_LOGE(TAG, "cannot open journal: errno %d", errno);
        return ESP_FAIL;
    }
    recover();

    s_ring = heap_caps_malloc(RING_BYTES, MALLOC_CAP_SPIRAM);
    if (!s_ring) {
        return ESP_ERR_NO_MEM;
    }
    esp_err_t err = audio_src_start();
    if (err != ESP_OK) {
        return err;
    }
    s_st.running = true;
    ESP_LOGI(TAG, "boot %u, source: %s, %d s files", (unsigned)s_boot_count, audio_src_name(), CONFIG_SHED_FILE_SECONDS);
    xTaskCreatePinnedToCore(writer_task, "rec_write", 8192, NULL, 10, NULL, 1);
    xTaskCreatePinnedToCore(capture_task, "rec_capture", 4096, NULL, 20, NULL, 1);
    return ESP_OK;
}

void recorder_get_status(recorder_status_t *out)
{
    *out = s_st;
    out->ring_used = s_ring ? ring_used() : 0;
    out->ring_size = RING_BYTES;
    out->seconds_captured = s_frames_captured / AUDIO_RATE_HZ;
}
