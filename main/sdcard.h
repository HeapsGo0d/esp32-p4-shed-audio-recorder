#pragma once
#include "esp_err.h"
#include "sdmmc_cmd.h"

esp_err_t sdcard_mount(void);
sdmmc_card_t *sdcard_get(void);
// Erase the card and make a fresh FAT32 filesystem with 64 KB clusters.
esp_err_t sdcard_format(void);
