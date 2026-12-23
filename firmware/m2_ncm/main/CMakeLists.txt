set(srcs "main.c")
if(NOT CONFIG_M2_RECOVERY_ONLY)
    list(APPEND srcs "bench_server.c")
endif()
idf_component_register(SRCS ${srcs}
                       INCLUDE_DIRS "."
                       PRIV_REQUIRES usb_recovery usb_ncm_netif esp_netif esp_event esp_timer nvs_flash lwip)
