// Work package D, phase 4: where the tunnel's throughput goes. Test images only (CONFIG_DONGLE_PERF).
//
// "perf start" takes a snapshot, "perf show" prints what happened since:
//  - CPU time of every task (FreeRTOS run-time stats, esp_timer clock) and per core (idle task of each core).
//  - lwIP input per input netif (USB, tunnel, Wi-Fi): packets, bytes, time waiting in the tcpip mailbox
//    (tcpip_input -> ip4_input; matched by IP id and length) and time spent in ip4_input (forwarding, hook, NAPT,
//    and everything called from there: encryption and the UDP send for the tunnel, the copy to USB).
//  - every lwIP mailbox posted to (tcpip, sockets): capacity, posts, failed posts, highest fill, blocked posts.
//  - MicroLink's stages through ml_perf_hook() (patch 0007): UDP receive task, wg_rx_queue, decrypt, encrypt,
//    UDP send.
// The lwIP functions are wrapped at link time (-Wl,--wrap, CMakeLists.txt); nothing in ESP-IDF is changed.
// Times are wall-clock microseconds (esp_timer), so a stage that is preempted counts the time it waited too.
#include <inttypes.h>
#include <string.h>
#include "dongle_perf.h"
#include "esp_netif_ip_addr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "lwip/netif.h"
#include "lwip/pbuf.h"
#include "lwip/sys.h"
#include "lwip/udp.h"
#include "ml_perf.h"

#if !CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS || !CONFIG_ML_PERF_HOOKS
#error "CONFIG_DONGLE_PERF needs CONFIG_FREERTOS_GENERATE_RUN_TIME_STATS and CONFIG_ML_PERF_HOOKS (sdkconfig.profile_test)"
#endif

static const char *TAG = "perf";

typedef struct {
    uint32_t n, max;
    uint64_t sum;
} acc_t;

static inline void acc_add(acc_t *a, uint32_t v)
{
    a->n++;
    a->sum += v;
    if (v > a->max) a->max = v;
}

static volatile bool s_on;

// ---------------------------------------------------------------- lwIP input per netif

enum { C_NCM, C_WG, C_STA, C_OTHER, C_N };
static const char *const C_NAME[C_N] = {"usb", "tunnel", "wifi", "other"};

static int cls(const struct netif *n)
{
    if (n && n == dongle_fwd_ncm_netif()) return C_NCM;
    if (n && n == dongle_fwd_wg_netif()) return C_WG;
    if (n && n->name[0] == 's' && n->name[1] == 't') return C_STA;
    return C_OTHER;
}

// One single-producer ring per netif class: the producer is the task that calls tcpip_input() for that netif
// (TinyUSB, wg_mgr, Wi-Fi), the consumer is the lwIP thread.
#define RING 128
typedef struct {
    uint32_t key;   // IP id << 16 | total length
    uint32_t t;     // esp_timer, low 32 bits
} ent_t;
static struct {
    ent_t e[RING];
    volatile uint32_t head, tail;
} s_ring[C_N];

static struct {
    acc_t wait, proc;
    uint32_t bytes, post_fail, unmatched, not_ipv4;
} s_in[C_N];

static bool ip4_key(const struct pbuf *p, uint16_t off, uint32_t *key)
{
    const uint8_t *b = (const uint8_t *)p->payload;
    if (p->len < off + 20 || (b[off] >> 4) != 4) return false;
    *key = (uint32_t)(b[off + 4] << 8 | b[off + 5]) << 16 | (uint32_t)(b[off + 2] << 8 | b[off + 3]);
    return true;
}

err_t __real_tcpip_input(struct pbuf *p, struct netif *inp);
err_t __wrap_tcpip_input(struct pbuf *p, struct netif *inp)
{
    const int c = cls(inp);
    if (s_on) {
        uint32_t key;
        const bool eth = inp && (inp->flags & (NETIF_FLAG_ETHARP | NETIF_FLAG_ETHERNET));
        const uint8_t *b = (const uint8_t *)p->payload;
        if (eth ? (p->len >= 34 && b[12] == 0x08 && b[13] == 0x00 && ip4_key(p, 14, &key)) : ip4_key(p, 0, &key)) {
            const uint32_t h = s_ring[c].head;
            if (h - s_ring[c].tail < RING) {
                s_ring[c].e[h % RING] = (ent_t){key, (uint32_t)esp_timer_get_time()};
                __atomic_store_n(&s_ring[c].head, h + 1, __ATOMIC_RELEASE);
            }
        } else {
            s_in[c].not_ipv4++;
        }
    }
    const err_t r = __real_tcpip_input(p, inp);
    if (r != ERR_OK && s_on) s_in[c].post_fail++;
    return r;
}

err_t __real_ip4_input(struct pbuf *p, struct netif *inp);
err_t __wrap_ip4_input(struct pbuf *p, struct netif *inp)
{
    if (!s_on) return __real_ip4_input(p, inp);
    const int c = cls(inp);
    const uint32_t t0 = (uint32_t)esp_timer_get_time();
    uint32_t key;
    if (ip4_key(p, 0, &key)) {
        s_in[c].bytes += key & 0xffff;
        // Pop until the entry for this packet: entries of packets dropped on the way are skipped.
        bool found = false;
        for (int i = 0; i < 8; i++) {
            const uint32_t tl = s_ring[c].tail;
            if (tl == __atomic_load_n(&s_ring[c].head, __ATOMIC_ACQUIRE)) break;
            const ent_t e = s_ring[c].e[tl % RING];
            s_ring[c].tail = tl + 1;
            if (e.key == key) {
                acc_add(&s_in[c].wait, t0 - e.t);
                found = true;
                break;
            }
        }
        if (!found) s_in[c].unmatched++;
    }
    const err_t r = __real_ip4_input(p, inp);
    acc_add(&s_in[c].proc, (uint32_t)esp_timer_get_time() - t0);
    return r;
}

// ---------------------------------------------------------------- lwIP mailboxes

#define MBOXES 16
static struct {
    QueueHandle_t q;
    uint32_t cap, posts, fails, max_fill, blocked, blocked_max_us;
} s_mb[MBOXES];
static portMUX_TYPE s_mb_lock = portMUX_INITIALIZER_UNLOCKED;

static void mbox_note(sys_mbox_t *mbox, bool failed, uint32_t post_us)
{
    if (!mbox || !*mbox) return;
    QueueHandle_t q = (*mbox)->os_mbox;
    int i;
    for (i = 0; i < MBOXES && s_mb[i].q && s_mb[i].q != q; i++) { }
    if (i == MBOXES) return;
    if (!s_mb[i].q) {
        taskENTER_CRITICAL(&s_mb_lock);
        for (i = 0; i < MBOXES && s_mb[i].q && s_mb[i].q != q; i++) { }
        if (i < MBOXES && !s_mb[i].q) {
            s_mb[i].cap = uxQueueMessagesWaiting(q) + uxQueueSpacesAvailable(q);
            s_mb[i].q = q;
        }
        taskEXIT_CRITICAL(&s_mb_lock);
        if (i == MBOXES) return;
    }
    const uint32_t fill = uxQueueMessagesWaiting(q);
    s_mb[i].posts++;
    if (failed) s_mb[i].fails++;
    if (fill > s_mb[i].max_fill) s_mb[i].max_fill = fill;
    if (post_us > 1000) {
        s_mb[i].blocked++;
        if (post_us > s_mb[i].blocked_max_us) s_mb[i].blocked_max_us = post_us;
    }
}

err_t __real_sys_mbox_trypost(sys_mbox_t *mbox, void *msg);
err_t __wrap_sys_mbox_trypost(sys_mbox_t *mbox, void *msg)
{
    const err_t r = __real_sys_mbox_trypost(mbox, msg);
    if (s_on) mbox_note(mbox, r != ERR_OK, 0);
    return r;
}

void __real_sys_mbox_post(sys_mbox_t *mbox, void *msg);
void __wrap_sys_mbox_post(sys_mbox_t *mbox, void *msg)
{
    const int64_t t0 = esp_timer_get_time();
    __real_sys_mbox_post(mbox, msg);
    if (s_on) mbox_note(mbox, false, (uint32_t)(esp_timer_get_time() - t0));
}

// ---------------------------------------------------------------- MicroLink stages (patch 0007)

static acc_t s_ml[ML_PERF_N];
static uint32_t s_udp_tx_fail;
static const char *const ML_NAME[ML_PERF_N] = {
    "netio_pkt", "netio_batch", "wgq_depth", "wgq_full", "wgq_wait", "wg_rx", "decrypt", "wg_tx", "encrypt", "udp_tx",
};

void ml_perf_hook(int id, int64_t t0_us, int32_t value)
{
    if (!s_on || id < 0 || id >= ML_PERF_N) return;
    if (id == ML_PERF_UDP_TX && value != 0) s_udp_tx_fail++;
    acc_add(&s_ml[id], t0_us ? (uint32_t)(esp_timer_get_time() - t0_us) : (uint32_t)value);
}

// ---------------------------------------------------------------- experiments (test images only, off by default)
//
// relay: WireGuard transport-data datagrams that MicroLink sends from port 51820 to ONE peer endpoint go to a UDP
// relay on the USB host instead, so that the encrypted packets cross USB as they do in the product (D4-throughput
// part 3). Handshakes, DISCO, other peers and everything else are untouched. The relay forwards them to the peer.
// wgtos: DSCP/TOS byte of those datagrams (MicroLink sets 0xB8, EF -> Wi-Fi AC_VO); -1 = leave MicroLink's.
#define WG_PORT 51820
static volatile uint32_t s_relay_ip;        // network order; 0 = off
static volatile uint16_t s_relay_port;
static volatile uint32_t s_relay_peer_ip;   // only datagrams to this endpoint are redirected
static volatile uint16_t s_relay_peer_port;
static volatile uint32_t s_wg_dst_ip;       // last WireGuard data destination that was not the relay
static volatile uint16_t s_wg_dst_port;
static volatile uint32_t s_relayed;
static volatile int s_wg_tos = -1;

err_t __real_udp_sendto(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst_ip, u16_t dst_port);
err_t __wrap_udp_sendto(struct udp_pcb *pcb, struct pbuf *p, const ip_addr_t *dst_ip, u16_t dst_port)
{
    if (pcb && pcb->local_port == WG_PORT && p && p->len >= 16 && dst_ip && IP_IS_V4(dst_ip)) {
        const uint8_t *b = (const uint8_t *)p->payload;
        if (b[0] == 4 && b[1] == 0 && b[2] == 0 && b[3] == 0) {     // WireGuard message type 4: transport data
            if (s_wg_tos >= 0) pcb->tos = (u8_t)s_wg_tos;
            const uint32_t ip = ip4_addr_get_u32(ip_2_ip4(dst_ip));
            const uint32_t rip = s_relay_ip;
            s_wg_dst_ip = ip;
            s_wg_dst_port = dst_port;
            if (rip && ip == s_relay_peer_ip && dst_port == s_relay_peer_port) {
                ip_addr_t r;
                IP_SET_TYPE_VAL(r, IPADDR_TYPE_V4);
                ip4_addr_set_u32(ip_2_ip4(&r), rip);
                s_relayed++;
                return __real_udp_sendto(pcb, p, &r, s_relay_port);
            }
        }
    }
    return __real_udp_sendto(pcb, p, dst_ip, dst_port);
}

void dongle_perf_relay(bool set, uint32_t ip_nbo, uint16_t port, uint32_t peer_nbo, uint16_t peer_port)
{
    if (set) {
        s_relay_ip = 0;
        s_relay_port = port;
        s_relay_peer_ip = peer_nbo;
        s_relay_peer_port = peer_port;
        s_relay_ip = ip_nbo;
    }
    ip_nbo = s_relay_ip;
    peer_nbo = s_relay_peer_ip;
    const uint32_t d = s_wg_dst_ip;
    ESP_LOGI(TAG, "RELAY %s -> " IPSTR ":%u for " IPSTR ":%u | last tunnel datagram to " IPSTR ":%u | relayed=%lu",
             ip_nbo ? "on" : "off", IP2STR((esp_ip4_addr_t *)&ip_nbo), s_relay_port, IP2STR((esp_ip4_addr_t *)&peer_nbo),
             s_relay_peer_port, IP2STR((esp_ip4_addr_t *)&d), s_wg_dst_port, (unsigned long)s_relayed);
}

void dongle_perf_wgtos(int tos)
{
    s_wg_tos = tos;
    ESP_LOGI(TAG, "WGTOS %d (-1 = MicroLink's own, 0xB8)", tos);
}

// ---------------------------------------------------------------- tasks

#define TASKS 40
static TaskStatus_t s_t0[TASKS], s_t1[TASKS];
static UBaseType_t s_n0;
static int64_t s_start_us;

void dongle_perf_start(void)
{
    s_on = false;
    vTaskDelay(pdMS_TO_TICKS(5));       // let wrappers that are running finish
    memset(s_in, 0, sizeof(s_in));
    memset(s_ml, 0, sizeof(s_ml));
    s_udp_tx_fail = 0;
    for (int i = 0; i < MBOXES; i++) {
        s_mb[i].posts = s_mb[i].fails = s_mb[i].max_fill = s_mb[i].blocked = s_mb[i].blocked_max_us = 0;
    }
    for (int c = 0; c < C_N; c++) {
        s_ring[c].tail = s_ring[c].head;    // only the lwIP thread pops; it does not while s_on is false
    }
    s_n0 = uxTaskGetSystemState(s_t0, TASKS, NULL);
    s_start_us = esp_timer_get_time();
    s_on = true;
    ESP_LOGI(TAG, "PERF started");
}

static uint64_t avg(const acc_t *a) { return a->n ? a->sum / a->n : 0; }

void dongle_perf_show(void)
{
    const int64_t win = esp_timer_get_time() - s_start_us;
    const UBaseType_t n1 = uxTaskGetSystemState(s_t1, TASKS, NULL);
    uint64_t idle[2] = {0, 0};
    for (UBaseType_t i = 0; i < n1; i++) {
        uint64_t before = 0;
        for (UBaseType_t j = 0; j < s_n0; j++) {
            if (s_t0[j].xHandle == s_t1[i].xHandle) before = s_t0[j].ulRunTimeCounter;
        }
        const uint64_t d = s_t1[i].ulRunTimeCounter - before;
        const BaseType_t core = xTaskGetCoreID(s_t1[i].xHandle);    // pinned core, or tskNO_AFFINITY
        if (!strncmp(s_t1[i].pcTaskName, "IDLE", 4) && core >= 0 && core < 2) idle[core] = d;
        if (d * 1000 >= (uint64_t)win) {    // at least 0.1 %
            ESP_LOGI(TAG, "PERF task %-12s core=%c prio=%-2u cpu=%6" PRIu64 " ms %5.1f%%", s_t1[i].pcTaskName,
                     core >= 0 && core < 2 ? (char)('0' + core) : '-', (unsigned)s_t1[i].uxCurrentPriority,
                     d / 1000, 100.0 * d / win);
        }
    }
    ESP_LOGI(TAG, "PERF window=%.2fs core0 busy=%.1f%% core1 busy=%.1f%%", win / 1e6, 100.0 - 100.0 * idle[0] / win,
             100.0 - 100.0 * idle[1] / win);
    for (int c = 0; c < C_N; c++) {
        if (!s_in[c].proc.n && !s_in[c].post_fail) continue;
        ESP_LOGI(TAG, "PERF in %-6s pkts=%lu bytes=%lu | mbox wait avg=%" PRIu64 " max=%lu us (n=%lu unmatched=%lu "
                 "post_fail=%lu) | ip4_input avg=%" PRIu64 " max=%lu us",
                 C_NAME[c], (unsigned long)s_in[c].proc.n, (unsigned long)s_in[c].bytes, avg(&s_in[c].wait),
                 (unsigned long)s_in[c].wait.max, (unsigned long)s_in[c].wait.n, (unsigned long)s_in[c].unmatched,
                 (unsigned long)s_in[c].post_fail, avg(&s_in[c].proc), (unsigned long)s_in[c].proc.max);
    }
    for (int i = 0; i < MBOXES && s_mb[i].q; i++) {
        if (!s_mb[i].posts) continue;
        ESP_LOGI(TAG, "PERF mbox %p cap=%lu posts=%lu fails=%lu max_fill=%lu blocked=%lu (max %lu us)", s_mb[i].q,
                 (unsigned long)s_mb[i].cap, (unsigned long)s_mb[i].posts, (unsigned long)s_mb[i].fails,
                 (unsigned long)s_mb[i].max_fill, (unsigned long)s_mb[i].blocked, (unsigned long)s_mb[i].blocked_max_us);
    }
    for (int id = 0; id < ML_PERF_N; id++) {
        const acc_t *a = &s_ml[id];
        if (!a->n) continue;
        const bool sample = id == ML_PERF_NETIO_BATCH || id == ML_PERF_WGQ_DEPTH || id == ML_PERF_WGQ_FULL;
        ESP_LOGI(TAG, "PERF ml %-11s n=%lu avg=%" PRIu64 " max=%lu %s%s", ML_NAME[id], (unsigned long)a->n, avg(a),
                 (unsigned long)a->max, sample ? "" : "us", id == ML_PERF_UDP_TX ? (s_udp_tx_fail ? " FAILED>0" : "") : "");
    }
    if (s_udp_tx_fail) ESP_LOGI(TAG, "PERF ml udp_tx failed=%lu", (unsigned long)s_udp_tx_fail);
}

int dongle_perf_prio(const char *task, int prio)
{
    TaskHandle_t h = xTaskGetHandle(task);
    if (!h || prio < 1 || prio >= configMAX_PRIORITIES) return -1;
    const int old = (int)uxTaskPriorityGet(h);
    vTaskPrioritySet(h, (UBaseType_t)prio);
    ESP_LOGI(TAG, "PRIO %s %d -> %d", task, old, prio);
    return old;
}
