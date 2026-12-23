#pragma once
#include "usb_ncm_netif.h"

esp_err_t usb_ncm_console_start(usb_ncm_console_cb_t cb, void *ctx);    // after tinyusb_driver_install()
