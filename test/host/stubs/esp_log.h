#pragma once
#include <stdio.h>
extern int host_verbose;
#define HOST_LOG(l, tag, ...) do { if (host_verbose) { fprintf(stderr, "    %s %s: ", l, tag); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)
#define ESP_LOGE(tag, ...) HOST_LOG("E", tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) HOST_LOG("W", tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) HOST_LOG("I", tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) do { } while (0)
