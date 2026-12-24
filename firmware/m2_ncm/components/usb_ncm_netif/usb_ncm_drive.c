// The read-only USB drive (CONFIG_TINYUSB_MSC_ENABLED): what TinyUSB's mass storage class asks for, answered from an
// image in flash. All of it runs in the TinyUSB task.
//
// esp_tinyusb's own storage layer (tinyusb_msc.c) wants a writable partition or an SD card. It is never started, and the
// --wrap options in CMakeLists.txt keep the linker from taking its callbacks.
#include "usb_ncm_priv.h"

#if CONFIG_TINYUSB_MSC_ENABLED
#include <string.h>
#include "tinyusb.h"
#include "usb_ncm_drive.h"

static const uint8_t *s_image;
static size_t s_len;
static uint32_t s_sectors;
static bool s_ejected;      // by the user, until the stick is plugged in again

esp_err_t usb_ncm_drive_init(const uint8_t *image, size_t len)
{
    s_sectors = usb_ncm_drive_sectors(image, len);
    if (!s_sectors) {
        return ESP_ERR_INVALID_ARG;
    }
    s_image = image;
    s_len = len;
    return ESP_OK;
}

void usb_ncm_drive_mounted(void)
{
    s_ejected = false;
}

static bool ready(uint8_t lun)
{
    if (s_ejected) {
        tud_msc_set_sense(lun, SCSI_SENSE_NOT_READY, 0x3A, 0x00);   // medium not present
    }
    return !s_ejected;
}

bool __wrap_tud_msc_test_unit_ready_cb(uint8_t lun)
{
    return ready(lun);
}

void __wrap_tud_msc_capacity_cb(uint8_t lun, uint32_t *block_count, uint16_t *block_size)
{
    *block_count = s_ejected ? 0 : s_sectors;
    *block_size = USB_NCM_DRIVE_SECTOR;
}

int32_t __wrap_tud_msc_read10_cb(uint8_t lun, uint32_t lba, uint32_t offset, void *buffer, uint32_t bufsize)
{
    if (!ready(lun)) {
        return -1;
    }
    if (!usb_ncm_drive_read(s_image, s_len, s_sectors, lba, offset, buffer, bufsize)) {
        tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x21, 0x00);     // block address out of range
        return -1;
    }
    return bufsize;
}

int32_t __wrap_tud_msc_write10_cb(uint8_t lun, uint32_t lba, uint32_t offset, uint8_t *buffer, uint32_t bufsize)
{
    tud_msc_set_sense(lun, SCSI_SENSE_DATA_PROTECT, 0x27, 0x00);            // write protected
    return -1;
}

int32_t __wrap_tud_msc_scsi_cb(uint8_t lun, uint8_t const scsi_cmd[16], void *buffer, uint16_t bufsize)
{
    tud_msc_set_sense(lun, SCSI_SENSE_ILLEGAL_REQUEST, 0x20, 0x00);         // no such command
    return -1;
}

// esp_tinyusb calls these on every plug and unplug to hand its own storage over; there is none
void __wrap_msc_storage_mount_to_usb(void)
{
}

void __wrap_msc_storage_mount_to_app(void)
{
}

// These replace weak defaults in TinyUSB's msc_device.c
bool tud_msc_is_writable_cb(uint8_t lun)
{
    return false;
}

void tud_msc_inquiry_cb(uint8_t lun, uint8_t vendor_id[8], uint8_t product_id[16], uint8_t product_rev[4])
{
    memcpy(vendor_id, "ESP32   ", 8);
    memcpy(product_id, "Tailnet dongle  ", 16);
    memcpy(product_rev, "1.0 ", 4);
}

bool tud_msc_start_stop_cb(uint8_t lun, uint8_t power_condition, bool start, bool load_eject)
{
    if (load_eject) {
        s_ejected = !start;
    }
    return true;
}
#endif
