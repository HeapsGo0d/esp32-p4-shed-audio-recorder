#pragma once
// Card qualification test (the step 1 milestone): paced, verified SD writes while Wi-Fi carries traffic
// and is dropped and rejoined. Controlled over HTTP:
//   GET /dev/stress/start?secs=180&kbps=1000   start a run (writes /sdcard/shedtest/stress.bin)
//   GET /dev/stress/stream?mb=50               send generated data (Wi-Fi load, no SD access)
//   GET /dev/stress/file                       download the test file (SD read + Wi-Fi)
//   GET /dev/stress/result                     text report of the current/last run
//   GET /dev/stress/cleanup                    delete the test file and folder
#include "esp_http_server.h"
void stress_register(httpd_handle_t srv);
