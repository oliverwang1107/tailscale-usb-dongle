/*
 * M1: board A joins the tailnet over Wi-Fi with MicroLink v2.3.0.
 * Start-up order follows MicroLink examples/basic_connect (MIT, Cameron Malone).
 *
 * D8 (bootloader_random_enable) is not used here: MicroLink creates its keys in
 * microlink_init(), which runs after esp_wifi_start(), and the running radio
 * already feeds the hardware RNG. Calling it would also disturb Wi-Fi. A build
 * without Wi-Fi still needs it.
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
#include "ping/ping_sock.h"
#include "microlink.h"
#include "microlink_internal.h"  /* ml_wg_mgr_post_request, ml_wg_mgr_peer_is_up */
#include "secrets.h"

static const char *TAG = "m1";

#define EVT_IP          BIT0
#define EVT_CONNECTED   BIT1
#define EVT_REFUSED     BIT2
#define EVT_PING_DONE   BIT3

static EventGroupHandle_t s_evt;
static uint32_t s_wifi_lost, s_ts_connected, s_ts_reconnecting, s_echo_rx;
static RTC_NOINIT_ATTR uint32_t s_boot_magic, s_boot_count;
static const char *const STATE[] = {"IDLE", "WIFI_WAIT", "CONNECTING", "REGISTERING", "CONNECTED",
                                    "RECONNECTING", "ERROR", "AUTH_FAILED", "NEEDS_LOGIN"};

static const char *state_name(microlink_state_t s)
{
    return (size_t)s < sizeof(STATE) / sizeof(STATE[0]) ? STATE[s] : "?";
}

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
    ESP_LOGI(TAG, "TAILNET state=%s at %lld ms", state_name(state), esp_timer_get_time() / 1000);
    if (state == ML_STATE_CONNECTED) {
        s_ts_connected++;
        xEventGroupSetBits(s_evt, EVT_CONNECTED);
    } else if (state == ML_STATE_RECONNECTING) {
        s_ts_reconnecting++;
    } else if (state == ML_STATE_AUTH_FAILED || state == ML_STATE_NEEDS_LOGIN) {
        xEventGroupSetBits(s_evt, EVT_REFUSED);
    }
}

static void on_udp(microlink_udp_socket_t *sock, uint32_t ip, uint16_t port, const uint8_t *data,
                   size_t len, void *ctx)
{
    char src[16];
    microlink_ip_to_str(ip, src);
    s_echo_rx++;
    esp_err_t err = microlink_udp_send(sock, ip, port, data, len);
    ESP_LOGI(TAG, "UDP echo #%lu %s:%u %u bytes -> %s", (unsigned long)s_echo_rx, src, port,
             (unsigned)len, esp_err_to_name(err));
}

static void on_ping_ok(esp_ping_handle_t h, void *arg)
{
    uint32_t ms = 0;
    uint16_t seq = 0;
    esp_ping_get_profile(h, ESP_PING_PROF_TIMEGAP, &ms, sizeof(ms));
    esp_ping_get_profile(h, ESP_PING_PROF_SEQNO, &seq, sizeof(seq));
    ESP_LOGI(TAG, "PING seq=%u time=%lu ms", seq, (unsigned long)ms);
}

static void on_ping_end(esp_ping_handle_t h, void *arg)
{
    uint32_t *rx = arg;
    esp_ping_get_profile(h, ESP_PING_PROF_REPLY, rx, sizeof(*rx));
    xEventGroupSetBits(s_evt, EVT_PING_DONE);
}

/* A packet sent straight through lwIP never starts a handshake (see D6), so ask for one first. */
static void ping_peer(microlink_t *ml, uint32_t ip_host_order, int count)
{
    char ip[16];
    microlink_ip_to_str(ip_host_order, ip);
    if (!ml_wg_mgr_peer_is_up(ml, ip_host_order)) {
        ml_wg_mgr_post_request(ml, ML_PEER_REQ_HANDSHAKE, ip_host_order);
        for (int i = 0; i < 50 && !ml_wg_mgr_peer_is_up(ml, ip_host_order); i++) vTaskDelay(pdMS_TO_TICKS(200));
    }
    ESP_LOGI(TAG, "WG session with %s: %s", ip, ml_wg_mgr_peer_is_up(ml, ip_host_order) ? "up" : "none");
    uint32_t rx = 0;
    esp_ping_config_t cfg = ESP_PING_DEFAULT_CONFIG();
    cfg.count = count;
    cfg.timeout_ms = 3000;
    cfg.task_stack_size = 4096;
    ip_addr_set_ip4_u32(&cfg.target_addr, lwip_htonl(ip_host_order));
    esp_ping_callbacks_t cb = {.cb_args = &rx, .on_ping_success = on_ping_ok, .on_ping_end = on_ping_end};
    esp_ping_handle_t h;
    xEventGroupClearBits(s_evt, EVT_PING_DONE);
    if (esp_ping_new_session(&cfg, &cb, &h) != ESP_OK) {
        ESP_LOGE(TAG, "PING session failed");
        return;
    }
    esp_ping_start(h);
    xEventGroupWaitBits(s_evt, EVT_PING_DONE, pdTRUE, pdTRUE, portMAX_DELAY);
    esp_ping_delete_session(h);
    ESP_LOGI(TAG, "PING %s: %lu/%d replies", ip, (unsigned long)rx, count);
}

static void print_peers(microlink_t *ml)
{
    int n = microlink_get_peer_count(ml), online = 0, pinged = 0;
    for (int i = 0; i < n; i++) {
        microlink_peer_info_t p = {0};
        if (microlink_get_peer_info(ml, i, &p) != ESP_OK) continue;
        char ip[16];
        microlink_ip_to_str(p.vpn_ip, ip);
        ESP_LOGI(TAG, "PEER %d %s online=%d direct=%d", i, ip, p.online, p.direct_path);  /* no names */
        online += p.online;
        if (p.online && pinged < CONFIG_M1_PING_ONLINE_PEERS) {
            pinged++;
            ping_peer(ml, p.vpn_ip, 3);
        }
    }
    ESP_LOGI(TAG, "PEERS total=%d online=%d", n, online);
}

static void print_health(microlink_t *ml)
{
    wifi_ap_record_t ap = {0};
    esp_wifi_sta_get_ap_info(&ap);
    ESP_LOGI(TAG, "HEALTH up=%llds state=%s wifi_lost=%lu connected=%lu reconnecting=%lu echo=%lu rssi=%d",
             esp_timer_get_time() / 1000000, state_name(microlink_get_state(ml)), (unsigned long)s_wifi_lost,
             (unsigned long)s_ts_connected, (unsigned long)s_ts_reconnecting, (unsigned long)s_echo_rx, ap.rssi);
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

void app_main(void)
{
    if (s_boot_magic != 0x4d314131) {
        s_boot_magic = 0x4d314131;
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

    microlink_config_t cfg = {.auth_key = secret_ts_authkey, .device_name = CONFIG_M1_HOSTNAME};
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

    microlink_udp_socket_t *echo = microlink_udp_create(ml, CONFIG_M1_UDP_ECHO_PORT);
    if (echo) microlink_udp_set_rx_callback(echo, on_udp, NULL);

    for (int tick = 0;; tick++) {
        print_health(ml);
        if (tick % 2 == 0) print_peers(ml);
        if (tick % 10 == 1) print_stacks();
        if (xEventGroupGetBits(s_evt) & EVT_REFUSED) {
            ESP_LOGE(TAG, "REGISTRATION REFUSED later (%s): stopping", state_name(microlink_get_state(ml)));
            if (echo) microlink_udp_close(echo);
            microlink_stop(ml);
            return;
        }
        vTaskDelay(pdMS_TO_TICKS(30000));
    }
}
