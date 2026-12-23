/* Host test: single-threaded; a binary semaphore is a flag. Taking one that was not given aborts (would block). */
#pragma once
#include <stdlib.h>
typedef int *SemaphoreHandle_t;
static inline SemaphoreHandle_t xSemaphoreCreateBinary(void) { return calloc(1, sizeof(int)); }
static inline int host_sem_take(SemaphoreHandle_t s) { if (!*s) abort(); *s = 0; return 1; }
static inline int host_sem_give(SemaphoreHandle_t s) { *s = 1; return 1; }
#define xSemaphoreTake(s, t) host_sem_take(s)
#define xSemaphoreGive(s) host_sem_give(s)
#define vSemaphoreDelete(s) free(s)
