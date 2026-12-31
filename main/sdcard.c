#include "sdcard.h"
#include "board.h"

#include "driver/gpio.h"
#include "driver/sdmmc_host.h"
#include "esp_check.h"
#include "esp_log.h"
#include "esp_vfs_fat.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sd_pwr_ctrl_by_on_chip_ldo.h"

static const char *TAG = "sdcard";
static sdmmc_card_t *s_card;

sdmmc_card_t *sdcard_get(void) { return s_card; }
// The card's serial number, to tell one card from another; 0 before a card is mounted.
uint32_t card_serial(void) { return s_card ? s_card->cid.serial : 0; }

esp_err_t sdcard_mount(void)
{
    // Power-cycle the card so it always starts from a known state.
    gpio_config_t io = { .mode = GPIO_MODE_OUTPUT, .pin_bit_mask = 1ULL << BOARD_SD_POWER_GPIO };
    ESP_RETURN_ON_ERROR(gpio_config(&io), TAG, "power gpio");
    gpio_set_level(BOARD_SD_POWER_GPIO, 1);
    vTaskDelay(pdMS_TO_TICKS(100));
    gpio_set_level(BOARD_SD_POWER_GPIO, 0);
    vTaskDelay(pdMS_TO_TICKS(50));

    sdmmc_host_t host = SDMMC_HOST_DEFAULT();
    host.slot = BOARD_SD_SLOT;
    host.max_freq_khz = SDMMC_FREQ_HIGHSPEED;

    sd_pwr_ctrl_ldo_config_t ldo = { .ldo_chan_id = BOARD_SD_LDO_CHANNEL };
    sd_pwr_ctrl_handle_t pwr = NULL;
    ESP_RETURN_ON_ERROR(sd_pwr_ctrl_new_on_chip_ldo(&ldo, &pwr), TAG, "LDO channel %d", BOARD_SD_LDO_CHANNEL);
    host.pwr_ctrl_handle = pwr;

    sdmmc_slot_config_t slot = SDMMC_SLOT_CONFIG_DEFAULT();
    slot.width = 4;
    slot.flags |= SDMMC_SLOT_FLAG_INTERNAL_PULLUP;

    // Never format on a failed mount: a glitch must not erase recordings.
    esp_vfs_fat_sdmmc_mount_config_t mount = {
        .format_if_mount_failed = false,
        .max_files = 16,                                     // recorder 4, downloads 3, scan, enhancement 2, and odd jobs
        .allocation_unit_size = 64 * 1024,
    };

    esp_err_t err = esp_vfs_fat_sdmmc_mount(SD_MOUNT_POINT, &host, &slot, &mount, &s_card);
    if (err != ESP_OK) {
        ESP_LOGE(TAG, "mount failed: %s%s", esp_err_to_name(err),
                 err == ESP_FAIL ? " (card found, but no FAT filesystem)" : " (no card, or card not responding)");
        s_card = NULL;
        return err;
    }
    sdmmc_card_print_info(stdout, s_card);

    uint64_t total = 0, free_bytes = 0;
    if (esp_vfs_fat_info(SD_MOUNT_POINT, &total, &free_bytes) == ESP_OK) {
        ESP_LOGI(TAG, "filesystem: %llu MB total, %llu MB free",
                 (unsigned long long)(total >> 20), (unsigned long long)(free_bytes >> 20));
    }
    return ESP_OK;
}

esp_err_t sdcard_format(void)
{
    esp_vfs_fat_mount_config_t cfg = {
        .format_if_mount_failed = false,
        .max_files = 16,                                     // recorder 4, downloads 3, scan, enhancement 2, and odd jobs
        .allocation_unit_size = 64 * 1024,
    };
    ESP_LOGW(TAG, "formatting card: everything on it will be erased");
    esp_err_t err = esp_vfs_fat_sdcard_format_cfg(SD_MOUNT_POINT, s_card, &cfg);
    ESP_LOGI(TAG, "RESULT format: %s", esp_err_to_name(err));
    return err;
}
