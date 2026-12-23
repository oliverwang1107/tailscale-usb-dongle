// Work package D, phase 2: DHCP server for the USB bench subnet of the test image (D27).
//
// ESP-IDF's dhcpserver cannot send a classless static route, so the test image runs the USB netif in STATIC mode
// and answers DHCP itself. One host sits on the other end of the cable, so there is one address to hand out.
// Offered: subnet mask, lease time, server identifier, optionally the interface MTU (26, D30) and, if switched on,
// the route 100.64.0.0/10 via the stick
// as option 121 (RFC 3442) and/or 249 (Microsoft's number for the same thing). Never a router (3) and never a DNS
// server (6): the host's default route and name resolution must stay as they are.
//
// The PCB is bound to the USB netif, so DHCP requests from the Wi-Fi LAN never reach this code. All of it runs in
// the lwIP thread (udp callbacks and tcpip_callback).
#include <string.h>
#include "dongle_net.h"
#include "esp_log.h"
#include "esp_netif_net_stack.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/ip.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

static const char *TAG = "dongle_dhcps";

#define PORT_SERVER     67
#define PORT_CLIENT     68
#define BOOTP_FIXED     236     // op .. file
#define COOKIE          0x63825363UL
#define MSG_MAX         576
#define REPLY_MIN       300     // BOOTP minimum; some clients drop shorter replies

enum { DISCOVER = 1, OFFER, REQUEST, DECLINE, ACK, NAK, RELEASE, INFORM };
enum {
    OPT_PAD = 0, OPT_MASK = 1, OPT_MTU = 26, OPT_REQ_IP = 50, OPT_LEASE = 51, OPT_MSG_TYPE = 53, OPT_SERVER_ID = 54,
    OPT_PARAM_LIST = 55, OPT_ROUTE121 = 121, OPT_ROUTE249 = 249, OPT_END = 255,
};

static struct udp_pcb *s_pcb;
static struct netif *s_netif;
static dongle_dhcps_config_t s_cfg;     // addresses in network order (esp_ip4_addr_t)
static volatile unsigned s_routes;
static volatile uint16_t s_mtu;
static dongle_dhcps_stats_t s;

typedef struct {
    int type;
    uint32_t req_ip, server_id;     // network order, 0 = absent
    bool asked_121, asked_249, asked_26;
} parsed_t;

static bool parse(const uint8_t *m, size_t len, parsed_t *o)
{
    memset(o, 0, sizeof(*o));
    if (len < BOOTP_FIXED + 4 || m[0] != 1 || m[1] != 1 || m[2] != 6) {
        return false;
    }
    if (((uint32_t)m[236] << 24 | (uint32_t)m[237] << 16 | (uint32_t)m[238] << 8 | m[239]) != COOKIE) {
        return false;
    }
    bool end = false;     // a message without the end option is cut off or malformed: not answered
    for (size_t i = BOOTP_FIXED + 4; i < len;) {
        const uint8_t code = m[i++];
        if (code == OPT_PAD) {
            continue;
        }
        if (code == OPT_END) {
            end = true;
            break;
        }
        if (i >= len) {
            break;
        }
        const size_t n = m[i++];
        if (i + n > len) {
            return false;
        }
        const uint8_t *v = m + i;
        if (code == OPT_MSG_TYPE && n == 1) {
            o->type = v[0];
        } else if (code == OPT_REQ_IP && n == 4) {
            memcpy(&o->req_ip, v, 4);
        } else if (code == OPT_SERVER_ID && n == 4) {
            memcpy(&o->server_id, v, 4);
        } else if (code == OPT_PARAM_LIST) {
            for (size_t k = 0; k < n; k++) {
                o->asked_121 |= v[k] == OPT_ROUTE121;
                o->asked_249 |= v[k] == OPT_ROUTE249;
                o->asked_26 |= v[k] == OPT_MTU;
            }
        }
        i += n;
    }
    return end && o->type != 0;
}

static uint8_t *put_ip(uint8_t *p, uint8_t code, uint32_t addr_net)
{
    *p++ = code;
    *p++ = 4;
    memcpy(p, &addr_net, 4);
    return p + 4;
}

// RFC 3442 encoding: prefix length, the significant octets of the destination, then the router.
static uint8_t *put_route(uint8_t *p, uint8_t code)
{
    const uint8_t sig = (s_cfg.route_prefix + 7) / 8;
    *p++ = code;
    *p++ = 1 + sig + 4;
    *p++ = s_cfg.route_prefix;
    memcpy(p, &s_cfg.route_net.addr, sig);
    p += sig;
    memcpy(p, &s_cfg.server.addr, 4);
    return p + 4;
}

static void reply(const uint8_t *req, int type, uint32_t yiaddr_net, uint32_t dst_net)
{
    struct pbuf *pb = pbuf_alloc(PBUF_TRANSPORT, MSG_MAX, PBUF_RAM);
    if (!pb) {
        return;
    }
    uint8_t *m = pb->payload;   // PBUF_RAM: one contiguous buffer
    memset(m, 0, MSG_MAX);
    m[0] = 2;                                   // BOOTREPLY
    m[1] = 1;
    m[2] = 6;
    memcpy(m + 4, req + 4, 4);                  // xid
    memcpy(m + 10, req + 10, 2);                // flags (broadcast bit)
    if (type == ACK) {
        memcpy(m + 12, req + 12, 4);            // ciaddr, as the client sent it
    }
    memcpy(m + 16, &yiaddr_net, 4);
    memcpy(m + 24, req + 24, 4);                // giaddr
    memcpy(m + 28, req + 28, 16);               // chaddr
    m[236] = 0x63; m[237] = 0x82; m[238] = 0x53; m[239] = 0x63;
    uint8_t *p = m + 240;
    *p++ = OPT_MSG_TYPE;
    *p++ = 1;
    *p++ = (uint8_t)type;
    p = put_ip(p, OPT_SERVER_ID, s_cfg.server.addr);
    if (type != NAK) {
        if (yiaddr_net) {                       // not for INFORM
            const uint32_t lease = lwip_htonl(s_cfg.lease_s);
            p = put_ip(p, OPT_LEASE, lease);
        }
        p = put_ip(p, OPT_MASK, s_cfg.netmask.addr);
        const uint16_t mtu = s_mtu;
        if (mtu) {
            *p++ = OPT_MTU;
            *p++ = 2;
            *p++ = (uint8_t)(mtu >> 8);
            *p++ = (uint8_t)mtu;
        }
        const unsigned routes = s_routes;
        if (routes & DONGLE_ROUTE_OPT121) {
            p = put_route(p, OPT_ROUTE121);
        }
        if (routes & DONGLE_ROUTE_OPT249) {
            p = put_route(p, OPT_ROUTE249);
        }
    }
    *p++ = OPT_END;
    size_t len = p - m;
    if (len < REPLY_MIN) {
        len = REPLY_MIN;
    }
    pbuf_realloc(pb, len);
    ip_addr_t dst = IPADDR4_INIT(dst_net);
    const err_t err = udp_sendto_if(s_pcb, pb, &dst, PORT_CLIENT, s_netif);
    pbuf_free(pb);
    if (err != ERR_OK) {
        ESP_LOGW(TAG, "send failed: %d", err);
    }
}

static void on_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    (void)arg; (void)pcb; (void)addr; (void)port;
    static uint8_t m[MSG_MAX];
    const size_t len = pbuf_copy_partial(p, m, sizeof(m), 0);
    pbuf_free(p);
    if (ip_current_input_netif() != s_netif) {  // bound to the netif already; belt and braces
        s.ignored++;
        return;
    }
    parsed_t o;
    if (!parse(m, len, &o)) {
        s.bad++;
        return;
    }
    uint32_t ciaddr;
    memcpy(&ciaddr, m + 12, 4);
    const uint32_t me = s_cfg.server.addr, client = s_cfg.client.addr, bcast = IPADDR_BROADCAST;
    s.asked_121 = o.asked_121;
    s.asked_249 = o.asked_249;
    s.asked_26 = o.asked_26;
    const unsigned routes = s_routes;
    switch (o.type) {
    case DISCOVER:
        s.discover++;
        s.offer++;
        reply(m, OFFER, client, bcast);
        ESP_LOGI(TAG, "DISCOVER -> OFFER (route 121:%d 249:%d; client asked for 121:%d 249:%d)",
                 !!(routes & DONGLE_ROUTE_OPT121), !!(routes & DONGLE_ROUTE_OPT249), o.asked_121, o.asked_249);
        break;
    case REQUEST: {
        s.request++;
        if (o.server_id && o.server_id != me) {
            s.ignored++;                        // the client picked another server
            break;
        }
        // SELECTING / INIT-REBOOT carry the address in option 50, RENEWING / REBINDING in ciaddr
        const uint32_t want = o.req_ip ? o.req_ip : ciaddr;
        if (want == client) {
            s.ack++;
            reply(m, ACK, client, ciaddr ? ciaddr : bcast);
            ESP_LOGI(TAG, "REQUEST -> ACK (route 121:%d 249:%d; client asked for 121:%d 249:%d)",
                     !!(routes & DONGLE_ROUTE_OPT121), !!(routes & DONGLE_ROUTE_OPT249), o.asked_121, o.asked_249);
        } else {
            s.nak++;
            reply(m, NAK, 0, bcast);
            ESP_LOGI(TAG, "REQUEST for another address -> NAK");
        }
        break;
    }
    case INFORM:
        s.inform++;
        reply(m, ACK, 0, ciaddr ? ciaddr : bcast);
        break;
    case RELEASE:
        s.release++;
        break;
    case DECLINE:
        s.decline++;
        ESP_LOGW(TAG, "DECLINE: the host says the address is in use");
        break;
    default:
        s.ignored++;
        break;
    }
}

static esp_err_t s_start_err;

static void start_in_tcpip(void *arg)
{
    SemaphoreHandle_t done = arg;
    s_start_err = ESP_FAIL;
    s_pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    if (s_pcb) {
        ip_set_option(s_pcb, SOF_BROADCAST);
        if (udp_bind(s_pcb, IP4_ADDR_ANY, PORT_SERVER) == ERR_OK) {
            udp_bind_netif(s_pcb, s_netif);
            udp_recv(s_pcb, on_recv, NULL);
            s_start_err = ESP_OK;
        } else {
            udp_remove(s_pcb);
            s_pcb = NULL;
        }
    }
    xSemaphoreGive(done);
}

esp_err_t dongle_dhcps_start(esp_netif_t *netif, const dongle_dhcps_config_t *cfg)
{
    if (s_pcb || !netif || !cfg || cfg->route_prefix > 32) {
        return ESP_ERR_INVALID_ARG;
    }
    s_netif = esp_netif_get_netif_impl(netif);
    s_cfg = *cfg;
    s_routes = cfg->routes;
    s_mtu = cfg->mtu;
    SemaphoreHandle_t done = xSemaphoreCreateBinary();
    if (!done) {
        return ESP_ERR_NO_MEM;
    }
    if (tcpip_callback(start_in_tcpip, done) != ERR_OK) {
        vSemaphoreDelete(done);
        return ESP_FAIL;
    }
    xSemaphoreTake(done, portMAX_DELAY);
    vSemaphoreDelete(done);
    ESP_LOGI(TAG, "started: host " IPSTR "/%d, lease %lu s, no router, no DNS, route option 121:%d 249:%d, mtu %u",
             IP2STR(&cfg->client), __builtin_popcount(lwip_ntohl(cfg->netmask.addr)), (unsigned long)cfg->lease_s,
             !!(cfg->routes & DONGLE_ROUTE_OPT121), !!(cfg->routes & DONGLE_ROUTE_OPT249), cfg->mtu);
    return s_start_err;
}

void dongle_dhcps_set_routes(unsigned routes)
{
    s_routes = routes & (DONGLE_ROUTE_OPT121 | DONGLE_ROUTE_OPT249);
}

void dongle_dhcps_set_mtu(uint16_t mtu)
{
    s_mtu = mtu;
}

void dongle_dhcps_get_stats(dongle_dhcps_stats_t *out)
{
    *out = s;
    out->routes = s_routes;
    out->mtu = s_mtu;
}
