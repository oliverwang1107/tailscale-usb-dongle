// Pulled into lwIP's own sources through ESP_IDF_LWIP_HOOK_FILENAME (project CMakeLists.txt). Implemented in
// dongle_fwd.c. Both hooks run in the lwIP thread only (LWIP_TCPIP_CORE_LOCKING_INPUT is off, D25).
#pragma once

#include "lwip/arch.h"

struct pbuf;
struct netif;

// Notes the input netif and the destination as it arrived, before NAPT (ip_napt_recv) may rewrite it. Never eats.
int dongle_hook_ip4_input(struct pbuf *p, struct netif *inp);
// D28: 1 = forward, 0 = drop. Only USB NCM -> WireGuard, and WireGuard -> USB NCM for packets NAPT has just
// translated back to the host.
int dongle_hook_ip4_canforward(struct pbuf *p, u32_t dest_host_order);

#define LWIP_HOOK_IP4_INPUT(p, inp)         dongle_hook_ip4_input((p), (inp))
#define LWIP_HOOK_IP4_CANFORWARD(p, addr)   dongle_hook_ip4_canforward((p), (addr))
