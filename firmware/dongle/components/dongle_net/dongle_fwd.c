// Work package D, phase 2: which packets the stick forwards (D28), and NAPT on the USB side only (D4).
//
// With IP_FORWARD on, lwIP forwards between any two netifs. The only thing that stopped a host on the Wi-Fi LAN
// from using the stick as a router into the tailnet, or the USB host from reaching the Wi-Fi LAN, was MicroLink's
// packet filter on the tunnel side. The hooks below allow exactly two paths:
//   USB NCM -> WireGuard           the route for the destination leads into the tunnel
//   WireGuard -> USB NCM           the packet came in for our tailnet address and NAPT (ip_napt_recv, which runs
//                                  in ip4_input before the forwarding decision) has rewritten it to the host
// Everything else that lwIP would forward is dropped and counted by reason.
// D30 (dongle_mtu.c), only for packets these rules allow: TCP SYN/SYN-ACK get their MSS clamped to 1240 in both
// directions, and a DF packet from the host that does not fit the tunnel is answered with "fragmentation needed"
// (next-hop MTU 1280) instead of being forwarded.
//
// lwIP calls LWIP_HOOK_IP4_CANFORWARD before ip_data.current_input_netif is set, so LWIP_HOOK_IP4_INPUT notes the
// input netif and the original destination first. Both run in the lwIP thread only: every netif here hands its
// packets to tcpip_input and LWIP_TCPIP_CORE_LOCKING_INPUT is off (D25), so plain statics are enough.
#include <string.h>
#include "dongle_net.h"
#include "dongle_lwip_hooks.h"
#include "dongle_mtu.h"
#include "dongle_tcpwin.h"
#include "esp_log.h"
#include "esp_netif_net_stack.h"
#include "lwip/ip.h"
#include "lwip/ip4.h"
#include "lwip/lwip_napt.h"
#include "lwip/netif.h"
#include "lwip/prot/ip4.h"
#include "lwip/stats.h"
#include "lwip/tcpip.h"

#if !IP_FORWARD || !IP_NAPT
#error "dongle_net needs CONFIG_LWIP_IP_FORWARD and CONFIG_LWIP_IPV4_NAPT"
#endif
#if LWIP_TCPIP_CORE_LOCKING_INPUT
#error "D25: input must run in the lwIP thread only (the hooks keep per-packet state in statics)"
#endif

static const char *TAG = "dongle_fwd";

static struct netif *volatile s_ncm;    // set once
static struct netif *volatile s_wg;     // looked up by name in the lwIP thread; compared, never dereferenced
static struct netif *s_inp;             // lwIP thread only: input netif of the packet being processed
static u32_t s_in_dest;                 // ... and its destination before NAPT (network order)
static dongle_fwd_stats_t s;            // written in the lwIP thread only
static volatile bool s_poll_queued;

int dongle_hook_ip4_input(struct pbuf *p, struct netif *inp)
{
    s_inp = inp;
    s_in_dest = p->len >= IP_HLEN ? ((const struct ip_hdr *)p->payload)->dest.addr : 0;
    return 0;
}

static void count_mss(dongle_mss_result_t r, uint32_t *clamped)
{
    switch (r) {
    case DONGLE_MSS_CLAMPED:   (*clamped)++; break;
    case DONGLE_MSS_UNCHANGED: s.mss_unchanged++; break;
    case DONGLE_MSS_ABSENT:    s.mss_absent++; break;
    case DONGLE_MSS_MALFORMED: s.mss_malformed++; break;
    default: break;
    }
}

int dongle_hook_ip4_canforward(struct pbuf *p, u32_t dest)
{
    struct netif *const inp = s_inp, *const ncm = s_ncm, *const wg = s_wg;
    if (IP_MULTICAST(dest) || dest == 0xffffffffUL || (p->flags & (PBUF_FLAG_LLBCAST | PBUF_FLAG_LLMCAST))) {
        s.drop_bcast++;
        return 0;
    }
    if (!ncm || !inp) {
        s.drop_unready++;
        return 0;
    }
    if (inp == ncm) {
        // Same lookup as ip4_forward() does right after this hook
        struct netif *out = wg ? ip4_route_src(ip4_current_src_addr(), ip4_current_dest_addr()) : NULL;
        if (out && out == wg) {
            if (dongle_too_big_df(p, out->mtu)) {
                s.too_big_df++;
                const dongle_frag_result_t r = dongle_send_frag_needed(p, inp, out->mtu);
                s.icmp_frag_sent += r == DONGLE_FRAG_SENT;
                s.icmp_frag_ratelimited += r == DONGLE_FRAG_RATE_LIMITED;
                return 0;
            }
            count_mss(dongle_mss_clamp(p, DONGLE_MSS_MAX), &s.mss_clamped_out);
#if CONFIG_DONGLE_TCPWIN
            dongle_tcpwin_packet(p, true);
#endif
            s.ncm_to_wg++;
            return 1;
        }
        s.drop_ncm_not_wg++;
        return 0;
    }
    if (wg && inp == wg) {
        // inp is the live netif the packet came in on, so dereferencing it is safe
        if (s_in_dest == ip4_addr_get_u32(netif_ip4_addr(inp)) && lwip_htonl(dest) != s_in_dest &&
            ip4_route_src(ip4_current_src_addr(), ip4_current_dest_addr()) == ncm) {
            count_mss(dongle_mss_clamp(p, DONGLE_MSS_MAX), &s.mss_clamped_in);
#if CONFIG_DONGLE_TCPWIN
            dongle_tcpwin_packet(p, false);
#endif
            s.wg_to_ncm++;
            return 1;
        }
        s.drop_wg_not_napt++;
        return 0;
    }
    s.drop_other_in++;
    return 0;
}

// lwIP thread: find the WireGuard netif, keep NAPT on for the USB netif (it can only be switched on while the
// netif is up, so it is retried after every link change).
static void poll_in_tcpip(void *arg)
{
    (void)arg;
    s_poll_queued = false;
    struct netif *wg = NULL, *n;
    NETIF_FOREACH(n) {
        if (n->name[0] == 'w' && n->name[1] == 'g' && netif_is_up(n)) {
            wg = n;
            break;
        }
    }
    if (wg != s_wg) {
        s_wg = wg;
        ESP_LOGI(TAG, "WireGuard netif %s", wg ? "found" : "gone");
    }
    s.wg_found = wg != NULL;
    struct netif *ncm = s_ncm;
    if (ncm && netif_is_up(ncm) && !ncm->napt) {
        s.napt_enable_calls++;
        if (ip_napt_enable_netif(ncm, 1)) {
            ESP_LOGI(TAG, "NAPT on for the USB netif (timeout TCP %d s, UDP %d s, table %d)", IP_NAPT_TIMEOUT_MS_TCP / 1000,
                     IP_NAPT_TIMEOUT_MS_UDP / 1000,
                     IP_NAPT_MAX);
        } else {
            ESP_LOGW(TAG, "NAPT could not be switched on yet");
        }
    }
    s.napt_enabled = ncm && ncm->napt;
    // D4: never on the WireGuard side (MicroLink only does that when it advertises routes; it must not here)
    if (wg && wg->napt) {
        ESP_LOGE(TAG, "NAPT is on for the WireGuard netif: host -> tailnet would not be translated");
    }
}

void dongle_fwd_poll(void)
{
    if (s_ncm && !s_poll_queued) {
        s_poll_queued = true;
        if (tcpip_callback(poll_in_tcpip, NULL) != ERR_OK) {
            s_poll_queued = false;
        }
    }
}

esp_err_t dongle_fwd_start(esp_netif_t *ncm)
{
    struct netif *n = esp_netif_get_netif_impl(ncm);
    if (!n) {
        return ESP_ERR_INVALID_ARG;
    }
    s_ncm = n;
    _Static_assert(IP_NAPT_TIMEOUT_MS_UDP >= 60000, "D5: NAPT UDP timeout must be at least 60 s");
#if IP_NAPT_TIMEOUT_MS_TCP < 7440000
#warning "D35: NAPT TCP timeout below 2 h 4 min (RFC 5382): idle SSH sessions will hang. Only for tests."
#endif
    dongle_fwd_poll();
#if CONFIG_DONGLE_TCPWIN
    dongle_lat_cmd_start();
#endif
    return ESP_OK;
}

void dongle_fwd_get_stats(dongle_fwd_stats_t *out)
{
    *out = s;   // 32-bit counters, each read atomically; a snapshot across them is not needed
#if CONFIG_DONGLE_TCPWIN
    dongle_tcpwin_get_stats(out);
#endif
}

void dongle_napt_get_stats(dongle_napt_stats_t *out)
{
    memset(out, 0, sizeof(*out));
    out->max = IP_NAPT_MAX;
#if LWIP_STATS
    struct stats_ip_napt st;
    ip_napt_get_stats(&st);
    out->tcp = st.nr_active_tcp;
    out->udp = st.nr_active_udp;
    out->icmp = st.nr_active_icmp;
    out->evictions = st.nr_forced_evictions;
#endif
}

#if CONFIG_DONGLE_PERF
// Phase 4 measurement (dongle_perf.c): which netif a packet came in on. Compared only, never dereferenced.
struct netif *dongle_fwd_ncm_netif(void) { return s_ncm; }
struct netif *dongle_fwd_wg_netif(void) { return s_wg; }
#endif
