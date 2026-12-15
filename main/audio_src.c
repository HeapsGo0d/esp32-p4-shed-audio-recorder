// Audio source. Two choices, picked by a stored setting:
//  - the two external ICS-43434 I2S microphones (true stereo), or
//  - the on-board mono PDM microphone (MEMSensing MSM261DGT003), copied to both channels.
// Either way the rest of the recorder sees 48 kHz 16-bit stereo.
#include "audio_src.h"
#include "board.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>
#include "driver/i2s_pdm.h"
#include "driver/i2s_std.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "freertos/FreeRTOS.h"
#include "nvs.h"

static const char *TAG = "audio";
static i2s_chan_handle_t s_rx;
static bool s_external;
static int s_gain_db, s_shift;
static int32_t *s_raw;
static size_t s_raw_frames;
static audio_raw_stats_t s_stats;

// Running totals for the statistics, folded into s_stats once a second.
static struct {
    int64_t sum[2];
    uint64_t sq[2];
    int32_t peak[2];
    uint32_t zeros[2], low8, n;
} s_acc;

bool audio_src_external(void) { return s_external; }
int audio_src_gain_db(void) { return s_gain_db; }
void audio_src_raw_stats(audio_raw_stats_t *out) { *out = s_stats; }

const char *audio_src_name(void)
{
    return s_external ? "2 x ICS-43434 external mics (stereo)" : "on-board MSM261DGT003 PDM mic (mono, duplicated to stereo)";
}

static void load(void)
{
    nvs_handle_t nvs;
    uint8_t ext = 0, gain = 0;
    if (nvs_open("audio", NVS_READONLY, &nvs) == ESP_OK) {
        nvs_get_u8(nvs, "external", &ext);
        nvs_get_u8(nvs, "gain_db", &gain);
        nvs_close(nvs);
    }
    s_external = ext;
    s_gain_db = gain > 48 ? 48 : gain / 6 * 6;
    // The mic's 24 bits sit at the top of a 32-bit word. Keeping the top 16 is
    // 0 dB; each 6 dB of gain keeps bits one place further down.
    s_shift = 16 - s_gain_db / 6;
}

esp_err_t audio_src_save(bool external, int gain_db)
{
    if (gain_db < 0 || gain_db > 48 || gain_db % 6) {
        return ESP_ERR_INVALID_ARG;
    }
    nvs_handle_t nvs;
    ESP_RETURN_ON_ERROR(nvs_open("audio", NVS_READWRITE, &nvs), TAG, "nvs");
    nvs_set_u8(nvs, "external", external);
    nvs_set_u8(nvs, "gain_db", gain_db);
    esp_err_t err = nvs_commit(nvs);
    nvs_close(nvs);
    return err;
}

static esp_err_t start_external(void)
{
    i2s_std_config_t cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(AUDIO_RATE_HZ),
        // Standard (Philips) I2S, 24-bit samples in 32-bit slots, both channels.
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_32BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = I2S_GPIO_UNUSED,
            .bclk = BOARD_I2S_BCLK_GPIO,
            .ws = BOARD_I2S_WS_GPIO,
            .dout = I2S_GPIO_UNUSED,
            .din = BOARD_I2S_DIN_GPIO,
        },
    };
    cfg.clk_cfg.clk_src = I2S_CLK_SRC_APLL;            // exact 48 kHz
    ESP_RETURN_ON_ERROR(i2s_channel_init_std_mode(s_rx, &cfg), TAG, "std rx init");
    return ESP_OK;
}

static esp_err_t start_onboard(void)
{
    i2s_pdm_rx_config_t cfg = {
        .clk_cfg = I2S_PDM_RX_CLK_DEFAULT_CONFIG(AUDIO_RATE_HZ),
        .slot_cfg = I2S_PDM_RX_SLOT_PCM_FMT_DEFAULT_CONFIG(I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_MONO),
        .gpio_cfg = {
            .clk = BOARD_PDM_CLK_GPIO,
            .dins = { BOARD_PDM_DATA_GPIO, I2S_GPIO_UNUSED, I2S_GPIO_UNUSED, I2S_GPIO_UNUSED },
        },
    };
    // The default 40 MHz crystal cannot produce the 48 kHz PDM clock; the audio PLL can, exactly.
    cfg.clk_cfg.clk_src = I2S_CLK_SRC_APLL;
    ESP_RETURN_ON_ERROR(i2s_channel_init_pdm_rx_mode(s_rx, &cfg), TAG, "pdm rx init");
    return ESP_OK;
}

esp_err_t audio_src_start(void)
{
    load();
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = 8;
    chan.dma_frame_num = 480;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan, NULL, &s_rx), TAG, "new channel");
    ESP_RETURN_ON_ERROR(s_external ? start_external() : start_onboard(), TAG, "source");
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx), TAG, "enable");
    if (s_external) {
        ESP_LOGI(TAG, "external mics, gain %d dB", s_gain_db);
    }
    return ESP_OK;
}

static esp_err_t read_external(int16_t *out, size_t frames)
{
    if (frames > s_raw_frames) {
        free(s_raw);
        s_raw = heap_caps_malloc(frames * 2 * sizeof(int32_t), MALLOC_CAP_INTERNAL);
        s_raw_frames = s_raw ? frames : 0;
        ESP_RETURN_ON_FALSE(s_raw, ESP_ERR_NO_MEM, TAG, "raw buffer");
    }
    size_t got = 0;
    ESP_RETURN_ON_ERROR(i2s_channel_read(s_rx, s_raw, frames * 2 * sizeof(int32_t), &got, portMAX_DELAY), TAG, "read");
    for (size_t i = 0; i < frames * 2; i++) {
        int ch = i & 1;
        int32_t word = s_raw[i];
        // The low 8 bits are not driven by the mic, so they are dropped, never trusted.
        int32_t s24 = word >> 8;
        int32_t v = word >> s_shift;
        if (v > 32767) {
            v = 32767;
            s_stats.clipped++;
        } else if (v < -32768) {
            v = -32768;
            s_stats.clipped++;
        }
        out[i] = (int16_t)v;

        int32_t mag = s24 < 0 ? -s24 : s24;
        if (mag > s_acc.peak[ch]) {
            s_acc.peak[ch] = mag;
        }
        s_acc.sum[ch] += s24;
        s_acc.sq[ch] += (uint64_t)((int64_t)s24 * s24);
        s_acc.zeros[ch] += s24 == 0;
        s_acc.low8 += (word & 0xff) != 0;
    }
    s_acc.n += frames;
    if (s_acc.n >= AUDIO_RATE_HZ) {
        for (int ch = 0; ch < 2; ch++) {
            s_stats.peak[ch] = s_acc.peak[ch];
            s_stats.mean[ch] = (int32_t)(s_acc.sum[ch] / s_acc.n);
            s_stats.rms[ch] = (int32_t)sqrt((double)s_acc.sq[ch] / s_acc.n);
            s_stats.zero_permille[ch] = (uint32_t)((uint64_t)s_acc.zeros[ch] * 1000 / s_acc.n);
        }
        s_stats.low8_nonzero_permille = (uint32_t)((uint64_t)s_acc.low8 * 1000 / (s_acc.n * 2));
        memset(&s_acc, 0, sizeof(s_acc));
    }
    return ESP_OK;
}

esp_err_t audio_src_read(int16_t *out, size_t frames)
{
    if (s_external) {
        return read_external(out, frames);
    }
    // Read mono into the first half of the buffer, then spread to stereo back to front.
    size_t got = 0;
    ESP_RETURN_ON_ERROR(i2s_channel_read(s_rx, out, frames * sizeof(int16_t), &got, portMAX_DELAY), TAG, "read");
    for (size_t i = frames; i-- > 0;) {
        out[2 * i] = out[2 * i + 1] = out[i];
    }
    return ESP_OK;
}
