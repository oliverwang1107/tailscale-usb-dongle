/*
 * Work package nvsenc: test of components/dongle_nvs on a spare board, with dummy keys.
 *
 * Every boot calls dongle_nvs_init() as the product would, then compares the NVS with the dummy contents.
 * "fill" makes a plain NVS with those contents; the next boot (or "migrate") encrypts it.
 * Refuses to run on board A (CONFIG_NVS_ENC_TEST_FORBIDDEN_MAC) and to touch an NVS that holds anything else than
 * its own dummy contents, unless told "fill force". Never writes an eFuse.
 */
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "driver/usb_serial_jtag.h"
#include "driver/usb_serial_jtag_vfs.h"
#include "esp_attr.h"
#include "esp_efuse.h"
#include "esp_efuse_chip.h"
#include "esp_flash.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "dongle_nvs.h"
#include "dongle_nvs_priv.h"

#define PART NVS_DEFAULT_PART_NAME
#define TEST_NS "nvsenc_test"           /* marks an NVS as ours */

static const char *TAG = "nvstest";
static bool s_open;                     /* NVS is open */

/* Survives esp_restart(), not a power loss */
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    int32_t cut_at;                     /* restart before this flash operation; -1: no */
    uint32_t testing, left, done, failed;       /* "restarts" */
    uint32_t seed;
} s_rtc;
#define RTC_MAGIC 0x4e565354

static uint32_t rnd(void)
{
    s_rtc.seed ^= s_rtc.seed << 13;
    s_rtc.seed ^= s_rtc.seed >> 17;
    s_rtc.seed ^= s_rtc.seed << 5;
    return s_rtc.seed;
}

/* ---- dummy contents, the shape of what MicroLink stores ---- */

typedef struct {
    const char *ns, *key;
    uint16_t len;
} item_t;
static const item_t ITEMS[] = {
    {"microlink", "machine_pri", 32}, {"microlink", "machine_pub", 32}, {"microlink", "wg_private", 32},
    {"microlink", "wg_public", 32},   {"microlink", "disco_pri", 32},   {"microlink", "disco_pub", 32},
    {TEST_NS, "cal_data", 1904},      {"ml_peers", "tbl", 4 + 92 * 64},
};
#define N_ITEMS (sizeof(ITEMS) / sizeof(ITEMS[0]))
#define MAX_LEN (4 + 92 * 64)

/* Every value starts with this mark. Made at run time, so that the app image does not contain it. */
static void mark(char m[9])
{
    static volatile char two = 2;       /* volatile: keeps the compiler from storing the result */
    for (int i = 0; i < 8; i++) m[i] = (char)("QCAPCR##"[i] + two);
    m[8] = 0;
}

static void value(const item_t *it, uint32_t version, uint8_t *b)
{
    uint32_t x = version * 2654435761u + it->len;
    for (const char *p = it->key; *p; p++) x = x * 31 + (uint8_t)*p;
    for (unsigned i = 0; i < it->len; i++) {
        x = x * 1664525 + 1013904223;
        b[i] = (uint8_t)(x >> 24);
    }
    char m[9];
    mark(m);
    memcpy(b, m, 8);
}

static esp_err_t put(const item_t *it, uint32_t version, uint8_t *buf)
{
    nvs_handle_t h;
    esp_err_t err = nvs_open(it->ns, NVS_READWRITE, &h);
    if (err != ESP_OK) return err;
    value(it, version, buf);
    err = nvs_set_blob(h, it->key, buf, it->len);
    if (err == ESP_OK) err = nvs_commit(h);
    nvs_close(h);
    return err;
}

static int wrong_values(void)
{
    int bad = 0;
    uint8_t *want = malloc(MAX_LEN), *got = malloc(MAX_LEN);
    for (unsigned i = 0; i < N_ITEMS; i++) {
        nvs_handle_t h;
        size_t n = MAX_LEN;
        value(&ITEMS[i], 0, want);
        bool ok = nvs_open(ITEMS[i].ns, NVS_READONLY, &h) == ESP_OK;
        if (ok) {
            ok = nvs_get_blob(h, ITEMS[i].key, got, &n) == ESP_OK && n == ITEMS[i].len && !memcmp(got, want, n);
            nvs_close(h);
        }
        if (!ok) {
            bad++;
            ESP_LOGE(TAG, "VALUE %s/%s is wrong or missing", ITEMS[i].ns, ITEMS[i].key);
        }
    }
    free(want);
    free(got);
    return bad;
}

/* The mark anywhere in the whole flash = plain text left behind */
static int plain_text_places(void)
{
    enum { BLOCK = 32768 };
    char m[9];
    mark(m);
    int found = 0;
    uint32_t size = 0;
    esp_flash_get_size(NULL, &size);
    uint8_t *b = heap_caps_malloc(BLOCK + 7, MALLOC_CAP_8BIT);
    for (uint32_t a = 0; b && a < size; a += BLOCK) {
        const uint32_t n = size - a < BLOCK + 7 ? size - a : BLOCK + 7;
        if (esp_flash_read(NULL, b, a, n) != ESP_OK) {
            found = -1;
            break;
        }
        for (uint32_t i = 0; i + 8 <= n; i++) {
            if (b[i] == (uint8_t)m[0] && !memcmp(b + i, m, 8)) {
                if (found++ < 5) ESP_LOGW(TAG, "plain text at 0x%06" PRIx32, a + i);
            }
        }
        vTaskDelay(1);
    }
    free(b);
    return b ? found : -1;
}

/* The image is gone and no record is left. Pulling the plug in the very last erase can leave scraps of the header. */
static bool stage_is_gone(void)
{
    nvsenc_io_t io;
    bool go, done;
    if (dongle_nvs_make_io(&io) != 0 || !io.stage_ok || nvsenc_stage_records(&io, &go, &done) != 0 || go || done) {
        return false;
    }
    uint32_t b[64];
    for (uint32_t o = NVSENC_SECTOR; o < (io.sectors + 1) * NVSENC_SECTOR; o += sizeof(b)) {
        if (io.read(io.ctx, NVSENC_AREA_STAGE, o, b, sizeof(b)) != 0) return false;
        for (int i = 0; i < 64; i++) {
            if (b[i] != 0xffffffff) return false;
        }
    }
    return true;
}

/* ---- flash hook: count, stop or slow down ---- */

static long s_ops, s_stop_at = -1;
static int s_slow_ms;

static int hook(nvsenc_area_t area, uint32_t off, bool erase)
{
    const long op = s_ops++;
    if (s_rtc.cut_at >= 0 && op == s_rtc.cut_at) {
        s_rtc.cut_at = -1;
        esp_rom_printf("restart before flash operation %ld (%s %s 0x%05lx)\n", op, erase ? "erase" : "write",
                       area == NVSENC_AREA_STAGE ? "stage" : "nvs", (unsigned long)off);
        esp_restart();
    }
    if (s_slow_ms) {
        ESP_LOGI(TAG, "op %ld %s %s 0x%05" PRIx32, op, erase ? "erase" : "write", area == NVSENC_AREA_STAGE ? "stage" : "nvs", off);
        vTaskDelay(pdMS_TO_TICKS(s_slow_ms));
    }
    return s_stop_at >= 0 && op >= s_stop_at ? -1 : 0;
}

/* ---- steps ---- */

static void close_nvs(void)
{
    nvs_flash_deinit();
    s_open = false;
}

static esp_err_t open_as_product(void)
{
    close_nvs();
    s_ops = 0;
    const esp_err_t err = dongle_nvs_init();
    s_open = err == ESP_OK;
    return err;
}

/* All checks after a finished migration */
static bool verify(void)
{
    const nvsenc_result_t *r = dongle_nvs_last_result();
    const int bad = s_open ? wrong_values() : -1, plain = plain_text_places();
    const bool gone = stage_is_gone(), ok = s_open && r->open_enc && bad == 0 && plain == 0 && gone;
    ESP_LOGI(TAG, "%s encrypted=%d wrong_values=%d plain_text_places=%d stage_erased=%d", ok ? "PASS" : "FAIL",
             r->open_enc, bad, plain, gone);
    return ok;
}

/* Blank, or holds our dummy contents. An unfinished migration cannot be looked into: finishing it is harmless
 * whoever started it, erasing it is not. */
static bool ours(bool to_erase)
{
    nvsenc_io_t io;
    nvsenc_scan_t s;
    nvs_sec_cfg_t cfg;
    const char *why;
    bool go = false, done = false;
    if (dongle_nvs_make_io(&io) != 0 || nvsenc_stage_records(&io, &go, &done) != 0) return false;
    if (go || done) return !to_erase;
    const bool have_key = dongle_nvs_get_key((uint8_t *)&cfg, &why) == 0;
    if (nvsenc_scan(&io, have_key ? (const uint8_t *)&cfg : NULL, &s) != 0) return false;
    if (s.cls == NVSENC_N_BLANK || s.cls == NVSENC_N_EMPTY) return true;
    if (s.cls != NVSENC_N_PLAIN && s.cls != NVSENC_N_ENC) return false;
    nvs_handle_t h;
    const esp_err_t err = s.cls == NVSENC_N_ENC ? nvs_flash_secure_init_partition(PART, &cfg) : nvs_flash_init();
    const bool yes = err == ESP_OK && nvs_open(TEST_NS, NVS_READONLY, &h) == ESP_OK;
    if (yes) nvs_close(h);
    nvs_flash_deinit();
    return yes;
}

static esp_err_t erase_all(void)
{
    nvsenc_io_t io;
    if (dongle_nvs_make_io(&io) != 0 || !io.stage_ok) return ESP_FAIL;
    for (uint32_t i = 0; i <= io.sectors; i++) {
        if (io.erase(io.ctx, NVSENC_AREA_STAGE, i * NVSENC_SECTOR) != 0) return ESP_FAIL;
    }
    return nvs_flash_erase();
}

/* Plain NVS with the dummy contents, and older versions of them in erased entries */
static bool fill(void)
{
    close_nvs();
    uint8_t *buf = malloc(MAX_LEN);
    esp_err_t err = erase_all();
    if (err == ESP_OK) err = nvs_flash_init();      /* CONFIG_NVS_ENCRYPTION is off: plain */
    const item_t first = {TEST_NS, "mark", 32};
    if (err == ESP_OK) err = put(&first, 0, buf);
    for (int v = 3; err == ESP_OK && v >= 0; v--) {
        for (unsigned i = 0; err == ESP_OK && i < N_ITEMS; i++) err = put(&ITEMS[i], v, buf);
    }
    free(buf);
    const bool ok = err == ESP_OK && wrong_values() == 0;
    nvs_flash_deinit();
    ESP_LOGI(TAG, "%s plain NVS filled (%s), plain_text_places=%d", ok ? "OK" : "FAIL", esp_err_to_name(err),
             plain_text_places());
    return ok;
}

/* The flash stops working at every step-th operation, then a second attempt must finish. No restart in between. */
static void sweep(int step)
{
    const esp_partition_t *p = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, PART);
    uint8_t *img = heap_caps_malloc(p->size, MALLOC_CAP_SPIRAM);
    if (!img || !fill() || esp_partition_read(p, 0, img, p->size) != ESP_OK || open_as_product() != ESP_OK || !verify()) {
        ESP_LOGE(TAG, "SWEEP cannot start");
        free(img);
        return;
    }
    const long ops = s_ops;
    int runs = 0, failed = 0;
    ESP_LOGI(TAG, "SWEEP %ld operations, every %d", ops, step);
    for (long at = 0; at < ops; at += step) {
        close_nvs();
        bool ok = erase_all() == ESP_OK && esp_partition_write(p, 0, img, p->size) == ESP_OK;
        s_stop_at = at;
        const esp_err_t e1 = open_as_product();
        s_stop_at = -1;
        const bool plain1 = s_open && dongle_nvs_last_result()->open_plain;
        ok = ok && (e1 != ESP_OK || plain1 || dongle_nvs_last_result()->open_enc);
        ok = ok && open_as_product() == ESP_OK && verify();
        runs++;
        failed += !ok;
        ESP_LOGI(TAG, "SWEEP stop at %ld: %s", at, ok ? "ok" : "FAILED");
    }
    free(img);
    ESP_LOGI(TAG, "%s SWEEP %d runs, %d failed", failed ? "FAIL" : "PASS", runs, failed);
}

static void next_restart(void)
{
    if (!fill()) {
        ESP_LOGE(TAG, "RESTARTS stopped");
        s_rtc.testing = 0;
        return;
    }
    s_rtc.left--;
    s_rtc.cut_at = (int32_t)(rnd() % 420);
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
}

static void status(void)
{
    static const char *const P[] = {"USER", "RESERVED", "XTS_AES_256_KEY_1", "XTS_AES_256_KEY_2", "XTS_AES_128_KEY",
                                    "HMAC_DOWN_ALL", "HMAC_DOWN_JTAG", "HMAC_DOWN_DIGITAL_SIGNATURE", "HMAC_UP",
                                    "SECURE_BOOT_DIGEST0", "SECURE_BOOT_DIGEST1", "SECURE_BOOT_DIGEST2"};
    for (esp_efuse_block_t b = EFUSE_BLK_KEY0; b < EFUSE_BLK_KEY_MAX; b++) {
        const unsigned u = esp_efuse_get_key_purpose(b);
        ESP_LOGI(TAG, "EFUSE BLOCK_KEY%d %s purpose=%s read_protected=%d write_protected=%d", b - EFUSE_BLK_KEY0,
                 esp_efuse_key_block_unused(b) ? "empty" : "USED", u < 12 ? P[u] : "?", esp_efuse_get_key_dis_read(b),
                 esp_efuse_get_key_dis_write(b));
    }
    dongle_nvs_log_status();
    if (s_open) verify();
}

static void run(char *line)
{
    int n = 0;
    line[strcspn(line, "\r\n")] = 0;
    if (!*line) return;
    printf("> %s\n", line);
    if (!strcmp(line, "status")) {
        status();
    } else if (!strcmp(line, "fill") || !strcmp(line, "fill force")) {
        close_nvs();
        if (line[4] || ours(true)) {
            fill();
        } else {
            ESP_LOGE(TAG, "this NVS holds something else; \"fill force\" erases it");
        }
    } else if (!strcmp(line, "migrate")) {
        close_nvs();
        if (!ours(false)) {
            ESP_LOGE(TAG, "this NVS holds something else");
        } else if (open_as_product() == ESP_OK) {
            verify();
            ESP_LOGI(TAG, "%ld flash operations", s_ops);
        }
    } else if (sscanf(line, "slow %d", &n) == 1 && n > 0 && n <= 5000) {
        close_nvs();
        if (ours(true) && fill()) {
            s_slow_ms = n;
            ESP_LOGW(TAG, "pull the plug at any time from now on; the next boot must say PASS");
            if (open_as_product() == ESP_OK) verify();
            s_slow_ms = 0;
        }
    } else if (sscanf(line, "sweep %d", &n) == 1 && n > 0) {
        close_nvs();
        if (ours(true)) sweep(n);
    } else if (sscanf(line, "restarts %d", &n) == 1 && n > 0 && n <= 1000) {
        close_nvs();
        if (ours(true)) {
            s_rtc.testing = 1;
            s_rtc.left = n;
            s_rtc.done = s_rtc.failed = 0;
            next_restart();
        }
    } else if (!strcmp(line, "reboot")) {
        esp_restart();
    } else {
        printf("status | fill [force] | migrate | sweep <every n-th> | restarts <count> | slow <ms per operation> | reboot\n");
    }
}

void app_main(void)
{
    usb_serial_jtag_driver_config_t uc = USB_SERIAL_JTAG_DRIVER_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(usb_serial_jtag_driver_install(&uc));
    usb_serial_jtag_vfs_use_driver();

    uint8_t m[6] = {0};
    char mac[18];
    esp_read_mac(m, ESP_MAC_BASE);
    snprintf(mac, sizeof(mac), "%02x:%02x:%02x:%02x:%02x:%02x", m[0], m[1], m[2], m[3], m[4], m[5]);
    if (!strcasecmp(mac, CONFIG_NVS_ENC_TEST_FORBIDDEN_MAC)) {
        for (;;) {
            ESP_LOGE(TAG, "this board holds a real node identity: the test does nothing here");
            vTaskDelay(pdMS_TO_TICKS(5000));
        }
    }
    if (s_rtc.magic != RTC_MAGIC) {
        memset(&s_rtc, 0, sizeof(s_rtc));
        s_rtc.magic = RTC_MAGIC;
        s_rtc.cut_at = -1;
        s_rtc.seed = 0x1234567;
    }
    dongle_nvs_test_hook = hook;
#if CONFIG_DONGLE_NVS_ENC_TEST_KEY
    ESP_LOGW(TAG, "BOOT board %s, INSECURE fixed test key", mac);
#else
    ESP_LOGI(TAG, "BOOT board %s, HMAC key from eFuse BLOCK_KEY%d", mac, CONFIG_DONGLE_NVS_ENC_KEY_ID);
#endif

    if (!ours(false)) {
        s_rtc.testing = 0;
        s_rtc.cut_at = -1;
        ESP_LOGW(TAG, "this NVS holds something else: not touched. \"fill force\" erases it");
    } else {
        const esp_err_t err = open_as_product();        /* may restart in the middle, see hook() */
        s_rtc.cut_at = -1;
        if (err == ESP_OK && dongle_nvs_last_result()->scan.cls == NVSENC_N_BLANK) {
            ESP_LOGI(TAG, "NVS is blank: start with \"fill\"");
        } else {
            const bool ok = verify();
            if (s_rtc.testing) {
                s_rtc.done++;
                s_rtc.failed += !ok;
                ESP_LOGI(TAG, "RESTARTS %lu done, %lu failed, %lu left", (unsigned long)s_rtc.done,
                         (unsigned long)s_rtc.failed, (unsigned long)s_rtc.left);
                if (s_rtc.left) next_restart();
                ESP_LOGI(TAG, "%s RESTARTS", s_rtc.failed || s_rtc.left ? "FAIL" : "PASS");
                s_rtc.testing = 0;
            }
        }
    }
    char line[64];
    for (;;) {
        if (fgets(line, sizeof(line), stdin)) {
            run(line);
        } else {
            vTaskDelay(pdMS_TO_TICKS(50));
        }
    }
}
