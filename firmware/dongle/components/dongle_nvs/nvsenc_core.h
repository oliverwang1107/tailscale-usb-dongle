// Work package nvsenc: moves a plain NVS partition to an encrypted one in place, safe against power loss.
// Pure C: no ESP-IDF calls, only mbedTLS (AES-XTS, SHA-256) and the flash functions in nvsenc_io_t, so that the same
// code runs in the host tests (host_test/) and on the board (dongle_nvs.c).
//
// N = the NVS partition. S = the stage: 1 header sector + a complete encrypted image of N, at the end of the OTA slot
// that is not running. Only ciphertext is ever written to S.
//
//   records in S   who holds the truth   what a boot does
//   none           N                     N plain: write S, verify it, write GO. N encrypted: just open it.
//   GO             S                     write all of N from S again, verify, write DONE
//   DONE           N (encrypted)         erase S, then open N
//
// N is not touched before GO has been written and read back, and S is not touched before DONE has been.
#pragma once
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define NVSENC_SECTOR 4096u
#define NVSENC_KEY_LEN 64u          // as nvs_sec_cfg_t: 32 bytes E-key, 32 bytes T-key

typedef enum { NVSENC_AREA_NVS = 0, NVSENC_AREA_STAGE = 1 } nvsenc_area_t;

// Return 0 on success. Offsets are relative to the area; erase works on one 4 KB sector.
typedef struct {
    void *ctx;
    int (*read)(void *ctx, nvsenc_area_t area, uint32_t off, void *buf, uint32_t len);
    int (*write)(void *ctx, nvsenc_area_t area, uint32_t off, const void *buf, uint32_t len);
    int (*erase)(void *ctx, nvsenc_area_t area, uint32_t off);
    uint32_t nvs_addr;              // flash address of N, bound into the records
    uint32_t sectors;               // size of N in sectors; S has one more
    bool stage_ok;                  // there is a stage area to read
    bool stage_writable;            // ... which is not in the running slot and not used by an app image
} nvsenc_io_t;

// What N looks like
typedef enum {
    NVSENC_N_BLANK,                 // all 0xff
    NVSENC_N_EMPTY,                 // no live item, but not blank
    NVSENC_N_PLAIN,
    NVSENC_N_ENC,                   // encrypted with our key
    NVSENC_N_MIXED,                 // live plain and live encrypted items
    NVSENC_N_WIPED,                 // encrypted items of ours, all marked erased: a build without encryption opened N
    NVSENC_N_FOREIGN,               // items that are neither plain nor ours (without a key: anything encrypted)
} nvsenc_class_t;

typedef struct {
    nvsenc_class_t cls;
    uint32_t live_plain, live_enc, live_bad;    // items (live_bad: entries)
    uint32_t dead_plain, dead_enc;              // entries not in use whose content is still a valid item
    bool leftover;                              // old plain text can still be read (dead_plain, or a damaged page)
    bool old_version;                           // a page has another NVS format version
} nvsenc_scan_t;

typedef enum {
    NVSENC_DO_OPEN_PLAIN,           // use N without encryption
    NVSENC_DO_OPEN_ENC,
    NVSENC_DO_MIGRATE,              // S <- encrypt(N), GO, then as RESUME
    NVSENC_DO_RESUME,               // N <- S, DONE, then as CLEAN
    NVSENC_DO_CLEAN,                // erase S, open N encrypted
    NVSENC_DO_REFUSE,               // touch nothing, open nothing
} nvsenc_action_t;

typedef enum {
    NVSENC_WHY_OK = 0,
    NVSENC_WHY_NO_KEY,              // plain: the eFuse block holds no usable key
    NVSENC_WHY_NOT_ALLOWED,         // plain: migration is not enabled in this build
    NVSENC_WHY_NO_STAGE,            // plain: no room for S
    NVSENC_WHY_NVS_VERSION,         // plain: unknown NVS format version
    NVSENC_WHY_STAGE_FAILED,        // plain: S could not be written or verified; N was not touched
    NVSENC_WHY_FOREIGN,             // refuse: encrypted with another key, or damaged (or encrypted and no key here)
    NVSENC_WHY_WIPED,               // refuse: a build without encryption has opened the encrypted N
    NVSENC_WHY_MIXED,               // refuse
    NVSENC_WHY_STAGE_LOST,          // refuse: GO, but S is damaged and N is not complete
    NVSENC_WHY_STAGE_KEY,           // refuse: S was made with another key
    NVSENC_WHY_STAGE_RUNNING,       // refuse: S is in the slot that is running now
    NVSENC_WHY_ONLY_STAGE,          // refuse: DONE, but N was erased by somebody while S still holds the contents
    NVSENC_WHY_FLASH,               // refuse: flash error; the next boot tries again
} nvsenc_why_t;

typedef struct {
    bool have_key, may_migrate;
    bool stage_ok, stage_writable;
    bool go, done;                  // valid records found
    bool key_match;                 // the record was made with our key
    bool stage_valid;               // SHA-256 of the image in S matches the record
    bool stage_blank;               // the image area of S is erased
    bool nvs_is_image;              // SHA-256 of N matches the record: the copy is complete
    nvsenc_class_t cls;
    bool leftover, old_version;     // from nvsenc_scan_t
} nvsenc_view_t;

typedef struct {
    nvsenc_action_t action;         // what was decided
    nvsenc_why_t why;
    bool open_enc, open_plain;      // what the caller may open now
    bool migrated;                  // this run finished a migration
    nvsenc_view_t view;
    nvsenc_scan_t scan;
    uint32_t t_items;               // live items moved
} nvsenc_result_t;

// The state table, without side effects.
nvsenc_action_t nvsenc_decide(const nvsenc_view_t *v, nvsenc_why_t *why);

// Looks at both areas, decides, acts. key: NVSENC_KEY_LEN bytes, or NULL if there is none.
// Returns 0 if N may be opened as r->open_enc / r->open_plain say, otherwise -1 (open nothing).
int nvsenc_run(const nvsenc_io_t *io, const uint8_t *key, bool may_migrate, nvsenc_result_t *r);

// Parts of it, also used by dongle_nvs.c and the tests
int nvsenc_scan(const nvsenc_io_t *io, const uint8_t *key, nvsenc_scan_t *out);
int nvsenc_stage_records(const nvsenc_io_t *io, bool *go, bool *done);
int nvsenc_encrypt_sector(const uint8_t *key, uint32_t rel_addr, const uint8_t *in, uint8_t *out);
void nvsenc_key_check_value(const uint8_t *key, uint8_t kcv[8]);    // tells keys apart, reveals nothing about them

const char *nvsenc_class_name(nvsenc_class_t c);
const char *nvsenc_action_name(nvsenc_action_t a);
const char *nvsenc_why_name(nvsenc_why_t w);

#ifdef __cplusplus
}
#endif
