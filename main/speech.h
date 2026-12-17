#pragma once
#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"

// Speech marking: a low-priority task listens to a copy of the audio as it is
// recorded and notes, for every 10 seconds of the day, how much of it a neural
// detector called speech. The result is rec/<day>/speech.bin, one byte per
// 10 seconds: 0 = not listened to, otherwise 1 + the percentage that was speech.
// The recorder never waits for it.
void speech_start(void);
bool speech_running(void);

// The day's marks (REC_SPEECH_BYTES of them; all zero if there are none). Use this
// rather than opening the file: today's is held open by the live task.
bool speech_read_day(const char *day, uint8_t *out);

// Mark a day's existing recordings: only the pieces that have no mark yet. One at a time.
esp_err_t speech_scan_start(const char *day);
void speech_scan_stop(void);
void speech_scan_status(bool *busy, const char **day, int *done, int *total, const char **note);
// Housekeeping for the scan; call every few seconds from a task with an ordinary stack.
void speech_housekeeping(void);
