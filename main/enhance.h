#pragma once
#include <stdbool.h>
#include "esp_err.h"

#define ENHANCE_MAX_SECONDS 120

// The speech library's models from the "model" flash partition, loaded on first use.
// Returns a srmodel_list_t pointer, or NULL if there are none.
void *enhance_models_ptr(void);
// The speech library asks for its working memory with ordinary small requests,
// which normally come from the scarce internal memory the card and Wi-Fi depend on.
// Switch this on around creating one of its models and those requests are met from
// external memory instead; switch it off again straight after.
void enhance_prefer_external(bool on);
#define enhance_models() ((srmodel_list_t *)enhance_models_ptr())

// Start making the comparison set for `len` seconds of the recording that covers
// clock time `start` (seconds after midnight) on `day` ("2026-12-17"). One at a time.
esp_err_t enhance_start(const char *day, int start, int len);
// What it is doing, or how the last run ended; `set` is the folder under /sdcard/enh.
// `percent` and `left_s` estimate how far through it is and how long remains.
void enhance_status(bool *busy, const char **step, const char **set, int *percent, int *left_s);
