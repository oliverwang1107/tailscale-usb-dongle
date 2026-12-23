/*
 * Host unit test for components/dongle_net (work package D, phase 2):
 *  - D28 forwarding hooks: what is forwarded and what is dropped, and that NAPT is switched on for the USB netif
 *    only;
 *  - the bench DHCP server: offers/acks/naks, exact option 121/249 bytes, never a router or DNS option, ignores
 *    malformed packets and packets from other netifs.
 * The real sources are compiled against ESP-IDF's lwIP headers; the lwIP and esp_netif functions they call are
 * stubbed below (single-threaded; tcpip_callback runs the call at once).
 */
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "dongle_net.h"
#include "dongle_lwip_hooks.h"
#include "lwip/ip.h"
#include "lwip/ip4.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/prot/ip4.h"
#include "lwip/prot/tcp.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"
#if CONFIG_DONGLE_TCPWIN
#include "usb_ncm_netif.h"
#endif

static int failures;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); failures++; } } while (0)

/* ---------------------------------------------------------------- stubs */

struct ip_globals ip_data;
const ip_addr_t ip_addr_any = IPADDR4_INIT(0);
struct netif *netif_list;
static struct netif *g_route;           /* what ip4_route_src() returns */

u32_t lwip_htonl(u32_t n) { return __builtin_bswap32(n); }
u16_t lwip_htons(u16_t n) { return __builtin_bswap16(n); }

struct netif *ip4_route_src(const ip4_addr_t *src, const ip4_addr_t *dest)
{
    (void)src; (void)dest;
    return g_route;
}

err_t tcpip_callback(tcpip_callback_fn fn, void *ctx)
{
    fn(ctx);
    return ERR_OK;
}

static int g_napt_calls;
int ip_napt_enable_netif(struct netif *netif, int enable)
{
    g_napt_calls++;
    if (!netif_is_up(netif)) return 0;
    netif->napt = (u8_t)enable;
    return 1;
}

void *esp_netif_get_netif_impl(esp_netif_t *e) { return e; }

static struct udp_pcb g_pcb;
static udp_recv_fn g_recv;
static const struct netif *g_bound_netif;
static struct { int n; uint8_t data[600]; size_t len; uint32_t dst; u16_t port; struct netif *nif; } g_sent;

struct udp_pcb *udp_new_ip_type(u8_t type) { (void)type; memset(&g_pcb, 0, sizeof(g_pcb)); return &g_pcb; }
err_t udp_bind(struct udp_pcb *pcb, const ip_addr_t *ip, u16_t port) { (void)ip; pcb->local_port = port; return ERR_OK; }
void udp_bind_netif(struct udp_pcb *pcb, const struct netif *netif) { (void)pcb; g_bound_netif = netif; }
void udp_recv(struct udp_pcb *pcb, udp_recv_fn recv, void *arg) { (void)pcb; (void)arg; g_recv = recv; }
void udp_remove(struct udp_pcb *pcb) { (void)pcb; }
err_t udp_sendto_if(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst, u16_t port, struct netif *nif)
{
    (void)pcb;
    g_sent.n++;
    g_sent.len = p->tot_len < sizeof(g_sent.data) ? p->tot_len : sizeof(g_sent.data);
    memcpy(g_sent.data, p->payload, g_sent.len);
    g_sent.dst = ip4_addr_get_u32(ip_2_ip4(dst));
    g_sent.port = port;
    g_sent.nif = nif;
    return ERR_OK;
}

struct pbuf *pbuf_alloc(pbuf_layer layer, u16_t length, pbuf_type type)
{
    (void)layer; (void)type;
    struct pbuf *p = calloc(1, sizeof(*p) + length);
    p->payload = (u8_t *)(p + 1);
    p->len = p->tot_len = length;
    p->ref = 1;
    return p;
}
u8_t pbuf_free(struct pbuf *p)
{
    while (p) {                     /* chains built by mk_chain() are freed link by link */
        struct pbuf *n = p->next;
        free(p);
        p = n;
    }
    return 1;
}
void pbuf_realloc(struct pbuf *p, u16_t len) { assert(len <= p->len && !p->next); p->len = p->tot_len = len; }
u16_t pbuf_copy_partial(const struct pbuf *p, void *buf, u16_t len, u16_t offset)
{
    u16_t done = 0;
    for (; p && done < len; p = p->next) {
        if (offset >= p->len) { offset = (u16_t)(offset - p->len); continue; }
        u16_t n = (u16_t)(p->len - offset);
        if (n > len - done) n = (u16_t)(len - done);
        memcpy((u8_t *)buf + done, (const u8_t *)p->payload + offset, n);
        done = (u16_t)(done + n);
        offset = 0;
    }
    return done;
}
err_t pbuf_take_at(struct pbuf *p, const void *data, u16_t len, u16_t offset)
{
    if ((u32_t)offset + len > p->tot_len) return ERR_MEM;
    u16_t done = 0;
    for (; p && done < len; p = p->next) {
        if (offset >= p->len) { offset = (u16_t)(offset - p->len); continue; }
        u16_t n = (u16_t)(p->len - offset);
        if (n > len - done) n = (u16_t)(len - done);
        memcpy((u8_t *)p->payload + offset, (const u8_t *)data + done, n);
        done = (u16_t)(done + n);
        offset = 0;
    }
    return ERR_OK;
}
u8_t pbuf_get_at(const struct pbuf *p, u16_t offset)
{
    u8_t b = 0;
    CHECK(pbuf_copy_partial(p, &b, 1, offset) == 1);
    return b;
}

u8_t ip4_addr_isbroadcast_u32(u32_t addr, const struct netif *netif) { (void)netif; return addr == 0xffffffffu; }

static u32_t g_now;
u32_t sys_now(void) { return g_now; }

/* ICMP sent by the code under test */
static struct { int n; uint8_t data[200]; u16_t len; uint32_t src, dst; u8_t proto; struct netif *nif; } g_icmp;
err_t ip4_output_if(struct pbuf *p, const ip4_addr_t *src, const ip4_addr_t *dest, u8_t ttl, u8_t tos, u8_t proto,
                    struct netif *netif)
{
    (void)ttl; (void)tos;
    g_icmp.n++;
    g_icmp.len = pbuf_copy_partial(p, g_icmp.data, sizeof(g_icmp.data), 0);
    g_icmp.src = ip4_addr_get_u32(src);
    g_icmp.dst = ip4_addr_get_u32(dest);
    g_icmp.proto = proto;
    g_icmp.nif = netif;
    return ERR_OK;
}

/* ---------------------------------------------------------------- helpers */

static uint32_t ip(u32_t a, u32_t b, u32_t c, u32_t d) { return lwip_htonl(a << 24 | b << 16 | c << 8 | d); }

static void mk_netif(struct netif *n, const char *name, uint32_t addr)
{
    memset(n, 0, sizeof(*n));
    n->name[0] = name[0];
    n->name[1] = name[1];
    ip4_addr_set_u32(ip_2_ip4(&n->ip_addr), addr);
    n->flags = NETIF_FLAG_UP | NETIF_FLAG_LINK_UP;
}

/* What ip4_input does for one packet up to the forwarding decision: the input hook sees the destination as it
 * arrived, NAPT may rewrite it (napt_dest), then ip4_forward asks the canforward hook. */
static int forward(struct netif *inp, uint32_t src, uint32_t dst, uint32_t napt_dest, struct netif *route)
{
    struct pbuf *p = pbuf_alloc(PBUF_IP, 60, PBUF_RAM);
    struct ip_hdr *h = p->payload;
    IPH_VHL_SET(h, 4, 5);
    h->src.addr = src;
    h->dest.addr = dst;
    CHECK(dongle_hook_ip4_input(p, inp) == 0);
    if (napt_dest) h->dest.addr = napt_dest;
    ip4_addr_set_u32(ip_2_ip4(&ip_data.current_iphdr_src), h->src.addr);
    ip4_addr_set_u32(ip_2_ip4(&ip_data.current_iphdr_dest), h->dest.addr);
    ip_data.current_input_netif = NULL;     /* lwIP has not set it yet at this point */
    g_route = route;
    int r = dongle_hook_ip4_canforward(p, lwip_ntohl(h->dest.addr));
    pbuf_free(p);
    return r;
}

/* ---------------------------------------------------------------- D28 */

static struct netif ncm, wg, sta;

static void test_forwarding(void)
{
    dongle_fwd_stats_t s;
    const uint32_t pc = ip(192, 168, 78, 2), wg_ip = ip(100, 101, 102, 104), peer = ip(100, 101, 102, 103);
    mk_netif(&ncm, "en", ip(192, 168, 78, 1));
    mk_netif(&wg, "wg", wg_ip);
    mk_netif(&sta, "st", ip(192, 168, 0, 50));
    ncm.next = &sta; sta.next = NULL; netif_list = &ncm;    /* no WireGuard netif yet */

    /* before start: nothing at all */
    CHECK(forward(&ncm, pc, peer, 0, &sta) == 0);
    dongle_fwd_get_stats(&s);
    CHECK(s.drop_unready == 1);

    CHECK(dongle_fwd_start((esp_netif_t *)&ncm) == ESP_OK);
    CHECK(ncm.napt == 1 && wg.napt == 0 && sta.napt == 0);  /* D4: USB side only */
    dongle_fwd_get_stats(&s);
    CHECK(s.napt_enabled == 1 && s.wg_found == 0);

    /* MicroLink not up: host -> tailnet would go out the default route (Wi-Fi): dropped */
    CHECK(forward(&ncm, pc, peer, 0, &sta) == 0);

    sta.next = &wg; dongle_fwd_poll();
    dongle_fwd_get_stats(&s);
    CHECK(s.wg_found == 1 && ncm.napt == 1 && wg.napt == 0);

    /* host -> tailnet peer through the tunnel */
    CHECK(forward(&ncm, pc, peer, 0, &wg) == 1);
    /* host -> internet / Wi-Fi LAN through the stick: no */
    CHECK(forward(&ncm, pc, ip(1, 1, 1, 1), 0, &sta) == 0);
    CHECK(forward(&ncm, pc, ip(192, 168, 0, 1), 0, &sta) == 0);
    /* host multicast / broadcast chatter (mDNS, SSDP, LLMNR) */
    CHECK(forward(&ncm, pc, ip(224, 0, 0, 251), 0, &sta) == 0);
    CHECK(forward(&ncm, pc, ip(239, 255, 255, 250), 0, &sta) == 0);

    /* reply from the peer to our tailnet address, NAPT restored the host's address (ICMP echo reply, TCP, UDP
     * look the same here) */
    CHECK(forward(&wg, peer, wg_ip, pc, &ncm) == 1);
    /* a peer sends straight to the host's private address (not translated): no */
    CHECK(forward(&wg, peer, pc, 0, &ncm) == 0);
    /* a peer sends to some other address that routes out Wi-Fi: no */
    CHECK(forward(&wg, peer, ip(192, 168, 0, 1), 0, &sta) == 0);
    /* restored, but the route does not lead to the USB side (cannot happen with NAPT on NCM; still refused) */
    CHECK(forward(&wg, peer, wg_ip, ip(192, 168, 0, 9), &sta) == 0);

    /* a host on the Wi-Fi LAN uses the stick as its router into the tailnet: no */
    CHECK(forward(&sta, ip(192, 168, 0, 9), peer, 0, &wg) == 0);
    /* ... or to the USB host */
    CHECK(forward(&sta, ip(192, 168, 0, 9), pc, 0, &ncm) == 0);

    dongle_fwd_get_stats(&s);
    CHECK(s.ncm_to_wg == 1);
    CHECK(s.wg_to_ncm == 1);
    CHECK(s.drop_ncm_not_wg == 3);      /* before wg, 1.1.1.1, 192.168.0.1 */
    CHECK(s.drop_bcast == 2);
    CHECK(s.drop_wg_not_napt == 3);
    CHECK(s.drop_other_in == 2);

    /* link down/up on USB: NAPT is switched on again by the next poll */
    ncm.napt = 0;
    ncm.flags &= (u8_t)~NETIF_FLAG_UP;
    dongle_fwd_poll();
    CHECK(ncm.napt == 0);
    ncm.flags |= NETIF_FLAG_UP;
    dongle_fwd_poll();
    CHECK(ncm.napt == 1);

    /* MicroLink re-creates its netif: the old pointer is forgotten */
    sta.next = NULL; dongle_fwd_poll();
    CHECK(forward(&ncm, pc, peer, 0, &wg) == 0);
    sta.next = &wg; dongle_fwd_poll();
    CHECK(forward(&ncm, pc, peer, 0, &wg) == 1);

    /* a runt packet in the input hook must not be read past its end */
    struct pbuf *p = pbuf_alloc(PBUF_IP, 8, PBUF_RAM);
    memset(p->payload, 0x45, 8);
    CHECK(dongle_hook_ip4_input(p, &wg) == 0);
    pbuf_free(p);
}

/* ---------------------------------------------------------------- DHCP */

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };

static size_t mk_dhcp(uint8_t *m, int type, uint32_t ciaddr, uint32_t req_ip, uint32_t server_id, bool params)
{
    memset(m, 0, 548);
    m[0] = 1; m[1] = 1; m[2] = 6;
    m[4] = 0x12; m[5] = 0x34; m[6] = 0x56; m[7] = 0x78;
    m[10] = 0x80;                                   /* broadcast flag */
    memcpy(m + 12, &ciaddr, 4);
    const uint8_t mac[6] = {0xda, 0x3b, 0xda, 0x00, 0x00, 0xa3};
    memcpy(m + 28, mac, 6);
    m[236] = 0x63; m[237] = 0x82; m[238] = 0x53; m[239] = 0x63;
    uint8_t *p = m + 240;
    *p++ = 53; *p++ = 1; *p++ = (uint8_t)type;
    if (req_ip) { *p++ = 50; *p++ = 4; memcpy(p, &req_ip, 4); p += 4; }
    if (server_id) { *p++ = 54; *p++ = 4; memcpy(p, &server_id, 4); p += 4; }
    if (params) {   /* Windows 11's list */
        static const uint8_t l[] = {1, 3, 6, 15, 31, 33, 43, 44, 46, 47, 119, 121, 249, 252};
        *p++ = 55; *p++ = sizeof(l); memcpy(p, l, sizeof(l)); p += sizeof(l);
    }
    *p++ = 255;
    return 300;
}

static void deliver(const uint8_t *m, size_t len, struct netif *from)
{
    struct pbuf *p = pbuf_alloc(PBUF_TRANSPORT, (u16_t)len, PBUF_RAM);
    memcpy(p->payload, m, len);
    ip_data.current_input_netif = from;
    ip_addr_t src = IPADDR4_INIT(0);
    g_recv(NULL, &g_pcb, p, &src, 68);  /* the callback frees p */
}

/* Returns the option's value and length, or NULL. Fails the test on a malformed option area. */
static const uint8_t *opt(int code, int *len)
{
    const uint8_t *m = g_sent.data;
    for (size_t i = 240; i < g_sent.len;) {
        int c = m[i++];
        if (c == 0) continue;
        if (c == 255) return NULL;
        if (i >= g_sent.len) break;
        int n = m[i++];
        if (i + (size_t)n > g_sent.len) { CHECK(!"option runs past the end"); return NULL; }
        if (c == code) { *len = n; return m + i; }
        i += (size_t)n;
    }
    CHECK(!"no end option");
    return NULL;
}

static void check_reply_common(int type, uint32_t yiaddr, uint32_t dst)
{
    int n;
    const uint8_t *v;
    CHECK(g_sent.len >= 300);
    CHECK(g_sent.data[0] == 2 && g_sent.data[1] == 1 && g_sent.data[2] == 6);
    CHECK(!memcmp(g_sent.data + 4, "\x12\x34\x56\x78", 4));
    CHECK(!memcmp(g_sent.data + 16, &yiaddr, 4));
    CHECK(!memcmp(g_sent.data + 28, "\xda\x3b\xda\x00\x00\xa3", 6));
    CHECK(g_sent.dst == dst && g_sent.port == 68 && g_sent.nif == &ncm);
    v = opt(53, &n); CHECK(v && n == 1 && v[0] == type);
    v = opt(54, &n); CHECK(v && n == 4 && !memcmp(v, "\xc0\xa8\x4e\x01", 4));
    CHECK(opt(3, &n) == NULL);      /* never a router */
    CHECK(opt(6, &n) == NULL);      /* never a DNS server */
    CHECK(opt(15, &n) == NULL);
}

static void test_dhcp(void)
{
    uint8_t m[548];
    int n;
    const uint8_t *v;
    const uint32_t me = ip(192, 168, 78, 1), pc = ip(192, 168, 78, 2), bcast = 0xffffffffu;
    static const uint8_t route[] = {10, 100, 64, 192, 168, 78, 1};  /* 100.64.0.0/10 via 192.168.78.1 */
    dongle_dhcps_config_t cfg = {
        .server.addr = me, .client.addr = pc, .netmask.addr = ip(255, 255, 255, 0),
        .route_net.addr = ip(100, 64, 0, 0), .route_prefix = 10, .lease_s = 3600, .routes = DONGLE_ROUTE_OPT121,
    };
    CHECK(dongle_dhcps_start((esp_netif_t *)&ncm, &cfg) == ESP_OK);
    CHECK(g_pcb.local_port == 67 && g_bound_netif == &ncm && g_recv);

    /* DISCOVER -> OFFER with option 121 only */
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, DISCOVER, 0, 0, 0, true), &ncm);
    CHECK(g_sent.n == 1);
    check_reply_common(OFFER, pc, bcast);
    v = opt(51, &n); CHECK(v && n == 4 && !memcmp(v, "\x00\x00\x0e\x10", 4));
    v = opt(1, &n); CHECK(v && n == 4 && !memcmp(v, "\xff\xff\xff\x00", 4));
    v = opt(121, &n); CHECK(v && n == 7 && !memcmp(v, route, 7));
    CHECK(opt(249, &n) == NULL);

    /* REQUEST (selecting) -> ACK */
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, REQUEST, 0, pc, me, true), &ncm);
    CHECK(g_sent.n == 1);
    check_reply_common(ACK, pc, bcast);
    v = opt(121, &n); CHECK(v && n == 7 && !memcmp(v, route, 7));

    /* REQUEST naming another server -> silence */
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, REQUEST, 0, pc, ip(192, 168, 78, 9), true), &ncm);
    CHECK(g_sent.n == 0);

    /* INIT-REBOOT for an address from another network -> NAK, no lease / route options */
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, REQUEST, 0, ip(192, 168, 137, 50), 0, true), &ncm);
    CHECK(g_sent.n == 1);
    check_reply_common(NAK, 0, bcast);
    CHECK(opt(51, &n) == NULL && opt(121, &n) == NULL && opt(1, &n) == NULL);

    /* RENEWING (ciaddr, unicast) -> ACK to the host's address; routes switched to 249 only */
    dongle_dhcps_set_routes(DONGLE_ROUTE_OPT249);
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, REQUEST, pc, 0, 0, true), &ncm);
    CHECK(g_sent.n == 1);
    check_reply_common(ACK, pc, pc);
    CHECK(!memcmp(g_sent.data + 12, &pc, 4));
    CHECK(opt(121, &n) == NULL);
    v = opt(249, &n); CHECK(v && n == 7 && !memcmp(v, route, 7));

    /* both, then none */
    dongle_dhcps_set_routes(DONGLE_ROUTE_OPT121 | DONGLE_ROUTE_OPT249);
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, DISCOVER, 0, 0, 0, false), &ncm);
    CHECK(opt(121, &n) && opt(249, &n));
    dongle_dhcps_set_routes(0);
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, DISCOVER, 0, 0, 0, true), &ncm);
    check_reply_common(OFFER, pc, bcast);
    CHECK(opt(121, &n) == NULL && opt(249, &n) == NULL);

    /* option 26 (D30): only when configured */
    CHECK(opt(26, &n) == NULL);
    dongle_dhcps_set_mtu(1280);
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, DISCOVER, 0, 0, 0, true), &ncm);
    v = opt(26, &n); CHECK(v && n == 2 && v[0] == 0x05 && v[1] == 0x00);
    check_reply_common(OFFER, pc, bcast);
    dongle_dhcps_set_mtu(0);

    /* INFORM -> ACK without an address or lease */
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, INFORM, pc, 0, 0, true), &ncm);
    CHECK(g_sent.n == 1);
    check_reply_common(ACK, 0, pc);
    CHECK(opt(51, &n) == NULL);

    /* RELEASE / DECLINE: counted, no answer */
    memset(&g_sent, 0, sizeof(g_sent));
    deliver(m, mk_dhcp(m, RELEASE, pc, 0, me, false), &ncm);
    deliver(m, mk_dhcp(m, DECLINE, 0, pc, me, false), &ncm);
    CHECK(g_sent.n == 0);

    /* from the Wi-Fi side: never answered */
    deliver(m, mk_dhcp(m, DISCOVER, 0, 0, 0, true), &sta);
    CHECK(g_sent.n == 0);

    /* malformed: too short, bad cookie, BOOTREPLY, option running past the end, no message type */
    deliver(m, 100, &ncm);
    mk_dhcp(m, DISCOVER, 0, 0, 0, true); m[236] = 0; deliver(m, 300, &ncm);
    mk_dhcp(m, DISCOVER, 0, 0, 0, true); m[0] = 2; deliver(m, 300, &ncm);
    mk_dhcp(m, DISCOVER, 0, 0, 0, false); m[240] = 55; m[241] = 200; deliver(m, 300, &ncm);
    mk_dhcp(m, DISCOVER, 0, 0, 0, false); m[240] = 255; deliver(m, 300, &ncm);
    /* the same, truncated at every length: never a crash, never a reply */
    size_t full = mk_dhcp(m, REQUEST, 0, pc, me, true);
    for (size_t l = 0; l < 252; l++) deliver(m, l, &ncm);
    CHECK(g_sent.n == 0);
    (void)full;

    dongle_dhcps_stats_t s;
    dongle_dhcps_get_stats(&s);
    CHECK(s.discover == 4 && s.offer == 4);     /* the Wi-Fi one is not counted as a DISCOVER */
    CHECK(s.request == 4 && s.ack == 2 && s.nak == 1);
    CHECK(s.inform == 1 && s.release == 1 && s.decline == 1);
    CHECK(s.ignored == 2);      /* other server, Wi-Fi side */
    CHECK(s.bad == 5 + 252);
    CHECK(s.routes == 0);
}

/* ---------------------------------------------------------------- D30: MSS clamp, fragmentation needed */

/* Independent full checksum (RFC 1071), for comparing with what the code under test produced incrementally. */
static u16_t csum_full(const u8_t *d, size_t n, u32_t acc)
{
    for (size_t i = 0; i + 1 < n; i += 2) acc += (u32_t)(d[i] << 8 | d[i + 1]);
    if (n & 1) acc += (u32_t)d[n - 1] << 8;
    while (acc >> 16) acc = (acc & 0xffff) + (acc >> 16);
    return (u16_t)~acc;
}

static u16_t tcp_csum(const u8_t *pkt, size_t len)
{
    const size_t hl = (size_t)(pkt[0] & 0x0f) * 4;
    u8_t tmp[1600];
    memcpy(tmp, pkt + hl, len - hl);
    tmp[16] = tmp[17] = 0;
    u32_t acc = 0;
    for (int i = 12; i < 20; i += 2) acc += (u32_t)(pkt[i] << 8 | pkt[i + 1]);   /* src, dst */
    acc += 6 + (u32_t)(len - hl);                                                /* proto, TCP length */
    return csum_full(tmp, len - hl, acc);
}

/* IPv4 (+ ip_opt bytes of IP options) + TCP with the given options + payload. Checksums filled in. */
static size_t mk_tcp(u8_t *b, uint32_t src, uint32_t dst, u8_t flags, const u8_t *opts, size_t optlen,
                     size_t ip_opt, size_t payload, u16_t frag)
{
    const size_t hl = 20 + ip_opt, thl = 20 + optlen, len = hl + thl + payload;
    memset(b, 0, len);
    b[0] = (u8_t)(0x40 | (hl / 4));
    b[2] = (u8_t)(len >> 8); b[3] = (u8_t)len;
    b[4] = 0xab; b[5] = 0xcd;
    b[6] = (u8_t)(frag >> 8); b[7] = (u8_t)frag;
    b[8] = 64; b[9] = 6;
    memcpy(b + 12, &src, 4); memcpy(b + 16, &dst, 4);
    for (size_t i = 0; i < ip_opt; i++) b[20 + i] = 1;     /* IP option NOP */
    u8_t *t = b + hl;
    t[0] = 0xd4; t[1] = 0x31; t[2] = 0x01; t[3] = 0xbb;     /* ports 54321 -> 443 */
    t[4] = 0x11; t[5] = 0x22; t[6] = 0x33; t[7] = 0x44;
    t[12] = (u8_t)((thl / 4) << 4);
    t[13] = flags;
    t[14] = 0xfa; t[15] = 0xf0;
    memcpy(t + 20, opts, optlen);
    for (size_t i = 0; i < payload; i++) t[thl + i] = (u8_t)(i * 7 + 3);
    u16_t ic = csum_full(b, hl, 0);
    b[10] = (u8_t)(ic >> 8); b[11] = (u8_t)ic;
    u16_t tc = tcp_csum(b, len);
    t[16] = (u8_t)(tc >> 8); t[17] = (u8_t)tc;
    return len;
}

/* The packet in a chain of pbufs, split at the given offsets (0-terminated list). */
static struct pbuf *mk_chain(const u8_t *pkt, size_t len, const size_t *splits)
{
    struct pbuf *head = NULL, **link = &head;
    size_t at = 0;
    for (int k = 0;; k++) {
        size_t end = splits && splits[k] && splits[k] < len ? splits[k] : len;
        struct pbuf *q = calloc(1, sizeof(*q) + (end - at));
        q->payload = (u8_t *)(q + 1);
        memcpy(q->payload, pkt + at, end - at);
        q->len = (u16_t)(end - at);
        q->ref = 1;
        *link = q; link = &q->next;
        at = end;
        if (at >= len) break;
    }
    for (struct pbuf *q = head; q; q = q->next) {
        u16_t tot = 0;
        for (struct pbuf *r = q; r; r = r->next) tot = (u16_t)(tot + r->len);
        q->tot_len = tot;
    }
    return head;
}

static size_t flat(const struct pbuf *p, u8_t *out) { return pbuf_copy_partial(p, out, 2000, 0); }

/* Like forward() but with a real packet in p; napt_dest rewrites the destination after the input hook. */
static int forward_p(struct pbuf *p, struct netif *inp, uint32_t napt_dest, struct netif *route)
{
    struct ip_hdr *h = p->payload;
    CHECK(dongle_hook_ip4_input(p, inp) == 0);
    if (napt_dest) h->dest.addr = napt_dest;     /* checksum not fixed: not looked at by the hook */
    ip4_addr_set_u32(ip_2_ip4(&ip_data.current_iphdr_src), h->src.addr);
    ip4_addr_set_u32(ip_2_ip4(&ip_data.current_iphdr_dest), h->dest.addr);
    ip_data.current_input_netif = NULL;
    g_route = route;
    return dongle_hook_ip4_canforward(p, lwip_ntohl(h->dest.addr));
}

static const u8_t WIN_SYN[] = {2, 4, 0x05, 0xb4, 1, 3, 3, 8, 1, 1, 4, 2};       /* MSS 1460, NOP, WS 8, NOP NOP SACK-perm */
static u16_t mss_of(const u8_t *pkt, size_t at) { return (u16_t)(pkt[at] << 8 | pkt[at + 1]); }

/* One SYN through the NCM -> WG path; returns the hook's verdict, the result in out. */
static int syn_case(const u8_t *opts, size_t optlen, size_t ip_opt, u8_t flags, u16_t frag, const size_t *splits,
                    u8_t *in, size_t *len, u8_t *out)
{
    *len = mk_tcp(in, ip(192, 168, 78, 2), ip(100, 101, 102, 103), flags, opts, optlen, ip_opt, 10, frag);
    struct pbuf *p = mk_chain(in, *len, splits);
    int r = forward_p(p, &ncm, 0, &wg);
    CHECK(flat(p, out) == *len);
    pbuf_free(p);
    return r;
}

static void test_mss(void)
{
    u8_t in[200], out[200];
    size_t len;
    dongle_fwd_stats_t a, b;
    const uint32_t pc = ip(192, 168, 78, 2), wg_ip = ip(100, 101, 102, 104), peer = ip(100, 101, 102, 103);
    wg.mtu = 1280; ncm.mtu = 1500;

    /* Windows SYN, MSS 1460 -> 1240; nothing else changes; checksum equals a full recomputation */
    dongle_fwd_get_stats(&a);
    CHECK(syn_case(WIN_SYN, sizeof(WIN_SYN), 0, TCP_SYN, 0, NULL, in, &len, out) == 1);
    CHECK(mss_of(out, 42) == 1240);
    CHECK(tcp_csum(out, len) == mss_of(out, 20 + 16));
    CHECK(!memcmp(in, out, 36) && !memcmp(in + 38, out + 38, 4) && !memcmp(in + 44, out + 44, len - 44));
    dongle_fwd_get_stats(&b);
    CHECK(b.mss_clamped_out == a.mss_clamped_out + 1 && b.ncm_to_wg == a.ncm_to_wg + 1);

    /* SYN-ACK from the peer (WG -> host, after NAPT), MSS 1300 -> 1240 */
    static const u8_t sa[] = {2, 4, 0x05, 0x14, 1, 1, 4, 2};
    len = mk_tcp(in, peer, wg_ip, TCP_SYN | TCP_ACK, sa, sizeof(sa), 0, 0, 0);
    struct pbuf *p = mk_chain(in, len, NULL);
    /* NAPT rewrites the destination and fixes the TCP checksum for it; emulate that with a fresh packet */
    len = mk_tcp(in, peer, pc, TCP_SYN | TCP_ACK, sa, sizeof(sa), 0, 0, 0);
    memcpy(p->payload, in, len);
    ((struct ip_hdr *)p->payload)->dest.addr = wg_ip;      /* as it arrived; forward_p() puts pc back */
    dongle_fwd_get_stats(&a);
    CHECK(forward_p(p, &wg, pc, &ncm) == 1);
    flat(p, out);
    CHECK(mss_of(out, 42) == 1240 && tcp_csum(out, len) == mss_of(out, 36));
    dongle_fwd_get_stats(&b);
    CHECK(b.mss_clamped_in == a.mss_clamped_in + 1);
    pbuf_free(p);

    /* already small, or tiny: never raised, bytes identical */
    static const u8_t small[] = {2, 4, 0x04, 0xb0};          /* 1200 */
    static const u8_t tiny[] = {2, 4, 0x02, 0x18, 1, 1, 1, 0}; /* 536, NOPs, EOL */
    dongle_fwd_get_stats(&a);
    syn_case(small, sizeof(small), 0, TCP_SYN, 0, NULL, in, &len, out); CHECK(!memcmp(in, out, len));
    syn_case(tiny, sizeof(tiny), 0, TCP_SYN, 0, NULL, in, &len, out); CHECK(!memcmp(in, out, len));
    static const u8_t exact[] = {2, 4, 0x04, 0xd8};          /* 1240 */
    syn_case(exact, sizeof(exact), 0, TCP_SYN, 0, NULL, in, &len, out); CHECK(!memcmp(in, out, len));
    dongle_fwd_get_stats(&b);
    CHECK(b.mss_unchanged == a.mss_unchanged + 3);

    /* no MSS option: as it is */
    static const u8_t none[] = {1, 1, 4, 2};
    dongle_fwd_get_stats(&a);
    syn_case(NULL, 0, 0, TCP_SYN, 0, NULL, in, &len, out); CHECK(!memcmp(in, out, len));
    syn_case(none, sizeof(none), 0, TCP_SYN, 0, NULL, in, &len, out); CHECK(!memcmp(in, out, len));
    dongle_fwd_get_stats(&b);
    CHECK(b.mss_absent == a.mss_absent + 2);

    /* MSS at an odd offset (after one NOP): touches two checksum words */
    static const u8_t odd[] = {1, 2, 4, 0x23, 0x28, 1, 1, 1};   /* MSS 9000 at offset 21 */
    syn_case(odd, sizeof(odd), 0, TCP_SYN, 0, NULL, in, &len, out);
    CHECK(mss_of(out, 20 + 23) == 1240 && tcp_csum(out, len) == mss_of(out, 36));
    CHECK(!memcmp(in, out, 36) && !memcmp(in + 38, out + 38, 5) && !memcmp(in + 45, out + 45, len - 45));

    /* two MSS options, both above: both lowered */
    static const u8_t two[] = {2, 4, 0x05, 0xb4, 2, 4, 0x23, 0x28};
    syn_case(two, sizeof(two), 0, TCP_SYN, 0, NULL, in, &len, out);
    CHECK(mss_of(out, 42) == 1240 && mss_of(out, 46) == 1240 && tcp_csum(out, len) == mss_of(out, 36));

    /* malformed options: untouched, counted (also an MSS before the bad option stays as it is) */
    static const u8_t bad[][8] = {
        {2, 4, 0x05, 0xb4, 8, 0, 1, 1},     /* length 0 */
        {2, 4, 0x05, 0xb4, 8, 9, 1, 1},     /* runs past the header */
        {2, 3, 0x05, 0xb4, 1, 1, 1, 1},     /* MSS with length 3 */
        {1, 1, 1, 1, 1, 1, 1, 2},           /* kind without its length byte */
    };
    dongle_fwd_get_stats(&a);
    for (int k = 0; k < 4; k++) {
        syn_case(bad[k], 8, 0, TCP_SYN, 0, NULL, in, &len, out);
        CHECK(!memcmp(in, out, len));
    }
    /* data offset says 60 bytes, the packet ends before: truncated */
    len = mk_tcp(in, pc, peer, TCP_SYN, WIN_SYN, sizeof(WIN_SYN), 0, 0, 0);
    in[20 + 12] = 0xf0;
    p = mk_chain(in, len, NULL);
    CHECK(forward_p(p, &ncm, 0, &wg) == 1);
    flat(p, out); CHECK(!memcmp(in, out, len));
    pbuf_free(p);
    dongle_fwd_get_stats(&b);
    CHECK(b.mss_malformed == a.mss_malformed + 5);

    /* IP options (24-byte IP header) */
    syn_case(WIN_SYN, sizeof(WIN_SYN), 4, TCP_SYN, 0, NULL, in, &len, out);
    CHECK(mss_of(out, 24 + 22) == 1240 && tcp_csum(out, len) == mss_of(out, 24 + 16));   /* 24 + 20 + 2 */

    /* fragments: a non-first fragment is not TCP-parsed; a first fragment with the whole header is clamped */
    syn_case(WIN_SYN, sizeof(WIN_SYN), 0, TCP_SYN, 0x0010, NULL, in, &len, out);
    CHECK(!memcmp(in, out, len));
    syn_case(WIN_SYN, sizeof(WIN_SYN), 0, TCP_SYN, 0x2000, NULL, in, &len, out);
    CHECK(mss_of(out, 42) == 1240 && tcp_csum(out, len) == mss_of(out, 36));

    /* TCP header spanning pbufs: split inside the fixed header, inside the MSS value, between value and checksum */
    const size_t cuts[][3] = {{30, 0, 0}, {23, 0, 0}, {20 + 17, 20 + 23, 0}, {21, 22, 0}};
    for (int k = 0; k < 4; k++) {
        size_t sp[3] = {cuts[k][0], cuts[k][1], 0};
        syn_case(WIN_SYN, sizeof(WIN_SYN), 0, TCP_SYN, 0, sp, in, &len, out);
        CHECK(mss_of(out, 42) == 1240 && tcp_csum(out, len) == mss_of(out, 36));
    }

    /* not a SYN, or SYN+RST: not touched */
    syn_case(WIN_SYN, sizeof(WIN_SYN), 0, TCP_ACK, 0, NULL, in, &len, out); CHECK(!memcmp(in, out, len));
    syn_case(WIN_SYN, sizeof(WIN_SYN), 0, TCP_SYN | TCP_RST, 0, NULL, in, &len, out); CHECK(!memcmp(in, out, len));

    /* random option layouts, MSS values and pbuf splits: clamped iff above, checksum always valid, only the MSS
     * value and the checksum may change */
    uint32_t seed = 12345;
#define RND() (seed = seed * 1103515245u + 12345u, (seed >> 16) & 0x7fff)
    int clamped = 0;
    for (int it = 0; it < 3000; it++) {
        u8_t o[40];
        size_t ol = 0;
        int mss_pos = -1;
        u16_t mss = (u16_t)(RND() % 3 == 0 ? RND() % 1300 : 1000 + RND() % 9000);
        while (ol < 36) {
            int c = RND() % 5;
            if (c == 0) o[ol++] = 1;
            else if (c == 1 && mss_pos < 0) { o[ol] = 2; o[ol + 1] = 4; o[ol + 2] = (u8_t)(mss >> 8); o[ol + 3] = (u8_t)mss; mss_pos = (int)ol + 2; ol += 4; }
            else if (c == 2) { o[ol] = 3; o[ol + 1] = 3; o[ol + 2] = 7; ol += 3; }
            else if (c == 3) { o[ol] = 4; o[ol + 1] = 2; ol += 2; }
            else break;
        }
        while (ol % 4) o[ol++] = 1;
        size_t sp[3] = {20 + 1 + RND() % (20 + ol), 0, 0};
        int ipo = (RND() % 4 == 0) ? 4 : 0;
        syn_case(o, ol, (size_t)ipo, TCP_SYN | (RND() % 2 ? TCP_ACK : 0), 0, sp, in, &len, out);
        const size_t hl = 20 + (size_t)ipo;
        CHECK(tcp_csum(out, len) == mss_of(out, hl + 16));
        for (size_t i = 0; i < len; i++) {
            bool may = i == hl + 16 || i == hl + 17 ||
                       (mss_pos >= 0 && (i == hl + 20 + (size_t)mss_pos || i == hl + 21 + (size_t)mss_pos));
            if (!may && in[i] != out[i]) { CHECK(!"unexpected byte change"); break; }
        }
        if (mss_pos >= 0) {
            u16_t got = mss_of(out, hl + 20 + (size_t)mss_pos);
            CHECK(got == (mss > 1240 ? 1240 : mss));
            clamped += mss > 1240;
        } else {
            CHECK(!memcmp(in, out, len));
        }
    }
    CHECK(clamped > 500);
}

/* ICMP echo request of total length len, DF if df */
static size_t mk_echo(u8_t *b, uint32_t src, uint32_t dst, size_t len, bool df, u8_t type)
{
    memset(b, 0, len);
    b[0] = 0x45; b[2] = (u8_t)(len >> 8); b[3] = (u8_t)len;
    b[4] = 0x12; b[5] = 0x34;
    b[6] = df ? 0x40 : 0; b[8] = 128; b[9] = 1;
    memcpy(b + 12, &src, 4); memcpy(b + 16, &dst, 4);
    u16_t ic = csum_full(b, 20, 0); b[10] = (u8_t)(ic >> 8); b[11] = (u8_t)ic;
    b[20] = type; b[24] = 0x00; b[25] = 0x01; b[26] = 0x00; b[27] = 0x2a;   /* id 1, seq 42 */
    for (size_t i = 28; i < len; i++) b[i] = (u8_t)('a' + i % 23);
    u16_t c = csum_full(b + 20, len - 20, 0); b[22] = (u8_t)(c >> 8); b[23] = (u8_t)c;
    return len;
}

static void test_frag_needed(void)
{
    static u8_t pkt[1600];
    dongle_fwd_stats_t a, b;
    const uint32_t pc = ip(192, 168, 78, 2), peer = ip(100, 101, 102, 103);
    wg.mtu = 1280; ncm.mtu = 1500;
    g_now = 100000;

    /* ping -f -l 1253: 1281 bytes with DF -> ICMP 3/4 to the host, MTU 1280, original header quoted */
    size_t len = mk_echo(pkt, pc, peer, 1281, true, 8);
    struct pbuf *p = mk_chain(pkt, len, NULL);
    memset(&g_icmp, 0, sizeof(g_icmp));
    dongle_fwd_get_stats(&a);
    CHECK(forward_p(p, &ncm, 0, &wg) == 0);
    pbuf_free(p);
    dongle_fwd_get_stats(&b);
    CHECK(b.too_big_df == a.too_big_df + 1 && b.icmp_frag_sent == a.icmp_frag_sent + 1);
    CHECK(b.ncm_to_wg == a.ncm_to_wg);
    CHECK(g_icmp.n == 1 && g_icmp.proto == 1 && g_icmp.nif == &ncm);
    CHECK(g_icmp.dst == pc && g_icmp.src == ip(192, 168, 78, 1));
    CHECK(g_icmp.len == 8 + 28);
    CHECK(g_icmp.data[0] == 3 && g_icmp.data[1] == 4 && g_icmp.data[4] == 0 && g_icmp.data[5] == 0);
    CHECK(g_icmp.data[6] == 0x05 && g_icmp.data[7] == 0x00);              /* next-hop MTU 1280 */
    CHECK(!memcmp(g_icmp.data + 8, pkt, 28));                             /* as the host sent it */
    CHECK(csum_full(g_icmp.data, g_icmp.len, 0) == 0);                    /* ICMP checksum valid */

    /* TCP with DF, IP options: the quote carries the host's own address and port */
    static u8_t big[1500];
    static const u8_t mssopt[] = {2, 4, 0x04, 0xd8};
    len = mk_tcp(big, pc, peer, TCP_ACK, mssopt, 4, 4, 1300 - 48, 0x4000);
    p = mk_chain(big, len, (const size_t[]){100, 0});
    memset(&g_icmp, 0, sizeof(g_icmp));
    CHECK(forward_p(p, &ncm, 0, &wg) == 0);
    pbuf_free(p);
    CHECK(g_icmp.n == 1 && g_icmp.len == 8 + 24 + 8 && !memcmp(g_icmp.data + 8, big, 32));
    CHECK(csum_full(g_icmp.data, g_icmp.len, 0) == 0);

    /* not DF: lwIP fragments it as before; exactly the MTU with DF: forwarded */
    memset(&g_icmp, 0, sizeof(g_icmp));
    len = mk_echo(pkt, pc, peer, 1281, false, 8);
    p = mk_chain(pkt, len, NULL); CHECK(forward_p(p, &ncm, 0, &wg) == 1); pbuf_free(p);
    len = mk_echo(pkt, pc, peer, 1280, true, 8);
    p = mk_chain(pkt, len, NULL); CHECK(forward_p(p, &ncm, 0, &wg) == 1); pbuf_free(p);
    CHECK(g_icmp.n == 0);

    /* an oversized ICMP error message is dropped without an answer */
    dongle_fwd_get_stats(&a);
    len = mk_echo(pkt, pc, peer, 1400, true, 3);
    p = mk_chain(pkt, len, NULL); CHECK(forward_p(p, &ncm, 0, &wg) == 0); pbuf_free(p);
    dongle_fwd_get_stats(&b);
    CHECK(g_icmp.n == 0 && b.too_big_df == a.too_big_df + 1 && b.icmp_frag_sent == a.icmp_frag_sent);

    /* D28 first: oversized DF towards the Wi-Fi side, or arriving from it, is a D28 drop and gets no ICMP */
    dongle_fwd_get_stats(&a);
    len = mk_echo(pkt, pc, ip(1, 1, 1, 1), 1400, true, 8);
    p = mk_chain(pkt, len, NULL); CHECK(forward_p(p, &ncm, 0, &sta) == 0); pbuf_free(p);
    len = mk_echo(pkt, ip(192, 168, 0, 9), peer, 1400, true, 8);
    p = mk_chain(pkt, len, NULL); CHECK(forward_p(p, &sta, 0, &wg) == 0); pbuf_free(p);
    dongle_fwd_get_stats(&b);
    CHECK(g_icmp.n == 0 && b.too_big_df == a.too_big_df);
    CHECK(b.drop_ncm_not_wg == a.drop_ncm_not_wg + 1 && b.drop_other_in == a.drop_other_in + 1);

    /* rate limit: 10 per second, bursts of 10 */
    g_now = 200000;
    dongle_fwd_get_stats(&a);
    memset(&g_icmp, 0, sizeof(g_icmp));
    len = mk_echo(pkt, pc, peer, 1300, true, 8);
    for (int k = 0; k < 25; k++) { p = mk_chain(pkt, len, NULL); forward_p(p, &ncm, 0, &wg); pbuf_free(p); }
    dongle_fwd_get_stats(&b);
    CHECK(g_icmp.n == 10 && b.icmp_frag_ratelimited == a.icmp_frag_ratelimited + 15);
    g_now += 500;
    for (int k = 0; k < 10; k++) { p = mk_chain(pkt, len, NULL); forward_p(p, &ncm, 0, &wg); pbuf_free(p); }
    CHECK(g_icmp.n == 15);
    g_now += 5000;
    for (int k = 0; k < 12; k++) { p = mk_chain(pkt, len, NULL); forward_p(p, &ncm, 0, &wg); pbuf_free(p); }
    CHECK(g_icmp.n == 25);
}

/* ---------------------------------------------------------------- window limit: only the wiring, see test_dongle_tcpwin.c */

#if CONFIG_DONGLE_TCPWIN
static int g_cmds;
esp_err_t usb_ncm_console_add(const char *word, usb_ncm_console_cb_t cb, void *ctx) { (void)word; (void)cb; (void)ctx; g_cmds++; return ESP_OK; }
void usb_ncm_console_printf(const char *fmt, ...) { (void)fmt; }
#endif

static void test_window(void)
{
    u8_t in[200], out[200];
    size_t len;
    dongle_fwd_stats_t s;
    const uint32_t pc = ip(192, 168, 78, 2), wg_ip = ip(100, 101, 102, 104), peer = ip(100, 101, 102, 103);
    for (int k = 0; k < 3; k++) {       /* SYN 54322 -> 443, SYN-ACK 5 ms later, an ACK of the peer */
        static const u8_t flags[] = {TCP_SYN, TCP_SYN | TCP_ACK, TCP_ACK};
        len = mk_tcp(in, k ? peer : pc, k ? pc : peer, flags[k], NULL, 0, 0, 0, 0);
        memcpy(in + 20, k ? "\x01\xbb\xd4\x32" : "\xd4\x32\x01\xbb", 4);
        if (k) memcpy(in + 28, "\x11\x22\x33\x45", 4);                         /* acknowledges the SYN */
        const u16_t c = tcp_csum(in, len);
        in[36] = (u8_t)(c >> 8); in[37] = (u8_t)c;
        struct pbuf *p = mk_chain(in, len, NULL);
        if (k) ((struct ip_hdr *)p->payload)->dest.addr = wg_ip;
        CHECK(forward_p(p, k ? &wg : &ncm, k ? pc : 0, k ? &ncm : &wg) == 1);
        flat(p, out);
        pbuf_free(p);
        g_now += 5;
        if (!k) { CHECK(!memcmp(in, out, len)); continue; }
#if CONFIG_DONGLE_TCPWIN
        CHECK(mss_of(out, 34) == 512 * (5 + 3 + 30));
        CHECK(tcp_csum(out, len) == mss_of(out, 36));
#else
        CHECK(!memcmp(in, out, len));                                           /* present behaviour */
#endif
    }
    dongle_fwd_get_stats(&s);
#if CONFIG_DONGLE_TCPWIN
    CHECK(g_cmds == 1 && s.win_lowered == 2 && s.win_delay_ms == 30 && s.win_rtt_ms == 5);
#else
    CHECK(s.win_lowered == 0 && s.win_flows == 0 && s.win_delay_ms == 0);
#endif
}

int main(void)
{
    test_forwarding();
    test_dhcp();
    test_mss();
    test_frag_needed();
    test_window();
    printf("%s (%d failure%s)\n", failures ? "FAILED" : "OK", failures, failures == 1 ? "" : "s");
    return failures != 0;
}
