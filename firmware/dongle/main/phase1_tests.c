/*
 * Work package D, phase 1: MicroLink with the patches in patches/ (D6, D7, D18, D22, D8, STUN),
 * over Wi-Fi, on board A. Start-up, NVS use and hostname are those of firmware/m1_wifi
 * (order from MicroLink examples/basic_connect, MIT, Cameron Malone), so the node keeps
 * its identity. No TinyUSB here; the USB NCM link and NAPT come in phase 2.
 *
 * Test schedule once the tailnet is up (read with firmware/m1_wifi/tools/capture.py):
 *  1. D6: plain lwIP ping (esp_ping, no MicroLink call first) to a peer without a session.
 *  2. D22 A/B with work package A's ping pattern (3 pings every minute):
 *     CONFIG_DONGLE_TEST_PHASE_MIN minutes with the passive keep-alive off, then on.
 *  3. A ping every 2 s for CONFIG_DONGLE_TEST_PHASE_MIN minutes (passive keep-alive on).
 *  Then A's pattern until reset. HEALTH, HEAP and WG lines every 30 s, STACK lines every
 *  5 minutes, a PHASE line after each phase.
 *
 * D8 is handled inside MicroLink (CONFIG_ML_HW_ENTROPY_WITHOUT_WIFI): with Wi-Fi running,
 * as here, it leaves the entropy source alone and says so in the log.
 */
#include <stdio.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs_flash.h"
#include "lwip/ip4_addr.h"
#include "ping/ping_sock.h"
#include "microlink.h"
#include "microlink_internal.h"  /* ml_wg_mgr_peer_is_up, ml_wg_mgr_get_stats, ml_wg_mgr_set_passive_keepalive */
#include "secrets.h"

static const char *TAG = "dongle";

#define EVT_IP          BIT0
#define EVT_CONNECTED   BIT1
#define EVT_REFUSED     BIT2
#define EVT_PING_DONE   BIT3

#define HEALTH_EVERY_S  30
#define STACKS_EVERY_S  300

static EventGroupHandle_t s_evt;
static uint32_t s_wifi_lost, s_ts_connected, s_ts_reconnecting;
static int64_t s_last_health_us, s_last_stacks_us;
static RTC_NOINIT_ATTR uint32_t s_boot_magic, s_boot_count;
static const char *const STATE[] = {"IDLE", "WIFI_WAIT", "CONNECTING", "REGISTERING", "CONNECTED",
                                    "RECONNECTING", "ERROR", "AUTH_FAILED", "NEEDS_LOGIN"};

static const char *state_name(microlink_state_t s)
{
    return (size_t)s < sizeof(STATE) / sizeof(STATE[0]) ? STATE[s] : "?";
}

static int64_t now_ms(void)
{
    return esp_timer_get_time() / 1000;
}

/* ---- Wi-Fi (as in m1_wifi) ---- */

static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_lost++;
        xEventGroupClearBits(s_evt, EVT_IP);
        ESP_LOGW(TAG, "WIFI lost #%lu reason=%d", (unsigned long)s_wifi_lost,
                 ((wifi_event_sta_disconnected_t *)data)->reason);
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ESP_LOGI(TAG, "WIFI ip=" IPSTR, IP2STR(&((ip_event_got_ip_t *)data)->ip_info.ip));
        xEventGroupSetBits(s_evt, EVT_IP);
    }
}

static void wifi_start(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    esp_netif_create_default_wifi_sta();
    wifi_init_config_t init = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&init));
    ESP_ERROR_CHECK(esp_wifi_set_storage(WIFI_STORAGE_RAM));  /* no second copy of the password in NVS */
    ESP_ERROR_CHECK(esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, on_wifi, NULL));
    ESP_ERROR_CHECK(esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, on_wifi, NULL));

    wifi_config_t cfg = {.sta = {.sae_pwe_h2e = WPA3_SAE_PWE_BOTH, .pmf_cfg = {.capable = true}}};
    memcpy(cfg.sta.ssid, secret_wifi_ssid, strnlen(secret_wifi_ssid, sizeof(cfg.sta.ssid)));
    memcpy(cfg.sta.password, secret_wifi_password, strnlen(secret_wifi_password, sizeof(cfg.sta.password)));
    cfg.sta.threshold.authmode = cfg.sta.password[0] ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_STA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &cfg));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_ERROR_CHECK(esp_wifi_set_ps(WIFI_PS_NONE));
}

/* Runs on MicroLink's own task, which must not call microlink_stop(): only set flags here. */
static void on_state(microlink_t *ml, microlink_state_t state, void *ctx)
{
    ESP_LOGI(TAG, "TAILNET state=%s at %lld ms", state_name(state), now_ms());
    if (state == ML_STATE_CONNECTED) {
        s_ts_connected++;
        xEventGroupSetBits(s_evt, EVT_CONNECTED);
    } else if (state == ML_STATE_RECONNECTING) {
        s_ts_reconnecting++;
    } else if (state == ML_STATE_AUTH_FAILED || state == ML_STATE_NEEDS_LOGIN) {
        xEventGroupSetBits(s_evt, EVT_REFUSED);
    }
}

/* ---- diagnostics ---- */

static void print_wg(microlink_t *ml)
{
    ml_wg_stats_t s;
    if (ml_wg_mgr_get_stats(ml, &s) != ESP_OK) return;
    ESP_LOGI(TAG, "WG ondemand=%lu queued=%lu q_sent=%lu q_dropped=%lu nomem=%lu "
             "hs_init_tx=%lu hs_initiator=%lu hs_responder=%lu passive_ka=%lu",
             (unsigned long)s.ondemand_requests, (unsigned long)s.pending_queued,
             (unsigned long)s.pending_sent, (unsigned long)s.pending_dropped,
             (unsigned long)s.no_session_dropped, (unsigned long)s.hs_initiations,
             (unsigned long)s.hs_initiator_done, (unsigned long)s.hs_responder_done,
             (unsigned long)s.passive_keepalives);
}

static void print_heap(void)
{
    ESP_LOGI(TAG, "HEAP internal free=%u min=%u largest=%u | psram free=%u min=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM),
             (unsigned)heap_caps_get_minimum_free_size(MALLOC_CAP_SPIRAM));
}

static void print_stacks(void)
{
    UBaseType_t n = uxTaskGetNumberOfTasks() + 4;
    TaskStatus_t *t = calloc(n, sizeof(*t));
    if (!t) return;
    n = uxTaskGetSystemState(t, n, NULL);
    for (UBaseType_t i = 0; i < n; i++) {
        ESP_LOGI(TAG, "STACK %-16s prio=%-2u unused_min=%lu bytes", t[i].pcTaskName,
                 (unsigned)t[i].uxCurrentPriority, (unsigned long)t[i].usStackHighWaterMark);
    }
    free(t);
}

static void print_peers(microlink_t *ml)
{
    int n = microlink_get_peer_count(ml), online = 0;
    for (int i = 0; i < n; i++) {
        microlink_peer_info_t p = {0};
        if (microlink_get_peer_info(ml, i, &p) != ESP_OK) continue;
        char ip[16];
        microlink_ip_to_str(p.vpn_ip, ip);
        ESP_LOGI(TAG, "PEER %d %s online=%d direct=%d session=%d", i, ip, p.online, p.direct_path,
                 ml_wg_mgr_peer_is_up(ml, p.vpn_ip));  /* no names */
        online += p.online;
    }
    ESP_LOGI(TAG, "PEERS total=%d online=%d", n, online);
}

static void print_health(microlink_t *ml)
{
    wifi_ap_record_t ap = {0};
    esp_wifi_sta_get_ap_info(&ap);
    ESP_LOGI(TAG, "HEALTH up=%llds state=%s wifi_lost=%lu connected=%lu reconnecting=%lu rssi=%d",
             esp_timer_get_time() / 1000000, state_name(microlink_get_state(ml)), (unsigned long)s_wifi_lost,
             (unsigned long)s_ts_connected, (unsigned long)s_ts_reconnecting, ap.rssi);
    print_heap();
    print_wg(ml);
}

/* Health every 30 s and stacks/peers every 5 minutes, from whatever loop is waiting */
static void periodic(microlink_t *ml)
{
    int64_t t = esp_timer_get_time();
    if (t - s_last_health_us >= HEALTH_EVERY_S * 1000000LL) {
        s_last_health_us = t;
        print_health(ml);
    }
    if (t - s_last_stacks_us >= STACKS_EVERY_S * 1000000LL) {
        s_last_stacks_us = t;
        print_stacks();
        print_peers(ml);
    }
}

/* ---- pings: plain lwIP (esp_ping, raw ICMP socket), never a MicroLink call ---- */

typedef struct {
    bool verbose;
    int64_t t0_us;
    int64_t first_reply_us;
    uint32_t rx, tx;
} ping_ctx_t;

static void on_ping_ok(esp_ping_handle_t h, void *arg)
{
    ping_ctx_t *c = arg;
    uint32_t ms = 0;
    uint16_t seq = 0;
    esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &ms, sizeof(ms));
    esp_ping_get_profile(h, ESP_PING_PROF_SEQNO, &seq, sizeof(seq));
    if (!c->first_reply_us) c->first_reply_us = esp_timer_get_time();
    if (c->verbose) {
        ESP_LOGI(TAG, "PING seq=%u time=%lu ms (t+%lld ms)", seq, (unsigned long)ms,
                 (esp_timer_get_time() - c->t0_us) / 1000);
    }
}

static void on_ping_timeout(esp_ping_handle_t h, void *arg)
{
    ping_ctx_t *c = arg;
    uint16_t seq = 0;
    esp_ping_get_profile(h, ESP_PING_PROF_SEQNO, &seq, sizeof(seq));
    ESP_LOGW(TAG, "PING seq=%u timeout (t+%lld ms)", seq, (esp_timer_get_time() - c->t0_us) / 1000);
}

static void on_ping_end(esp_ping_handle_t h, void *arg)
{
    ping_ctx_t *c = arg;
    esp_ping_get_profile(h, ESP_PING_PROF_REPLY, &c->rx, sizeof(c->rx));
    esp_ping_get_profile(h, ESP_PING_PROF_REQUEST, &c->tx, sizeof(c->tx));
    xEventGroupSetBits(s_evt, EVT_PING_DONE);
}

/* Blocks until the session ends; keeps the periodic prints going meanwhile. */
static bool run_ping(microlink_t *ml, uint32_t ip_host_order, int count, uint32_t interval_ms,
                     uint32_t timeout_ms, bool verbose, ping_ctx_t *c)
{
    memset(c, 0, sizeof(*c));
    c->verbose = verbose;
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = count;
    cfg.interval_ms = interval_ms;
    cfg.timeout_ms = timeout_ms;
    cfg.task_stack_size = 4096;
    ip_addr_set_ip4_u32(&cfg.target_addr, lwip_htonl(ip_host_order));
    esp_ping_callbacks_t cb = {.cb_args = c, .on_ping_success = on_ping_ok,
                               .on_ping_timeout = on_ping_timeout, .on_ping_end = on_ping_end};
    esp_ping_handle_t h;
    xEventGroupClearBits(s_evt, EVT_PING_DONE);
    if (esp_ping_new_session(&cfg, &cb, &h) != ESP_OK) {
        ESP_LOGE(TAG, "PING session failed");
        return false;
    }
    c->t0_us = esp_timer_get_time();
    esp_ping_start(h);
    while (!(xEventGroupWaitBits(s_evt, EVT_PING_DONE, pdTRUE, pdTRUE, pdMS_TO_TICKS(1000)) & EVT_PING_DONE)) {
        periodic(ml);
    }
    esp_ping_delete_session(h);
    return true;
}

static void wait_s(microlink_t *ml, int seconds)
{
    int64_t end = esp_timer_get_time() + seconds * 1000000LL;
    while (esp_timer_get_time() < end) {
        periodic(ml);
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}

static uint32_t pick_target(microlink_t *ml)
{
    ip4_addr_t want;
    uint32_t want_ip = ip4addr_aton(CONFIG_DONGLE_PING_TARGET, &want) ? lwip_ntohl(want.addr) : 0;
    uint32_t first_online = 0;
    int n = microlink_get_peer_count(ml);
    for (int i = 0; i < n; i++) {
        microlink_peer_info_t p = {0};
        if (microlink_get_peer_info(ml, i, &p) != ESP_OK || !p.online) continue;
        if (p.vpn_ip == want_ip) return want_ip;
        if (!first_online) first_online = p.vpn_ip;
    }
    return first_online;
}

/* 1. D6: the first packet to a peer without a session must start the handshake itself. */
static void test_d6(microlink_t *ml, uint32_t ip)
{
    char s[16];
    microlink_ip_to_str(ip, s);
    ml_wg_stats_t a = {0}, b = {0};
    ml_wg_mgr_get_stats(ml, &a);
    bool before = ml_wg_mgr_peer_is_up(ml, ip);
    ESP_LOGI(TAG, "D6 TEST target=%s session_before=%d; plain lwIP ping, no MicroLink call first", s, before);
    ping_ctx_t c;
    run_ping(ml, ip, 5, 1000, 2000, true, &c);
    ml_wg_mgr_get_stats(ml, &b);
    ESP_LOGI(TAG, "D6 RESULT target=%s replies=%lu/%lu first_reply_after=%lld ms session_before=%d session_after=%d "
             "ondemand=+%lu queued=+%lu q_sent=+%lu q_dropped=+%lu hs_initiator=+%lu hs_responder=+%lu",
             s, (unsigned long)c.rx, (unsigned long)c.tx,
             c.first_reply_us ? (c.first_reply_us - c.t0_us) / 1000 : -1LL, before, ml_wg_mgr_peer_is_up(ml, ip),
             (unsigned long)(b.ondemand_requests - a.ondemand_requests),
             (unsigned long)(b.pending_queued - a.pending_queued),
             (unsigned long)(b.pending_sent - a.pending_sent),
             (unsigned long)(b.pending_dropped - a.pending_dropped),
             (unsigned long)(b.hs_initiator_done - a.hs_initiator_done),
             (unsigned long)(b.hs_responder_done - a.hs_responder_done));
}

/* 2./3. One measurement phase; a PHASE line with the handshake counts at the end. */
static void run_phase(microlink_t *ml, uint32_t ip, const char *name, bool passive, bool every_2s)
{
    const int minutes = CONFIG_DONGLE_TEST_PHASE_MIN;
    ml_wg_mgr_set_passive_keepalive(ml, passive);
    ml_wg_stats_t a = {0}, b = {0};
    ml_wg_mgr_get_stats(ml, &a);
    ESP_LOGI(TAG, "PHASE %s start: %d min, passive_keepalive=%d, %s", name, minutes, passive,
             every_2s ? "1 ping every 2 s" : "3 pings every 60 s");
    uint32_t tx = 0, rx = 0;
    ping_ctx_t c;
    if (every_2s) {
        run_ping(ml, ip, minutes * 30, 2000, 1500, false, &c);
        tx = c.tx;
        rx = c.rx;
    } else {
        for (int m = 0; m < minutes; m++) {
            int64_t start = esp_timer_get_time();
            run_ping(ml, ip, 3, 1000, 2000, false, &c);
            tx += c.tx;
            rx += c.rx;
            ESP_LOGI(TAG, "PING round %d/%d: %lu/%lu replies", m + 1, minutes, (unsigned long)c.rx, (unsigned long)c.tx);
            int64_t left = 60 - (esp_timer_get_time() - start) / 1000000;
            if (left > 0) wait_s(ml, (int)left);
        }
    }
    ml_wg_mgr_get_stats(ml, &b);
    ESP_LOGI(TAG, "PHASE %s done: pings=%lu/%lu handshakes: as_initiator=+%lu as_responder=+%lu init_tx=+%lu "
             "passive_ka=+%lu ondemand=+%lu q_dropped=+%lu", name, (unsigned long)rx, (unsigned long)tx,
             (unsigned long)(b.hs_initiator_done - a.hs_initiator_done),
             (unsigned long)(b.hs_responder_done - a.hs_responder_done),
             (unsigned long)(b.hs_initiations - a.hs_initiations),
             (unsigned long)(b.passive_keepalives - a.passive_keepalives),
             (unsigned long)(b.ondemand_requests - a.ondemand_requests),
             (unsigned long)(b.pending_dropped - a.pending_dropped));
}

void app_main(void)
{
    if (s_boot_magic != 0x44314131) {
        s_boot_magic = 0x44314131;
        s_boot_count = 0;
    }
    s_boot_count++;
    ESP_LOGI(TAG, "BOOT #%lu reset_reason=%d", (unsigned long)s_boot_count, esp_reset_reason());

    /* Never erase NVS here: it holds the node keys, and the auth key may work only once. */
    ESP_ERROR_CHECK(nvs_flash_init());
    s_evt = xEventGroupCreate();
    wifi_start();
    xEventGroupWaitBits(s_evt, EVT_IP, pdFALSE, pdTRUE, portMAX_DELAY);
    ESP_LOGI(TAG, "HEAP before MicroLink: internal=%u psram=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    microlink_config_t cfg = {.auth_key = secret_ts_authkey, .device_name = CONFIG_DONGLE_HOSTNAME};
    microlink_t *ml = microlink_init(&cfg);
    if (!ml) {
        ESP_LOGE(TAG, "microlink_init failed");
        return;
    }
    microlink_set_state_callback(ml, on_state, NULL);
    ESP_ERROR_CHECK(microlink_start(ml));

    EventBits_t bits = xEventGroupWaitBits(s_evt, EVT_CONNECTED | EVT_REFUSED, pdFALSE, pdFALSE, portMAX_DELAY);
    if (bits & EVT_REFUSED) {
        ESP_LOGE(TAG, "REGISTRATION REFUSED (%s): stopping, no retries", state_name(microlink_get_state(ml)));
        microlink_stop(ml);
        return;
    }
    char ip[16];
    microlink_ip_to_str(microlink_get_vpn_ip(ml), ip);
    ESP_LOGI(TAG, "TAILNET ip=%s", ip);

    /* First thing, before DISCO or anything else may have set up a session */
    uint32_t target = pick_target(ml);
    if (target) {
        test_d6(ml, target);
    } else {
        ESP_LOGW(TAG, "D6 TEST skipped: no peer online");
    }
    print_peers(ml);
    print_stacks();
    print_health(ml);
    s_last_health_us = s_last_stacks_us = esp_timer_get_time();

    if (!target) target = pick_target(ml);
    if (target) {
        run_phase(ml, target, "A_PATTERN_D22_OFF", false, false);
        run_phase(ml, target, "A_PATTERN_D22_ON", true, false);
        run_phase(ml, target, "PING_2S_D22_ON", true, true);
    }
    ESP_LOGI(TAG, "TESTS done; A's pattern with the passive keep-alive on until reset");
    ml_wg_mgr_set_passive_keepalive(ml, true);
    for (;;) {
        if (xEventGroupGetBits(s_evt) & EVT_REFUSED) {
            ESP_LOGE(TAG, "REGISTRATION REFUSED later (%s): stopping", state_name(microlink_get_state(ml)));
            microlink_stop(ml);
            return;
        }
        ping_ctx_t c;
        target = pick_target(ml);
        if (target) {
            run_ping(ml, target, 3, 1000, 2000, false, &c);
            ESP_LOGI(TAG, "PING %lu/%lu replies", (unsigned long)c.rx, (unsigned long)c.tx);
        }
        wait_s(ml, 57);
    }
}
