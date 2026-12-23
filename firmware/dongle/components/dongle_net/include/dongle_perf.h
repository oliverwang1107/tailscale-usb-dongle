// Work package D, phase 4: throughput measurement in test images (CONFIG_DONGLE_PERF). Not in the product.
#pragma once

#include "sdkconfig.h"

#if CONFIG_DONGLE_PERF
struct netif;
struct netif *dongle_fwd_ncm_netif(void);
struct netif *dongle_fwd_wg_netif(void);

void dongle_perf_start(void);   // snapshot of task run times; all counters to zero
void dongle_perf_show(void);    // CPU per task and core, per-stage times and queues since dongle_perf_start()
int dongle_perf_prio(const char *task, int prio);  // vTaskPrioritySet by task name; -1 if not found
#include <stdbool.h>
#include <stdint.h>
// set: redirect tunnel datagrams for peer endpoint peer_nbo:peer_port to ip_nbo:port (0 = off); always prints the state
void dongle_perf_relay(bool set, uint32_t ip_nbo, uint16_t port, uint32_t peer_nbo, uint16_t peer_port);
void dongle_perf_wgtos(int tos);                          // -1 = MicroLink's own
#endif
