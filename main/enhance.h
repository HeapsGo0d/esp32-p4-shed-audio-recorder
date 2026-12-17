#pragma once
#include <stdbool.h>
#include "esp_err.h"

#define ENHANCE_MAX_SECONDS 120

// Start making the comparison set for `len` seconds of the recording that covers
// clock time `start` (seconds after midnight) on `day` ("2026-12-17"). One at a time.
esp_err_t enhance_start(const char *day, int start, int len);
// What it is doing, or how the last run ended; `set` is the folder under /sdcard/enh.
// `percent` and `left_s` estimate how far through it is and how long remains.
void enhance_status(bool *busy, const char **step, const char **set, int *percent, int *left_s);
