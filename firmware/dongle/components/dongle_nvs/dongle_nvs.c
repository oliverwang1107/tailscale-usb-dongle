// Work package nvsenc: ESP-IDF side of nvsenc_core.c. See include/dongle_nvs.h and nvsenc_core.h.
#include "dongle_nvs.h"
#include <inttypes.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "esp_efuse.h"
#include "esp_efuse_chip.h"
#include "esp_hmac.h"
#include "esp_image_format.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_timer.h"
#include "mbedtls/platform_util.h"
#include "nvs_flash.h"
#include "private/nvs_sec_provider_private.h"   // EKEY_SEED, TKEY_SEED
#include "sdkconfig.h"
#include "dongle_nvs_priv.h"

#if CONFIG_NVS_ENCRYPTION
#error "Keep CONFIG_NVS_ENCRYPTION off: with it nvs_flash_init() generates a key and burns it into an eFuse without asking"
#endif
#if CONFIG_DONGLE_NVS_ENC_TEST_KEY && (CONFIG_DONGLE_PROFILE_PRODUCT || CONFIG_DONGLE_PROFILE_TEST)
#error "DONGLE_NVS_ENC_TEST_KEY is for firmware/nvs_enc_test only: the key is public"
#endif

#if CONFIG_DONGLE_NVS_ENC || CONFIG_DONGLE_NVS_GUARD

static const char *TAG = "dongle_nvs";

static nvsenc_result_t s_res;
static const char *s_key_state = "not used";
static uint8_t s_kcv[8];
static int s_ms, s_stack_left;
static esp_err_t s_open_err;

// ---- key ----

#if CONFIG_DONGLE_NVS_ENC_TEST_KEY
int dongle_nvs_get_key(uint8_t key[NVSENC_KEY_LEN], const char **why)
{
    for (unsigned i = 0; i < NVSENC_KEY_LEN; i++) {
        key[i] = (uint8_t)(0xA5 ^ (i * 7));
    }
    *why = "INSECURE TEST KEY";
    return 0;
}
#elif CONFIG_DONGLE_NVS_ENC
static esp_err_t derive(uint8_t key[NVSENC_KEY_LEN])
{
    // The same as compute_nvs_keys_with_hmac() in ESP-IDF's nvs_sec_provider, so that its tools fit
    uint32_t seed[8];
    for (int i = 0; i < 8; i++) seed[i] = EKEY_SEED;
    esp_err_t err = esp_hmac_calculate(CONFIG_DONGLE_NVS_ENC_KEY_ID, seed, sizeof(seed), key);
    for (int i = 0; i < 8; i++) seed[i] = TKEY_SEED;
    return err != ESP_OK ? err : esp_hmac_calculate(CONFIG_DONGLE_NVS_ENC_KEY_ID, seed, sizeof(seed), key + 32);
}

int dongle_nvs_get_key(uint8_t key[NVSENC_KEY_LEN], const char **why)
{
    const esp_efuse_block_t blk = EFUSE_BLK_KEY0 + CONFIG_DONGLE_NVS_ENC_KEY_ID;
    if (esp_efuse_key_block_unused(blk)) {
        *why = "eFuse key block is empty";
        return -1;
    }
    if (esp_efuse_get_key_purpose(blk) != ESP_EFUSE_KEY_PURPOSE_HMAC_UP) {
        *why = "eFuse key block is not an HMAC_UP key";
        return -1;
    }
    if (!esp_efuse_get_key_dis_read(blk) || !esp_efuse_get_key_dis_write(blk)) {
        *why = "HMAC key is not read and write protected";
        return -1;
    }
    uint8_t again[NVSENC_KEY_LEN];
    int rc = derive(key) == ESP_OK && memcmp(key, key + 32, 32) != 0 ? 0 : -1;
    for (int i = 0; rc == 0 && i < 8; i++) {
        rc = derive(again) == ESP_OK && memcmp(key, again, sizeof(again)) == 0 ? 0 : -1;
    }
    mbedtls_platform_zeroize(again, sizeof(again));
    if (rc) mbedtls_platform_zeroize(key, NVSENC_KEY_LEN);
    *why = rc ? "HMAC peripheral gives no stable result" : "eFuse HMAC";
    return rc;
}
#else
int dongle_nvs_get_key(uint8_t key[NVSENC_KEY_LEN], const char **why)
{
    *why = "build without encryption";
    return -1;
}
#endif

// ---- flash ----

static const esp_partition_t *s_nvs, *s_slot;
static uint32_t s_stage_off;

#if CONFIG_DONGLE_NVS_ENC_TEST_HOOK
int (*dongle_nvs_test_hook)(nvsenc_area_t area, uint32_t off, bool erase);
#endif

static int fl_read(void *ctx, nvsenc_area_t area, uint32_t off, void *buf, uint32_t len)
{
    return area == NVSENC_AREA_STAGE ? esp_partition_read(s_slot, s_stage_off + off, buf, len)
                                     : esp_partition_read(s_nvs, off, buf, len);
}

static int fl_write(void *ctx, nvsenc_area_t area, uint32_t off, const void *buf, uint32_t len)
{
#if CONFIG_DONGLE_NVS_ENC_TEST_HOOK
    if (dongle_nvs_test_hook) {     // one flash page at a time, so that a test can stop between any two
        for (uint32_t i = 0, n; i < len; i += n) {
            n = len - i > 256 ? 256 : len - i;
            if (dongle_nvs_test_hook(area, off + i, false) != 0) return -1;
            const esp_err_t err = area == NVSENC_AREA_STAGE
                                      ? esp_partition_write(s_slot, s_stage_off + off + i, (const uint8_t *)buf + i, n)
                                      : esp_partition_write(s_nvs, off + i, (const uint8_t *)buf + i, n);
            if (err != ESP_OK) return err;
        }
        return 0;
    }
#endif
    return area == NVSENC_AREA_STAGE ? esp_partition_write(s_slot, s_stage_off + off, buf, len)
                                     : esp_partition_write(s_nvs, off, buf, len);
}

static int fl_erase(void *ctx, nvsenc_area_t area, uint32_t off)
{
#if CONFIG_DONGLE_NVS_ENC_TEST_HOOK
    if (dongle_nvs_test_hook && dongle_nvs_test_hook(area, off, true) != 0) return -1;
#endif
    vTaskDelay(1);      // up to 50 erases in a row: let the idle task (watchdog) run
    return area == NVSENC_AREA_STAGE ? esp_partition_erase_range(s_slot, s_stage_off + off, NVSENC_SECTOR)
                                     : esp_partition_erase_range(s_nvs, off, NVSENC_SECTOR);
}

// Does an app image in this slot reach into its last bytes from off on?
static bool image_reaches(const esp_partition_t *slot, uint32_t off)
{
    uint8_t magic = 0;
    if (esp_partition_read(slot, 0, &magic, 1) != ESP_OK) return true;
    if (magic != ESP_IMAGE_HEADER_MAGIC) return false;
    const esp_partition_pos_t pos = {.offset = slot->address, .size = slot->size};
    esp_image_metadata_t meta;
    return esp_image_get_metadata(&pos, &meta) == ESP_OK && meta.image_len > off;
}

int dongle_nvs_make_io(nvsenc_io_t *io)
{
    memset(io, 0, sizeof(*io));
    io->read = fl_read;
    io->write = fl_write;
    io->erase = fl_erase;
    s_nvs = esp_partition_find_first(ESP_PARTITION_TYPE_DATA, ESP_PARTITION_SUBTYPE_DATA_NVS, NVS_DEFAULT_PART_NAME);
    if (!s_nvs) return -1;
    io->nvs_addr = s_nvs->address;
    io->sectors = s_nvs->size / NVSENC_SECTOR;

    // The slot that holds records, in case the slots were switched in between; else the one that is not running
    const uint32_t need = s_nvs->size + NVSENC_SECTOR;
    const esp_partition_t *running = esp_ota_get_running_partition(), *pick = NULL;
    bool has_records = false;
    esp_partition_iterator_t it = esp_partition_find(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, NULL);
    for (; it && !has_records; it = esp_partition_next(it)) {
        const esp_partition_t *p = esp_partition_get(it);
        if (p->size <= need || p->size % NVSENC_SECTOR) continue;
        s_slot = p;
        s_stage_off = p->size - need;
        io->stage_ok = true;
        bool go = false, done = false;
        if (nvsenc_stage_records(io, &go, &done) != 0) {
            esp_partition_iterator_release(it);
            return -1;
        }
        has_records = go || done;
        if (has_records || p != running) pick = p;
    }
    esp_partition_iterator_release(it);
    s_slot = pick;
    s_stage_off = pick ? pick->size - need : 0;
    io->stage_ok = pick != NULL;
    io->stage_writable = pick && pick != running && (has_records || !image_reaches(pick, s_stage_off));
    return 0;
}

// ---- API ----

const nvsenc_result_t *dongle_nvs_last_result(void)
{
    return &s_res;
}

esp_err_t dongle_nvs_init(void)
{
    const int64_t t0 = esp_timer_get_time();
    nvs_sec_cfg_t cfg;
    _Static_assert(sizeof(cfg) == NVSENC_KEY_LEN, "nvs_sec_cfg_t");
    const bool have_key = dongle_nvs_get_key((uint8_t *)&cfg, &s_key_state) == 0;
    if (have_key) nvsenc_key_check_value((const uint8_t *)&cfg, s_kcv);
#if CONFIG_DONGLE_NVS_ENC_MIGRATE
    const bool may_migrate = true;
#else
    const bool may_migrate = false;
#endif
    nvsenc_io_t io;
    esp_err_t err = dongle_nvs_make_io(&io) == 0 ? ESP_OK : ESP_ERR_NOT_FOUND;
    if (err == ESP_OK && nvsenc_run(&io, have_key ? (const uint8_t *)&cfg : NULL, may_migrate, &s_res) != 0) {
        err = ESP_ERR_INVALID_STATE;
    }
    if (err == ESP_OK) {
        err = s_res.open_enc ? nvs_flash_secure_init_partition(NVS_DEFAULT_PART_NAME, &cfg) : nvs_flash_init();
    }
    mbedtls_platform_zeroize(&cfg, sizeof(cfg));
    s_open_err = err;
    s_ms = (int)((esp_timer_get_time() - t0) / 1000);
    s_stack_left = (int)uxTaskGetStackHighWaterMark(NULL);
    dongle_nvs_log_status();
    return err;
}

void dongle_nvs_log_status(void)
{
    const nvsenc_scan_t *c = &s_res.scan;
    if (s_open_err != ESP_OK) {
        ESP_LOGE(TAG, "NVS CLOSED (%s), reason: %s. Key: %s", esp_err_to_name(s_open_err), nvsenc_why_name(s_res.why),
                 s_key_state);
    } else if (s_res.open_enc) {
        ESP_LOGI(TAG, "NVS encrypted, key: %s, check value %02x%02x%02x%02x%02x%02x%02x%02x%s", s_key_state, s_kcv[0],
                 s_kcv[1], s_kcv[2], s_kcv[3], s_kcv[4], s_kcv[5], s_kcv[6], s_kcv[7],
                 s_res.migrated ? ", migrated in this boot" : "");
#if CONFIG_DONGLE_NVS_ENC
    } else {
        ESP_LOGW(TAG, "NVS NOT ENCRYPTED, reason: %s. Key: %s", nvsenc_why_name(s_res.why), s_key_state);
#endif
    }
    ESP_LOGI(TAG, "NVS at boot: %s, action %s, items plain=%" PRIu32 " encrypted=%" PRIu32 " unreadable=%" PRIu32
             ", old plain text=%d, records GO=%d DONE=%d, %d ms, stack left %d", nvsenc_class_name(c->cls),
             nvsenc_action_name(s_res.action), c->live_plain, c->live_enc, c->live_bad, c->leftover, s_res.view.go,
             s_res.view.done, s_ms, s_stack_left);
}

#else   // all options off

esp_err_t dongle_nvs_init(void)
{
    ESP_ERROR_CHECK(nvs_flash_init());
    return ESP_OK;
}

void dongle_nvs_log_status(void)
{
}
#endif
