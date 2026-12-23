// Work package nvsenc: the default NVS partition, plain or encrypted (Kconfig: DONGLE_NVS_*).
#pragma once
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Call instead of nvs_flash_init(), before anything else uses NVS.
//
// All DONGLE_NVS_* options off: nvs_flash_init(), and abort() if it fails, as main.c did before.
//
// Otherwise it looks at the partition first. ESP_OK: NVS is open. Any error: NVS is closed and nothing on the flash
// was changed that the next boot could not repair. Do not start MicroLink then: without NVS it makes new keys and
// would register a second node. Never burns an eFuse, never erases an NVS that it cannot read.
esp_err_t dongle_nvs_init(void);

// One or two log lines: encrypted or not and why, what this boot did.
void dongle_nvs_log_status(void);

#ifdef __cplusplus
}
#endif
