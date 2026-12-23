// How long to wait before the next start after several crashes in a row (CONFIG_USB_RECOVERY_CRASH_BACKOFF).
// Pure function, tested in firmware/dongle/test/host/test_reliab.c.
#pragma once

#include <stdint.h>

// `crashes` in a row so far; the first `limit` - 1 of them restart at once, then first_s, twice that, ... up to max_s.
// limit 0 = never wait.
static inline uint32_t usb_recovery_backoff_s(uint32_t crashes, uint32_t limit, uint32_t first_s, uint32_t max_s)
{
    if (limit == 0 || crashes < limit) {
        return 0;
    }
    uint32_t d = first_s;
    for (uint32_t i = limit; i < crashes && d < max_s; i++) {
        d = d > max_s / 2 ? max_s : d * 2;
    }
    return d < max_s ? d : max_s;
}
