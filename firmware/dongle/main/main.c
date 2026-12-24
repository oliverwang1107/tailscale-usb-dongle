/*
 * Work package D, phase 2: the PC reaches the tailnet through the stick.
 *
 * USB CDC-NCM network card (work package B's components, unchanged) + MicroLink with patches/ (phase 1) +
 * NAPT on the USB netif only (D4, D5) + forwarding limited to USB <-> tunnel (D28, components/dongle_net).
 *
 * Two build profiles (main/Kconfig.projbuild, sdkconfig.profile_*):
 *   test     (D27)  Wi-Fi station is the uplink. USB side 192.168.78.1/24; our own DHCP server gives the host
 *                   192.168.78.2 with no router, no DNS, and optionally the route 100.64.0.0/10 via the stick
 *                   (option 121 and/or 249, CONFIG_DONGLE_DHCP_ROUTE_*).
 *   product (D9)    no Wi-Fi; USB side static 192.168.137.2/24, gateway and DNS 192.168.137.1 (the host shares
 *                   its connection). Hardware entropy on from the first lines of app_main (D29).
 *
 * Start-up, NVS use and hostname are those of firmware/m1_wifi (order from MicroLink examples/basic_connect,
 * MIT, Cameron Malone), so board A keeps its identity. NVS is never erased.
 *
 * Board A keeps its name (CONFIG_DONGLE_HOSTNAME for CONFIG_DONGLE_HOSTNAME_MAC); any other board is called
 * CONFIG_DONGLE_HOSTNAME_PREFIX + the last 3 bytes of its MAC. A board without a node key in NVS does not register
 * on its own (the auth key may work only once): USB and the console run, and the console command "register"
 * starts MicroLink (or build with CONFIG_DONGLE_REGISTER_NEW_NODE).
 *
 * The product must get out of every trouble by itself (docs: report of package reliab): repeated crashes only make the
 * next start wait (usb_recovery), a refused registration is asked again by MicroLink, an expired node key is replaced
 * (the user has to log in again), and components/dongle_link reconnects as soon as the uplink is back or has changed.
 *
 * Console (TinyUSB CDC; "help" lists the component's own commands): st, stack, peers, sping, route, register, rebind, ?
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "lwip/ip4_addr.h"
#include "lwip/stats.h"
#include "ping/ping_sock.h"
#include "microlink.h"
#include "microlink_internal.h"  /* ml_wg_mgr_peer_is_up, ml_wg_mgr_get_stats */
#include "ml_filter.h"
#include "usb_recovery.h"
#include "usb_ncm_netif.h"
#include "dongle_led.h"
#include "dongle_link.h"
#include "dongle_net.h"
#include "dongle_nvs.h"
#include "dongle_dns.h"
#include "dongle_perf.h"
#include "dongle_rekey.h"
#include "secrets.h"

/* D36: the product image carries no auth key. The node key in NVS is enough; if the control plane wants a new login,
 * it sends a URL that the user opens (shown on the console by print_login_url). */
#if CONFIG_DONGLE_PROFILE_PRODUCT
#define AUTH_KEY ""
#else
#define AUTH_KEY secret_ts_authkey
#endif
#if CONFIG_DONGLE_PROFILE_TEST
#include "esp_wifi.h"
#else
#include "bootloader_random.h"
#endif

static const char *TAG = "dongle";

#define EVT_UPLINK      BIT0    /* test: Wi-Fi has an address; product: USB link up */
#define EVT_CONNECTED   BIT1
#define EVT_REFUSED     BIT2
#define EVT_PING_DONE   BIT3
#define EVT_REGISTER    BIT4    /* console "register": a board without a node key may register */

#define LOGIN_URL_EVERY_S 30    /* the user is waiting for it, so not only with the health lines */

#if CONFIG_DONGLE_DHCP_ROUTE_121
#define DHCP_ROUTES DONGLE_ROUTE_OPT121
#elif CONFIG_DONGLE_DHCP_ROUTE_249
#define DHCP_ROUTES DONGLE_ROUTE_OPT249
#elif CONFIG_DONGLE_DHCP_ROUTE_BOTH
#define DHCP_ROUTES (DONGLE_ROUTE_OPT121 | DONGLE_ROUTE_OPT249)
#else
#define DHCP_ROUTES 0
#endif
#if CONFIG_DONGLE_REGISTER_NEW_NODE
#define REGISTER_NEW_NODE true
#else
#define REGISTER_NEW_NODE false
#endif

typedef struct {
    char line[64];
} cmd_t;

static EventGroupHandle_t s_evt;
static QueueHandle_t s_cmdq;
static microlink_t *s_ml;
static uint32_t s_wifi_lost, s_ts_connected, s_ts_reconnecting;
static bool s_nvs_closed, s_wait_register;  /* the user has to do something: shown by the LED */
static int64_t s_last_health_us, s_last_poll_us, s_last_url_us;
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

/* ---- faults on purpose, to test the recovery (never in an image for a user) ---- */

#if CONFIG_DONGLE_TEST_FAULTS
#define FAULT_MAGIC 0x46415554u
/* "crash <n> [early]": the next n boots crash as well. Survives the crashes, garbage after power-on. */
static RTC_NOINIT_ATTR struct {
    uint32_t magic, left, early;
} s_fault;

static void fault_point(bool early)
{
    if (s_fault.magic == FAULT_MAGIC && s_fault.left && !!s_fault.early == early) {
        s_fault.left--;
        ESP_LOGE(TAG, "FAULT crashing on purpose, %lu more to come", (unsigned long)s_fault.left);
        vTaskDelay(pdMS_TO_TICKS(300));
        abort();
    }
}

static void fault_command(int n, bool early)
{
    s_fault.magic = FAULT_MAGIC;
    s_fault.left = n;
    s_fault.early = early;
    ESP_LOGE(TAG, "FAULT crash now, then in the next %d boots %s USB is up", n, early ? "before" : "after");
    vTaskDelay(pdMS_TO_TICKS(300));
    abort();
}
#else
static void fault_point(bool early) { }
#endif

/* ---- uplink ---- */

#if CONFIG_DONGLE_PROFILE_TEST
/* Wi-Fi as in m1_wifi */
static void on_wifi(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START) {
        esp_wifi_connect();
    } else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED) {
        s_wifi_lost++;
        xEventGroupClearBits(s_evt, EVT_UPLINK);
        ESP_LOGW(TAG, "WIFI lost #%lu reason=%d", (unsigned long)s_wifi_lost,
                 ((wifi_event_sta_disconnected_t *)data)->reason);
        vTaskDelay(pdMS_TO_TICKS(500));
        esp_wifi_connect();
    } else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP) {
        ESP_LOGI(TAG, "WIFI ip=" IPSTR, IP2STR(&((ip_event_got_ip_t *)data)->ip_info.ip));
        xEventGroupSetBits(s_evt, EVT_UPLINK);
    }
}

static void uplink_start(void)
{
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

static int wifi_rssi(void)
{
    wifi_ap_record_t ap = {0};
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK ? ap.rssi : 0;
}
#else
/* Product: the uplink is the host's shared connection over the same USB link */
static void on_usb_link(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (id == USB_NCM_EVENT_LINK_UP) {
        xEventGroupSetBits(s_evt, EVT_UPLINK);
    } else {
        xEventGroupClearBits(s_evt, EVT_UPLINK);
    }
}

static void uplink_start(void)
{
    ESP_ERROR_CHECK(esp_event_handler_register(USB_NCM_EVENT, ESP_EVENT_ANY_ID, on_usb_link, NULL));
    if (usb_ncm_is_link_up()) {
        xEventGroupSetBits(s_evt, EVT_UPLINK);
    }
}

static int wifi_rssi(void)
{
    return 0;
}
#endif

/* ---- expired node key ---- */

#define REKEY_MAGIC 0x52454b59u
/* Node keys replaced since one was last accepted; survives the restart that goes with it, garbage after power-on. */
static RTC_NOINIT_ATTR struct {
    uint32_t magic, done;
} s_rekey;

#if CONFIG_DONGLE_REKEY_EXPIRED
#define REPLACES_KEY true
/* The control plane has said that the node key expired, and no auth key can help: a new login needs a new node key
 * (Tailscale's own client does the same). Only the two entries of that key are removed. The machine key stays, so it
 * is the same device for the control plane. A restart is the one way to start MicroLink again that cannot leave tasks
 * or memory of the old instance behind. */
static void replace_expired_key(void)
{
    static bool said;
    if (!microlink_key_expired(s_ml)) {
        said = false;
        return;
    }
    if (!dongle_rekey_allowed(s_rekey.done, (uint32_t)(esp_timer_get_time() / 1000000))) {
        if (!said) ESP_LOGE(TAG, "NODE KEY EXPIRED, and the last new one did not help: next try %d s after boot",
                            DONGLE_REKEY_AGAIN_S);
        said = true;
        return;
    }
    nvs_handle_t h;
    esp_err_t err = nvs_open("microlink", NVS_READWRITE, &h);
    if (err == ESP_OK) {
        err = nvs_erase_key(h, "wg_private");
        if (err == ESP_OK) err = nvs_erase_key(h, "wg_public");
        if (err == ESP_OK || err == ESP_ERR_NVS_NOT_FOUND) err = nvs_commit(h);
        nvs_close(h);
    }
    if (err != ESP_OK) {
        if (!said) ESP_LOGE(TAG, "NODE KEY EXPIRED, removing it failed: %s", esp_err_to_name(err));
        said = true;
        return;
    }
    s_rekey.done++;
    ESP_LOGE(TAG, "NODE KEY EXPIRED: restarting to make a new one; the login page follows on this console");
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_restart();
}
#else
#define REPLACES_KEY false
static void replace_expired_key(void) { }
#endif

/* Runs on MicroLink's own task, which must not call microlink_stop(): only set flags here. */
static void on_state(microlink_t *ml, microlink_state_t state, void *ctx)
{
    ESP_LOGI(TAG, "TAILNET state=%s at %lld ms", state_name(state), now_ms());
    if (state == ML_STATE_NEEDS_LOGIN || (state == ML_STATE_CONNECTED && !microlink_key_expired(ml))) {
        s_rekey.done = 0;
    }
    if (state == ML_STATE_CONNECTED) {
        s_ts_connected++;
        xEventGroupSetBits(s_evt, EVT_CONNECTED);
    } else if (state == ML_STATE_RECONNECTING) {
        s_ts_reconnecting++;
#if CONFIG_DONGLE_PROFILE_PRODUCT
    } else if (state == ML_STATE_NEEDS_LOGIN) {
        /* MicroLink keeps asking until the user has logged in; service() shows the URL */
    } else if (state == ML_STATE_AUTH_FAILED) {
#else
    } else if (state == ML_STATE_AUTH_FAILED || state == ML_STATE_NEEDS_LOGIN) {
#endif
        xEventGroupSetBits(s_evt, EVT_REFUSED);
    }
}

/* ---- uplink supervisor (components/dongle_link) ---- */

#if CONFIG_DONGLE_UPLINK_WATCH
static void link_servers(dongle_link_server_t out[2])
{
    out[0] = (dongle_link_server_t){.ip = s_ml->stun_primary_ip, .port = ML_STUN_PRIMARY_PORT};
    out[1] = (dongle_link_server_t){.ip = s_ml->stun_fallback_ip, .port = ML_STUN_FALLBACK_PORT};
}

static uint32_t link_connects(void)
{
    return s_ts_connected;
}

static esp_err_t link_reconnect(link_sup_reason_t why)
{
    return microlink_rebind(s_ml);
}

static void link_watch_start(void)
{
    const dongle_link_config_t cfg = {.servers = link_servers, .boot_host = CONFIG_ML_STUN_BOOTSTRAP_HOST,
                                      .connects = link_connects, .reconnect = link_reconnect};
    const esp_err_t err = dongle_link_start(&cfg);
    if (err != ESP_OK) ESP_LOGE(TAG, "UPLINK supervisor: %s", esp_err_to_name(err));    /* works without, only slower */
}

static void print_uplink(void)
{
    dongle_link_stats_t l;
    dongle_link_get_stats(&l);
    ESP_LOGI(TAG, "UPLINK state=%s last_answer=%lds probes=%lu answers=%lu | lost=%lu address_changed=%lu reconnects=%lu",
             link_sup_state_name(l.state), (long)(int32_t)l.last_answer_s, (unsigned long)l.probes,
             (unsigned long)l.answers, (unsigned long)l.lost, (unsigned long)l.changed, (unsigned long)l.reconnects);
}
#else
static void link_watch_start(void) { }
static void print_uplink(void) { }
#endif

/* ---- status LED (components/dongle_led) ---- */

static void update_led(void)
{
    static bool usb_was_up;
    static int64_t waiting_since_ms;
    const microlink_state_t ts = s_ml ? microlink_get_state(s_ml) : ML_STATE_IDLE;
    led_input_t in = {
        .uptime_s = (uint32_t)(esp_timer_get_time() / 1000000),
        .usb_up = usb_ncm_is_link_up(),
        .fault = s_nvs_closed || usb_recovery_backoff_left_s() > 0,
        .needs_user = s_wait_register || ts == ML_STATE_NEEDS_LOGIN || ts == ML_STATE_AUTH_FAILED,
        .connected = ts == ML_STATE_CONNECTED,
    };
    in.usb_was_up = usb_was_up |= in.usb_up;
#if CONFIG_DONGLE_UPLINK_WATCH
    dongle_link_stats_t l;
    dongle_link_get_stats(&l);
    in.uplink_ok = l.state == LINK_SUP_OK || l.state == LINK_SUP_DOUBT;
    in.uplink_waiting = l.state == LINK_SUP_WAIT;
    if (!in.uplink_waiting) waiting_since_ms = now_ms();
    in.waiting_s = (uint32_t)((now_ms() - waiting_since_ms) / 1000);
    /* Connected although the probe never got an answer: this network blocks UDP, so the probe says nothing */
    in.uplink_known = l.state != LINK_SUP_NO_LINK && (l.answers || !in.connected);
#endif
    dongle_led_update(&in);
}

/* ---- counters ---- */

static void print_counters(void)
{
    dongle_fwd_stats_t f;
    dongle_fwd_get_stats(&f);
    ESP_LOGI(TAG, "FWD pc->wg=%lu wg->pc=%lu | drop: pc_not_to_wg=%lu wg_not_napt=%lu other_netif=%lu bcast=%lu "
             "unready=%lu | napt_on=%lu wg_netif=%lu",
             (unsigned long)f.ncm_to_wg, (unsigned long)f.wg_to_ncm, (unsigned long)f.drop_ncm_not_wg,
             (unsigned long)f.drop_wg_not_napt, (unsigned long)f.drop_other_in, (unsigned long)f.drop_bcast,
             (unsigned long)f.drop_unready, (unsigned long)f.napt_enabled, (unsigned long)f.wg_found);
    ESP_LOGI(TAG, "MTU mss_clamped pc->wg=%lu wg->pc=%lu unchanged=%lu absent=%lu malformed=%lu | too_big_df=%lu "
             "icmp_frag_needed sent=%lu ratelimited=%lu",
             (unsigned long)f.mss_clamped_out, (unsigned long)f.mss_clamped_in, (unsigned long)f.mss_unchanged,
             (unsigned long)f.mss_absent, (unsigned long)f.mss_malformed, (unsigned long)f.too_big_df,
             (unsigned long)f.icmp_frag_sent, (unsigned long)f.icmp_frag_ratelimited);
#if CONFIG_DONGLE_TCPWIN
    ESP_LOGI(TAG, "WIN delay=%lu large=%lu limit=%lu rtt=%lu lowered=%lu untracked=%lu", (unsigned long)f.win_delay_ms,
             (unsigned long)f.win_bulk, (unsigned long)f.win_limit, (unsigned long)f.win_rtt_ms,
             (unsigned long)f.win_lowered, (unsigned long)f.win_untracked);
#endif
    dongle_napt_stats_t n;
    dongle_napt_get_stats(&n);
    ESP_LOGI(TAG, "NAPT in_use tcp=%lu udp=%lu icmp=%lu of %lu, forced_evictions=%lu",
             (unsigned long)n.tcp, (unsigned long)n.udp, (unsigned long)n.icmp, (unsigned long)n.max,
             (unsigned long)n.evictions);
    ml_wg_stats_t w;
    if (s_ml && ml_wg_mgr_get_stats(s_ml, &w) == ESP_OK) {
        ESP_LOGI(TAG, "D6 ondemand=%lu queued=%lu q_sent=%lu q_dropped=%lu no_session_drop=%lu | hs init_tx=%lu "
                 "as_initiator=%lu as_responder=%lu passive_ka=%lu",
                 (unsigned long)w.ondemand_requests, (unsigned long)w.pending_queued, (unsigned long)w.pending_sent,
                 (unsigned long)w.pending_dropped, (unsigned long)w.no_session_dropped,
                 (unsigned long)w.hs_initiations, (unsigned long)w.hs_initiator_done,
                 (unsigned long)w.hs_responder_done, (unsigned long)w.passive_keepalives);
    }
    ml_filter_stats_t fl;
    ml_filter_get_stats(&fl);
    usb_ncm_stats_t u;
    usb_ncm_get_stats(&u);
    ESP_LOGI(TAG, "USB tx=%lu rx=%lu | drop: tx_full=%lu tx_link=%lu rx=%lu | rx_stalls=%lu txq_peak=%lu/%lu "
             "links=%lu/%lu | filter accepted=%lu dropped=%lu",
             (unsigned long)u.tx_frames, (unsigned long)u.rx_frames, (unsigned long)u.tx_drop_full,
             (unsigned long)u.tx_drop_link, (unsigned long)u.rx_drop, (unsigned long)u.rx_stalls,
             (unsigned long)u.tx_queue_peak, (unsigned long)u.tx_queue_size, (unsigned long)u.link_ups,
             (unsigned long)u.link_downs, (unsigned long)fl.accepted, (unsigned long)fl.dropped);
    dongle_dns_stats_t q;
    dongle_dns_get_stats(&q);
    ESP_LOGI(TAG, "DNS queries=%lu answered=%lu nodata=%lu nxdomain=%lu refused=%lu not_ready=%lu malformed=%lu "
             "dropped=%lu | names=%lu skipped=%lu updates=%lu",
             (unsigned long)q.queries, (unsigned long)q.answered, (unsigned long)q.nodata, (unsigned long)q.nxdomain,
             (unsigned long)q.refused, (unsigned long)q.not_ready, (unsigned long)q.malformed,
             (unsigned long)q.dropped, (unsigned long)q.names, (unsigned long)q.skipped, (unsigned long)q.updates);
#if LWIP_STATS
    ESP_LOGI(TAG, "LWIP ip fw=%u drop=%u rterr=%u err=%u | frag xmit=%u | icmp xmit=%u drop=%u",
             (unsigned)lwip_stats.ip.fw, (unsigned)lwip_stats.ip.drop, (unsigned)lwip_stats.ip.rterr,
             (unsigned)lwip_stats.ip.err, (unsigned)lwip_stats.ip_frag.xmit, (unsigned)lwip_stats.icmp.xmit,
             (unsigned)lwip_stats.icmp.drop);
#endif
#if CONFIG_DONGLE_PROFILE_TEST
    dongle_dhcps_stats_t d;
    dongle_dhcps_get_stats(&d);
    ESP_LOGI(TAG, "DHCPS discover=%lu offer=%lu request=%lu ack=%lu nak=%lu inform=%lu release=%lu decline=%lu "
             "bad=%lu | route 121:%d 249:%d mtu:%u | host asked 121:%lu 249:%lu 26:%lu",
             (unsigned long)d.discover, (unsigned long)d.offer, (unsigned long)d.request, (unsigned long)d.ack,
             (unsigned long)d.nak, (unsigned long)d.inform, (unsigned long)d.release, (unsigned long)d.decline,
             (unsigned long)d.bad, !!(d.routes & DONGLE_ROUTE_OPT121), !!(d.routes & DONGLE_ROUTE_OPT249), d.mtu,
             (unsigned long)d.asked_121, (unsigned long)d.asked_249, (unsigned long)d.asked_26);
#endif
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

static void print_peers(void)
{
    if (!s_ml) return;
    int n = microlink_get_peer_count(s_ml), online = 0;
    for (int i = 0; i < n; i++) {
        microlink_peer_info_t p = {0};
        if (microlink_get_peer_info(s_ml, i, &p) != ESP_OK) continue;
        char ip[16];
        microlink_ip_to_str(p.vpn_ip, ip);
        ESP_LOGI(TAG, "PEER %d %s online=%d direct=%d session=%d", i, ip, p.online, p.direct_path,
                 ml_wg_mgr_peer_is_up(s_ml, p.vpn_ip));  /* no names */
        online += p.online;
    }
    ESP_LOGI(TAG, "PEERS total=%d online=%d", n, online);
}

static void print_login_url(void)
{
    char url[MICROLINK_AUTH_URL_MAX];
    if (s_ml && microlink_get_state(s_ml) == ML_STATE_NEEDS_LOGIN &&
        microlink_get_auth_url(s_ml, url, sizeof(url)) == ESP_OK && url[0]) {
        ESP_LOGW(TAG, "LOGIN open this page to add the stick to your tailnet: %s", url);
    }
}

static void print_health(void)
{
    ESP_LOGI(TAG, "HEALTH up=%llds state=%s wifi_lost=%lu connected=%lu reconnecting=%lu rssi=%d usb_link=%d "
             "recovery_timer=%lus led=%s",
             esp_timer_get_time() / 1000000, s_ml ? state_name(microlink_get_state(s_ml)) : "-",
             (unsigned long)s_wifi_lost, (unsigned long)s_ts_connected, (unsigned long)s_ts_reconnecting,
             wifi_rssi(), usb_ncm_is_link_up(), (unsigned long)usb_recovery_timer_left_s(),
             led_state_name(dongle_led_state()));
    print_heap();
    print_counters();
    dongle_nvs_log_status();
    print_uplink();
    print_login_url();
}

/* ---- the stick's own ping: plain lwIP (esp_ping), for comparison with the host's ---- */

typedef struct {
    int64_t t0_us, first_reply_us;
    uint32_t rx, tx, min_ms, max_ms, sum_ms;
} ping_ctx_t;

static void on_ping_ok(esp_ping_handle_t h, void *arg)
{
    ping_ctx_t *c = arg;
    uint32_t ms = 0;
    esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &ms, sizeof(ms));
    if (!c->first_reply_us) c->first_reply_us = esp_timer_get_time();
    c->min_ms = c->min_ms ? (ms < c->min_ms ? ms : c->min_ms) : (ms ? ms : 1);
    c->max_ms = ms > c->max_ms ? ms : c->max_ms;
    c->sum_ms += ms;
}

static void on_ping_end(esp_ping_handle_t h, void *arg)
{
    ping_ctx_t *c = arg;
    esp_ping_get_profile(h, ESP_PING_PROF_REPLY, &c->rx, sizeof(c->rx));
    esp_ping_get_profile(h, ESP_PING_PROF_REQUEST, &c->tx, sizeof(c->tx));
    xEventGroupSetBits(s_evt, EVT_PING_DONE);
}

static uint32_t pick_target(void)
{
    ip4_addr_t want;
    uint32_t want_ip = ip4addr_aton(CONFIG_DONGLE_PING_TARGET, &want) ? lwip_ntohl(want.addr) : 0;
    uint32_t first_online = 0;
    int n = s_ml ? microlink_get_peer_count(s_ml) : 0;
    for (int i = 0; i < n; i++) {
        microlink_peer_info_t p = {0};
        if (microlink_get_peer_info(s_ml, i, &p) != ESP_OK || !p.online) continue;
        if (p.vpn_ip == want_ip) return want_ip;
        if (!first_online) first_online = p.vpn_ip;
    }
    return first_online;
}

static void stick_ping(int count, int size, int interval_ms)
{
    uint32_t ip = pick_target();
    if (!ip) {
        ESP_LOGW(TAG, "SPING no online peer");
        return;
    }
    char s[16];
    microlink_ip_to_str(ip, s);
    ping_ctx_t c = {0};
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = count;
    cfg.interval_ms = interval_ms;
    cfg.timeout_ms = 2000;
    cfg.data_size = size;
    cfg.task_stack_size = 4096;
    ip_addr_set_ip4_u32(&cfg.target_addr, lwip_htonl(ip));
    esp_ping_callbacks_t cb = {.cb_args = &c, .on_ping_success = on_ping_ok, .on_ping_end = on_ping_end};
    esp_ping_handle_t h;
    xEventGroupClearBits(s_evt, EVT_PING_DONE);
    if (esp_ping_new_session(&cfg, &cb, &h) != ESP_OK) {
        ESP_LOGE(TAG, "SPING session failed");
        return;
    }
    ESP_LOGI(TAG, "SPING %s count=%d size=%d interval=%d ms", s, count, size, interval_ms);
    c.t0_us = esp_timer_get_time();
    esp_ping_start(h);
    xEventGroupWaitBits(s_evt, EVT_PING_DONE, pdTRUE, pdTRUE, portMAX_DELAY);
    esp_ping_delete_session(h);
    ESP_LOGI(TAG, "SPING %s replies=%lu/%lu loss=%lu%% rtt min/avg/max=%lu/%lu/%lu ms first_reply_after=%lld ms", s,
             (unsigned long)c.rx, (unsigned long)c.tx, c.tx ? (unsigned long)((c.tx - c.rx) * 100 / c.tx) : 0UL,
             (unsigned long)c.min_ms, c.rx ? (unsigned long)(c.sum_ms / c.rx) : 0UL, (unsigned long)c.max_ms,
             c.first_reply_us ? (c.first_reply_us - c.t0_us) / 1000 : -1LL);
}

/* ---- identity ---- */

static const char *hostname(void)
{
    static char name[40];
    uint8_t mac[6] = {0};
    esp_read_mac(mac, ESP_MAC_BASE);
    char mac_s[18];
    snprintf(mac_s, sizeof(mac_s), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
    if (!strcasecmp(mac_s, CONFIG_DONGLE_HOSTNAME_MAC)) {
        strlcpy(name, CONFIG_DONGLE_HOSTNAME, sizeof(name));
    } else {
        snprintf(name, sizeof(name), "%s%02x%02x%02x", CONFIG_DONGLE_HOSTNAME_PREFIX, mac[3], mac[4], mac[5]);
    }
    return name;
}

/* Read only. MicroLink keeps its keys in NVS namespace "microlink" (src/microlink.c). With DONGLE_REKEY_EXPIRED the
 * machine key alone is enough: that is a registered stick whose expired node key has just been removed. */
static bool has_node_key(void)
{
    nvs_handle_t h;
    if (nvs_open("microlink", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    size_t a = 0, b = 0;
    bool ok = nvs_get_blob(h, "machine_pri", NULL, &a) == ESP_OK && a == 32 &&
              ((nvs_get_blob(h, "wg_private", NULL, &b) == ESP_OK && b == 32) || REPLACES_KEY);
    nvs_close(h);
    return ok;
}

/* ---- console: lines arrive in the TinyUSB task, which must not block; the main task runs them ---- */

static void on_console_line(const char *line, void *ctx)
{
    cmd_t c = {0};
    strlcpy(c.line, line, sizeof(c.line));
    if (xQueueSend(s_cmdq, &c, 0) != pdTRUE) {
        usb_ncm_console_printf("busy\r\n");
    }
}

#if CONFIG_DONGLE_PROFILE_TEST
static unsigned parse_routes(const char *a)
{
    if (!strcmp(a, "121")) return DONGLE_ROUTE_OPT121;
    if (!strcmp(a, "249")) return DONGLE_ROUTE_OPT249;
    if (!strcmp(a, "both")) return DONGLE_ROUTE_OPT121 | DONGLE_ROUTE_OPT249;
    return 0;
}
#endif

/* "led": brightness; "led <connected %> [blink %]"; "led <state> [seconds]" shows a state. All until the next reboot. */
static void led_command(const char *line)
{
    char word[16] = "";
    int a = 0, b = 0;
    led_state_t st;
    led_levels_t lv = dongle_led_get_levels();
    const int n = sscanf(line, "%*s %d %d", &a, &b);
    if (n >= 1 && a >= 0 && a <= 100 && b >= 0 && b <= 100) {
        lv.steady = (uint8_t)a;
        if (n == 2) lv.blink = (uint8_t)b;
        dongle_led_set_levels(lv);
    } else if (n < 1 && sscanf(line, "%*s %15s %d", word, &a) >= 1 && led_state_from_name(word, &st)) {
        dongle_led_show(st, a > 0 && a <= 60 ? a : 5);
    }
    ESP_LOGI(TAG, "LED state=%s connected=%u%% blink=%u%%", led_state_name(dongle_led_state()), lv.steady, lv.blink);
}

static void run_command(const char *line)
{
    char word[16] = "";
    int a = 0, b = 0, c = 0;
#if CONFIG_DONGLE_PROFILE_TEST
    char arg[16] = "";
#endif
    sscanf(line, "%15s", word);
    if (!strcmp(word, "st")) {
        print_health();
    } else if (!strcmp(word, "stack")) {
        print_stacks();
        print_heap();
    } else if (!strcmp(word, "register")) {
        ESP_LOGW(TAG, "REGISTER allowed from the console");
        xEventGroupSetBits(s_evt, EVT_REGISTER);
    } else if (!strcmp(word, "led")) {
        led_command(line);
    } else if (!strcmp(word, "peers")) {
        print_peers();
    } else if (!strcmp(word, "sping")) {
        int n = sscanf(line, "%*s %d %d %d", &a, &b, &c);
        stick_ping(n >= 1 && a > 0 ? a : 10, n >= 2 && b >= 0 ? b : 32, n >= 3 && c >= 100 ? c : 1000);
    } else if (!strcmp(word, "rebind")) {
        /* what the uplink supervisor does; also ends MicroLink's wait after a refusal or a failed connection */
        ESP_LOGW(TAG, "REBIND from the console%s", s_ml ? "" : ": MicroLink is not running");
        if (s_ml) {
#if CONFIG_DONGLE_UPLINK_WATCH
            dongle_link_reconnect_now();
#else
            microlink_rebind(s_ml);
#endif
        }
#if CONFIG_DONGLE_TEST_FAULTS
    } else if (!strcmp(word, "crash")) {
        char when[8] = "";
        const int n = sscanf(line, "%*s %d %7s", &a, when);
        fault_command(n >= 1 && a >= 0 && a <= 20 ? a : 0, !strcmp(when, "early"));
#endif
#if CONFIG_DONGLE_PROFILE_TEST
    } else if (!strcmp(word, "route") && sscanf(line, "%*s %15s", arg) == 1) {
        /* RAM only: the next boot uses CONFIG_DONGLE_DHCP_ROUTE_* again */
        unsigned r = parse_routes(arg);
        dongle_dhcps_set_routes(r);
        ESP_LOGI(TAG, "ROUTE option 121:%d 249:%d until reboot; soft re-plug so the host asks again",
                 !!(r & DONGLE_ROUTE_OPT121), !!(r & DONGLE_ROUTE_OPT249));
        usb_ncm_replug(1500);
#if CONFIG_DONGLE_PERF
    } else if (!strcmp(word, "perf") && sscanf(line, "%*s %15s", arg) == 1) {
        /* phase 4: "perf start" ... traffic ... "perf show" */
        if (!strcmp(arg, "start")) {
            print_counters();
            dongle_perf_start();
        } else {
            dongle_perf_show();
            print_heap();
            print_counters();
        }
    } else if (!strcmp(word, "prio") && sscanf(line, "%*s %15s %d", arg, &a) == 2) {
        if (dongle_perf_prio(arg, a) < 0) ESP_LOGW(TAG, "PRIO no task %s (or priority %d out of range)", arg, a);
    } else if (!strcmp(word, "relay")) {
        /* test only (D4 part 3): "relay <host ip> <port> <peer ip> <peer port>" | "relay off" | "relay" (status) */
        ip4_addr_t ip = {0}, peer = {0};
        char parg[16] = "";
        if (sscanf(line, "%*s %15s %d %15s %d", arg, &a, parg, &b) == 4 && ip4addr_aton(arg, &ip) && a > 0 &&
            a < 65536 && ip4addr_aton(parg, &peer) && b > 0 && b < 65536 &&
            ip4_addr_netcmp(&ip, &(ip4_addr_t){PP_HTONL(LWIP_MAKEU32(192, 168, 78, 0))},
                            &(ip4_addr_t){PP_HTONL(0xffffff00UL)})) {
            dongle_perf_relay(true, ip.addr, (uint16_t)a, peer.addr, (uint16_t)b);  /* relay on the USB subnet only */
        } else if (sscanf(line, "%*s %15s", arg) == 1 && !strcmp(arg, "off")) {
            dongle_perf_relay(true, 0, 0, 0, 0);
        } else {
            dongle_perf_relay(false, 0, 0, 0, 0);           /* status only */
        }
    } else if (!strcmp(word, "wgtos") && sscanf(line, "%*s %i", &a) == 1 && a >= -1 && a <= 255) {
        dongle_perf_wgtos(a);
#endif
    } else if (!strcmp(word, "mtu") && sscanf(line, "%*s %d", &a) == 1 && (a == 0 || (a >= 576 && a <= 1500))) {
        /* RAM only, no re-plug: offered (option 26) from the host's next DHCP exchange on */
        dongle_dhcps_set_mtu((uint16_t)a);
        ESP_LOGI(TAG, "DHCP option 26 = %d until reboot (0 = not offered); applies at the next DHCP exchange", a);
#endif
    } else {
        usb_ncm_console_printf("st | stack | peers | led [<%%>|<state>] | sping [count] [size] [interval_ms]"
#if CONFIG_DONGLE_PROFILE_TEST
                               " | route none|121|249|both | mtu <0|576-1500>"
#endif
#if CONFIG_DONGLE_PERF
                               " | perf start|show | prio <task> <n> | relay <ip> <port> <peer ip> <peer port>|off | wgtos <n>"
#endif
#if CONFIG_DONGLE_TEST_FAULTS
                               " | crash [more boots] [early]"
#endif
                               " | register | rebind | help (component: download, reboot, timer <s>, stats)\r\n");
    }
}

/* Waits up to ms, running console commands and the periodic work meanwhile. */
static void service(uint32_t ms)
{
    int64_t end = esp_timer_get_time() + ms * 1000LL;
    do {
        cmd_t c;
        int64_t left_ms = (end - esp_timer_get_time()) / 1000;
        if (left_ms > 500) left_ms = 500;
        if (left_ms < 0) left_ms = 0;
        if (xQueueReceive(s_cmdq, &c, pdMS_TO_TICKS(left_ms)) == pdTRUE) {
            run_command(c.line);
        }
        update_led();
        int64_t t = esp_timer_get_time();
        if (t - s_last_poll_us >= 1000000) {
            s_last_poll_us = t;
            dongle_fwd_poll();
            if (usb_ncm_is_link_up()) usb_recovery_usb_works();
        }
        if (t - s_last_health_us >= CONFIG_DONGLE_HEALTH_EVERY_S * 1000000LL) {
            s_last_health_us = s_last_url_us = t;
            print_health();
        } else if (t - s_last_url_us >= LOGIN_URL_EVERY_S * 1000000LL) {
            s_last_url_us = t;
            print_login_url();
        }
    } while (esp_timer_get_time() < end);
}

static void wait_bits(EventBits_t bits)
{
    while (!(xEventGroupGetBits(s_evt) & bits)) {
        service(500);
    }
}

/* The control plane refused us. */
static void on_refused(void)
{
#if CONFIG_DONGLE_PROFILE_PRODUCT
    /* MicroLink asks again after 1, 2, 5 and then every 10 min (patch 0012). It is not stopped and started here: that
     * would only add ways to fail (tasks that do not end in time are parked for ever, ml_reap_orphans). */
    xEventGroupClearBits(s_evt, EVT_REFUSED);
    ESP_LOGE(TAG, "REGISTRATION REFUSED%s: trying again after 1, 2, 5, then every 10 min (\"rebind\": now)",
             microlink_key_expired(s_ml) ? " (node key expired)" : "");
#else
    ESP_LOGE(TAG, "REGISTRATION REFUSED (%s): stopping, no retries", state_name(microlink_get_state(s_ml)));
    microlink_stop(s_ml);
    for (;;) service(1000);
#endif
}

void app_main(void)
{
    usb_recovery_init();            /* first: the way back to ROM download mode (crash counter, boot timer) */
    if (s_rekey.magic != REKEY_MAGIC) {
        s_rekey.magic = REKEY_MAGIC;
        s_rekey.done = 0;
    }
    (void)dongle_led_start();       /* logs a failure itself; never worth a reboot */
    fault_point(true);
#if CONFIG_DONGLE_PROFILE_PRODUCT
    bootloader_random_enable();     /* D29: lwIP draws random numbers during init; no Wi-Fi/ADC in this image */
#endif
    ESP_LOGI(TAG, "BOOT profile=%s reset=%s crashes=%lu recovery_timer=%lus", CONFIG_DONGLE_PROFILE_NAME,
             usb_recovery_reset_reason(), (unsigned long)usb_recovery_crash_count(),
             (unsigned long)usb_recovery_timer_left_s());

    /* Never erase NVS here: it holds the node keys, and the auth key may work only once. */
    const esp_err_t nvs_err = dongle_nvs_init();
    s_evt = xEventGroupCreate();
    s_cmdq = xQueueCreate(4, sizeof(cmd_t));
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    /* USB first, so that the console is there to watch the rest */
    usb_ncm_config_t ncfg = USB_NCM_CONFIG_DEFAULT();
    ncfg.console_cb = on_console_line;
#if CONFIG_TINYUSB_MSC_ENABLED
    extern const uint8_t drive_start[] asm("_binary_drive_img_start"), drive_end[] asm("_binary_drive_img_end");
    ncfg.drive_image = drive_start;
    ncfg.drive_len = drive_end - drive_start;
#endif
    esp_netif_t *ncm = NULL;
    ESP_ERROR_CHECK(usb_ncm_start(&ncfg, &ncm));
    for (int i = 0; usb_recovery_backoff_left_s() > 0; i++) {
        /* Product after repeated crashes: only USB and the console run, so that "download" can replace the image.
         * Every 5 s: the first line is out before the PC has the port open. */
        if (i % 10 == 0) {
            ESP_LOGE(TAG, "CRASH LOOP %lu in a row (last: %s): starting in %lu s. Console: \"download\" for a new image, "
                     "\"reboot\" to start now", (unsigned long)usb_recovery_crash_count(), usb_recovery_reset_reason(),
                     (unsigned long)usb_recovery_backoff_left_s());
        }
        service(500);
    }
    ESP_ERROR_CHECK(dongle_fwd_start(ncm));
    (void)dongle_dns_start(ncm);    /* logs a failure itself; names are never worth a reboot */
#if CONFIG_DONGLE_PROFILE_TEST
    const dongle_dhcps_config_t dcfg = {
        .server.addr = ncfg.ip.ip.addr,
        .client.addr = esp_ip4addr_aton(CONFIG_DONGLE_BENCH_HOST_IP),
        .netmask.addr = ncfg.ip.netmask.addr,
        .route_net.addr = esp_ip4addr_aton("100.64.0.0"),
        .route_prefix = 10,
        .lease_s = CONFIG_DONGLE_DHCP_LEASE_S,
        .routes = DHCP_ROUTES,
        .mtu = CONFIG_DONGLE_DHCP_MTU,
    };
    ESP_ERROR_CHECK(dongle_dhcps_start(ncm, &dcfg));
#endif
    if (nvs_err != ESP_OK) {
        /* Without its NVS MicroLink would make new keys and register a second node. The console says why ("st"). */
        ESP_LOGE(TAG, "NVS closed: the tailnet stays off");
        s_nvs_closed = true;
        for (;;) service(1000);
    }
    uplink_start();
    wait_bits(EVT_UPLINK);
    if (usb_ncm_is_link_up()) usb_recovery_usb_works();     /* not only in service(): what follows is what may crash */
    fault_point(false);
    ESP_LOGI(TAG, "HEAP before MicroLink: internal=%u psram=%u",
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
             (unsigned)heap_caps_get_free_size(MALLOC_CAP_SPIRAM));

    const char *name = hostname();
    const bool known = has_node_key();
    ESP_LOGI(TAG, "NODE hostname=%s node_key_in_nvs=%d", name, known);
    if (!known && !REGISTER_NEW_NODE) {
        ESP_LOGW(TAG, "NODE no node key: not registering until the console command \"register\" "
                 "(the auth key may work only once)");
        s_wait_register = true;
        wait_bits(EVT_REGISTER);
        s_wait_register = false;
    }

    microlink_config_t cfg = {.auth_key = AUTH_KEY, .device_name = name};
    while (!(s_ml = microlink_init(&cfg))) {
        ESP_LOGE(TAG, "microlink_init failed");
#if CONFIG_DONGLE_PROFILE_PRODUCT
        service(10000);
#else
        for (;;) service(1000);
#endif
    }
    microlink_set_state_callback(s_ml, on_state, NULL);
    dongle_dns_attach(s_ml);
    ESP_ERROR_CHECK(microlink_start(s_ml));
    link_watch_start();

    do {
        wait_bits(EVT_CONNECTED | EVT_REFUSED);
        if (xEventGroupGetBits(s_evt) & EVT_REFUSED) {
            on_refused();
            replace_expired_key();
        }
    } while (!(xEventGroupGetBits(s_evt) & EVT_CONNECTED));
    char ip[16];
    microlink_ip_to_str(microlink_get_vpn_ip(s_ml), ip);
    ESP_LOGI(TAG, "TAILNET ip=%s ready for forwarding", ip);
    print_health();
    print_stacks();
    s_last_health_us = esp_timer_get_time();

    for (;;) {
        if (xEventGroupGetBits(s_evt) & EVT_REFUSED) {
            on_refused();
        }
        replace_expired_key();
        service(1000);
    }
}
