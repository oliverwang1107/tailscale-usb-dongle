idf_component_register(SRCS "usb_recovery.c"
                       INCLUDE_DIRS "include"
                       PRIV_REQUIRES esp_timer esp_hw_support esp_rom esp_system hal soc log)
