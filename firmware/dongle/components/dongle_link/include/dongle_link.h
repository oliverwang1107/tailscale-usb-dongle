// Watches the uplink of the product image (the PC's shared connection) and makes MicroLink connect again as soon as it
// is back or has changed. Without this MicroLink finds out by its own timeouts (docs: REPORT of package reliab).
//
// A small STUN request every 5 s (every second while there is no answer) shows whether the uplink works and which
// public address we have. The USB link alone does not tell: it stays up while the PC changes its network.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "link_sup.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t ip;            // host byte order, 0 = not known
    uint16_t port;
} dongle_link_server_t;

// All of these are called from the component's own task.
typedef struct {
    void (*servers)(dongle_link_server_t out[2]);   // STUN servers; [0] is asked regularly, [1] when [0] does not answer
    const char *boot_host;                          // resolved while servers() knows none (port 3478)
    uint32_t (*connects)(void);                     // how often MicroLink has connected since boot
    esp_err_t (*reconnect)(link_sup_reason_t why);  // make all connections again; may block for a second
} dongle_link_config_t;

typedef struct {
    link_sup_state_t state;
    uint32_t probes, answers;
    uint32_t reconnects, lost, changed;     // reconnects asked for; times the uplink was lost; address changes seen
    uint32_t last_answer_s;                 // seconds ago, UINT32_MAX = never
} dongle_link_stats_t;

esp_err_t dongle_link_start(const dongle_link_config_t *cfg);
// Reconnect now, whatever the state (console). Done by the component's task: two at a time would race for the sockets.
void dongle_link_reconnect_now(void);
void dongle_link_get_stats(dongle_link_stats_t *out);

#ifdef __cplusplus
}
#endif
