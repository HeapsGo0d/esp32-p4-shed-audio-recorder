#pragma once
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
#include "freertos/FreeRTOS.h"
#include "freertos/stream_buffer.h"

#define REC_WAV_HEADER        512                 // bytes before the audio in every file
#define REC_BYTES_PER_FRAME   4                   // 16-bit stereo
#define REC_BYTES_PER_SECOND  (48000 * REC_BYTES_PER_FRAME)

typedef struct {
    bool running;
    char current_file[96];
    uint32_t current_bytes;          // audio bytes in the open file
    uint64_t total_bytes;            // audio bytes written since boot
    uint32_t seconds_captured;
    uint32_t files_started, files_completed, files_deleted;
    uint32_t overrun_frames;         // audio lost because the buffer filled
    uint32_t write_errors;
    uint32_t max_write_ms;           // slowest single card write since boot
    size_t ring_used, ring_high_water, ring_size;
    int16_t level_peak[2], level_rms[2];   // sound level per channel over roughly the last second (16-bit scale)
    uint32_t card_total_mb, card_free_mb;
} recorder_status_t;

// Repair any file left open by a power cut, then start recording. Needs the SD card mounted.
esp_err_t recorder_start(void);
void recorder_get_status(recorder_status_t *out);
// Fill a REC_WAV_HEADER-byte header describing data_bytes of audio.
void recorder_wav_header(uint8_t *header, uint32_t data_bytes);
// Also copy captured audio (left channel, 48 kHz mono 16-bit) into this buffer for
// live listening; NULL turns the copy off. Never blocks capture: if the buffer is
// full the audio is simply not copied.
void recorder_set_live_sink(StreamBufferHandle_t sink);
