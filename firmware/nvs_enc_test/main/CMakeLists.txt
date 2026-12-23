idf_component_register(SRCS "main.c"
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES dongle_nvs efuse esp_driver_usb_serial_jtag esp_hw_support esp_partition esp_system
                                     esp_timer heap nvs_flash spi_flash)
# The test uses the inside of the component (scan, flash areas, hook)
target_include_directories(${COMPONENT_LIB} PRIVATE "${CMAKE_CURRENT_LIST_DIR}/../../dongle/components/dongle_nvs")
