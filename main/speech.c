#include "speech.h"
#include "board.h"
#include "clock.h"
#include "enhance.h"
#include "recorder.h"
#include "events.h"

#include <dirent.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "esp_vadn_models.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/semphr.h"
#include "freertos/stream_buffer.h"
#include "freertos/task.h"
#include "model_path.h"
#include "nvs.h"

static const char *TAG = "speech";

#define IN_RATE   48000
#define BLOCK     480                    // 10 ms of input makes 160 samples at 16 kHz
#define TAPS      48
// How long a sound must last before the detector calls it speech, and how long a gap
// before it calls it over. At the library's 96 ms, a hard drive ticking near the
// microphones (gain 12 dB) was marked as speech all night; at 320 ms it was not, and a
// recording with real speech kept 38 of its 43 marked pieces (measured 31 December 2026,
// see README). Higher detector modes are MORE willing to call something speech, not less.
#define MIN_SPEECH_MS 320
#define MIN_NOISE_MS  320
#define MIN_HEARD (5 * 16000)            // a 10-second slot counts only if at least half of it was heard

static StreamBufferHandle_t s_audio;
static volatile bool s_running;

bool speech_running(void) { return s_running; }

static float s_taps[TAPS];                                // low-pass at 7 kHz before dropping to 16 kHz
static SemaphoreHandle_t s_lock;                          // guards the marks files: the live task and a scan both write them
static SemaphoreHandle_t s_scan_lock;             // starting a scan, and forgetting one that has ended

// `in` holds TAPS samples of history then `n` new ones (a multiple of 3) at 48 kHz.
// Writes n / 3 samples at 16 kHz and keeps the tail as history for next time.
static int decimate(int16_t *in, int n, int16_t *out)
{
    int made = 0;
    for (int i = 0; i < n; i += 3) {
        const int16_t *p = in + i + 1;
        float v = 0;
        for (int k = 0; k < TAPS; k++) {
            v += s_taps[k] * p[k];
        }
        out[made++] = (int16_t)lrintf(v);
    }
    memmove(in, in + n, TAPS * sizeof(int16_t));
    return made;
}

// Today's file is kept open by the live task. Two open copies of one file would each
// hold their own stale piece of it, so everything goes through here, under the lock.
static int s_fd = -1;
static char s_day[16];

static int open_day(const char *day, bool create)
{
    char path[96];
    snprintf(path, sizeof(path), SD_MOUNT_POINT "/rec/%s/" REC_SPEECH_FILE, day);
    struct stat st;
    bool fresh = stat(path, &st) != 0 || st.st_size != REC_SPEECH_BYTES;
    if (fresh && !create) {
        return -1;
    }
    int fd = open(path, O_RDWR | O_CREAT, 0664);           // fails until the recorder has made the day's folder
    if (fd >= 0 && fresh) {
        static const uint8_t zeros[512];
        for (int left = REC_SPEECH_BYTES; left > 0; left -= sizeof(zeros)) {
            write(fd, zeros, left < (int)sizeof(zeros) ? left : (int)sizeof(zeros));
        }
    }
    return fd;
}

// Record one slot. `keep_open` is for the live task: the day it is writing stays open.
static bool put_slot(const char *day, int slot, int percent, bool keep_open)
{
    uint8_t v = 1 + (percent > 100 ? 100 : percent < 0 ? 0 : percent);
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (keep_open && strcmp(day, s_day) != 0) {
        if (s_fd >= 0) {
            close(s_fd);
        }
        s_fd = open_day(day, true);
        strlcpy(s_day, s_fd >= 0 ? day : "", sizeof(s_day));   // if it failed, try again at the next slot
    }
    bool shared = s_fd >= 0 && strcmp(day, s_day) == 0;
    int fd = shared ? s_fd : open_day(day, true);
    bool ok = fd >= 0 && lseek(fd, slot, SEEK_SET) == slot && write(fd, &v, 1) == 1;
    if (fd >= 0 && !shared) {
        ok = close(fd) == 0 && ok;
    } else if (fd >= 0 && keep_open && slot % 6 == 5) {
        fsync(fd);                                         // once a minute
    }
    xSemaphoreGive(s_lock);
    return ok;
}

bool speech_read_day(const char *day, uint8_t *out)
{
    memset(out, 0, REC_SPEECH_BYTES);
    if (!s_lock) {
        return false;
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    bool shared = s_fd >= 0 && strcmp(day, s_day) == 0;
    int fd = shared ? s_fd : open_day(day, false);
    bool ok = false;
    if (fd >= 0) {
        lseek(fd, 0, SEEK_SET);
        ok = read(fd, out, REC_SPEECH_BYTES) == REC_SPEECH_BYTES;
        if (!shared) {
            close(fd);
        }
    }
    xSemaphoreGive(s_lock);
    if (!ok) {
        memset(out, 0, REC_SPEECH_BYTES);
    }
    return ok;
}

static void note_slot(time_t when, int percent)
{
    struct tm tm;
    char day[16];
    localtime_r(&when, &tm);
    strftime(day, sizeof(day), "%Y-%m-%d", &tm);
    put_slot(day, (tm.tm_hour * 3600 + tm.tm_min * 60 + tm.tm_sec) / 10, percent, true);
}

static model_iface_data_t *new_detector(const esp_vadn_iface_t **vn_out)
{
    srmodel_list_t *models = enhance_models();
    char *name = models ? esp_srmodel_filter(models, ESP_VADN_PREFIX, NULL) : NULL;
    const esp_vadn_iface_t *vn = name ? esp_vadn_handle_from_name(name) : NULL;
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    enhance_prefer_external(true);
    model_iface_data_t *h = vn ? vn->create(name, VAD_MODE_0, 1, MIN_SPEECH_MS, MIN_NOISE_MS) : NULL;
    enhance_prefer_external(false);
    if (h) {
        ESP_LOGI(TAG, "a speech detector (%s) took %d KB of internal memory", name,
                 (int)(before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024);
    }
    *vn_out = vn;
    return h;
}

static void speech_task(void *arg)
{
    const esp_vadn_iface_t *vn;
    model_iface_data_t *h = new_detector(&vn);
    if (!h) {
        // The model lives in its own flash partition, written over USB; a firmware
        // update over Wi-Fi does not carry it.
        ESP_LOGW(TAG, "RESULT speech marking is off: no speech model in the model partition");
        vTaskDeleteWithCaps(NULL);
    }
    int chunk = vn->get_samp_chunksize(h);
    int16_t *in = heap_caps_calloc(TAPS + BLOCK, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int16_t *out = heap_caps_calloc(chunk + BLOCK / 3, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    s_audio = xStreamBufferCreateWithCaps(IN_RATE * 2, BLOCK * 2, MALLOC_CAP_SPIRAM);  // a second of audio, in external memory
    if (!in || !out || !s_audio) {
        ESP_LOGE(TAG, "speech marking is off: not enough memory");
        vTaskDeleteWithCaps(NULL);
    }
    recorder_set_speech_sink(s_audio);
    s_running = true;
    ESP_LOGI(TAG, "RESULT speech marking is on (%d samples at a time)", chunk);

    int have = 0;                                          // 16 kHz samples waiting for the detector
    int heard = 0, spoken = 0;                             // samples listened to and called speech in this slot
    time_t slot_time = 0;
    for (;;) {
        size_t got = 0;
        while (got < BLOCK * 2) {
            size_t r = xStreamBufferReceive(s_audio, (uint8_t *)(in + TAPS) + got, BLOCK * 2 - got, pdMS_TO_TICKS(2000));
            if (r == 0) {
                break;                                     // paused or stopped: nothing is arriving
            }
            got += r;
        }
        time_t now = time(NULL);
        if (slot_time && now / 10 != slot_time / 10) {
            if (heard >= MIN_HEARD && clock_is_synced()) {
                note_slot(slot_time, 100 * spoken / heard);
            }
            heard = spoken = 0;
        }
        slot_time = now;
        if (got < BLOCK * 2) {
            have = 0;
            vn->clean(h);
            continue;
        }
        have += decimate(in, BLOCK, out + have);
        while (have >= chunk) {
            heard += chunk;
            spoken += vn->detect(h, out) == VAD_SPEECH ? chunk : 0;
            have -= chunk;
            memmove(out, out + chunk, have * sizeof(int16_t));
        }
    }
}

// ---- marking recordings made earlier ----------------------------------------------------

typedef struct {
    char name[44];
    int start;                           // seconds after midnight
    int seconds;
} scan_file_t;

#define SCAN_FILES 200
static struct {
    volatile bool busy, cancel;
    char day[16];
    volatile int done, total;
    char note[64];
    volatile bool ended;                 // finished or stopped (not merely interrupted by a restart)
} s_scan;

static int by_start(const void *a, const void *b)
{
    return ((const scan_file_t *)a)->start - ((const scan_file_t *)b)->start;
}

static void scan_task(void *arg)
{
    const esp_vadn_iface_t *vn = NULL;
    model_iface_data_t *h = new_detector(&vn);
    uint8_t *marks = heap_caps_malloc(REC_SPEECH_BYTES, MALLOC_CAP_SPIRAM);
    scan_file_t *files = heap_caps_calloc(SCAN_FILES, sizeof(scan_file_t), MALLOC_CAP_SPIRAM);
    uint8_t *raw = heap_caps_aligned_alloc(64, REC_BYTES_PER_SECOND, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    int16_t *in = heap_caps_calloc(TAPS + IN_RATE, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int chunk = h ? vn->get_samp_chunksize(h) : 512;
    int16_t *out = heap_caps_calloc(16000 + chunk, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int n_files = 0;
    if (!h || !marks || !files || !raw || !in || !out) {
        strlcpy(s_scan.note, h ? "not enough memory" : "no speech model on this board", sizeof(s_scan.note));
        goto done;
    }
    speech_read_day(s_scan.day, marks);

    // The day's finished recordings, with when each starts and how long it runs. The one
    // being recorded now is left to the live marking.
    char dir[64], path[160];
    snprintf(dir, sizeof(dir), SD_MOUNT_POINT "/rec/%s", s_scan.day);
    recorder_status_t r;
    recorder_get_status(&r);
    DIR *d = opendir(dir);
    struct dirent *f;
    while (d && (f = readdir(d)) != NULL && n_files < SCAN_FILES) {
        size_t len = strlen(f->d_name);
        int hh, mm, ss;
        struct stat st;
        if (len < 19 || len > 43 || strcmp(f->d_name + len - 4, ".wav") != 0 || f->d_name[8] != 'T' ||
            sscanf(f->d_name + 9, "%2d%2d%2d", &hh, &mm, &ss) != 3) {
            continue;
        }
        snprintf(path, sizeof(path), "%s/%.43s", dir, f->d_name);
        if (strcmp(path, r.current_file) == 0 || stat(path, &st) != 0 || st.st_size <= REC_WAV_HEADER) {
            continue;
        }
        strlcpy(files[n_files].name, f->d_name, sizeof(files[n_files].name));
        files[n_files].start = hh * 3600 + mm * 60 + ss;
        files[n_files++].seconds = (st.st_size - REC_WAV_HEADER) / REC_BYTES_PER_SECOND;
    }
    if (d) {
        closedir(d);
    }
    qsort(files, n_files, sizeof(scan_file_t), by_start);

    // A slot is this file's to do if it has no mark yet and at least half of it lies in the file.
#define OVERLAP(fl, slot) ((((slot) + 1) * 10 < (fl)->start + (fl)->seconds ? ((slot) + 1) * 10 : (fl)->start + (fl)->seconds) - \
                           ((slot) * 10 > (fl)->start ? (slot) * 10 : (fl)->start))
    int total = 0;
    for (int i = 0; i < n_files; i++) {
        for (int slot = files[i].start / 10; slot <= (files[i].start + files[i].seconds) / 10 && slot < REC_SPEECH_BYTES; slot++) {
            total += !marks[slot] && OVERLAP(&files[i], slot) >= 5;
        }
    }
    s_scan.total = total;
    ESP_LOGW(TAG, "RESULT scanning %s for speech: %d recordings, %d unmarked 10-second pieces", s_scan.day, n_files, total);

    int64_t t0 = esp_timer_get_time();
    // Newest recording first: the recent ones are the ones most likely to be wanted.
    for (int i = n_files - 1; i >= 0 && !s_scan.cancel && total; i--) {
        scan_file_t *fl = &files[i];
        snprintf(path, sizeof(path), "%s/%s", dir, fl->name);
        int fd = -1, at = -1, have = 0;                    // `at`: the second of the day the detector has heard up to
        for (int slot = fl->start / 10; slot <= (fl->start + fl->seconds) / 10 && slot < REC_SPEECH_BYTES && !s_scan.cancel; slot++) {
            if (marks[slot] || OVERLAP(fl, slot) < 5) {
                continue;
            }
            int begin = slot * 10 > fl->start ? slot * 10 : fl->start;
            int end = begin + OVERLAP(fl, slot);
            if (fd < 0 && (fd = open(path, O_RDONLY)) < 0) {
                break;
            }
            if (at != begin) {
                // Not carrying on from the piece before: start the detector afresh, a second early if possible.
                at = begin > fl->start ? begin - 1 : begin;
                vn->clean(h);
                memset(in, 0, TAPS * sizeof(int16_t));
                have = 0;
                lseek(fd, REC_WAV_HEADER + (off_t)(at - fl->start) * REC_BYTES_PER_SECOND, SEEK_SET);
            }
            int heard = 0, spoken = 0;
            bool ok = true;
            for (; ok && at < end; at++) {
                ok = read(fd, raw, REC_BYTES_PER_SECOND) == REC_BYTES_PER_SECOND;
                const int16_t *st = (const int16_t *)raw;
                for (int k = 0; ok && k < IN_RATE; k++) {
                    in[TAPS + k] = st[k * 2];              // left microphone, as the live marking uses
                }
                have += ok ? decimate(in, IN_RATE, out + have) : 0;
                int used = 0;
                for (; have - used >= chunk; used += chunk) {
                    bool speech = vn->detect(h, out + used) == VAD_SPEECH;
                    if (at >= begin) {
                        heard += chunk;
                        spoken += speech ? chunk : 0;
                    }
                }
                have -= used;
                memmove(out, out + used, have * sizeof(int16_t));
                vTaskDelay(pdMS_TO_TICKS(20));             // leave the card and the processor to others between seconds
            }
            if (!ok) {
                at = -1;
                continue;
            }
            if (!put_slot(s_scan.day, slot, heard ? 100 * spoken / heard : 0, false)) {
                // Not counted as done, and not worth carrying on if the card will not take it.
                strlcpy(s_scan.note, "stopped: the card refused the marks", sizeof(s_scan.note));
                s_scan.cancel = true;
                break;
            }
            marks[slot] = 1;
            s_scan.done++;
        }
        if (fd >= 0) {
            close(fd);
        }
    }
    if (!s_scan.note[0]) {
        snprintf(s_scan.note, sizeof(s_scan.note), s_scan.cancel ? "stopped" : "finished");
    }
    event_notef("looking for speech in %s %s: %d of %d pieces checked", s_scan.day, s_scan.note, s_scan.done, total);
    ESP_LOGW(TAG, "RESULT speech scan of %s %s: %d of %d pieces in %d s", s_scan.day, s_scan.note, s_scan.done, total,
             (int)((esp_timer_get_time() - t0) / 1000000));
done:
    if (h) {
        vn->destroy(h);
    }
    free(marks);
    free(files);
    free(raw);
    free(in);
    free(out);
    s_scan.ended = true;
    s_scan.busy = false;
    vTaskDeleteWithCaps(NULL);
}

esp_err_t speech_scan_start(const char *day)
{
    if (!s_running) {
        return ESP_ERR_NOT_SUPPORTED;
    }
    // Under the same lock as speech_housekeeping, so that the tidy-up after the scan
    // before this one cannot wipe the note of this one.
    xSemaphoreTake(s_scan_lock, portMAX_DELAY);
    if (s_scan.busy) {
        xSemaphoreGive(s_scan_lock);
        return ESP_ERR_INVALID_STATE;
    }
    s_scan.busy = true;
    s_scan.ended = false;
    s_scan.cancel = false;
    s_scan.done = s_scan.total = 0;
    s_scan.note[0] = 0;
    strlcpy(s_scan.day, day, sizeof(s_scan.day));
    // Remember it, so that a restart part-way does not end it (see speech_housekeeping).
    nvs_handle_t nvs;
    if (nvs_open("speech", NVS_READWRITE, &nvs) == ESP_OK) {
        nvs_set_str(nvs, "scan", day);
        nvs_commit(nvs);
        nvs_close(nvs);
    }
    // Lowest priority of all the audio work, on the web side's processor.
    esp_err_t err = ESP_OK;
    if (xTaskCreatePinnedToCoreWithCaps(scan_task, "speechscan", 24 * 1024, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_scan.ended = true;                               // nothing to carry on with after a restart
        s_scan.busy = false;
        err = ESP_ERR_NO_MEM;
    }
    xSemaphoreGive(s_scan_lock);
    return err;
}

void speech_scan_stop(void) { s_scan.cancel = true; }

// Called every few seconds from a task with an ordinary stack (the scan's own stack is
// in external memory, so it may not write settings). Forgets a scan that has ended, and
// a minute after start-up carries on with one that a restart interrupted.
void speech_housekeeping(void)
{
    static bool resumed;
    nvs_handle_t nvs;
    if (!s_scan_lock) {
        return;
    }
    xSemaphoreTake(s_scan_lock, portMAX_DELAY);
    if (s_scan.ended && !s_scan.busy) {                    // not if another scan has started since
        s_scan.ended = false;
        if (nvs_open("speech", NVS_READWRITE, &nvs) == ESP_OK) {
            nvs_erase_key(nvs, "scan");
            nvs_commit(nvs);
            nvs_close(nvs);
        }
    }
    xSemaphoreGive(s_scan_lock);
    if (!resumed && s_running && esp_timer_get_time() > 60 * 1000000LL) {
        resumed = true;
        char day[16] = "";
        size_t len = sizeof(day);
        if (!s_scan.busy && nvs_open("speech", NVS_READONLY, &nvs) == ESP_OK) {
            if (nvs_get_str(nvs, "scan", day, &len) == ESP_OK && strlen(day) == 10) {
                ESP_LOGW(TAG, "RESULT carrying on looking for speech in %s after the restart", day);
                speech_scan_start(day);
            }
            nvs_close(nvs);
        }
    }
}

void speech_scan_status(bool *busy, const char **day, int *done, int *total, const char **note)
{
    *busy = s_scan.busy;
    *day = s_scan.day;
    *done = s_scan.done;
    *total = s_scan.total;
    *note = s_scan.note;
}

void speech_start(void)
{
    s_lock = xSemaphoreCreateMutex();
    s_scan_lock = xSemaphoreCreateMutex();
    float sum = 0;
    for (int i = 0; i < TAPS; i++) {
        float x = i - (TAPS - 1) / 2.0f, fc = 7000.0f / IN_RATE;
        float sinc = fabsf(x) < 1e-6f ? 2 * fc : sinf(2 * (float)M_PI * fc * x) / ((float)M_PI * x);
        s_taps[i] = sinc * (0.54f - 0.46f * cosf(2 * (float)M_PI * i / (TAPS - 1)));
        sum += s_taps[i];
    }
    for (int i = 0; i < TAPS; i++) {
        s_taps[i] /= sum;
    }
    // Load the models here, on the caller's ordinary stack: reading flash is not
    // allowed from a task whose stack is in external memory, as this one's is.
    enhance_models();
    // On the web side's processor, just above the web server (it needs about a seventh of
    // that processor, and busy downloads would otherwise make it miss stretches), with
    // its stack in external memory.
    xTaskCreatePinnedToCoreWithCaps(speech_task, "speech", 24 * 1024, NULL, 6, NULL, 0, MALLOC_CAP_SPIRAM);
}

#ifdef CONFIG_SHED_TEST_HOOKS
// ---- trying detector settings on a recording (test builds) -----------------------------
// Runs a second detector with the given settings over one recording and reports what it
// would have marked. Nothing is written to the card.
static struct {
    volatile bool busy;
    char path[128], note[48];
    int mode, min_speech_ms, min_noise_ms, gain;
    float thr, energy, thr_used, took_s;
    int seconds, stretches, n_slots;
    uint8_t pct[128];
} s_try;

static void try_task(void *arg)
{
    srmodel_list_t *models = enhance_models();
    char *name = models ? esp_srmodel_filter(models, ESP_VADN_PREFIX, NULL) : NULL;
    const esp_vadn_iface_t *vn = name ? esp_vadn_handle_from_name(name) : NULL;
    enhance_prefer_external(true);
    model_iface_data_t *h = vn ? vn->create(name, (vad_mode_t)s_try.mode, 1, s_try.min_speech_ms, s_try.min_noise_ms) : NULL;
    enhance_prefer_external(false);
    uint8_t *raw = heap_caps_aligned_alloc(64, REC_BYTES_PER_SECOND, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    int16_t *in = heap_caps_calloc(TAPS + IN_RATE, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int chunk = h ? vn->get_samp_chunksize(h) : 512;
    int16_t *out = heap_caps_calloc(16000 + chunk, sizeof(int16_t), MALLOC_CAP_SPIRAM);
    int fd = h && raw && in && out ? open(s_try.path, O_RDONLY) : -1;
    if (fd < 0) {
        strlcpy(s_try.note, h ? "cannot open the recording" : "no detector", sizeof(s_try.note));
    } else {
        if (s_try.thr > 0) {
            vn->set_det_threshold(h, s_try.thr);
        }
        if (s_try.energy < 0) {
            vn->set_energy_threshold(h, s_try.energy);
        }
        s_try.thr_used = vn->get_det_threshold(h);
        int64_t t0 = esp_timer_get_time();
        lseek(fd, REC_WAV_HEADER, SEEK_SET);
        int have = 0, heard = 0, spoken = 0, sec = 0;
        bool was = false;
        while (read(fd, raw, REC_BYTES_PER_SECOND) == REC_BYTES_PER_SECOND) {
            const int16_t *st = (const int16_t *)raw;
            for (int k = 0; k < IN_RATE; k++) {
                int v = st[k * 2] * s_try.gain;
                in[TAPS + k] = v > 32767 ? 32767 : v < -32768 ? -32768 : v;
            }
            have += decimate(in, IN_RATE, out + have);
            int used = 0;
            for (; have - used >= chunk; used += chunk) {
                bool speech = vn->detect(h, out + used) == VAD_SPEECH;
                heard += chunk;
                spoken += speech ? chunk : 0;
                s_try.stretches += speech && !was;
                was = speech;
            }
            have -= used;
            memmove(out, out + used, have * sizeof(int16_t));
            if (++sec % 10 == 0 && s_try.n_slots < (int)sizeof(s_try.pct)) {
                s_try.pct[s_try.n_slots++] = heard ? 100 * spoken / heard : 0;
                heard = spoken = 0;
            }
            s_try.seconds = sec;
            vTaskDelay(pdMS_TO_TICKS(5));
        }
        close(fd);
        s_try.took_s = (esp_timer_get_time() - t0) / 1e6;
        strlcpy(s_try.note, "finished", sizeof(s_try.note));
    }
    if (h) {
        vn->destroy(h);
    }
    free(raw);
    free(in);
    free(out);
    s_try.busy = false;
    vTaskDeleteWithCaps(NULL);
}

bool speech_try_start(const char *path, int mode, int min_speech_ms, int min_noise_ms, float thr, float energy, int gain)
{
    if (s_try.busy) {
        return false;
    }
    memset(&s_try, 0, sizeof(s_try));
    s_try.busy = true;
    strlcpy(s_try.path, path, sizeof(s_try.path));
    s_try.mode = mode;
    s_try.min_speech_ms = min_speech_ms;
    s_try.min_noise_ms = min_noise_ms;
    s_try.thr = thr;
    s_try.energy = energy;
    s_try.gain = gain < 1 ? 1 : gain;
    if (xTaskCreatePinnedToCoreWithCaps(try_task, "speechtry", 24 * 1024, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_try.busy = false;
        return false;
    }
    return true;
}

size_t speech_try_result(char *out, size_t len)
{
    size_t n = snprintf(out, len, "{\"busy\":%s,\"note\":\"%s\",\"seconds\":%d,\"took_s\":%.1f,\"thr\":%.3f,\"stretches\":%d,\"pct\":[",
                        s_try.busy ? "true" : "false", s_try.note, s_try.seconds, s_try.took_s, s_try.thr_used, s_try.stretches);
    for (int i = 0; i < s_try.n_slots && n + 8 < len; i++) {
        n += snprintf(out + n, len - n, "%s%d", i ? "," : "", s_try.pct[i]);
    }
    n += snprintf(out + n, len - n, "]}");
    return n;
}
#endif
