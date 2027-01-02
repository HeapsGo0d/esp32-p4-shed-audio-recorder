#pragma once
#include "esp_http_server.h"
#include "ota_confirm.h"

// Firmware update from the browser: POST /api/update with the .bin as the body.
// The new firmware boots on trial; if it does not come up healthy the bootloader
// goes back to the previous one automatically.
void ota_register(httpd_handle_t srv);
// "Dec 15 2026 17:40:02", the build time of the running firmware.
const char *ota_build(void);
// Eight characters that differ for every firmware, even two built in the same second.
const char *ota_id(void);
