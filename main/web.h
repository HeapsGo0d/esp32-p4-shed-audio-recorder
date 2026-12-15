#pragma once
#include <stdbool.h>
#include "esp_http_server.h"

// Local web interface: sign-in, status, browse/play/download/protect recordings.
void web_start(void);
// True if the request carries a valid session cookie.
bool web_authed(httpd_req_t *req);
// True once, if a card format was requested before the last restart.
bool web_take_format_request(void);
