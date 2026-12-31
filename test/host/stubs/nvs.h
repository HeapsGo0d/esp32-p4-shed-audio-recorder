#pragma once
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"
typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY, NVS_READWRITE } nvs_open_mode_t;
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out);
void nvs_close(nvs_handle_t h);
esp_err_t nvs_commit(nvs_handle_t h);
esp_err_t nvs_erase_key(nvs_handle_t h, const char *key);
esp_err_t nvs_get_blob(nvs_handle_t h, const char *key, void *out, size_t *len);
esp_err_t nvs_set_blob(nvs_handle_t h, const char *key, const void *in, size_t len);
#define NVS_NUM(T, name) esp_err_t nvs_get_##name(nvs_handle_t h, const char *key, T *out); esp_err_t nvs_set_##name(nvs_handle_t h, const char *key, T v);
NVS_NUM(uint8_t, u8) NVS_NUM(uint16_t, u16) NVS_NUM(uint32_t, u32) NVS_NUM(int64_t, i64)
