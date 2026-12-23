cmake_minimum_required(VERSION 3.16)
# Work package nvsenc: runs components/dongle_nvs on a spare board (B or C) with dummy keys. Never on board A.
set(EXTRA_COMPONENT_DIRS "${CMAKE_CURRENT_LIST_DIR}/../dongle/components/dongle_nvs")
if(NOT NVS_TEST_KEY)
    set(NVS_TEST_KEY fixed)     # fixed: public key from the source, no eFuse needed; hmac: the key in BLOCK_KEY5
endif()
set(SDKCONFIG_DEFAULTS "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.defaults" "${CMAKE_CURRENT_LIST_DIR}/sdkconfig.key_${NVS_TEST_KEY}")
include($ENV{IDF_PATH}/tools/cmake/project.cmake)
project(nvs_enc_test)
