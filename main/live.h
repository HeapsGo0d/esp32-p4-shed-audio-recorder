#pragma once
#include "esp_http_server.h"

// Live listening: WebSocket at /live sends the microphone as 48 kHz mono 16-bit
// PCM in 100 ms binary frames to up to two signed-in browsers.
void live_register(httpd_handle_t srv);
