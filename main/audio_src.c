// Audio source: the on-board mono PDM microphone, copied to both channels so the
// rest of the recorder already works in its final stereo format.
#include "audio_src.h"
#include "board.h"

#include "driver/i2s_pdm.h"
#include "freertos/FreeRTOS.h"
#include "esp_check.h"

static const char *TAG = "audio";
static i2s_chan_handle_t s_rx;

const char *audio_src_name(void) { return "on-board PDM mic (mono, duplicated to stereo)"; }

esp_err_t audio_src_start(void)
{
    i2s_chan_config_t chan = I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    chan.dma_desc_num = 8;
    chan.dma_frame_num = 480;
    ESP_RETURN_ON_ERROR(i2s_new_channel(&chan, NULL, &s_rx), TAG, "new channel");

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
    ESP_RETURN_ON_ERROR(i2s_channel_enable(s_rx), TAG, "enable");
    return ESP_OK;
}

esp_err_t audio_src_read(int16_t *out, size_t frames)
{
    // Read mono into the first half of the buffer, then spread to stereo back to front.
    size_t got = 0;
    ESP_RETURN_ON_ERROR(i2s_channel_read(s_rx, out, frames * sizeof(int16_t), &got, portMAX_DELAY), TAG, "read");
    for (size_t i = frames; i-- > 0;) {
        out[2 * i] = out[2 * i + 1] = out[i];
    }
    return ESP_OK;
}
