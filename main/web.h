#pragma once
#include <stdbool.h>
#include "esp_http_server.h"

// Local web interface: sign-in, status, browse/play/download/protect recordings.
void web_start(void);
// True if the request carries a valid session cookie.
bool web_authed(httpd_req_t *req);
// Why the board last started, in plain words.
const char *web_restart_reason(void);
// Keep downloads from starting (after letting any in progress finish), and allow them
// again. For work that needs the internal memory downloads would otherwise use.
void web_hold_downloads(bool hold);
// True once, if a card format was requested before the last restart.
bool web_take_format_request(void);
