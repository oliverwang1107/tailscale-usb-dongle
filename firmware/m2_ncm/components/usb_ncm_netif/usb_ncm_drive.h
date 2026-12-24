// A small read-only FAT volume that lives in the firmware image. No ESP-IDF or TinyUSB here, so that
// firmware/dongle/tools/drive_host_test.py can run the same code on the PC.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#define USB_NCM_DRIVE_SECTOR 512u

// Size of the volume from its boot sector; 0 = not a FAT12/16 image this drive can show. The image may be shorter than
// the volume: what is missing at the end reads as zeros.
static inline uint32_t usb_ncm_drive_sectors(const uint8_t *image, size_t len)
{
    if (!image || len < USB_NCM_DRIVE_SECTOR || image[510] != 0x55 || image[511] != 0xAA ||
            (image[11] | image[12] << 8) != USB_NCM_DRIVE_SECTOR) {
        return 0;
    }
    const uint32_t sectors = image[19] | image[20] << 8;
    return len <= (size_t)sectors * USB_NCM_DRIVE_SECTOR ? sectors : 0;
}

// Copies n bytes from byte `offset` of sector `lba` on. False if any of it is outside the volume.
static inline bool usb_ncm_drive_read(const uint8_t *image, size_t len, uint32_t sectors, uint32_t lba, uint32_t offset,
                                      void *buf, uint32_t n)
{
    const uint64_t at = (uint64_t)lba * USB_NCM_DRIVE_SECTOR + offset;
    if (at + n > (uint64_t)sectors * USB_NCM_DRIVE_SECTOR) {
        return false;
    }
    const size_t have = at >= len ? 0 : len - at < n ? len - (size_t)at : n;
    if (have) {
        memcpy(buf, image + at, have);
    }
    memset((uint8_t *)buf + have, 0, n - have);
    return true;
}
