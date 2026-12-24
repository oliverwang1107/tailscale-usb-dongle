#include "led_pattern.h"
#include <string.h>

led_state_t led_pick(const led_input_t *in)
{
    if (in->fault) return LED_ATTENTION;            // also without a PC: it explains why nothing works
    if (!in->usb_up) return !in->usb_was_up && in->uptime_s < LED_START_MAX_S ? LED_START : LED_OFF;
    const bool early = in->uplink_waiting && in->waiting_s < LED_WAIT_MAX_S;
    if (in->uplink_known && !in->uplink_ok && !early) return LED_NO_INTERNET;   // first: a login needs the internet too
    if (in->needs_user) return LED_ATTENTION;
    return in->connected ? LED_CONNECTED : LED_CONNECTING;
}

unsigned led_level(led_state_t st, uint32_t t_ms, led_levels_t lv)
{
    switch (st) {
    case LED_CONNECTED:
        return lv.steady;
    case LED_NO_INTERNET:
        return t_ms % 2000 < 1000 ? lv.blink : 0;
    case LED_START:
    case LED_CONNECTING:
        return t_ms % 300 < 150 ? lv.blink : 0;
    case LED_ATTENTION:
        t_ms %= 2000;
        return t_ms < 150 || (t_ms >= 300 && t_ms < 450) ? lv.blink : 0;
    default:
        return 0;
    }
}

static const char *const NAMES[] = {"off", "start", "no-internet", "connecting", "connected", "attention"};
#define N_STATES (sizeof(NAMES) / sizeof(NAMES[0]))

const char *led_state_name(led_state_t st)
{
    return (unsigned)st < N_STATES ? NAMES[st] : "?";
}

bool led_state_from_name(const char *name, led_state_t *out)
{
    for (unsigned i = 0; i < N_STATES; i++) {
        if (!strcmp(name, NAMES[i])) {
            *out = (led_state_t)i;
            return true;
        }
    }
    return false;
}
