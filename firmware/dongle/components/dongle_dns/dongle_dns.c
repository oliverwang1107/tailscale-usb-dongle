// The DNS responder's connection to lwIP and MicroLink (what it answers: dns_answer.c, what for: dongle_dns.h).
//
// Threads. The peer table belongs to MicroLink's wg_mgr task and has no lock, so it is read only inside the names
// callback, which runs on that task (patch 0030). The callback copies names and addresses into a new table and hands
// it to the lwIP thread, which owns it from then on: questions arrive there (udp_recv callback), so answering needs
// no lock, no task and no stack of its own. Work per question is one pass over at most CONFIG_ML_MAX_PEERS + 1 names.
//
// Memory: the table is in PSRAM (dns_table_size()); internal RAM holds the statics below and, while a question is
// being answered, one 512-byte buffer.
//
// The PCB is bound to the USB netif and only datagrams sent to the stick's own USB address are answered; replies
// leave through the USB netif. Tailnet peers and the Wi-Fi side (test image) never reach this code.
#include <string.h>
#include "dongle_dns.h"
#include "dns_answer.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif_net_stack.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "lwip/ip.h"
#include "lwip/pbuf.h"
#include "lwip/tcpip.h"
#include "lwip/udp.h"

static const char *TAG = "dongle_dns";

#define PORT_DNS 53

static struct udp_pcb *s_pcb;
static struct netif *s_netif;
static dns_table_t *s_table;        // lwIP thread only; NULL until the first netmap
static dongle_dns_stats_t s;        // written in the lwIP thread only
static esp_err_t s_start_err;

static void count(dns_verdict_t v)
{
    switch (v) {
    case DNS_ANSWER:   s.answered++; break;
    case DNS_NODATA:   s.nodata++; break;
    case DNS_NXDOMAIN: s.nxdomain++; break;
    case DNS_REFUSED:  s.refused++; break;
    case DNS_SERVFAIL: s.not_ready++; break;
    case DNS_FORMERR:
    case DNS_NOTIMP:   s.malformed++; break;
    default:           s.dropped++; break;
    }
}

static void on_recv(void *arg, struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *addr, u16_t port)
{
    (void)arg;
    const size_t qlen = p->tot_len;
    struct pbuf *r = NULL;
    s.queries++;
    // The PCB is bound to the netif already; the address check leaves out broadcasts and the tailnet address
    if (ip_current_input_netif() == s_netif && ip4_addr_cmp(ip4_current_dest_addr(), netif_ip4_addr(s_netif)) &&
        qlen <= DNS_MSG_MAX) {
        r = pbuf_alloc(PBUF_TRANSPORT, DNS_MSG_MAX, PBUF_RAM);      // PBUF_RAM: one contiguous buffer
    }
    if (!r) {
        s.dropped++;
        pbuf_free(p);
        return;
    }
    const size_t got = pbuf_copy_partial(p, r->payload, DNS_MSG_MAX, 0);
    pbuf_free(p);
    dns_verdict_t v;
    const size_t n = dns_answer(s_table, r->payload, got, DNS_MSG_MAX, &v);
    count(v);
    if (n) {
        pbuf_realloc(r, (u16_t)n);
        udp_sendto_if(pcb, r, addr, port, s_netif);     // lost replies are the host's to ask for again
    }
    pbuf_free(r);
}

static void swap_in_tcpip(void *arg)
{
    dns_table_t *old = s_table;
    s_table = arg;
    s.updates++;
    s.names = s_table->n;
    s.skipped = s_table->skipped;
    heap_caps_free(old);
}

// wg_mgr task: the peer table cannot change while this runs
static void on_names(microlink_t *ml, void *ctx)
{
    (void)ctx;
    char self[MICROLINK_SELF_NAME_MAX];
    const uint32_t self_ip = microlink_get_vpn_ip(ml);
    if (!self_ip || microlink_get_self_name(ml, self, sizeof(self)) != ESP_OK) {
        return;                                         // no netmap yet: called again when it is there
    }
    const int peers = microlink_get_peer_count(ml);
    dns_table_t *t = heap_caps_malloc_prefer(dns_table_size(peers + 1), 2, MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT,
                                             MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    if (!t) {
        ESP_LOGW(TAG, "no memory for the names, keeping the old ones");
        return;
    }
    if (!dns_table_init(t, peers + 1, self, self_ip)) {
        ESP_LOGW(TAG, "our own name has no usable suffix: not answering");
        heap_caps_free(t);
        return;
    }
    for (int i = 0; i < peers; i++) {
        microlink_peer_info_t p = {0};
        if (microlink_get_peer_info(ml, i, &p) == ESP_OK) {
            dns_table_add(t, p.hostname, sizeof(p.hostname) - 1, p.vpn_ip, p.online);
        }
    }
    if (tcpip_callback(swap_in_tcpip, t) != ERR_OK) {
        heap_caps_free(t);
    }
}

static void start_in_tcpip(void *arg)
{
    SemaphoreHandle_t done = arg;
    s_start_err = ESP_FAIL;
    s_pcb = udp_new_ip_type(IPADDR_TYPE_V4);
    if (s_pcb) {
        if (udp_bind(s_pcb, IP4_ADDR_ANY, PORT_DNS) == ERR_OK) {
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

esp_err_t dongle_dns_start(esp_netif_t *usb)
{
    if (s_pcb || !usb || !(s_netif = esp_netif_get_netif_impl(usb))) {
        return ESP_ERR_INVALID_ARG;
    }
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
    ESP_LOGI(TAG, "UDP port %d on the USB side: %s", PORT_DNS, s_start_err == ESP_OK ? "open" : "FAILED");
    return s_start_err;
}

void dongle_dns_attach(microlink_t *ml)
{
    microlink_set_names_callback(ml, on_names, NULL);
}

void dongle_dns_get_stats(dongle_dns_stats_t *out)
{
    *out = s;   // 32-bit counters, each read atomically
}
