#pragma once
#include "esp_http_server.h"

// Firmware update from the browser: POST /api/update with the .bin as the body.
// The new firmware boots on trial; if it does not come up healthy the bootloader
// goes back to the previous one automatically.
void ota_register(httpd_handle_t srv);
// Call once the recorder and web server are running: after 20 healthy seconds a
// firmware on trial is confirmed as good.
void ota_confirm_when_healthy(bool card_mounted);
// "Dec 15 2026 17:40:02", the build time of the running firmware.
const char *ota_build(void);
