#pragma once
#include <pthread.h>
#include <stdlib.h>
#include "freertos/FreeRTOS.h"
typedef void (*TaskFunction_t)(void *);
typedef void *TaskHandle_t;
typedef struct { TaskFunction_t fn; void *arg; } shim_task_t;
static void *shim_task_main(void *p)
{
    shim_task_t t = *(shim_task_t *)p;
    free(p);
    t.fn(t.arg);
    return NULL;
}
static inline BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack,
                                     void *arg, int prio, TaskHandle_t *h)
{
    (void)name, (void)stack, (void)prio, (void)h;
    shim_task_t *t = malloc(sizeof(*t));
    pthread_t th;
    t->fn = fn;
    t->arg = arg;
    if (pthread_create(&th, NULL, shim_task_main, t) != 0) {
        free(t);
        return pdFALSE;
    }
    pthread_detach(th);
    return pdPASS;
}
