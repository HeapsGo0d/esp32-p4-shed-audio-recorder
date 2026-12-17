// Speech-enhancement experiment: take a short piece of a recording and save
// several processed versions beside each other on the card, so they can be
// compared by ear. It never touches the recording path: it reads finished audio
// from the card, works in external memory at low priority, and writes small
// 16 kHz mono files under /sdcard/enh/<set>/.
#include "enhance.h"
#include "board.h"
#include "recorder.h"
#include "web.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>
#include "esp_doa.h"
#include "esp_gsc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_nnbf.h"
#include "esp_nsn_models.h"
#include "esp_timer.h"
#include "esp_vadn_models.h"
#include "freertos/FreeRTOS.h"
#include "freertos/idf_additions.h"
#include "freertos/task.h"
#include "model_path.h"

static const char *TAG = "enhance";

#define OUT_RATE     16000
#define DECIMATE     3                    // 48 kHz -> 16 kHz
#define FIR_TAPS     96
#define MIC_SPACING  0.05f                // metres between the two microphones
#define LOUD_TARGET  12000                // every version's loud moments are brought to this level, so loudness does not bias the comparison
#define MAX_GAIN     40.0f                // ... but never by more than 32 dB
#define WARM_UP      (2 * OUT_RATE)       // the methods need a second or so to settle; each is run over the first
                                          // two seconds with the result thrown away before the real pass
#define SETTLE       (OUT_RATE / 2)       // the neural methods start with a click while they settle: fade in, and leave it out of the level

static struct {
    volatile bool busy;
    char day[16];
    int start, len;
    char step[64];                        // what it is doing now, or how the last run ended
    char set[40];                         // folder name of the run in progress or last finished
    int seconds;                          // length actually being processed
    float done_w, cur_w;                  // work finished and the step in hand, in multiples of the clip length
    int64_t cur_t0;
} s_job;

// How long each step takes, as a multiple of the clip's length (measured on this board).
#define W_READ 0.12f
#define W_COPY 0.02f
#define W_ADD  0.08f
#define W_NS   0.66f
#define W_NNBF 0.80f
#define W_NNBF_CLEAN 1.48f
#define W_GSC  0.20f
#define W_VAD  0.10f
#define W_TOTAL (W_READ + 2 * W_COPY + W_VAD + W_ADD + W_NS + (W_ADD + W_NS) + W_NNBF + W_NNBF_CLEAN + W_GSC + (W_GSC + W_NS))

static void begin_step(float weight)
{
    s_job.done_w += s_job.cur_w;
    s_job.cur_w = weight;
    s_job.cur_t0 = esp_timer_get_time();
}

static srmodel_list_t *s_models;

void enhance_prefer_external(bool on)
{
    static portMUX_TYPE lock = portMUX_INITIALIZER_UNLOCKED;
    static int users;
    portENTER_CRITICAL(&lock);
    users += on ? 1 : -1;
    int n = users;
    portEXIT_CRITICAL(&lock);
    // Requests of this many bytes or more go to external memory first.
    heap_caps_malloc_extmem_enable(n > 0 ? 16 : CONFIG_SPIRAM_MALLOC_ALWAYSINTERNAL);
}

void *enhance_models_ptr(void)
{
    if (!s_models) {
        s_models = esp_srmodel_init("model");              // maps the models; stays loaded
    }
    return s_models;
}

static void set_step(const char *text)
{
    strlcpy(s_job.step, text, sizeof(s_job.step));
    ESP_LOGI(TAG, "%s", text);
}

// ---- reading and converting the clip --------------------------------------------------------

// The recording in rec/<day>/ that contains clock time `start` (seconds after midnight).
static bool find_recording(const char *day, int start, char *path, size_t len, int *offset_s, int *avail_s)
{
    char dir[64];
    snprintf(dir, sizeof(dir), SD_MOUNT_POINT "/rec/%s", day);
    DIR *d = opendir(dir);
    if (!d) {
        return false;
    }
    recorder_status_t r;
    recorder_get_status(&r);
    struct dirent *f;
    bool found = false;
    while (!found && (f = readdir(d)) != NULL) {
        size_t n = strlen(f->d_name);
        int hh, mm, ss;
        if (n < 19 || strcmp(f->d_name + n - 4, ".wav") != 0 || f->d_name[8] != 'T' ||
            sscanf(f->d_name + 9, "%2d%2d%2d", &hh, &mm, &ss) != 3) {
            continue;
        }
        struct stat st;
        snprintf(path, len, "%s/%.40s", dir, f->d_name);
        if (stat(path, &st) != 0) {
            continue;
        }
        uint32_t data = strcmp(path, r.current_file) == 0 ? r.current_bytes
                        : (st.st_size > REC_WAV_HEADER ? st.st_size - REC_WAV_HEADER : 0);
        int begin = hh * 3600 + mm * 60 + ss, seconds = data / REC_BYTES_PER_SECOND;
        if (start >= begin && start < begin + seconds) {
            *offset_s = start - begin;
            *avail_s = begin + seconds - start;
            found = true;
        }
    }
    closedir(d);
    return found;
}

// Read `seconds` of 48 kHz stereo from the file and produce 16 kHz left and right.
// The low-pass filter (a windowed sinc cutting at 7 kHz) stops anything above
// 8 kHz folding back into the speech band.
static bool load_clip(const char *path, int offset_s, int seconds, int16_t *left, int16_t *right)
{
    static float taps[FIR_TAPS];
    float sum = 0;
    for (int i = 0; i < FIR_TAPS; i++) {
        float x = i - (FIR_TAPS - 1) / 2.0f, fc = 7000.0f / 48000.0f;
        float sinc = fabsf(x) < 1e-6f ? 2 * fc : sinf(2 * (float)M_PI * fc * x) / ((float)M_PI * x);
        taps[i] = sinc * (0.54f - 0.46f * cosf(2 * (float)M_PI * i / (FIR_TAPS - 1)));
        sum += taps[i];
    }
    for (int i = 0; i < FIR_TAPS; i++) {
        taps[i] /= sum;
    }

    enum { BLOCK = 4800 };                                 // input frames per read: a tenth of a second
    int16_t *in = heap_caps_aligned_alloc(64, (FIR_TAPS + BLOCK) * 4 + 64, MALLOC_CAP_SPIRAM | MALLOC_CAP_DMA);
    int fd = open(path, O_RDONLY);
    bool ok = in && fd >= 0;
    if (ok) {
        memset(in, 0, FIR_TAPS * 4);                       // silence before the first sample
        lseek(fd, REC_WAV_HEADER + (off_t)offset_s * REC_BYTES_PER_SECOND, SEEK_SET);
    }
    int out_n = 0, total = seconds * OUT_RATE;
    while (ok && out_n < total) {
        ssize_t got = read(fd, in + FIR_TAPS * 2, BLOCK * 4);
        if (got != BLOCK * 4) {
            ok = false;
            break;
        }
        for (int i = 0; i < BLOCK && out_n < total; i += DECIMATE, out_n++) {
            const int16_t *p = in + (i + 1) * 2;           // newest frame for this output is i + FIR_TAPS - 1
            float l = 0, r = 0;
            for (int k = 0; k < FIR_TAPS; k++) {
                l += taps[k] * p[k * 2];
                r += taps[k] * p[k * 2 + 1];
            }
            left[out_n] = (int16_t)lrintf(l);
            right[out_n] = (int16_t)lrintf(r);
        }
        memmove(in, in + BLOCK * 2, FIR_TAPS * 4);         // keep the tail as history for the next block
        vTaskDelay(1);                                     // stay out of the recorder's way
    }
    if (fd >= 0) {
        close(fd);
    }
    free(in);
    return ok;
}

// ---- building blocks ---------------------------------------------------------------------

// Remove rumble below about 100 Hz (wind, traffic, handling). Speech has nothing down there.
static void high_pass(int16_t *x, int n)
{
    const float w = 2 * (float)M_PI * 100.0f / OUT_RATE, q = 0.7071f, alpha = sinf(w) / (2 * q), c = cosf(w);
    const float a0 = 1 + alpha, b0 = (1 + c) / 2 / a0, b1 = -(1 + c) / a0, b2 = b0, a1 = -2 * c / a0, a2 = (1 - alpha) / a0;
    float x1 = 0, x2 = 0, y1 = 0, y2 = 0;
    for (int i = 0; i < n; i++) {
        float y = b0 * x[i] + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
        x2 = x1; x1 = x[i]; y2 = y1; y1 = y;
        x[i] = y > 32767 ? 32767 : y < -32768 ? -32768 : (int16_t)lrintf(y);
    }
}

// The level of the loud moments: the level exceeded by one sample in a thousand. One
// click cannot decide it, as it would the single highest peak.
static int loud_level(const int16_t *x, int n)
{
    uint32_t *hist = heap_caps_calloc(2048, sizeof(uint32_t), MALLOC_CAP_SPIRAM);   // samples at each level, in steps of 16
    if (!hist) {
        return 32767;
    }
    int from = n > 4 * SETTLE ? SETTLE : 0;
    for (int i = from; i < n; i++) {
        hist[(x[i] < 0 ? -(x[i] + 1) : x[i]) >> 4]++;
    }
    uint32_t above = 0, limit = (n - from) / 1000;
    int level = 2047;
    while (level > 0 && above + hist[level] <= limit) {
        above += hist[level--];
    }
    free(hist);
    return level * 16 + 8;
}

static void scale(int16_t *x, int n, float gain)
{
    for (int i = 0; i < n; i++) {
        float v = x[i] * gain;
        x[i] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrintf(v);
    }
}

// Save a version at the common level. Returns the gain applied in dB.
static bool save(const char *set, const char *name, const int16_t *x, int n, float *gain_db)
{
    int level = loud_level(x, n), full = 0;
    for (int i = SETTLE; i < n; i++) {
        full += x[i] >= 32767 || x[i] <= -32768;
    }
    if (full) {
        ESP_LOGW(TAG, "%s: %d samples at full scale before level matching", name, full);
    }
    float gain = (float)LOUD_TARGET / level;
    gain = gain > MAX_GAIN ? MAX_GAIN : gain;

    char path[120];
    snprintf(path, sizeof(path), SD_MOUNT_POINT "/enh/%s/%s.wav", set, name);
    FILE *f = fopen(path, "wb");
    if (!f) {
        ESP_LOGE(TAG, "could not create %s (errno %d)", path, errno);
        return false;
    }
    uint32_t bytes = n * 2, v32;
    uint16_t v16;
    uint8_t head[44] = "RIFF....WAVEfmt ";
    v32 = 36 + bytes; memcpy(head + 4, &v32, 4);
    v32 = 16; memcpy(head + 16, &v32, 4);
    v16 = 1; memcpy(head + 20, &v16, 2); memcpy(head + 22, &v16, 2);
    v32 = OUT_RATE; memcpy(head + 24, &v32, 4);
    v32 = OUT_RATE * 2; memcpy(head + 28, &v32, 4);
    v16 = 2; memcpy(head + 32, &v16, 2);
    v16 = 16; memcpy(head + 34, &v16, 2);
    memcpy(head + 36, "data", 4); memcpy(head + 40, &bytes, 4);
    bool ok = fwrite(head, 1, sizeof(head), f) == sizeof(head);
    int16_t block[1024];
    for (int i = 0; ok && i < n; i += 1024) {
        int m = n - i < 1024 ? n - i : 1024;
        for (int k = 0; k < m; k++) {
            float v = x[i + k] * gain * (i + k < SETTLE ? (float)(i + k) / SETTLE : 1.0f);
            block[k] = v > 32767 ? 32767 : v < -32768 ? -32768 : (int16_t)lrintf(v);
        }
        ok = fwrite(block, 2, m, f) == (size_t)m;
        if ((i & 0xffff) == 0) {
            vTaskDelay(1);
        }
    }
    ok = fclose(f) == 0 && ok;
    if (!ok) {
        // A full or failing card: better no file than a cut-off one offered as whole.
        ESP_LOGE(TAG, "could not write all of %s (errno %d)", path, errno);
        unlink(path);
    }
    *gain_db = 20 * log10f(gain);
    return ok;
}

// ---- the versions ------------------------------------------------------------------------

// Both microphones added together after lining them up. Sound from the direction the
// pair faces adds fully; noise that differs between the microphones adds less (up to 3 dB).
static void two_mics_added(const int16_t *l, const int16_t *r, int16_t *out, int n)
{
    // Line up on whichever shift of the right channel (within 3 samples) matches the left best.
    int best = 0;
    double best_score = -1e30;
    for (int lag = -3; lag <= 3; lag++) {
        double s = 0;
        for (int i = 16; i < n - 16; i += 2) {
            s += (double)l[i] * r[i + lag];
        }
        if (s > best_score) {
            best_score = s;
            best = lag;
        }
    }
    for (int i = 0; i < n; i++) {
        int j = i + best;
        out[i] = (l[i] + (j >= 0 && j < n ? r[j] : 0)) / 2;
    }
    ESP_LOGI(TAG, "two microphones lined up with a shift of %d samples", best);
}

// Neural noise reduction on one channel.
static bool noise_reduction(const char *model, const int16_t *in, int16_t *out, int n)
{
    const esp_nsn_iface_t *ns = esp_nsnet_handle_from_name((char *)model);
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    enhance_prefer_external(true);
    esp_nsn_data_t *h = ns ? ns->create((char *)model) : NULL;
    enhance_prefer_external(false);
    ESP_LOGI(TAG, "noise reduction took %d KB of internal memory", (int)(before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024);
    if (!h) {
        return false;
    }
    int chunk = ns->get_samp_chunksize(h);
    memset(out, 0, n * 2);
    for (int i = 0; i + chunk <= n && i + chunk <= WARM_UP; i += chunk) {
        ns->process(h, (int16_t *)in + i, out);
    }
    for (int i = 0; i + chunk <= n; i += chunk) {
        ns->process(h, (int16_t *)in + i, out + i);
        if ((i / chunk) % 8 == 0) {
            vTaskDelay(1);
        }
    }
    ns->destroy(h);
    return true;
}

// Neural beamformer: a network decides, moment by moment, which parts are speech and
// steers the pair towards them. Needs no knowledge of where the microphones are.
static bool neural_beamformer(const char *model, int16_t *l, int16_t *r, int16_t *out, int n, bool post_filter)
{
    esp_nnbf_config_t cfg;
    esp_nnbf_default_config(&cfg);
    cfg.channel_num = 2;
    cfg.ref_channel = 0;
    cfg.enable_post_filter = post_filter;
    // This one takes 78 KB of internal memory whatever it is told, which is most of what
    // the Wi-Fi link has to spare. Downloads need the same memory, so they take turns:
    // wait for any in progress, then hold new ones off until this step is done.
    web_hold_downloads(true);
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    enhance_prefer_external(true);
    esp_nnbf_data_t *h = esp_nnbf_create((char *)model, &cfg);
    enhance_prefer_external(false);
    ESP_LOGI(TAG, "neural beamformer took %d KB of internal memory", (int)(before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024);
    if (!h) {
        web_hold_downloads(false);
        return false;
    }
    int chunk = esp_nnbf_get_samp_chunksize(h);
    memset(out, 0, n * 2);
    for (int i = 0; i + chunk <= n && i + chunk <= WARM_UP; i += chunk) {
        int16_t *in[2] = { l + i, r + i };
        esp_nnbf_process(h, in, out);
        if ((i / chunk) % 8 == 0) {
            vTaskDelay(1);
        }
    }
    for (int i = 0; i + chunk <= n; i += chunk) {
        int16_t *in[2] = { l + i, r + i };
        esp_nnbf_process(h, in, out + i);
        if ((i / chunk) % 8 == 0) {
            vTaskDelay(1);
        }
    }
    ESP_LOGI(TAG, "neural beamformer used its fallback %d times", esp_nnbf_get_fallback_count(h));
    esp_nnbf_destroy(h);
    web_hold_downloads(false);
    return true;
}

// Classic adaptive beamformer: estimate where the loudest source is, steer towards it
// and cancel what arrives from elsewhere. Needs the microphone positions.
static bool adaptive_beamformer(const int16_t *l, const int16_t *r, int16_t *out, int n)
{
    PlaneCoord mics[2] = { { -MIC_SPACING / 2, 0, 0 }, { MIC_SPACING / 2, 0, 0 } };
    enum { FRAME = 128, DOA_FRAME = 1024 };
    size_t before = heap_caps_get_free_size(MALLOC_CAP_INTERNAL);
    enhance_prefer_external(true);
    gsc_handle_t *gsc = esp_gsc_create(mics, 2);
    doa_handle_t *doa = esp_doa_create(OUT_RATE, 20, MIC_SPACING, DOA_FRAME);
    enhance_prefer_external(false);
    ESP_LOGI(TAG, "adaptive beamformer took %d KB of internal memory", (int)(before - heap_caps_get_free_size(MALLOC_CAP_INTERNAL)) / 1024);
    bool ok = gsc && doa;
    float angle = 90;                                      // straight ahead until the first estimate
    int16_t frame[FRAME * 2];
    memset(out, 0, n * 2);
    for (int i = 0; ok && i + FRAME <= n; i += FRAME) {
        if (i % DOA_FRAME == 0 && i + DOA_FRAME <= n) {
            float a = esp_doa_process(doa, (int16_t *)l + i, (int16_t *)r + i);
            angle += 0.3f * (a - angle);                   // follow the estimate without jumping about
        }
        memcpy(frame, l + i, FRAME * 2);
        memcpy(frame + FRAME, r + i, FRAME * 2);
        esp_gsc_process(gsc, frame, angle, out + i);
        if ((i / FRAME) % 16 == 0) {
            vTaskDelay(1);
        }
    }
    ESP_LOGI(TAG, "adaptive beamformer finished pointing at %.0f degrees", angle);
    if (gsc) {
        esp_gsc_destroy(gsc);
    }
    if (doa) {
        esp_doa_destroy(doa);
    }
    return ok;
}

// ---- speech detection ------------------------------------------------------------------

// For each second of the clip, what share of it the neural detector called speech (0-100).
// The same detector, on the same un-raised audio, as the live marking in speech.c.
static bool detect_speech(const char *model, const int16_t *x, int n, uint8_t *share)
{
    int seconds = n / OUT_RATE;
    memset(share, 0, seconds);
    const esp_vadn_iface_t *vn = model ? esp_vadn_handle_from_name(model) : NULL;
    enhance_prefer_external(true);
    model_iface_data_t *h = vn ? vn->create(model, VAD_MODE_0, 1, 96, 320) : NULL;
    enhance_prefer_external(false);
    if (!h) {
        return false;
    }
    int chunk = vn->get_samp_chunksize(h);
    for (int i = 0; i + chunk <= n; i += chunk) {
        if (vn->detect(h, (int16_t *)x + i) == VAD_SPEECH && i / OUT_RATE < seconds) {
            int add = 100 * chunk / OUT_RATE + 1;
            share[i / OUT_RATE] = share[i / OUT_RATE] + add > 100 ? 100 : share[i / OUT_RATE] + add;
        }
        if ((i / chunk) % 16 == 0) {
            vTaskDelay(1);
        }
    }
    vn->destroy(h);
    return true;
}

// ---- the job -----------------------------------------------------------------------------

static void run(void *arg)
{
    char path[160], out_dir[80], note[160];
    int offset = 0, avail = 0, n = 0;
    int16_t *l = NULL, *r = NULL, *a = NULL, *b = NULL;
    FILE *info = NULL;

    if (!find_recording(s_job.day, s_job.start, path, sizeof(path), &offset, &avail)) {
        set_step("failed: no recording covers that time");
        goto done;
    }
    int seconds = s_job.len < avail ? s_job.len : avail;   // stop at the end of that recording
    n = seconds * OUT_RATE;
    l = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
    r = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
    a = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
    b = heap_caps_malloc(n * 2, MALLOC_CAP_SPIRAM);
    if (!l || !r || !a || !b) {
        set_step("failed: not enough memory");
        goto done;
    }
    snprintf(s_job.set, sizeof(s_job.set), "%.4s%.2s%.2sT%02d%02d%02d_%ds", s_job.day, s_job.day + 5, s_job.day + 8,
             s_job.start / 3600, s_job.start / 60 % 60, s_job.start % 60, seconds);
    mkdir(SD_MOUNT_POINT "/enh", 0775);
    snprintf(out_dir, sizeof(out_dir), SD_MOUNT_POINT "/enh/%s", s_job.set);
    mkdir(out_dir, 0775);

    s_job.seconds = seconds;
    begin_step(W_READ);
    set_step("reading the recording");
    if (!load_clip(path, offset, seconds, l, r)) {
        set_step("failed: could not read the recording");
        goto done;
    }
    snprintf(path, sizeof(path), SD_MOUNT_POINT "/enh/%s/info.txt", s_job.set);
    info = fopen(path, "w");
#define VERSION(file, label, weight, expr) do { \
        begin_step(weight); \
        set_step(label); \
        int64_t t0 = esp_timer_get_time(); \
        bool made = (expr); \
        float secs = (esp_timer_get_time() - t0) / 1e6f; \
        float gain = 0; \
        bool saved = made && save(s_job.set, file, a, n, &gain); \
        snprintf(note, sizeof(note), "%s\t%s\ttook %.0f s (%.2f of real time)\tgain %+.0f dB", file, \
                 saved ? label : made ? "could not be saved to the card" : "not available", secs, secs / seconds, gain); \
        ESP_LOGW(TAG, "RESULT %s", note); \
        if (info) { fprintf(info, "%s\n", note); } \
    } while (0)

    VERSION("0_original", "original, left microphone", W_COPY, (memcpy(a, l, n * 2), true));
    high_pass(l, n);
    high_pass(r, n);
    VERSION("1_rumble_removed", "rumble removed, left microphone", W_COPY, (memcpy(a, l, n * 2), true));
    // Shed recordings are very quiet (around -50 dB), far below what the speech library
    // expects, and its beamformer misbehaves down there. Bring both microphones up by the
    // same amount first, which leaves the relationship between them untouched.
    memcpy(b, l, n * 2);                                   // the left microphone before it is raised, for the speech trial
    int in_level = loud_level(l, n), in_r = loud_level(r, n);
    float pre = 6000.0f / (in_level > in_r ? in_level : in_r);
    pre = pre > 100 ? 100 : pre < 1 ? 1 : pre;
    scale(l, n, pre);
    scale(r, n, pre);
    ESP_LOGW(TAG, "RESULT both microphones raised by %.0f dB before processing", 20 * log10f(pre));
    if (info) {
        fprintf(info, "# both microphones raised by %.0f dB before processing\n", 20 * log10f(pre));
    }
    // Where the detector hears speech, second by second, kept with the set as speech.txt.
    {
        uint8_t *d = heap_caps_calloc(1, seconds, MALLOC_CAP_SPIRAM);
        char *vad_model = s_models ? esp_srmodel_filter(s_models, ESP_VADN_PREFIX, NULL) : NULL;
        begin_step(W_VAD);
        set_step("looking for speech");
        snprintf(path, sizeof(path), SD_MOUNT_POINT "/enh/%s/speech.txt", s_job.set);
        FILE *sp = d && detect_speech(vad_model, b, n, d) ? fopen(path, "w") : NULL;
        if (sp) {
            fprintf(sp, "second\tlevel_db\tspeech_percent\n");
            for (int i = 0; i < seconds; i++) {
                double sum = 0;
                for (int k = 0; k < OUT_RATE; k++) {
                    sum += (double)b[i * OUT_RATE + k] * b[i * OUT_RATE + k];
                }
                fprintf(sp, "%d\t%.1f\t%d\n", i, 10 * log10(sum / OUT_RATE / (32768.0 * 32768.0) + 1e-12), d[i]);
            }
            fclose(sp);
        }
        free(d);
    }
    VERSION("2_two_mics_added", "both microphones added together", W_ADD, (two_mics_added(l, r, a, n), true));

    char *model = s_models ? esp_srmodel_filter(s_models, ESP_NSNET_PREFIX, NULL) : NULL;
    if (model) {
        ESP_LOGI(TAG, "noise-reduction model: %s", model);
        VERSION("3_noise_reduction", "neural noise reduction, left microphone", W_NS, noise_reduction(model, l, a, n));
        begin_step(W_ADD);
        two_mics_added(l, r, b, n);
        VERSION("4_added_then_noise_reduction", "both microphones added, then noise reduction", W_NS, noise_reduction(model, b, a, n));
        VERSION("5_neural_beamformer", "neural beamformer", W_NNBF, neural_beamformer(model, l, r, a, n, false));
        VERSION("6_neural_beamformer_cleaned", "neural beamformer with clean-up", W_NNBF_CLEAN, neural_beamformer(model, l, r, a, n, true));
    } else {
        ESP_LOGE(TAG, "no noise-reduction model in the model partition");
    }
    VERSION("7_adaptive_beamformer", "adaptive beamformer", W_GSC, adaptive_beamformer(l, r, a, n));
    if (model) {
        begin_step(W_GSC);
        adaptive_beamformer(l, r, b, n);
        VERSION("8_adaptive_then_noise_reduction", "adaptive beamformer, then noise reduction", W_NS, noise_reduction(model, b, a, n));
    }
    set_step("finished");
done:
    if (info) {
        fclose(info);
    }
    free(l);
    free(r);
    free(a);
    free(b);
    ESP_LOGW(TAG, "RESULT enhancement run ended: %s; internal memory low point %u KB", s_job.step,
             (unsigned)(heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL) / 1024));
    s_job.busy = false;
    vTaskDeleteWithCaps(NULL);                             // the stack is in external memory
}

esp_err_t enhance_start(const char *day, int start, int len)
{
    if (s_job.busy) {
        return ESP_ERR_INVALID_STATE;
    }
    if (len < 5 || len > ENHANCE_MAX_SECONDS || start < 0 || start >= 86400 || strlen(day) != 10) {
        return ESP_ERR_INVALID_ARG;
    }
    enhance_models_ptr();
    s_job.busy = true;
    strlcpy(s_job.day, day, sizeof(s_job.day));
    s_job.start = start;
    s_job.len = len;
    s_job.set[0] = 0;
    s_job.seconds = len;
    s_job.done_w = s_job.cur_w = 0;
    s_job.cur_t0 = esp_timer_get_time();
    set_step("starting");
    // Low priority on the web side's core, with its stack in external memory: the
    // recorder's tasks always run first and internal memory is left alone.
    if (xTaskCreatePinnedToCoreWithCaps(run, "enhance", 32 * 1024, NULL, 2, NULL, 0, MALLOC_CAP_SPIRAM) != pdPASS) {
        s_job.busy = false;
        set_step("failed: could not start");
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}

void enhance_status(bool *busy, const char **step, const char **set, int *percent, int *left_s)
{
    // Work finished, plus the time spent on the step in hand (capped at what it should take).
    float in_step = (esp_timer_get_time() - s_job.cur_t0) / 1e6f / (s_job.seconds > 0 ? s_job.seconds : 1);
    float done = s_job.done_w + (in_step < s_job.cur_w ? in_step : s_job.cur_w);
    done = done > W_TOTAL ? W_TOTAL : done;
    *percent = s_job.busy ? (int)(100 * done / W_TOTAL) : 100;
    *left_s = s_job.busy ? (int)((W_TOTAL - done) * s_job.seconds) + 1 : 0;
    *busy = s_job.busy;
    *step = s_job.step;
    *set = s_job.set;
}
