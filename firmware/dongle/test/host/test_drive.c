// The USB drive read back by ESP-IDF's FatFs (a different FAT implementation than tools/make_drive.py) through the
// firmware's own read function. Usage: test_drive IMAGE OUTDIR; writes every file to OUTDIR as FILE<n> and prints
// "<n> <attributes> <size> <name in UTF-8>". Run by tools/drive_host_test.py.
#include <stdio.h>
#include <stdlib.h>
#include "ff.h"
#include "diskio.h"
#include "usb_ncm_drive.h"

#define CHECK(x) do { if (!(x)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #x); fails++; } } while (0)
static int fails;
static uint8_t *img;
static size_t len;
static uint32_t sectors;

DSTATUS disk_initialize(BYTE d) { return STA_PROTECT; }
DSTATUS disk_status(BYTE d) { return STA_PROTECT; }
DRESULT disk_ioctl(BYTE d, BYTE cmd, void *buf) { return RES_OK; }
DRESULT disk_write(BYTE d, const BYTE *b, LBA_t s, UINT n) { return RES_WRPRT; }
DWORD get_fattime(void) { return 0; }
void *ff_memalloc(UINT n) { return malloc(n); }
void ff_memfree(void *p) { free(p); }
DRESULT disk_read(BYTE d, BYTE *b, LBA_t s, UINT n)
{
    // In pieces of 64 bytes, as odd as TinyUSB may ask
    for (uint32_t at = 0; at < n * 512u; at += 64) {
        if (!usb_ncm_drive_read(img, len, sectors, s, at, b + at, 64)) {
            return RES_PARERR;
        }
    }
    return RES_OK;
}

static void test_read(void)
{
    uint8_t b[1024], zero[1024] = { 0 };
    const uint32_t end = sectors * 512u;
    CHECK(usb_ncm_drive_read(img, len, sectors, 0, 0, b, 512) && !memcmp(b, img, 512));
    CHECK(usb_ncm_drive_read(img, len, sectors, 0, 500, b, 100) && !memcmp(b, img + 500, 100));
    // Across the end of the image: the rest is zeros
    memset(b, 0xEE, sizeof(b));
    CHECK(usb_ncm_drive_read(img, len - 10, sectors, 0, len - 20, b, 100) && !memcmp(b, img + len - 20, 10) && !memcmp(b + 10, zero, 90));
    CHECK(b[100] == 0xEE);
    memset(b, 0xEE, sizeof(b));
    CHECK(usb_ncm_drive_read(img, len, sectors, sectors - 1, 0, b, 512) && !memcmp(b, zero, 512) && b[512] == 0xEE);
    // Nothing outside the volume, also not where 32-bit arithmetic wraps
    CHECK(!usb_ncm_drive_read(img, len, sectors, sectors, 0, b, 1));
    CHECK(!usb_ncm_drive_read(img, len, sectors, sectors - 1, 1, b, 512));
    CHECK(usb_ncm_drive_read(img, len, sectors, 0, end, b, 0));
    CHECK(!usb_ncm_drive_read(img, len, sectors, 0x00800000u, 0, b, 512));      // * 512 = 2^32
    CHECK(!usb_ncm_drive_read(img, len, sectors, 0xFFFFFFFFu, 0xFFFFFFFFu, b, 512));

    CHECK(sectors >= len / 512 && sectors);
    CHECK(usb_ncm_drive_sectors(NULL, 0) == 0);
    CHECK(usb_ncm_drive_sectors(img, 511) == 0);
    CHECK(usb_ncm_drive_sectors(img, end) == sectors);
    CHECK(usb_ncm_drive_sectors(img, end + 1) == 0);
    memcpy(b, img, 512);
    b[511] = 0;
    CHECK(usb_ncm_drive_sectors(b, 512) == 0);
    memcpy(b, img, 512);
    b[12] = 8;                                                                  // 2048-byte sectors
    CHECK(usb_ncm_drive_sectors(b, 512) == 0);
}

int main(int argc, char **argv)
{
    FILE *f = fopen(argv[1], "rb");
    fseek(f, 0, SEEK_END);
    len = ftell(f);
    rewind(f);
    img = malloc(len);          // exactly as long as the image, as in flash
    CHECK(fread(img, 1, len, f) == len);
    fclose(f);
    sectors = usb_ncm_drive_sectors(img, len);
    test_read();

    static FATFS fs;
    FF_DIR dir;
    FILINFO fi;
    CHECK(f_mount(&fs, "", 1) == FR_OK);
    CHECK(fs.fs_type == FS_FAT12);
    char label[34] = "";
    CHECK(f_getlabel("", label, NULL) == FR_OK && !strcmp(label, "TS-DONGLE"));
    CHECK(f_opendir(&dir, "/") == FR_OK);
    for (int n = 0; f_readdir(&dir, &fi) == FR_OK && fi.fname[0]; n++) {
        FIL in;
        UINT got = 0;
        uint8_t *b = malloc(fi.fsize + 1);
        CHECK(f_open(&in, fi.fname, FA_READ) == FR_OK);
        CHECK(f_read(&in, b, fi.fsize + 1, &got) == FR_OK && got == fi.fsize);
        f_close(&in);
        char path[600];
        snprintf(path, sizeof(path), "%s/FILE%d", argv[2], n);
        f = fopen(path, "wb");
        fwrite(b, 1, got, f);
        fclose(f);
        free(b);
        printf("%d %02x %lu %s\n", n, fi.fattrib, (unsigned long)fi.fsize, fi.fname);
    }
    printf("%d failures\n", fails);
    return fails != 0;
}
