#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define AUDIO_RATE_HZ       48000
#define AUDIO_CHANNELS      2
#define AUDIO_BYTES_PER_FRAME (AUDIO_CHANNELS * sizeof(int16_t))

// Start capture. Frames are always 48 kHz, 16-bit, interleaved stereo, whatever the mic.
esp_err_t audio_src_start(void);
// Block until `frames` frames have been read into `out`.
esp_err_t audio_src_read(int16_t *out, size_t frames);
const char *audio_src_name(void);
