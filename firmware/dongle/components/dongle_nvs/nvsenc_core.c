// Work package nvsenc: see nvsenc_core.h. NVS page format: components/nvs_flash (ESP-IDF v5.5.0), nvs_page.cpp.
//
// An encrypted NVS page is a plain one in which every 32-byte entry is AES-XTS encrypted with the entry's address in
// the partition as the data unit; header and entry state bitmap stay as they are (nvs_encrypted_partition.cpp).
// So the image is made entry by entry, without the NVS library.
#include "nvsenc_core.h"
#include <stdlib.h>
#include <string.h>
#include "mbedtls/aes.h"
#include "mbedtls/platform_util.h"
#include "mbedtls/sha256.h"

#define ENTRY 32u
#define ENTRIES 126u
#define BITMAP_OFF 32u
#define DATA_OFF 64u
#define PAGE_VERSION 0xfe
#define PAGE_UNINIT 0xffffffffu
#define PAGE_ACTIVE 0xfffffffeu
#define PAGE_FULL 0xfffffffcu
#define PAGE_FREEING 0xfffffff8u
enum { ST_ERASED = 0, ST_ILLEGAL = 1, ST_WRITTEN = 2, ST_EMPTY = 3 };

// Records in the header sector of S, each in its own 256-byte flash page. More than one of each, because a boot that
// finds a record writes a fresh one before relying on it: the one it found may have been cut off while being written
// and read differently next time. For the same reason a DONE that is not valid now is overwritten with zeros before N
// is written again.
#define REC_PAGE 256u
#define REC_GO_FIRST 0u
#define REC_DONE_FIRST 8u
#define REC_PER_KIND 8u
#define REC_GO 0x214f4721u          // "!GO!"
#define REC_DONE 0x454e4f44u        // "DONE"

typedef struct {
    char magic[8];
    uint32_t kind;
    uint32_t nvs_addr;
    uint32_t nvs_size;
    uint8_t kcv[8];
    uint8_t sha[32];                // of the encrypted image
    uint32_t crc;
} record_t;
_Static_assert(sizeof(record_t) == 64, "record layout");

static const char MAGIC[8] = {'D', 'N', 'V', 'S', 'E', 'N', 'C', '1'};

#define TRIES 3

// So many erased items of ours and no live one: N was opened by a build without encryption. An encrypted N in normal
// use always has live items (the library never erases namespace entries); a power cut during the very first writes to
// a new N can leave one or two erased ones.
#define WIPED_MIN 4

static uint32_t rd32(const uint8_t *p)
{
    return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

// Same as ESP-IDF's esp_rom_crc32_le()
static uint32_t crc32(uint32_t crc, const uint8_t *p, uint32_t len)
{
    crc = ~crc;
    while (len--) {
        crc ^= *p++;
        for (int i = 0; i < 8; i++) {
            crc = (crc >> 1) ^ (0xedb88320u & (0u - (crc & 1)));
        }
    }
    return ~crc;
}

static bool all_byte(const uint8_t *p, uint32_t len, uint8_t v)
{
    while (len--) {
        if (*p++ != v) return false;
    }
    return true;
}

static int entry_crypt(mbedtls_aes_xts_context *c, int mode, uint32_t rel_addr, const uint8_t *in, uint8_t *out)
{
    uint8_t unit[16] = {0};
    memcpy(unit, &rel_addr, sizeof(rel_addr));
    return mbedtls_aes_crypt_xts(c, mode, ENTRY, unit, in, out);
}

void nvsenc_key_check_value(const uint8_t *key, uint8_t kcv[8])
{
    static const uint8_t text[ENTRY] = "dongle_nvs key check value  v1";
    uint8_t out[ENTRY] = {0};
    mbedtls_aes_xts_context c;
    mbedtls_aes_xts_init(&c);
    if (mbedtls_aes_xts_setkey_enc(&c, key, NVSENC_KEY_LEN * 8) != 0 ||
        entry_crypt(&c, MBEDTLS_AES_ENCRYPT, 0xffffffe0u, text, out) != 0) {   // no NVS entry has this address
        memset(out, 0, sizeof(out));
    }
    mbedtls_aes_xts_free(&c);
    memcpy(kcv, out, 8);
}

// ---- reading NVS pages ----

static unsigned entry_state(const uint8_t *page, unsigned i)
{
    return (page[BITMAP_OFF + i / 4] >> (i % 4 * 2)) & 3;
}

static void set_entry_erased(uint8_t *page, unsigned i)
{
    page[BITMAP_OFF + i / 4] &= (uint8_t)~(3u << (i % 4 * 2));
}

// The NVS library uses a page only if this holds; other pages count as free and are erased when needed.
static bool page_in_use(const uint8_t *page)
{
    const uint32_t st = rd32(page);
    return (st == PAGE_ACTIVE || st == PAGE_FULL || st == PAGE_FREEING) &&
           rd32(page + 28) == crc32(0xffffffffu, page + 4, 24);
}

// Number of entries of the item that starts here, 0 if this is not the first entry of a valid item
// (CRC as Item::calculateCrc32(): everything in the entry except the CRC itself)
static unsigned item_span(const uint8_t *e, unsigned index)
{
    uint32_t c = crc32(0xffffffffu, e, 4);
    c = crc32(c, e + 8, 24);
    const unsigned span = e[2];
    return c == rd32(e + 4) && span >= 1 && span <= ENTRIES - index ? span : 0;
}

static int scan_page(mbedtls_aes_xts_context *dec, uint32_t base, const uint8_t *page, nvsenc_scan_t *s)
{
    if (page[8] != PAGE_VERSION) {
        s->old_version = true;
    }
    unsigned span;
    for (unsigned i = 0; i < ENTRIES; i += span) {
        const uint8_t *e = page + DATA_OFF + i * ENTRY;
        const unsigned st = entry_state(page, i);
        span = 1;
        if (all_byte(e, ENTRY, e[0])) {
            if (st == ST_WRITTEN) s->live_bad++;
            continue;
        }
        const unsigned plain = item_span(e, i);
        unsigned enc = 0;
        if (!plain && dec && st != ST_EMPTY) {
            uint8_t d[ENTRY];
            if (entry_crypt(dec, MBEDTLS_AES_DECRYPT, base + DATA_OFF + i * ENTRY, e, d) != 0) return -1;
            enc = item_span(d, i);
            mbedtls_platform_zeroize(d, sizeof(d));
        }
        if (st != ST_WRITTEN) {
            s->dead_plain += plain != 0;
            s->dead_enc += enc != 0;
        } else {
            s->live_plain += plain != 0;
            s->live_enc += enc != 0;
            s->live_bad += !plain && !enc;
            span = plain ? plain : enc ? enc : 1;
        }
    }
    return 0;
}

int nvsenc_scan(const nvsenc_io_t *io, const uint8_t *key, nvsenc_scan_t *s)
{
    memset(s, 0, sizeof(*s));
    uint8_t *page = malloc(NVSENC_SECTOR);
    mbedtls_aes_xts_context dec;
    mbedtls_aes_xts_init(&dec);
    bool blank = true;
    int rc = page && (!key || mbedtls_aes_xts_setkey_dec(&dec, key, NVSENC_KEY_LEN * 8) == 0) ? 0 : -1;
    for (uint32_t i = 0; rc == 0 && i < io->sectors; i++) {
        rc = io->read(io->ctx, NVSENC_AREA_NVS, i * NVSENC_SECTOR, page, NVSENC_SECTOR);
        if (rc == 0 && !all_byte(page, NVSENC_SECTOR, 0xff)) {
            blank = false;
            if (page_in_use(page)) {
                rc = scan_page(key ? &dec : NULL, i * NVSENC_SECTOR, page, s);
            } else {
                s->leftover = true;
            }
        }
    }
    mbedtls_aes_xts_free(&dec);
    if (page) mbedtls_platform_zeroize(page, NVSENC_SECTOR);
    free(page);
    s->leftover |= s->dead_plain != 0;
    s->cls = blank ? NVSENC_N_BLANK
             : s->live_plain && s->live_enc ? NVSENC_N_MIXED
             : s->live_enc ? NVSENC_N_ENC
             : s->dead_enc >= WIPED_MIN ? NVSENC_N_WIPED
             : s->live_plain ? NVSENC_N_PLAIN
             : s->live_bad ? NVSENC_N_FOREIGN
                           : NVSENC_N_EMPTY;
    return rc ? -1 : 0;
}

// ---- making the image ----

static int encrypt_sector(mbedtls_aes_xts_context *enc, uint32_t base, const uint8_t *in, uint8_t *out)
{
    memset(out, 0xff, NVSENC_SECTOR);
    if (!page_in_use(in)) {
        return 0;                       // free or damaged: the library would erase it, so nothing is carried over
    }
    memcpy(out, in, DATA_OFF);
    // A power cut inside the NVS library can leave entries that are written but not marked. The library marks them
    // erased when it loads the page; do the same here, including gaps between them.
    unsigned dirty_end = 0;
    for (unsigned i = 0; i < ENTRIES; i++) {
        if (entry_state(in, i) == ST_EMPTY && !all_byte(in + DATA_OFF + i * ENTRY, ENTRY, 0xff)) dirty_end = i + 1;
    }
    for (unsigned i = 0; i < ENTRIES; i++) {
        const uint32_t off = DATA_OFF + i * ENTRY;
        const unsigned st = entry_state(in, i);
        if (st == ST_WRITTEN) {
            if (entry_crypt(enc, MBEDTLS_AES_ENCRYPT, base + off, in + off, out + off) != 0) return -1;
        } else if (st != ST_EMPTY || i < dirty_end) {
            memset(out + off, 0, ENTRY);    // erased entries keep old values readable: drop them
            set_entry_erased(out, i);
        }
    }
    return 0;
}

int nvsenc_encrypt_sector(const uint8_t *key, uint32_t rel_addr, const uint8_t *in, uint8_t *out)
{
    mbedtls_aes_xts_context enc;
    mbedtls_aes_xts_init(&enc);
    int rc = mbedtls_aes_xts_setkey_enc(&enc, key, NVSENC_KEY_LEN * 8);
    if (rc == 0) rc = encrypt_sector(&enc, rel_addr, in, out);
    mbedtls_aes_xts_free(&enc);
    return rc ? -1 : 0;
}

// Every live entry of the image, decrypted, equals the plain page.
static int check_sector(mbedtls_aes_xts_context *dec, uint32_t base, const uint8_t *plain, const uint8_t *image)
{
    if (!page_in_use(plain)) {
        return all_byte(image, NVSENC_SECTOR, 0xff) ? 0 : -1;
    }
    if (memcmp(plain, image, BITMAP_OFF) != 0) return -1;
    int rc = 0;
    uint8_t d[ENTRY];
    for (unsigned i = 0; rc == 0 && i < ENTRIES; i++) {
        const uint32_t off = DATA_OFF + i * ENTRY;
        const bool live = entry_state(plain, i) == ST_WRITTEN;
        if (live != (entry_state(image, i) == ST_WRITTEN)) {
            rc = -1;
        } else if (live) {
            rc = entry_crypt(dec, MBEDTLS_AES_DECRYPT, base + off, image + off, d);
            if (rc == 0 && memcmp(d, plain + off, ENTRY) != 0) rc = -1;
        }
    }
    mbedtls_platform_zeroize(d, sizeof(d));
    return rc ? -1 : 0;
}

// ---- flash helpers ----

static uint32_t image_off(const nvsenc_io_t *io, nvsenc_area_t area)
{
    (void)io;
    return area == NVSENC_AREA_STAGE ? NVSENC_SECTOR : 0;
}

static int area_sha(const nvsenc_io_t *io, nvsenc_area_t area, uint8_t *buf, uint8_t sha[32], bool *blank)
{
    mbedtls_sha256_context c;
    mbedtls_sha256_init(&c);
    int rc = mbedtls_sha256_starts(&c, 0);
    *blank = true;
    for (uint32_t i = 0; rc == 0 && i < io->sectors; i++) {
        rc = io->read(io->ctx, area, image_off(io, area) + i * NVSENC_SECTOR, buf, NVSENC_SECTOR);
        if (rc == 0) {
            if (*blank && !all_byte(buf, NVSENC_SECTOR, 0xff)) *blank = false;
            rc = mbedtls_sha256_update(&c, buf, NVSENC_SECTOR);
        }
    }
    if (rc == 0) rc = mbedtls_sha256_finish(&c, sha);
    mbedtls_sha256_free(&c);
    return rc ? -1 : 0;
}

static int erase_checked(const nvsenc_io_t *io, nvsenc_area_t area, uint32_t off, uint8_t *buf)
{
    for (int t = 0; t < TRIES; t++) {
        if (io->erase(io->ctx, area, off) == 0 && io->read(io->ctx, area, off, buf, NVSENC_SECTOR) == 0 &&
            all_byte(buf, NVSENC_SECTOR, 0xff)) {
            return 0;
        }
    }
    return -1;
}

// buf is scratch for reading back
static int put_sector(const nvsenc_io_t *io, nvsenc_area_t area, uint32_t off, const uint8_t *data, uint8_t *buf)
{
    for (int t = 0; t < TRIES; t++) {
        if (erase_checked(io, area, off, buf) != 0) return -1;
        if ((all_byte(data, NVSENC_SECTOR, 0xff) || io->write(io->ctx, area, off, data, NVSENC_SECTOR) == 0) &&
            io->read(io->ctx, area, off, buf, NVSENC_SECTOR) == 0 && memcmp(buf, data, NVSENC_SECTOR) == 0) {
            return 0;
        }
    }
    return -1;
}

// ---- records ----

static bool record_ok(const nvsenc_io_t *io, const record_t *r, uint32_t kind)
{
    return memcmp(r->magic, MAGIC, sizeof(MAGIC)) == 0 && r->kind == kind && r->nvs_addr == io->nvs_addr &&
           r->nvs_size == io->sectors * NVSENC_SECTOR &&
           r->crc == crc32(0xffffffffu, (const uint8_t *)r, sizeof(*r) - 4);
}

// The first valid record of a kind. out may be NULL.
static int find_record(const nvsenc_io_t *io, uint32_t kind, bool *found, record_t *out)
{
    const uint32_t first = kind == REC_GO ? REC_GO_FIRST : REC_DONE_FIRST;
    *found = false;
    for (uint32_t i = 0; i < REC_PER_KIND && !*found; i++) {
        record_t r;
        if (io->read(io->ctx, NVSENC_AREA_STAGE, (first + i) * REC_PAGE, &r, sizeof(r)) != 0) return -1;
        if (record_ok(io, &r, kind)) {
            *found = true;
            if (out) *out = r;
        }
    }
    return 0;
}

// Into the first page of its kind that is still erased. 1: no page left.
static int add_record(const nvsenc_io_t *io, uint32_t kind, const record_t *like)
{
    const uint32_t first = kind == REC_GO ? REC_GO_FIRST : REC_DONE_FIRST;
    record_t r = *like;
    memcpy(r.magic, MAGIC, sizeof(MAGIC));
    r.kind = kind;
    r.nvs_addr = io->nvs_addr;
    r.nvs_size = io->sectors * NVSENC_SECTOR;
    r.crc = crc32(0xffffffffu, (const uint8_t *)&r, sizeof(r) - 4);
    for (uint32_t i = 0; i < REC_PER_KIND; i++) {
        const uint32_t off = (first + i) * REC_PAGE;
        uint8_t b[sizeof(record_t)];
        if (io->read(io->ctx, NVSENC_AREA_STAGE, off, b, sizeof(b)) != 0) return -1;
        if (!all_byte(b, sizeof(b), 0xff)) continue;
        if (io->write(io->ctx, NVSENC_AREA_STAGE, off, &r, sizeof(r)) != 0) return -1;
        if (io->read(io->ctx, NVSENC_AREA_STAGE, off, b, sizeof(b)) != 0) return -1;
        if (memcmp(b, &r, sizeof(b)) == 0) return 0;
    }
    return 1;
}

// No scrap of a DONE may become valid while N is being written.
static int void_done(const nvsenc_io_t *io)
{
    static const uint8_t zero[sizeof(record_t)];
    for (uint32_t i = 0; i < REC_PER_KIND; i++) {
        const uint32_t off = (REC_DONE_FIRST + i) * REC_PAGE;
        uint8_t b[sizeof(record_t)];
        if (io->read(io->ctx, NVSENC_AREA_STAGE, off, b, sizeof(b)) != 0) return -1;
        if (all_byte(b, sizeof(b), 0xff) || all_byte(b, sizeof(b), 0)) continue;
        if (io->write(io->ctx, NVSENC_AREA_STAGE, off, zero, sizeof(zero)) != 0 ||
            io->read(io->ctx, NVSENC_AREA_STAGE, off, b, sizeof(b)) != 0 || !all_byte(b, sizeof(b), 0)) {
            return -1;
        }
    }
    return 0;
}

int nvsenc_stage_records(const nvsenc_io_t *io, bool *go, bool *done)
{
    *go = *done = false;
    if (!io->stage_ok) return 0;
    return find_record(io, REC_GO, go, NULL) || find_record(io, REC_DONE, done, NULL) ? -1 : 0;
}

// ---- the three steps ----

// S <- encrypt(N), then GO. N is only read.
static int step_stage(const nvsenc_io_t *io, const uint8_t *key, uint8_t *a, uint8_t *b, uint8_t *c, record_t *rec,
                      bool *go_tried)
{
    mbedtls_aes_xts_context enc, dec;
    mbedtls_sha256_context sha;
    mbedtls_aes_xts_init(&enc);
    mbedtls_aes_xts_init(&dec);
    mbedtls_sha256_init(&sha);
    // The header first: whatever is there must not be taken for a record of the image written next
    int rc = erase_checked(io, NVSENC_AREA_STAGE, 0, c);
    if (rc == 0) rc = mbedtls_aes_xts_setkey_enc(&enc, key, NVSENC_KEY_LEN * 8);
    if (rc == 0) rc = mbedtls_aes_xts_setkey_dec(&dec, key, NVSENC_KEY_LEN * 8);
    if (rc == 0) rc = mbedtls_sha256_starts(&sha, 0);
    for (uint32_t i = 0; rc == 0 && i < io->sectors; i++) {
        const uint32_t base = i * NVSENC_SECTOR;
        rc = io->read(io->ctx, NVSENC_AREA_NVS, base, a, NVSENC_SECTOR);
        if (rc == 0) rc = encrypt_sector(&enc, base, a, b);
        if (rc == 0) rc = put_sector(io, NVSENC_AREA_STAGE, image_off(io, NVSENC_AREA_STAGE) + base, b, c);
        if (rc == 0) rc = check_sector(&dec, base, a, c);           // c: read back from flash
        if (rc == 0) rc = mbedtls_sha256_update(&sha, b, NVSENC_SECTOR);
    }
    if (rc == 0) rc = mbedtls_sha256_finish(&sha, rec->sha);
    if (rc == 0) {
        uint8_t again[32];
        bool blank;
        rc = area_sha(io, NVSENC_AREA_STAGE, c, again, &blank);
        if (rc == 0 && memcmp(again, rec->sha, sizeof(again)) != 0) rc = -1;
    }
    if (rc == 0) {
        nvsenc_key_check_value(key, rec->kcv);
        *go_tried = true;
        rc = add_record(io, REC_GO, rec);
    }
    mbedtls_aes_xts_free(&enc);
    mbedtls_aes_xts_free(&dec);
    mbedtls_sha256_free(&sha);
    return rc ? -1 : 0;
}

// N <- S, then DONE. Always all sectors: one that looks right may be the one that was cut off.
static int step_copy(const nvsenc_io_t *io, const record_t *rec, uint8_t *a, uint8_t *b)
{
    int rc = 0;
    for (uint32_t i = 0; rc == 0 && i < io->sectors; i++) {
        const uint32_t base = i * NVSENC_SECTOR;
        rc = io->read(io->ctx, NVSENC_AREA_STAGE, image_off(io, NVSENC_AREA_STAGE) + base, a, NVSENC_SECTOR);
        if (rc == 0) rc = put_sector(io, NVSENC_AREA_NVS, base, a, b);
    }
    if (rc == 0) {
        uint8_t sha[32];
        bool blank;
        rc = area_sha(io, NVSENC_AREA_NVS, b, sha, &blank);
        if (rc == 0 && memcmp(sha, rec->sha, sizeof(sha)) != 0) rc = -1;
    }
    // No page left for DONE (8 cut-off attempts): N is complete and not in use yet, so erasing S is safe without it
    if (rc == 0) rc = add_record(io, REC_DONE, rec) < 0 ? -1 : 0;
    return rc ? -1 : 0;
}

// The records go last: while the image is being erased, DONE says that N is the one to use.
static int step_clean(const nvsenc_io_t *io, uint8_t *b)
{
    for (uint32_t i = io->sectors + 1; i-- > 0;) {
        if (erase_checked(io, NVSENC_AREA_STAGE, i * NVSENC_SECTOR, b) != 0) return -1;
    }
    return 0;
}

// ---- the state table ----

static nvsenc_action_t plain(nvsenc_why_t w, nvsenc_why_t *why)
{
    *why = w;
    return NVSENC_DO_OPEN_PLAIN;
}

static nvsenc_action_t refuse(nvsenc_why_t w, nvsenc_why_t *why)
{
    *why = w;
    return NVSENC_DO_REFUSE;
}

nvsenc_action_t nvsenc_decide(const nvsenc_view_t *v, nvsenc_why_t *why)
{
    *why = NVSENC_WHY_OK;
    const bool can_migrate = v->may_migrate && v->stage_ok && v->stage_writable && !v->old_version;

    if (v->done) {
        // N was complete when DONE was written, and may have been used since
        if (!v->have_key) return refuse(NVSENC_WHY_NO_KEY, why);
        if ((v->nvs_is_image && v->key_match) || v->cls == NVSENC_N_ENC) return NVSENC_DO_CLEAN;
        if (v->cls == NVSENC_N_EMPTY || v->cls == NVSENC_N_BLANK) {
            // Somebody erased N in between. Not possible by power loss, but then S is the only copy: keep it.
            return v->stage_valid ? refuse(NVSENC_WHY_ONLY_STAGE, why) : NVSENC_DO_CLEAN;
        }
        return refuse(v->cls == NVSENC_N_WIPED ? NVSENC_WHY_WIPED : NVSENC_WHY_FOREIGN, why);
    }
    if (v->go) {
        if (!v->have_key) return refuse(NVSENC_WHY_NO_KEY, why);
        if (!v->key_match) return refuse(NVSENC_WHY_STAGE_KEY, why);
        if (v->stage_valid) {
            return v->stage_writable ? NVSENC_DO_RESUME : refuse(NVSENC_WHY_STAGE_RUNNING, why);
        }
        // DONE can only be missing here if erasing the header sector was cut off. The image is erased before it.
        if (v->nvs_is_image || (v->stage_blank && v->cls == NVSENC_N_ENC)) return NVSENC_DO_CLEAN;
        return refuse(NVSENC_WHY_STAGE_LOST, why);
    }
    switch (v->cls) {
    case NVSENC_N_ENC:
        return v->have_key ? NVSENC_DO_OPEN_ENC : refuse(NVSENC_WHY_NO_KEY, why);
    case NVSENC_N_BLANK:
        return v->have_key ? NVSENC_DO_OPEN_ENC : plain(NVSENC_WHY_NO_KEY, why);
    case NVSENC_N_EMPTY:                    // nothing to lose; migrating only removes old plain text
        if (!v->have_key) return plain(NVSENC_WHY_NO_KEY, why);
        return v->leftover && can_migrate ? NVSENC_DO_MIGRATE : NVSENC_DO_OPEN_ENC;
    case NVSENC_N_PLAIN:
        if (can_migrate && v->have_key) return NVSENC_DO_MIGRATE;
        return plain(!v->have_key          ? NVSENC_WHY_NO_KEY
                     : !v->may_migrate     ? NVSENC_WHY_NOT_ALLOWED
                     : v->old_version      ? NVSENC_WHY_NVS_VERSION
                                           : NVSENC_WHY_NO_STAGE, why);
    case NVSENC_N_MIXED:
        return refuse(NVSENC_WHY_MIXED, why);
    case NVSENC_N_WIPED:
        return refuse(NVSENC_WHY_WIPED, why);
    default:
        return refuse(NVSENC_WHY_FOREIGN, why);
    }
}

int nvsenc_run(const nvsenc_io_t *io, const uint8_t *key, bool may_migrate, nvsenc_result_t *r)
{
    memset(r, 0, sizeof(*r));
    nvsenc_view_t *v = &r->view;
    record_t rec = {0};
    uint8_t *a = malloc(NVSENC_SECTOR), *b = malloc(NVSENC_SECTOR), *c = malloc(NVSENC_SECTOR);
    int rc = a && b && c ? 0 : -1;

    v->have_key = key != NULL;
    v->may_migrate = may_migrate;
    v->stage_ok = io->stage_ok;
    v->stage_writable = io->stage_writable;
    if (rc == 0 && io->stage_ok) {
        rc = find_record(io, REC_DONE, &v->done, &rec);
        if (rc == 0) {
            record_t go;
            rc = find_record(io, REC_GO, &v->go, &go);
            if (rc == 0 && v->go && !v->done) rec = go;
        }
        if (rc == 0 && (v->go || v->done)) {
            uint8_t sha[32], kcv[8] = {0};
            bool blank;
            if (key) nvsenc_key_check_value(key, kcv);
            v->key_match = key && memcmp(kcv, rec.kcv, sizeof(kcv)) == 0;
            rc = area_sha(io, NVSENC_AREA_STAGE, c, sha, &v->stage_blank);
            v->stage_valid = rc == 0 && memcmp(sha, rec.sha, sizeof(sha)) == 0;
            if (rc == 0) rc = area_sha(io, NVSENC_AREA_NVS, c, sha, &blank);
            v->nvs_is_image = rc == 0 && memcmp(sha, rec.sha, sizeof(sha)) == 0;
        }
    }
    if (rc == 0) rc = nvsenc_scan(io, key, &r->scan);
    v->cls = r->scan.cls;
    v->leftover = r->scan.leftover;
    v->old_version = r->scan.old_version;
    r->action = rc == 0 ? nvsenc_decide(v, &r->why) : refuse(NVSENC_WHY_FLASH, &r->why);

    bool to_copy = r->action == NVSENC_DO_RESUME;
    bool to_clean = r->action == NVSENC_DO_CLEAN;
    if (r->action == NVSENC_DO_MIGRATE) {
        r->t_items = r->scan.live_plain;
        bool go_tried = false;
        if (step_stage(io, key, a, b, c, &rec, &go_tried) == 0) {
            to_copy = true;
        } else {
            r->why = NVSENC_WHY_STAGE_FAILED;
            // Without GO the plain N stays the one in use. If GO did get written after all, it would win over
            // changes made to N from now on: make sure that it is gone, or stop here.
            bool go = true, done;
            r->open_plain = (!go_tried || erase_checked(io, NVSENC_AREA_STAGE, 0, c) == 0) &&
                            nvsenc_stage_records(io, &go, &done) == 0 && !go;
        }
    } else if (r->action == NVSENC_DO_RESUME) {
        rc = add_record(io, REC_GO, &rec) < 0 ? -1 : 0;     // a fresh one before N is touched
        if (rc == 0) rc = void_done(io);
        to_copy = rc == 0;
        if (rc) r->why = NVSENC_WHY_FLASH;
    } else if (r->action == NVSENC_DO_CLEAN && io->stage_writable) {
        (void)add_record(io, REC_DONE, &rec);               // a fresh one before S is erased; without it: see below
    }
    if (to_copy) {
        if (step_copy(io, &rec, a, b) == 0) {
            r->migrated = true;
            to_clean = true;
        } else {
            r->why = NVSENC_WHY_FLASH;                      // GO stays: the next boot starts the copy again
        }
    }
    if (to_clean) {
        // If this fails DONE is still there (or N is unused and complete): N may be opened, the next boot cleans
        const bool cleaned = io->stage_writable && step_clean(io, c) == 0;
        bool go = false, done = false;
        if (!cleaned && nvsenc_stage_records(io, &go, &done) != 0) go = true;
        r->open_enc = cleaned || done || !go;
        if (!r->open_enc) r->why = NVSENC_WHY_FLASH;
    }
    r->open_enc |= r->action == NVSENC_DO_OPEN_ENC;
    r->open_plain |= r->action == NVSENC_DO_OPEN_PLAIN;

    if (a) mbedtls_platform_zeroize(a, NVSENC_SECTOR);
    if (c) mbedtls_platform_zeroize(c, NVSENC_SECTOR);
    free(a);
    free(b);
    free(c);
    return r->open_enc || r->open_plain ? 0 : -1;
}

const char *nvsenc_class_name(nvsenc_class_t c)
{
    static const char *const n[] = {"blank", "empty", "plain", "encrypted", "mixed", "wiped", "foreign"};
    return (unsigned)c < sizeof(n) / sizeof(n[0]) ? n[c] : "?";
}

const char *nvsenc_action_name(nvsenc_action_t a)
{
    static const char *const n[] = {"open-plain", "open-encrypted", "migrate", "resume", "clean", "refuse"};
    return (unsigned)a < sizeof(n) / sizeof(n[0]) ? n[a] : "?";
}

const char *nvsenc_why_name(nvsenc_why_t w)
{
    static const char *const n[] = {"ok", "no-key", "migration-not-enabled", "no-stage-area", "nvs-version",
                                    "stage-failed", "foreign", "wiped-by-plain-build", "mixed", "stage-lost",
                                    "stage-other-key", "stage-in-running-slot", "only-copy-in-stage",
                                    "flash-error"};
    return (unsigned)w < sizeof(n) / sizeof(n[0]) ? n[w] : "?";
}
