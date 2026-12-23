// For firmware/nvs_enc_test only.
#pragma once
#include "nvsenc_core.h"

#ifdef __cplusplus
extern "C" {
#endif

// The NVS partition and the stage in the OTA slot that is not running. The areas are looked up on every call.
int dongle_nvs_make_io(nvsenc_io_t *io);

// XTS keys from the eFuse HMAC key (or the test key). 0: ok; otherwise *why says what is wrong.
int dongle_nvs_get_key(uint8_t key[NVSENC_KEY_LEN], const char **why);

// The result of the last dongle_nvs_init()
const nvsenc_result_t *dongle_nvs_last_result(void);

#if CONFIG_DONGLE_NVS_ENC_TEST_HOOK
// Called before every write (at most 256 bytes) and erase; not 0: the operation fails without being done.
extern int (*dongle_nvs_test_hook)(nvsenc_area_t area, uint32_t off, bool erase);
#endif

#ifdef __cplusplus
}
#endif
