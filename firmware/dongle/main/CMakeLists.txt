# phase1_tests.c is the phase-1 test app (kept for reference, not built).
idf_component_register(SRCS "main.c" "secrets.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES microlink nvs_flash esp_wifi esp_netif esp_event esp_timer lwip
                                     bootloader_support usb_recovery usb_ncm_netif dongle_net dongle_link dongle_led dongle_dns dongle_nvs)

# Wi-Fi name, password and auth key: secrets/tailnet.env -> build/secrets/tailnet_secrets.h
# (same as firmware/m1_wifi; only secrets.c sees the generated header)
idf_build_get_property(python PYTHON)
get_filename_component(repo_root "${CMAKE_CURRENT_LIST_DIR}/../../.." ABSOLUTE)
set(secrets_env "${repo_root}/secrets/tailnet.env")
set(secrets_gen "${repo_root}/tools/gen_secrets.py")
set(secrets_h "${CMAKE_BINARY_DIR}/secrets/tailnet_secrets.h")
add_custom_command(OUTPUT "${secrets_h}"
                   COMMAND "${python}" "${secrets_gen}" --env "${secrets_env}" --out "${secrets_h}"
                   DEPENDS "${secrets_env}" "${secrets_gen}"
                   VERBATIM)
add_custom_target(dongle_secrets DEPENDS "${secrets_h}")
add_dependencies(${COMPONENT_LIB} dongle_secrets)
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_BINARY_DIR}/secrets")

# The USB drive with the Windows setup files (usb_ncm_netif's drive_image)
if(CONFIG_TINYUSB_MSC_ENABLED)
    set(drive_img "${CMAKE_BINARY_DIR}/drive/drive.img")
    set(drive_py "${CMAKE_CURRENT_LIST_DIR}/../tools/make_drive.py")
    file(GLOB drive_files CONFIGURE_DEPENDS "${repo_root}/host/windows/*.ps1" "${repo_root}/host/windows/*.cmd"
         "${CMAKE_CURRENT_LIST_DIR}/../drive/*")
    add_custom_command(OUTPUT "${drive_img}" COMMAND "${python}" "${drive_py}" "${drive_img}"
                       DEPENDS "${drive_py}" ${drive_files} VERBATIM)
    add_custom_target(dongle_drive DEPENDS "${drive_img}")
    target_add_binary_data(${COMPONENT_LIB} "${drive_img}" BINARY DEPENDS dongle_drive)
endif()
