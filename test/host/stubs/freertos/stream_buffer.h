#pragma once
#include "freertos/FreeRTOS.h"
typedef void *StreamBufferHandle_t;
size_t xStreamBufferSend(StreamBufferHandle_t b, const void *data, size_t len, TickType_t wait);
size_t xStreamBufferSpacesAvailable(StreamBufferHandle_t b);
