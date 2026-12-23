#include "dongle_link.h"

#include <errno.h>
#include <string.h>
#include <unistd.h>
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/netdb.h"
#include "lwip/sockets.h"
#include "link_stun.h"
#include "usb_ncm_netif.h"

static const char *TAG = "dongle_link";

#define POLL_MS     200
#define DNS_EVERY_MS 2000

static dongle_link_config_t s_cfg;
static link_sup_t s_sup;                // own task only
static dongle_link_stats_t s_stats;     // written by the own task; single words, read without a lock
static volatile int64_t s_answer_ms;
static volatile bool s_now;             // dongle_link_reconnect_now()

// The request in flight per server. Unanswered ones are repeated with the same id, so that a slow answer still counts.
static struct {
    uint32_t server;        // 0 = none
    uint8_t txid[LINK_STUN_TXID_SIZE];
} s_asked[2];

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

static int open_socket(void)
{
    const int fd = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    if (fd >= 0) {
        const struct timeval tv = {.tv_usec = POLL_MS * 1000};
        setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
    }
    return fd;
}

// Before MicroLink has resolved its own servers (first connection not made yet). Blocks for up to about 7 s without DNS.
static uint32_t resolve_boot_host(void)
{
    static uint32_t ip;
    static int64_t next;
    if (ip || now_ms() < next) {
        return ip;
    }
    const struct addrinfo hints = {.ai_family = AF_INET, .ai_socktype = SOCK_DGRAM};
    struct addrinfo *res = NULL;
    if (getaddrinfo(s_cfg.boot_host, NULL, &hints, &res) == 0 && res) {
        ip = ntohl(((struct sockaddr_in *)res->ai_addr)->sin_addr.s_addr);
    }
    if (res) {
        freeaddrinfo(res);
    }
    next = now_ms() + DNS_EVERY_MS;
    return ip;
}

static void send_probe(int fd, bool both)
{
    dongle_link_server_t srv[2] = {0};
    s_cfg.servers(srv);
    if (!srv[0].ip && !srv[1].ip) {
        srv[0].ip = resolve_boot_host();
        srv[0].port = 3478;
    }
    if (!srv[0].ip) {
        both = true;
    }
    for (int i = 0; i < 2; i++) {
        if (!srv[i].ip || (i && !both)) {
            continue;
        }
        uint8_t req[LINK_STUN_REQUEST_SIZE];
        if (s_asked[i].server != srv[i].ip) {
            esp_fill_random(s_asked[i].txid, sizeof(s_asked[i].txid));
            s_asked[i].server = srv[i].ip;
        }
        link_stun_request(req, s_asked[i].txid);
        const struct sockaddr_in to = {.sin_family = AF_INET, .sin_port = htons(srv[i].port), .sin_addr.s_addr = htonl(srv[i].ip)};
        if (sendto(fd, req, sizeof(req), 0, (const struct sockaddr *)&to, sizeof(to)) == (ssize_t)sizeof(req)) {
            s_stats.probes++;
        }
    }
}

static void got_packet(const uint8_t *d, size_t len)
{
    for (int i = 0; i < 2; i++) {
        uint32_t ip;
        uint16_t port;
        if (!s_asked[i].server || !link_stun_answer(d, len, s_asked[i].txid, &ip, &port)) {
            continue;
        }
        const int64_t t = now_ms();
        const link_sup_reason_t before = s_sup.pending;
        const link_sup_state_t was = s_sup.state;
        const int64_t since = s_sup.since_ms;
        link_sup_answer(&s_sup, s_asked[i].server, ip, port, s_cfg.connects(), t);
        s_asked[i].server = 0;
        s_answer_ms = t;
        s_stats.answers++;
        if (s_sup.pending == LINK_SUP_CHANGED && before != LINK_SUP_CHANGED) {
            s_stats.changed++;
        }
        if (was != LINK_SUP_OK && was != LINK_SUP_DOUBT) {
            ESP_LOGI(TAG, "UPLINK answers (%s for %lld ms)", link_sup_state_name(was), t - since);
        }
        return;
    }
}

static void link_task(void *arg)
{
    (void)arg;
    int fd = -1;
    usb_ncm_stats_t u;
    usb_ncm_get_stats(&u);
    uint32_t downs = u.link_downs;
    link_sup_init(&s_sup, now_ms());
    for (;;) {
        usb_ncm_get_stats(&u);
        const bool up = usb_ncm_is_link_up();
        link_sup_usb(&s_sup, up, u.link_downs != downs, s_cfg.connects(), now_ms());
        downs = u.link_downs;

        const link_sup_state_t was = s_sup.state;
        const link_sup_action_t a = link_sup_tick(&s_sup, s_cfg.connects(), now_ms());
        if (s_sup.state == LINK_SUP_LOST && was != LINK_SUP_LOST) {
            s_stats.lost++;
            ESP_LOGW(TAG, "UPLINK lost: USB link is up, no answer for %d s", LINK_SUP_LOST_MS / 1000);
        }
        s_stats.state = s_sup.state;
        const bool asked = s_now;
        s_now = false;
        if (a.reconnect != LINK_SUP_NONE || asked) {
            s_stats.reconnects++;
            ESP_LOGW(TAG, "UPLINK reconnect #%lu: %s", (unsigned long)s_stats.reconnects,
                     asked ? "asked for" : link_sup_reason_name(a.reconnect));
            const esp_err_t err = s_cfg.reconnect(a.reconnect);
            if (err != ESP_OK) {
                ESP_LOGW(TAG, "reconnect: %s", esp_err_to_name(err));
            }
        }
        if (fd < 0) {
            fd = open_socket();
        }
        if (fd >= 0 && a.probe) {
            send_probe(fd, a.both);
        }
        uint8_t buf[256];
        const int n = fd >= 0 && up ? recv(fd, buf, sizeof(buf), 0) : -1;
        if (n > 0) {
            got_packet(buf, (size_t)n);
        } else if (fd < 0 || !up || (errno != EAGAIN && errno != EWOULDBLOCK)) {
            vTaskDelay(pdMS_TO_TICKS(POLL_MS));         // recv() did not wait
        }
    }
}

esp_err_t dongle_link_start(const dongle_link_config_t *cfg)
{
    if (!cfg || !cfg->servers || !cfg->boot_host || !cfg->connects || !cfg->reconnect) {
        return ESP_ERR_INVALID_ARG;
    }
    s_cfg = *cfg;
    return xTaskCreate(link_task, "dongle_link", 4096, NULL, 4, NULL) == pdPASS ? ESP_OK : ESP_ERR_NO_MEM;
}

void dongle_link_reconnect_now(void)
{
    s_now = true;
}

void dongle_link_get_stats(dongle_link_stats_t *out)
{
    *out = s_stats;
    out->last_answer_s = s_answer_ms ? (uint32_t)((now_ms() - s_answer_ms) / 1000) : UINT32_MAX;
}
