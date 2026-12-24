// What the stick's one LED shows. Pure logic: no ESP-IDF, no clock of its own; tested in test/host/test_reliab.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>

typedef enum {
    LED_OFF,            // no USB link: the PC sleeps, or does not use the network card
    LED_START,          // fast blink too: just powered, the PC has not taken the network card yet
    LED_NO_INTERNET,    // slow blink: the PC does not share its internet with the stick
    LED_CONNECTING,     // fast blink: on the way to the tailnet
    LED_CONNECTED,      // on: nothing else is on without a pause
    LED_ATTENTION,      // two short blinks, pause: the user has to do something (the console says what)
} led_state_t;

typedef struct {
    uint32_t uptime_s;
    bool usb_up;            // USB network link
    bool usb_was_up;        // ... at any time since boot
    bool fault;             // NVS closed, or waiting after repeated crashes
    bool uplink_known;      // the uplink watcher runs ...
    bool uplink_ok;         // ... and the internet answers it
    bool uplink_waiting;    // no answer yet since the USB link came up ...
    uint32_t waiting_s;     // ... for this long
    bool needs_user;        // no node key, login wanted, registration refused
    bool connected;         // tailnet
} led_input_t;

#define LED_START_MAX_S     15      // longer without a PC: off

#define LED_WAIT_MAX_S      8       // the first answer takes about 4 s: only after this it means "no internet"

typedef struct {
    uint8_t steady, blink;  // brightness in percent: connected; all the others
} led_levels_t;

#define LED_LEVELS_DEFAULT  ((led_levels_t){.steady = 100, .blink = 100})

led_state_t led_pick(const led_input_t *in);
// Brightness in percent, t_ms after the state began.
unsigned led_level(led_state_t st, uint32_t t_ms, led_levels_t lv);
const char *led_state_name(led_state_t st);
bool led_state_from_name(const char *name, led_state_t *out);
