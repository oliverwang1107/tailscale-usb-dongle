#include "bench_server.h"

#include <errno.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include "usb_ncm_netif.h"
#include "usb_recovery.h"

#define BUF 5840
#define TASK_PRIO 5
static const char *TAG = "bench";

static int listen_on(int type, uint16_t port)
{
    const int s = socket(AF_INET, type, 0);
    const struct sockaddr_in a = { .sin_family = AF_INET, .sin_port = htons(port), .sin_addr.s_addr = htonl(INADDR_ANY) };
    const int on = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on));
    ESP_ERROR_CHECK(s < 0 || bind(s, (const struct sockaddr *)&a, sizeof(a)) ? ESP_FAIL : ESP_OK);
    if (type == SOCK_STREAM) {
        ESP_ERROR_CHECK(listen(s, 2) ? ESP_FAIL : ESP_OK);
    }
    return s;
}

static bool send_all(int s, const uint8_t *p, size_t n)
{
    while (n) {
        const int r = send(s, p, n, 0);
        if (r <= 0) {
            return false;
        }
        p += r;
        n -= r;
    }
    return true;
}

// First line of a connection; what follows it in the same read is lost, so clients wait for the "\n" answer.
static long read_number(int s)
{
    char line[16];
    size_t n = 0;
    while (n < sizeof(line) - 1 && recv(s, line + n, 1, 0) == 1 && line[n] != '\n') {
        n++;
    }
    line[n] = '\0';
    return strtol(line, NULL, 10);
}

static void tcp_sink(int s, struct sockaddr_in *peer, uint8_t *buf)
{
    uint64_t total = 0;
    int64_t t0 = 0, t1 = 0;
    int n;
    while ((n = recv(s, buf, BUF, 0)) > 0) {
        t1 = esp_timer_get_time();
        if (!t0) {
            t0 = t1;
        }
        total += n;
    }
    char line[48];
    n = snprintf(line, sizeof(line), "%" PRIu64 " %" PRId64 "\n", total, t1 - t0);
    send(s, line, n, 0);
}

static void tcp_source(int s, struct sockaddr_in *peer, uint8_t *buf)
{
    const int64_t end = esp_timer_get_time() + read_number(s) * 1000000LL;
    while (esp_timer_get_time() < end && send_all(s, buf, BUF)) { }
}

static void tcp_echo(int s, struct sockaddr_in *peer, uint8_t *buf)
{
    int n;
    while ((n = recv(s, buf, BUF, 0)) > 0 && send_all(s, buf, n)) { }
}

// lwIP ignores MSG_WAITALL
static bool recv_exact(int s, uint8_t *p, size_t n)
{
    while (n) {
        const int r = recv(s, p, n, 0);
        if (r <= 0) {
            return false;
        }
        p += r;
        n -= r;
    }
    return true;
}

static void tcp_tunnel(int s, struct sockaddr_in *peer, uint8_t *buf)
{
    enum { PLAIN = 1240, SEALED = 1340 };       // TCP payload of a 1280-byte packet; IP packet + WireGuard overhead
    struct sockaddr_in to = *peer;
    to.sin_port = htons(read_number(s));
    send(s, "\n", 1, 0);
    const int u = socket(AF_INET, SOCK_DGRAM, 0);
    uint32_t seq = 0, retries = 0;
    while (recv_exact(s, buf + 100, PLAIN)) {
        memcpy(buf, &seq, 4);
        while (sendto(u, buf, SEALED, 0, (struct sockaddr *)&to, sizeof(to)) < 0 && errno == ENOMEM) {
            retries++;
            vTaskDelay(1);
        }
        seq++;
    }
    ESP_LOGI(TAG, "tunnel model: %" PRIu32 " datagrams, %" PRIu32 " waits for queue space", seq, retries);
    close(u);
}

typedef struct {
    uint16_t port;
    void (*serve)(int, struct sockaddr_in *, uint8_t *);
    const char *name;
} tcp_service_t;

static void tcp_task(void *arg)
{
    const tcp_service_t *svc = arg;
    uint8_t *buf = heap_caps_calloc(1, BUF, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
    assert(buf);
    const int ls = listen_on(SOCK_STREAM, svc->port);
    while (true) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        const int s = accept(ls, (struct sockaddr *)&peer, &len);
        if (s < 0) {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }
        const struct timeval tv = { .tv_sec = 10 };     // a vanished client must not block the service
        setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv));
        svc->serve(s, &peer, buf);
        shutdown(s, SHUT_WR);
        close(s);
    }
}

static void udp_sink_task(void *arg)
{
    static uint8_t buf[1600];
    const int s = listen_on(SOCK_DGRAM, 5005);
    uint32_t count = 0;
    uint64_t bytes = 0;
    int64_t t0 = 0, t1 = 0;
    while (true) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        const int n = recvfrom(s, buf, sizeof(buf), 0, (struct sockaddr *)&peer, &len);
        if (n >= 8 && !memcmp(buf, "DATA", 4)) {
            t1 = esp_timer_get_time();
            if (!count++) {
                t0 = t1;
            }
            bytes += n;
        } else if (n == 4 && !memcmp(buf, "STAT", 4)) {
            const int r = snprintf((char *)buf, sizeof(buf), "%" PRIu32 " %" PRIu64 " %" PRId64, count, bytes, t1 - t0);
            sendto(s, buf, r, 0, (struct sockaddr *)&peer, len);
        } else if (n == 4 && !memcmp(buf, "RSET", 4)) {
            count = 0;
            bytes = 0;
            sendto(s, "OK", 2, 0, (struct sockaddr *)&peer, len);
        }
    }
}

static void udp_source_task(void *arg)
{
    static uint8_t buf[1600];
    const int s = listen_on(SOCK_DGRAM, 5006);
    while (true) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        const int n = recvfrom(s, buf, 63, 0, (struct sockaddr *)&peer, &len);
        int size = 0, secs = 0;
        long bps = 0;
        if (n <= 0) {
            continue;
        }
        buf[n] = '\0';
        if (sscanf((char *)buf, "%d %d %ld", &size, &secs, &bps) != 3 || size < 8 || size > 1472) {
            continue;
        }
        uint32_t seq = 0, refused = 0;
        const int64_t t0 = esp_timer_get_time(), end = t0 + secs * 1000000LL;
        int64_t now;
        while ((now = esp_timer_get_time()) < end) {
            if (bps && (int64_t)seq * size * 8 * 1000000 / bps > now - t0) {
                vTaskDelay(1);
                continue;
            }
            memcpy(buf, "DATA", 4);
            memcpy(buf + 4, &seq, 4);
            if (sendto(s, buf, size, 0, (struct sockaddr *)&peer, len) < 0) {
                refused++;              // queue full: same datagram again after a tick
                vTaskDelay(1);
                continue;
            }
            seq++;
        }
        vTaskDelay(pdMS_TO_TICKS(50));
        const int r = snprintf((char *)buf, sizeof(buf), "DONE%" PRIu32 " %" PRIu32, seq, refused);
        sendto(s, buf, r, 0, (struct sockaddr *)&peer, len);
    }
}

static int cpu_report(char *out, size_t size)
{
    static configRUN_TIME_COUNTER_TYPE last_idle[2];
    static int64_t last;
    const int64_t now = esp_timer_get_time();
    int busy[2];
    for (int c = 0; c < 2; c++) {
        const configRUN_TIME_COUNTER_TYPE idle = ulTaskGetIdleRunTimeCounterForCore(c);
        busy[c] = 100 - (int)((uint64_t)(uint32_t)(idle - last_idle[c]) * 100 / (now - last));
        last_idle[c] = idle;
    }
    last = now;
    return snprintf(out, size, "cpu0 %d%% cpu1 %d%%", busy[0], busy[1]);
}

static void replug_task(void *arg)
{
    vTaskDelay(pdMS_TO_TICKS(200));
    usb_ncm_replug(1000);
    vTaskDelete(NULL);
}

void bench_command(const char *line, char *reply, size_t reply_len)
{
    if (usb_recovery_command(line, reply, reply_len)) {
        return;
    }
    if (!strcmp(line, "stats")) {
        usb_ncm_stats_t s;
        usb_ncm_get_stats(&s);
        snprintf(reply, reply_len,
                 "{\"up_s\":%" PRId64 ",\"tx_frames\":%" PRIu32 ",\"tx_bytes\":%" PRIu32 ",\"tx_drop_full\":%" PRIu32 ",\"tx_drop_link\":%" PRIu32
                 ",\"tx_ntb_busy\":%" PRIu32 ",\"tx_queue_peak\":%" PRIu32 ",\"tx_queue_size\":%" PRIu32 ",\"rx_frames\":%" PRIu32 ",\"rx_bytes\":%" PRIu32
                 ",\"rx_drop\":%" PRIu32 ",\"rx_stalls\":%" PRIu32 ",\"rx_inflight_peak\":%" PRIu32 ",\"link_ups\":%" PRIu32 ",\"link_downs\":%" PRIu32
                 ",\"heap\":%u,\"heap_min\":%u,\"timer_left_s\":%" PRIu32 ",\"crashes\":%" PRIu32 ",\"reset\":\"%s\"}",
                 esp_timer_get_time() / 1000000, s.tx_frames, s.tx_bytes, s.tx_drop_full, s.tx_drop_link, s.tx_ntb_busy, s.tx_queue_peak,
                 s.tx_queue_size, s.rx_frames, s.rx_bytes, s.rx_drop, s.rx_stalls, s.rx_inflight_peak, s.link_ups, s.link_downs,
                 (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
                 usb_recovery_timer_left_s(), usb_recovery_crash_count(), usb_recovery_reset_reason());
    } else if (!strcmp(line, "cpu")) {
        cpu_report(reply, reply_len);
    } else if (!strcmp(line, "config")) {
        snprintf(reply, reply_len, "{\"in_n\":%d,\"in_size\":%d,\"out_n\":%d,\"out_size\":%d,\"txq\":%d,\"rx_min_free\":%d,\"prio\":%d,\"core\":%d}",
                 CONFIG_TINYUSB_NCM_IN_NTB_BUFFS_COUNT, CONFIG_TINYUSB_NCM_IN_NTB_BUFF_MAX_SIZE, CONFIG_TINYUSB_NCM_OUT_NTB_BUFFS_COUNT,
                 CONFIG_TINYUSB_NCM_OUT_NTB_BUFF_MAX_SIZE, CONFIG_USB_NCM_TX_QUEUE_BYTES, CONFIG_USB_NCM_RX_MIN_FREE_HEAP, CONFIG_USB_NCM_TASK_PRIO,
                 CONFIG_USB_NCM_TASK_CORE);
    } else if (!strcmp(line, "replug")) {
        xTaskCreate(replug_task, "replug", 3072, NULL, 5, NULL);
        snprintf(reply, reply_len, "OK replug");
    } else if (!strcmp(line, "crash")) {
        extern void test_crash_arm(int count);
        test_crash_arm(1);
        snprintf(reply, reply_len, "OK one panic");
    } else if (!strcmp(line, "crashloop")) {
        extern void test_crash_arm(int count);
        test_crash_arm(10);
        snprintf(reply, reply_len, "OK panic on every boot until download mode");
    } else {
        snprintf(reply, reply_len, "ERR unknown command");
    }
}

static void control_task(void *arg)
{
    static char line[64], reply[700];
    const int s = listen_on(SOCK_DGRAM, 5000);
    while (true) {
        struct sockaddr_in peer;
        socklen_t len = sizeof(peer);
        const int n = recvfrom(s, line, sizeof(line) - 1, 0, (struct sockaddr *)&peer, &len);
        if (n > 0) {
            line[n] = '\0';
            bench_command(line, reply, sizeof(reply));
            sendto(s, reply, strlen(reply), 0, (struct sockaddr *)&peer, len);
        }
    }
}

void bench_server_start(void)
{
    static const tcp_service_t svc[] = {
        { 5001, tcp_sink, "tcp_sink" }, { 5002, tcp_source, "tcp_source" },
        { 5003, tcp_echo, "tcp_echo" }, { 5004, tcp_tunnel, "tcp_tunnel" },
    };
    for (size_t i = 0; i < sizeof(svc) / sizeof(svc[0]); i++) {
        xTaskCreate(tcp_task, svc[i].name, 4096, (void *)&svc[i], TASK_PRIO, NULL);
    }
    xTaskCreate(udp_sink_task, "udp_sink", 4096, NULL, TASK_PRIO, NULL);
    xTaskCreate(udp_source_task, "udp_source", 4096, NULL, TASK_PRIO, NULL);
    xTaskCreate(control_task, "control", 4096, NULL, TASK_PRIO + 1, NULL);
}
