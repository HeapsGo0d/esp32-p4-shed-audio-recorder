// DFRobot FireBeetle 2 ESP32-P4 (DFR1237) board facts.
#pragma once

#define BOARD_SD_SLOT          0    // SDMMC slot 0, fixed pins GPIO39-44, 4-bit
#define BOARD_SD_POWER_GPIO    45   // P-FET gate: LOW = card powered, HIGH = off
#define BOARD_SD_LDO_CHANNEL   4    // on-chip LDO feeding the SD IO rail and pull-ups
#define SD_MOUNT_POINT         "/sdcard"

// On-board PDM microphone (MEMSensing MSM261DGT003, mono). Stand-in until the two ICS-43434 I2S mics are wired.
#define BOARD_PDM_CLK_GPIO     12
#define BOARD_PDM_DATA_GPIO    9

// Planned external I2S mic bus (step 2).
#define BOARD_I2S_BCLK_GPIO    20
#define BOARD_I2S_WS_GPIO      21
#define BOARD_I2S_DIN_GPIO     22
