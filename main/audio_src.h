#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#define AUDIO_RATE_HZ       48000
#define AUDIO_CHANNELS      2
#define AUDIO_BYTES_PER_FRAME (AUDIO_CHANNELS * sizeof(int16_t))

// What the external mics delivered over roughly the last second, before any gain,
// on their native 24-bit scale (full scale is 8388607).
typedef struct {
    int32_t peak[2];           // largest magnitude, left then right
    int32_t rms[2];
    int32_t mean[2];           // DC offset
    uint32_t zero_permille[2]; // share of samples that were exactly zero
    uint32_t low8_nonzero_permille; // share of raw words whose unused low 8 bits were not zero
    uint32_t clipped;          // samples that hit the 16-bit limit after gain, since start
} audio_raw_stats_t;

// Start capture from the source chosen in settings. Frames are always 48 kHz,
// 16-bit, interleaved stereo, whatever the mic.
esp_err_t audio_src_start(void);
// Block until `frames` frames have been read into `out`.
esp_err_t audio_src_read(int16_t *out, size_t frames);
const char *audio_src_name(void);

// Settings, kept on the board and applied at the next start.
bool audio_src_external(void);             // true: the two I2S mics; false: the on-board mic
int audio_src_gain_db(void);               // external mics only: 0 to 48 in steps of 6
esp_err_t audio_src_save(bool external, int gain_db);
void audio_src_raw_stats(audio_raw_stats_t *out);
