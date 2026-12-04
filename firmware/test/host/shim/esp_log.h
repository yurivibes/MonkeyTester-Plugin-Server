#pragma once
#include <stdio.h>
#include <stdlib.h>
/* Quiet unless SHIM_LOG=1. */
#define SHIM_LOG_(lvl, tag, fmt, ...)                                      \
    do {                                                                   \
        const char *_e = getenv("SHIM_LOG");                               \
        if (_e && _e[0] == '1') {                                          \
            fprintf(stderr, lvl " (%s) " fmt "\n", tag, ##__VA_ARGS__);    \
        }                                                                  \
    } while (0)
#define ESP_LOGE(tag, fmt, ...) SHIM_LOG_("E", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGW(tag, fmt, ...) SHIM_LOG_("W", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGI(tag, fmt, ...) SHIM_LOG_("I", tag, fmt, ##__VA_ARGS__)
#define ESP_LOGD(tag, fmt, ...) SHIM_LOG_("D", tag, fmt, ##__VA_ARGS__)
