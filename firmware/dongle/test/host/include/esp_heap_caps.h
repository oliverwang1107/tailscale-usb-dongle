/* Host test stand-in: plain malloc; g_heap_fail makes the next allocations fail. */
#pragma once
#include <stdlib.h>
#define MALLOC_CAP_8BIT     (1 << 2)
#define MALLOC_CAP_SPIRAM   (1 << 10)
#define MALLOC_CAP_INTERNAL (1 << 11)
extern int g_heap_fail, g_heap_live;
static inline void *heap_caps_malloc_prefer(size_t size, size_t num, ...)
{
    (void)num;
    if (g_heap_fail) return NULL;
    g_heap_live++;
    return malloc(size);
}
static inline void heap_caps_free(void *p) { if (p) { g_heap_live--; free(p); } }
