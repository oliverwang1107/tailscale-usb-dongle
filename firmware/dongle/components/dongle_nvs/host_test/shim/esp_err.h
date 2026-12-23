// Host shims: just enough of ESP-IDF to compile its unchanged NVS library (components/nvs_flash/src) with MinGW.
#pragma once
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
typedef int esp_err_t;
#define ESP_OK 0
#define ESP_FAIL -1
#define ESP_ERR_NO_MEM 0x101
#define ESP_ERR_INVALID_ARG 0x102
#define ESP_ERR_INVALID_STATE 0x103
#define ESP_ERR_INVALID_SIZE 0x104
#define ESP_ERR_NOT_FOUND 0x105
#define ESP_ERR_NOT_SUPPORTED 0x106
#define ESP_ERR_TIMEOUT 0x107
#define ESP_ERR_INVALID_RESPONSE 0x108
#define ESP_ERR_INVALID_CRC 0x109
#define ESP_ERR_INVALID_VERSION 0x10A
#define ESP_ERR_NOT_FINISHED 0x10C
#define ESP_ERR_NOT_ALLOWED 0x10D
#ifdef __cplusplus
extern "C" {
#endif
const char *esp_err_to_name(esp_err_t e);
static inline size_t strlcpy(char *d, const char *s, size_t n)      // newlib has it, MinGW does not
{
    if (n) {
        strncpy(d, s, n - 1);
        d[n - 1] = 0;
    }
    return strlen(s);
}
#ifdef __cplusplus
}
#endif
