#pragma once
#include "usb_ncm_netif.h"

esp_err_t usb_ncm_console_start(usb_ncm_console_cb_t cb, void *ctx);    // after tinyusb_driver_install()

// CONFIG_TINYUSB_MSC_ENABLED only
esp_err_t usb_ncm_drive_init(const uint8_t *image, size_t len);         // before tinyusb_driver_install()
void usb_ncm_drive_mounted(void);
