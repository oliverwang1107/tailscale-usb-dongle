// Uplink supervisor: decides when to probe the uplink and when MicroLink has to connect again.
// Pure logic: no ESP-IDF, no clock of its own. dongle_link.c feeds it; tested in test/host/test_reliab.c.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#define LINK_SUP_PROBE_OK_MS      5000    // between probes while the uplink answers
#define LINK_SUP_PROBE_FAST_MS    1000    // between probes otherwise
#define LINK_SUP_PROBE_SLOW_MS    3000    // the same after LINK_SUP_FAST_FOR_MS without an answer
#define LINK_SUP_FAST_FOR_MS     60000
#define LINK_SUP_DOUBT_MS         6500    // no answer for this long: probe fast, ask the second server too
#define LINK_SUP_LOST_MS         10000    // no answer for this long: the uplink is gone
#define LINK_SUP_BLIND_MS        10000    // link up, no answer at all: maybe UDP is blocked, reconnect once anyway
#define LINK_SUP_SLOW_START_MS    3000    // first answer after boot later than this: MicroLink has failed once already
#define LINK_SUP_PORT_FRESH_MS   20000    // a mapped port is compared only with an answer at most this old
#define LINK_SUP_HOLD_MS         10000    // between two reconnects
#define LINK_SUP_HOLD_MAX_MS    600000    // the same if the public address keeps changing (doubles)

typedef enum {
    LINK_SUP_NO_LINK,       // USB link down (unplugged, suspended, host driver closed)
    LINK_SUP_WAIT,          // USB link up, no answer yet
    LINK_SUP_OK,
    LINK_SUP_DOUBT,
    LINK_SUP_LOST,          // USB link up, the host has no way to the internet
} link_sup_state_t;

typedef enum {
    LINK_SUP_NONE,
    LINK_SUP_BACK,          // the uplink answers again
    LINK_SUP_CHANGED,       // it answers, but we have another public address: every connection is dead
    LINK_SUP_BLIND,         // USB link is back and nothing answers our probes
} link_sup_reason_t;

typedef struct {
    bool probe;             // send a probe now
    bool both;              // ... to the second server as well
    link_sup_reason_t reconnect;
} link_sup_action_t;

typedef struct {
    link_sup_state_t state;
    bool booting;                   // the USB link has not been lost since boot
    bool blind_done;
    uint32_t connects_at_loss;      // MicroLink's "connected" count up to which every connection is known to be dead
    int64_t since_ms;               // state entered
    int64_t last_answer_ms, next_probe_ms;
    struct {
        uint32_t server, ip;
        uint16_t port;
        int64_t at_ms;
    } seen[2];                      // our public address as each server last saw it
    link_sup_reason_t pending;      // reconnect wanted, not yet allowed
    bool reconnected;               // last_reconnect_ms is valid
    int64_t last_reconnect_ms;
    uint32_t hold_ms;
} link_sup_t;

void link_sup_init(link_sup_t *s, int64_t now_ms);

// USB link. Call on every change; `flapped` if it went down and came back since the last call.
void link_sup_usb(link_sup_t *s, bool up, bool flapped, uint32_t connects, int64_t now_ms);

// A valid answer from `server` that says we are ip:port.
void link_sup_answer(link_sup_t *s, uint32_t server, uint32_t ip, uint16_t port, uint32_t connects, int64_t now_ms);

// Call at least every 250 ms. `connects` = how often MicroLink has connected since boot.
link_sup_action_t link_sup_tick(link_sup_t *s, uint32_t connects, int64_t now_ms);

const char *link_sup_state_name(link_sup_state_t st);
const char *link_sup_reason_name(link_sup_reason_t r);
