// Work package D, phase 3 (D30): MSS clamp and "fragmentation needed". Internal to dongle_net; lwIP thread only.
#pragma once

#include <stdbool.h>
#include "lwip/netif.h"
#include "lwip/pbuf.h"

#define DONGLE_MSS_MAX          1240    // WireGuard MTU 1280 - IPv4 header 20 - TCP header 20
#define DONGLE_FRAG_ICMP_PER_S  10      // "fragmentation needed" messages per second (and burst)

typedef enum {
    DONGLE_MSS_NOT_SYN,     // not TCP, not a SYN, or a non-first fragment: not looked at
    DONGLE_MSS_CLAMPED,     // MSS lowered to the limit
    DONGLE_MSS_UNCHANGED,   // MSS already at or below the limit
    DONGLE_MSS_ABSENT,      // SYN without an MSS option: left as it is
    DONGLE_MSS_MALFORMED,   // truncated header or malformed options: left as it is
} dongle_mss_result_t;

typedef enum {
    DONGLE_FRAG_SENT,
    DONGLE_FRAG_RATE_LIMITED,
    DONGLE_FRAG_NOT_SENT,   // not allowed by RFC 1122 (ICMP error, fragment, odd source) or out of memory
} dongle_frag_result_t;

// p->payload is the IPv4 header (as lwIP's forwarding path guarantees).
dongle_mss_result_t dongle_mss_clamp(struct pbuf *p, u16_t max_mss);
bool dongle_too_big_df(const struct pbuf *p, u16_t mtu);
dongle_frag_result_t dongle_send_frag_needed(struct pbuf *p, struct netif *in, u16_t mtu);
