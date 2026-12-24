# The status LED. led_pattern.c is pure logic (host test: test/host/test_reliab.c).
idf_component_register(SRCS "dongle_led.c" "led_pattern.c"
                       INCLUDE_DIRS "include"
                       REQUIRES esp_common
                       PRIV_REQUIRES esp_driver_ledc esp_timer log)
