// Work package D, phase 2: the network glue between the USB NCM netif and MicroLink's WireGuard netif.
#pragma once

#include <stdbool.h>
#include <stdint.h>
#include "esp_err.h"
#include "esp_netif.h"

#ifdef __cplusplus
extern "C" {
#endif

// ---- forwarding (D28) and NAPT (D4/D5) ----

typedef struct {
    uint32_t ncm_to_wg;         // host -> tailnet, allowed
    uint32_t wg_to_ncm;         // tailnet -> host after NAPT restored the destination, allowed
    uint32_t drop_ncm_not_wg;   // from the host, but the route does not lead into the tunnel
    uint32_t drop_wg_not_napt;  // from the tunnel to an address NAPT did not translate
    uint32_t drop_other_in;     // arrived on another netif (Wi-Fi): the stick is nobody's router
    uint32_t drop_bcast;        // broadcast / multicast never forwarded
    uint32_t drop_unready;      // before dongle_fwd_start()
    uint32_t napt_enabled;      // 1 while NAPT is on for the USB netif
    uint32_t napt_enable_calls; // times it had to be switched on (once per boot, normally)
    uint32_t wg_found;          // 1 once the WireGuard netif is known
    // D30
    uint32_t mss_clamped_out;   // host -> tailnet SYN/SYN-ACK with MSS lowered to 1240
    uint32_t mss_clamped_in;    // tailnet -> host SYN/SYN-ACK with MSS lowered to 1240
    uint32_t mss_unchanged;     // SYN with MSS already <= 1240
    uint32_t mss_absent;        // SYN without MSS option (left as it is)
    uint32_t mss_malformed;     // TCP header/options malformed or truncated (left as it is)
    uint32_t too_big_df;        // DF packets from the host larger than the tunnel MTU (dropped)
    uint32_t icmp_frag_sent;    // "fragmentation needed" sent to the host
    uint32_t icmp_frag_ratelimited;
    // Window limit (CONFIG_DONGLE_TCPWIN), all zero without it
    uint32_t win_delay_ms;      // setting: delay that large transfers may add; 0 = off
    uint32_t win_lowered;       // ACKs whose receive window was lowered
    uint32_t win_untracked;     // TCP packets of connections whose start was not seen (left as they are)
    uint32_t win_flows;         // connections being followed
    uint32_t win_bulk;          // large transfers in the last half second
    uint32_t win_limit;         // bytes one connection may have on the way (last value used)
    uint32_t win_rtt_ms;        // round trip stick - peer without load (last value used)
} dongle_fwd_stats_t;

// Remember the USB netif and switch NAPT on for it as soon as it is up; re-checked by dongle_fwd_poll().
esp_err_t dongle_fwd_start(esp_netif_t *ncm);
// Call about once a second from any task: finds MicroLink's WireGuard netif ("wg") and keeps NAPT on for the
// USB netif after link changes. Asynchronous (runs in the lwIP thread).
void dongle_fwd_poll(void);
void dongle_fwd_get_stats(dongle_fwd_stats_t *out);
// Changes CONFIG_DONGLE_TCPWIN_DELAY_MS until reboot, 0 = off; any task. Only with CONFIG_DONGLE_TCPWIN.
void dongle_tcpwin_set_delay(uint32_t ms);

// NAPT table: entries in use per protocol and forced evictions (needs CONFIG_LWIP_STATS; else all zero).
typedef struct {
    uint32_t tcp, udp, icmp, evictions, max;
} dongle_napt_stats_t;
void dongle_napt_get_stats(dongle_napt_stats_t *out);

// ---- DHCP server for the bench subnet (test image, D27) ----

enum {
    DONGLE_ROUTE_OPT121 = 1 << 0,   // RFC 3442 classless static route
    DONGLE_ROUTE_OPT249 = 1 << 1,   // the same in Microsoft's private option number
};

typedef struct {
    esp_ip4_addr_t server;      // the stick, e.g. 192.168.78.1
    esp_ip4_addr_t client;      // the one address handed out, e.g. 192.168.78.2
    esp_ip4_addr_t netmask;
    esp_ip4_addr_t route_net;   // 100.64.0.0
    uint8_t route_prefix;       // 10
    uint32_t lease_s;
    unsigned routes;            // DONGLE_ROUTE_* bits; 0 = no route option
    uint16_t mtu;               // option 26 (interface MTU); 0 = not offered
} dongle_dhcps_config_t;

typedef struct {
    uint32_t discover, offer, request, ack, nak, inform, release, decline, ignored, bad;
    uint32_t asked_121, asked_249;  // last client's parameter request list contained 121 / 249
    unsigned routes;                // what is offered now
    uint16_t mtu;                   // option 26 offered now (0 = none)
    uint32_t asked_26;              // last client's parameter request list contained 26
} dongle_dhcps_stats_t;

// Never a router option, never a DNS option: the host's own internet connection must not change.
esp_err_t dongle_dhcps_start(esp_netif_t *netif, const dongle_dhcps_config_t *cfg);
void dongle_dhcps_set_routes(unsigned routes);  // takes effect at the host's next DHCP exchange
void dongle_dhcps_set_mtu(uint16_t mtu);         // same; 0 = no option 26
void dongle_dhcps_get_stats(dongle_dhcps_stats_t *out);

#ifdef __cplusplus
}
#endif
