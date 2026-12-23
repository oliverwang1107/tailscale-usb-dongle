# Work package nvsenc: opens the default NVS partition, plain or encrypted, and moves a plain one over.
# host_test/ holds the tests that run on the PC.
idf_component_register(SRCS "dongle_nvs.c" "nvsenc_core.c"
                       INCLUDE_DIRS "include"
                       PRIV_INCLUDE_DIRS "."
                       REQUIRES esp_common
                       PRIV_REQUIRES app_update bootloader_support efuse esp_partition esp_security esp_timer mbedtls
                                     nvs_flash nvs_sec_provider)
