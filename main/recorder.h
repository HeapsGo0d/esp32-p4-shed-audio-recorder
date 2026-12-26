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
    uint32_t unsaved_frames;         // audio lost because the card refused a write
    uint32_t write_errors;           // card writes, saves or deletions that failed
    bool storage_fault;              // the most recent card operation failed; cleared by the next success
    uint32_t max_write_ms;           // slowest single card write since boot
    uint32_t max_change_ms;      // longest change from one recording file to the next
    char last_fault[72];             // what the most recent card problem was, "" if none since start
    int64_t last_fault_us;           // when (time since boot)
    int64_t last_sync_us;            // when audio was last confirmed safe on the card (time since boot), 0 = never
    size_t ring_used, ring_high_water, ring_size;
    int16_t level_peak[2], level_rms[2];   // sound level per channel over roughly the last second (16-bit scale)
    uint32_t card_total_mb, card_free_mb;
    bool paused;                     // recording is switched off on purpose
    uint8_t pause_reason;            // 0 not paused, 1 paused by hand, 2 outside the recording hours
    uint8_t mic_fault;               // external mics only: 0 fine, 1 left silent or far quieter, 2 right, 3 both silent
    int64_t pause_end;               // when a timed pause ends (seconds since 1970); 0 = until resumed
} recorder_status_t;

// One loudness value per second of the day is kept in <day>/levels.bin: two bytes
// per second (peak, then average). 0 means nothing was recorded in that second;
// otherwise the level is -(value - 1) / 2 dB relative to full scale.
#define REC_LEVELS_FILE      "levels.bin"
#define REC_LEVELS_BYTES     (86400 * 2)
#define REC_SPEECH_FILE      "speech.bin"        // written by speech.c: one byte per 10 seconds
#define REC_SPEECH_BYTES     8640

// Pause recording: minutes > 0 for a timed pause (needs the clock to be known),
// minutes < 0 until resumed, 0 to resume now. Survives a restart or power cut.
esp_err_t recorder_pause(int minutes);
// Recording hours: when on, record only between start and end (minutes after
// midnight; the window may run past midnight). Until the clock is known the recorder records.
esp_err_t recorder_set_schedule(bool on, int start_min, int end_min);
void recorder_get_schedule(bool *on, int *start_min, int *end_min);
// The recording retention will delete next ("" if none can be deleted).
// True if the recording has a keep-marker, or if the card could not say (fail safe).
bool recorder_is_protected(const char *wav_path);
void recorder_oldest(char *out, size_t len);
// Remove a day folder's leftovers once it holds no recordings.
void recorder_tidy_day(const char *day_dir);

// Repair any file left open by a power cut, then start recording. Needs the SD card mounted.
esp_err_t recorder_start(void);
void recorder_get_status(recorder_status_t *out);
// Fill a REC_WAV_HEADER-byte header describing data_bytes of audio.
void recorder_wav_header(uint8_t *header, uint32_t data_bytes);
#ifdef CONFIG_SHED_TEST_HOOKS
// Test builds only: make the next `count` card operations of one kind fail.
// kind: 'w' audio write, 'i' free-space query, 'u' delete, 's' save (fsync).
void recorder_test_fail(char kind, int count);
#endif

// Also copy captured audio (left channel, 48 kHz mono 16-bit) into this buffer for
// live listening; NULL turns the copy off. Never blocks capture: if the buffer is
// full the audio is simply not copied.
void recorder_set_live_sink(StreamBufferHandle_t sink);
// A second copy of the same audio (left channel, 48 kHz) for the speech marker. Never waited for.
void recorder_set_speech_sink(StreamBufferHandle_t sink);
// How much audio the speech marker has missed by being behind (the recording is unaffected).
uint32_t recorder_speech_missed_ms(void);
