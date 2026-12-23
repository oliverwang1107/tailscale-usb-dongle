// When an expired node key may be thrown away and replaced. Pure function, tested in test/host/test_reliab.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define DONGLE_REKEY_AGAIN_S 600

// `done`: replacements since the control plane last accepted a key or asked for a login. A second one in a row means
// that a new key does not help, so it waits; without that the board would restart in a loop and add a device every time.
static inline bool dongle_rekey_allowed(uint32_t done, uint32_t uptime_s)
{
    return done == 0 || uptime_s >= DONGLE_REKEY_AGAIN_S;
}
