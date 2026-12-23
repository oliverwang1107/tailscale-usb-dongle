/* Host test stand-in: the console part of components/usb_ncm_netif. */
#pragma once
#include "esp_err.h"
typedef void (*usb_ncm_console_cb_t)(const char *line, void *ctx);
void usb_ncm_console_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
esp_err_t usb_ncm_console_add(const char *word, usb_ncm_console_cb_t cb, void *ctx);
#define ESP_ERROR_CHECK_WITHOUT_ABORT(x) ((void)(x))
