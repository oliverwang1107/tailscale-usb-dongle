// The status LED (CONFIG_DONGLE_LED_GPIO, on the XIAO ESP32-S3 the yellow user LED). See led_pattern.h.
#pragma once

#include "esp_err.h"
#include "led_pattern.h"

#ifdef __cplusplus
extern "C" {
#endif

// Without an LED (GPIO -1) all of these do nothing.
esp_err_t dongle_led_start(void);
// From one task only; cheap, call it whenever something may have changed.
void dongle_led_update(const led_input_t *in);
led_state_t dongle_led_state(void);
// Console: until the next reboot. Show a state for some seconds, whatever the real one is.
void dongle_led_set_levels(led_levels_t lv);
led_levels_t dongle_led_get_levels(void);
void dongle_led_show(led_state_t st, uint32_t seconds);

#ifdef __cplusplus
}
#endif
