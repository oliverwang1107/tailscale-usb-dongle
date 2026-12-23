// Limits how much data forwarded TCP connections keep on the way (CONFIG_DONGLE_TCPWIN). Internal to dongle_net;
// lwIP thread only, except where noted.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "dongle_net.h"
#include "lwip/pbuf.h"

#define DONGLE_TCPWIN_FLOWS     128     // connections followed at the same time (NAPT holds 512)
#define DONGLE_TCPWIN_PEERS     8       // peers whose round-trip time is remembered
#define DONGLE_TCPWIN_TICK_MS   500     // how often it is decided which connections are large transfers
#define DONGLE_TCPWIN_BULK      16384   // payload bytes per tick, both directions, that make one
#define DONGLE_TCPWIN_FLOOR     3720    // a window is never lowered below three segments (3 * 1240)
#define DONGLE_TCPWIN_USB_MS    3       // round trip stick - PC, not part of the measured one

// Every packet the D28 rules let through, with the PC's own address and port in it: before NAPT towards the tunnel,
// after NAPT towards the PC. p->payload is the IPv4 header. Changes nothing but the window and the TCP checksum.
void dongle_tcpwin_packet(struct pbuf *p, bool from_pc);
void dongle_tcpwin_get_stats(dongle_fwd_stats_t *out);  // any task

// Console command "lat" (dongle_lat_cmd.c).
void dongle_lat_cmd_start(void);
