/* Host shim (test/host): just enough FreeRTOS for mqtt_broker.c. */
#pragma once
#include <stdint.h>
#include <unistd.h>
typedef uint32_t TickType_t;
typedef int BaseType_t;
#define pdPASS 1
#define pdTRUE 1
#define pdFALSE 0
#define portMAX_DELAY 0xFFFFFFFFu
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
static inline void vTaskDelay(TickType_t t) { usleep((useconds_t)t * 1000); }
