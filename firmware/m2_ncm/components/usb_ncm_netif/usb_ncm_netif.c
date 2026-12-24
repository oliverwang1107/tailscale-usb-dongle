// USB CDC-NCM <-> lwIP.
//
// TX (lwIP -> host): the netif's transmit function copies the frame into a byte queue and returns. The TinyUSB task moves
//   frames from the queue into NTBs, once when the queue is filled and again every time an NTB has been sent. Nothing is
//   lost when the NTBs are full; only a full queue refuses a frame, and that is counted.
// RX (host -> lwIP): frames are copied to the heap and handed to lwIP. When internal heap is short the datagram is left
//   in its NTB; with all NTBs occupied the USB controller NAKs and the host waits.
//
// The netif wiring follows ESP-IDF's examples/network/sta2eth/main/usb_ncm_iface.c (Unlicense OR CC0-1.0).
#include "usb_ncm_priv.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <string.h>
#include "device/usbd_pvt.h"
#include "dhcpserver/dhcpserver.h"
#include "dhcpserver/dhcpserver_options.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/ringbuf.h"
#include "freertos/task.h"
#include "lwip/esp_netif_net_stack.h"
#include "tinyusb.h"
#include "tinyusb_net.h"

#if !CONFIG_TINYUSB_NET_MODE_NCM || !CONFIG_TINYUSB_CDC_ENABLED || CONFIG_LWIP_DHCPS_ADD_DNS || !CONFIG_ESP_NETIF_RECEIVE_REPORT_ERRORS
#error "add components/usb_ncm_netif/sdkconfig.usb_ncm to SDKCONFIG_DEFAULTS and delete the old sdkconfig"
#endif

// The USB controller's DMA writes whole 64-byte packets, so a receive NTB must hold a whole number of them.
_Static_assert(CONFIG_TINYUSB_NCM_OUT_NTB_BUFF_MAX_SIZE % 64 == 0, "TINYUSB_NCM_OUT_NTB_BUFF_MAX_SIZE must be a multiple of 64");
_Static_assert(CONFIG_TINYUSB_NCM_IN_NTB_BUFF_MAX_SIZE >= 2048, "TINYUSB_NCM_IN_NTB_BUFF_MAX_SIZE must be at least 2048 (NCM 1.0)");
#if CONFIG_IDF_TARGET_ESP32S2 || CONFIG_IDF_TARGET_ESP32S3
// The full-speed OTG core counts at most 127 packets per transfer (OTG_PACKET_COUNT_WIDTH 7 in soc/usb_dwc_cfg.h) and
// TinyUSB does not split longer ones; esp_tinyusb's Kconfig still allows up to 10240. Seen on the board with 9600:
// the link comes up, then data stalls.
_Static_assert(CONFIG_TINYUSB_NCM_IN_NTB_BUFF_MAX_SIZE <= 127 * 64 && CONFIG_TINYUSB_NCM_OUT_NTB_BUFF_MAX_SIZE <= 127 * 64,
               "NCM NTB buffers above 8128 bytes do not work on this USB core");
#endif

#if CONFIG_TINYUSB_MSC_ENABLED
// Network card, console and drive together. The S3's USB controller has five IN endpoints including endpoint 0, one too
// few for the usual set, so the console does without its notification endpoint. That one only reports modem lines, which
// the console never uses; it is optional in TinyUSB, and Windows 11's usbser.sys works without it (tried).
// Interfaces 0-3 are numbered as without the drive: Windows ties the network card's identity, and with it the shared
// connection, to the interface number.
enum { ITF_CDC, ITF_CDC_DATA, ITF_NET, ITF_NET_DATA, ITF_DRIVE, ITF_COUNT };
enum { STR_CDC = 4, STR_MSC, STR_NET, STR_MAC };    // order of esp_tinyusb's string table (usb_descriptors.c)
#define CDC_NO_NOTIF_LEN (8 + 9 + 5 + 5 + 4 + 5 + 9 + 7 + 7)
#define CDC_NO_NOTIF_DESCRIPTOR(itf, str, ep_out, ep_in) \
    8, TUSB_DESC_INTERFACE_ASSOCIATION, itf, 2, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, CDC_COMM_PROTOCOL_NONE, 0, \
    9, TUSB_DESC_INTERFACE, itf, 0, 0, TUSB_CLASS_CDC, CDC_COMM_SUBCLASS_ABSTRACT_CONTROL_MODEL, CDC_COMM_PROTOCOL_NONE, str, \
    5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_HEADER, U16_TO_U8S_LE(0x0120), \
    5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_CALL_MANAGEMENT, 0, (uint8_t)((itf) + 1), \
    4, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_ABSTRACT_CONTROL_MANAGEMENT, 2, \
    5, TUSB_DESC_CS_INTERFACE, CDC_FUNC_DESC_UNION, itf, (uint8_t)((itf) + 1), \
    9, TUSB_DESC_INTERFACE, (uint8_t)((itf) + 1), 0, 2, TUSB_CLASS_CDC_DATA, 0, 0, 0, \
    7, TUSB_DESC_ENDPOINT, ep_out, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0, \
    7, TUSB_DESC_ENDPOINT, ep_in, TUSB_XFER_BULK, U16_TO_U8S_LE(64), 0
#define CONFIG_LEN (TUD_CONFIG_DESC_LEN + CDC_NO_NOTIF_LEN + TUD_CDC_NCM_DESC_LEN + TUD_MSC_DESC_LEN)

static const uint8_t s_config_desc[] = {
    TUD_CONFIG_DESCRIPTOR(1, ITF_COUNT, 0, CONFIG_LEN, TUSB_DESC_CONFIG_ATT_REMOTE_WAKEUP, 100),
    CDC_NO_NOTIF_DESCRIPTOR(ITF_CDC, STR_CDC, 0x02, 0x82),
    TUD_CDC_NCM_DESCRIPTOR(ITF_NET, STR_NET, STR_MAC, 0x83, 64, 0x04, 0x84, 64, CFG_TUD_NET_MTU),
    TUD_MSC_DESCRIPTOR(ITF_DRIVE, STR_MSC, 0x01, 0x81, 64),
};
_Static_assert(sizeof(s_config_desc) == CONFIG_LEN, "descriptor length");
#endif

#define FRAME_MAX 1514
#define RX_GIVE_UP_US 250000        // after this long at the in-flight limit, drop instead of holding the host back

static const char *TAG = "usb_ncm";
ESP_EVENT_DEFINE_BASE(USB_NCM_EVENT);

static struct {
    esp_netif_t *netif;
    usb_ncm_addr_mode_t mode;
    RingbufHandle_t txq;
    void *tx_cur;                   // frame taken from the queue that no NTB had room for; TinyUSB task only
    size_t tx_cur_len;
    atomic_bool tx_kick, rx_kick;   // a deferred call is queued in the TinyUSB task
    // link state; written by the TinyUSB task only
    bool mounted, suspended, data_open;
    atomic_bool link;
    // receive back-pressure
    atomic_int rx_inflight;
    atomic_bool rx_stalled;
    int64_t rx_stall_since;
    esp_timer_handle_t rx_timer;
    // counters
    atomic_uint tx_frames, tx_bytes, tx_drop_full, tx_drop_link, tx_ntb_busy, tx_queued, tx_peak;
    atomic_uint rx_frames, rx_bytes, rx_drop, rx_stalls, rx_peak, ups, downs;
} s;

#define COUNT(field) atomic_fetch_add_explicit(&s.field, 1, memory_order_relaxed)

static void raise_peak(atomic_uint *peak, uint32_t v)
{
    uint32_t old = atomic_load_explicit(peak, memory_order_relaxed);
    while (v > old && !atomic_compare_exchange_weak(peak, &old, v)) { }
}

// ---------------------------------------------------------------- TX

// Queue space a frame takes: 4-byte alignment and the ring buffer's 8-byte item header. Counted here because
// xRingbufferGetCurFreeSize() gives the largest item that fits, not the free space.
#define QUEUE_COST(len) ((((len) + 3) & ~3u) + 8)

// TinyUSB task only
static void tx_drain(void)
{
    while (true) {
        if (!s.tx_cur) {
            s.tx_cur = xRingbufferReceive(s.txq, &s.tx_cur_len, 0);
            if (!s.tx_cur) {
                return;
            }
        }
        if (!atomic_load(&s.link)) {
            COUNT(tx_drop_link);
        } else if (tud_network_can_xmit(s.tx_cur_len)) {
            tud_network_xmit(s.tx_cur, s.tx_cur_len);       // copies through __wrap_tud_network_xmit_cb
            COUNT(tx_frames);
            atomic_fetch_add_explicit(&s.tx_bytes, s.tx_cur_len, memory_order_relaxed);
        } else {
            COUNT(tx_ntb_busy);
            return;                                         // __wrap_netd_xfer_cb calls again when an NTB is free
        }
        vRingbufferReturnItem(s.txq, s.tx_cur);
        atomic_fetch_sub(&s.tx_queued, QUEUE_COST(s.tx_cur_len));
        s.tx_cur = NULL;
    }
}

static void tx_kick_cb(void *arg)
{
    atomic_store(&s.tx_kick, false);    // before looking at the queue, so a frame queued from now on kicks again
    tx_drain();
}

// At most one call is ever queued, so this cannot fill TinyUSB's event queue (a full one would block the caller).
static void tx_kick(void)
{
    if (!atomic_exchange(&s.tx_kick, true)) {
        usbd_defer_func(tx_kick_cb, NULL, false);
    }
}

static esp_err_t netif_transmit(void *h, void *buffer, size_t len)
{
    if (!atomic_load(&s.link)) {
        COUNT(tx_drop_link);
        return ESP_ERR_INVALID_STATE;
    }
    void *slot;
    if (len > FRAME_MAX || xRingbufferSendAcquire(s.txq, &slot, len, 0) != pdTRUE) {
        COUNT(tx_drop_full);
        tx_kick();
        return ESP_ERR_NO_MEM;          // lwIP's TCP keeps the segment and tries again
    }
    memcpy(slot, buffer, len);
    raise_peak(&s.tx_peak, atomic_fetch_add(&s.tx_queued, QUEUE_COST(len)) + QUEUE_COST(len));
    xRingbufferSendComplete(s.txq, slot);
    tx_kick();
    return ESP_OK;
}

uint16_t __wrap_tud_network_xmit_cb(uint8_t *dst, void *ref, uint16_t len)
{
    memcpy(dst, ref, len);
    return len;
}

bool __real_netd_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes);
bool __wrap_netd_xfer_cb(uint8_t rhport, uint8_t ep_addr, xfer_result_t result, uint32_t xferred_bytes)
{
    const bool ok = __real_netd_xfer_cb(rhport, ep_addr, result, xferred_bytes);
    if ((ep_addr & TUSB_DIR_IN_MASK) && s.txq) {
        tx_drain();
    }
    return ok;
}

// ---------------------------------------------------------------- RX

static void rx_resume_cb(void *arg)
{
    atomic_store(&s.rx_kick, false);
    tud_network_recv_renew();           // offers the held datagram again
}

static void rx_resume(void)
{
    if (!atomic_exchange(&s.rx_kick, true)) {
        usbd_defer_func(rx_resume_cb, NULL, false);
    }
}

static void rx_timer_cb(void *arg)
{
    if (atomic_exchange(&s.rx_stalled, false)) {
        rx_resume();
    }
}

static void rx_free(void *h, void *buffer)
{
    heap_caps_free(buffer);
    atomic_fetch_sub(&s.rx_inflight, 1);
    if (atomic_exchange(&s.rx_stalled, false)) {
        rx_resume();
    }
}

// Hold the host back only when memory is really short. A limit on frames inside lwIP would also count frames waiting in
// a socket that is itself waiting for an ACK, which then never gets in (seen on the board with a limit of 4).
// Small frames (TCP ACKs, ARP, ICMP) always get in: they cost little, and ACKs are what frees the send buffers that hold
// the memory. Holding them back too deadlocked TCP on the board when memory stayed short.
#define RX_SMALL_FRAME 128

static bool rx_room(uint16_t size)
{
    return size <= RX_SMALL_FRAME || heap_caps_get_free_size(MALLOC_CAP_INTERNAL) >= CONFIG_USB_NCM_RX_MIN_FREE_HEAP + size;
}

// No room: keep the datagram in its NTB, the USB controller NAKs the host. After RX_GIVE_UP_US this one frame is
// dropped and the next one gets a new grace period, so progress never stops for good.
static bool rx_hold_back(void)
{
    const int64_t now = esp_timer_get_time();
    if (!s.rx_stall_since) {
        s.rx_stall_since = now;
        COUNT(rx_stalls);
    } else if (now - s.rx_stall_since > RX_GIVE_UP_US) {
        s.rx_stall_since = 0;
        return false;
    }
    atomic_store(&s.rx_stalled, true);
    esp_timer_start_once(s.rx_timer, 20000);    // retries even if no buffer is freed
    return true;
}

// TinyUSB task. Returning false leaves the datagram with the NCM driver until tud_network_recv_renew().
bool __wrap_tud_network_recv_cb(const uint8_t *src, uint16_t size)
{
    void *buf = NULL;
    if (atomic_load(&s.link)) {
        if (rx_room(size)) {
            buf = heap_caps_malloc(size, MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT);
        }
        if (!buf && rx_hold_back()) {
            return false;
        }
    }
    if (buf) {
        s.rx_stall_since = 0;
        memcpy(buf, src, size);
        raise_peak(&s.rx_peak, atomic_fetch_add(&s.rx_inflight, 1) + 1);
        COUNT(rx_frames);
        atomic_fetch_add_explicit(&s.rx_bytes, size, memory_order_relaxed);
        if (esp_netif_receive(s.netif, buf, size, NULL) != ESP_OK) {    // frees buf through rx_free() in any case
            COUNT(rx_drop);
        }
    } else {
        COUNT(rx_drop);
    }
    tud_network_recv_renew();
    return true;
}

// ---------------------------------------------------------------- link state

// TinyUSB task only
static void link_update(void)
{
    const bool up = s.mounted && !s.suspended && s.data_open;
    if (up == atomic_load(&s.link)) {
        return;
    }
    atomic_store(&s.link, up);
    if (up) {
        COUNT(ups);
    } else {
        COUNT(downs);
        s.rx_stall_since = 0;
        if (s.txq) {
            tx_drain();     // link is down: flushes and counts
        }
    }
    // The netif calls wait for the lwIP task, so they run in the event task, not here.
    if (esp_event_post(USB_NCM_EVENT, up ? USB_NCM_EVENT_LINK_UP : USB_NCM_EVENT_LINK_DOWN, NULL, 0, pdMS_TO_TICKS(50)) != ESP_OK) {
        ESP_LOGE(TAG, "event queue full, link event lost");
    }
}

static void on_usb_event(tinyusb_event_t *event, void *arg)
{
    switch (event->id) {
    case TINYUSB_EVENT_ATTACHED:
        s.mounted = true;
        s.suspended = false;
#if CONFIG_TINYUSB_MSC_ENABLED
        usb_ncm_drive_mounted();
#endif
        break;
    case TINYUSB_EVENT_DETACHED:  s.mounted = false; s.data_open = false; break;
    case TINYUSB_EVENT_SUSPENDED: s.suspended = true;  break;
    case TINYUSB_EVENT_RESUMED:   s.suspended = false; break;
    }
    link_update();
}

// The host's NCM driver selects alternate setting 1 of the data interface when the card is in use.
bool __real_netd_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request);
bool __wrap_netd_control_xfer_cb(uint8_t rhport, uint8_t stage, tusb_control_request_t const *request)
{
    const bool ok = __real_netd_control_xfer_cb(rhport, stage, request);
    if (ok && stage == CONTROL_STAGE_SETUP && request->bmRequestType_bit.type == TUSB_REQ_TYPE_STANDARD &&
            request->bRequest == TUSB_REQ_SET_INTERFACE) {
        s.data_open = request->wValue == 1;
        link_update();
    }
    return ok;
}

// Bus reset. TinyUSB reports no DETACHED event for a reset that is followed by a new SET_CONFIGURATION.
void __real_netd_reset(uint8_t rhport);
void __wrap_netd_reset(uint8_t rhport)
{
    __real_netd_reset(rhport);
    s.data_open = false;
    link_update();
}

static void on_link_event(void *arg, esp_event_base_t base, int32_t id, void *data)
{
    // Two changes in quick succession: act on the latest state only, the next event is then a no-op.
    static bool applied;
    const bool up = atomic_load(&s.link);
    if (up == applied) {
        return;
    }
    applied = up;
    ESP_LOGI(TAG, "link %s", up ? "up" : "down");
    if (up) {
        esp_netif_action_connected(s.netif, base, id, data);
        if (s.mode == USB_NCM_ADDR_BENCH) {
            // esp_netif only starts the server if the netif is already up at esp_netif_start(). It then keeps running
            // across link changes, so the host gets the same address again; "already started" is expected.
            const esp_err_t err = esp_netif_dhcps_start(s.netif);
            if (err != ESP_OK && err != ESP_ERR_ESP_NETIF_DHCP_ALREADY_STARTED) {
                ESP_LOGE(TAG, "DHCP server: %s", esp_err_to_name(err));
            }
        }
    } else {
        esp_netif_action_disconnected(s.netif, base, id, data);
    }
}

// ---------------------------------------------------------------- setup

static esp_err_t create_netif(const usb_ncm_config_t *cfg)
{
    esp_netif_ip_info_t ip = cfg->ip;
    esp_netif_inherent_config_t base = {
        .flags = ESP_NETIF_FLAG_GARP | ESP_NETIF_FLAG_EVENT_IP_MODIFIED,
        .get_ip_event = IP_EVENT_ETH_GOT_IP,
        .lost_ip_event = IP_EVENT_ETH_LOST_IP,
        .if_key = USB_NCM_IF_KEY,
        .if_desc = "usb ncm",
        .route_prio = cfg->route_prio,
    };
    if (cfg->mode == USB_NCM_ADDR_BENCH) {
        base.flags |= ESP_NETIF_DHCP_SERVER;
        ip.gw.addr = 0;
        base.ip_info = &ip;
    } else {
        base.flags |= ESP_NETIF_DHCP_CLIENT;
    }
    const esp_netif_driver_ifconfig_t driver = {
        .handle = (void *)1,            // the card is a singleton; must not be NULL
        .transmit = netif_transmit,
        .driver_free_rx_buffer = rx_free,
    };
    const esp_netif_config_t config = { .base = &base, .driver = &driver, .stack = ESP_NETIF_NETSTACK_DEFAULT_ETH };
    s.netif = esp_netif_new(&config);
    ESP_RETURN_ON_FALSE(s.netif, ESP_FAIL, TAG, "esp_netif_new failed");

    if (cfg->mode == USB_NCM_ADDR_BENCH) {
        // Offer neither a router nor a DNS server: the host's own internet connection must not change. The router option
        // is on by default; the DNS option needs CONFIG_LWIP_DHCPS_ADD_DNS=n as well (checked at the top of this file).
        uint8_t off = 0;
        ESP_RETURN_ON_ERROR(esp_netif_dhcps_option(s.netif, ESP_NETIF_OP_SET, ESP_NETIF_ROUTER_SOLICITATION_ADDRESS, &off, sizeof(off)), TAG, "router option");
        ESP_RETURN_ON_ERROR(esp_netif_dhcps_option(s.netif, ESP_NETIF_OP_SET, ESP_NETIF_DOMAIN_NAME_SERVER, &off, sizeof(off)), TAG, "dns option");
    } else if (cfg->mode == USB_NCM_ADDR_STATIC) {
        ESP_RETURN_ON_ERROR(esp_netif_dhcpc_stop(s.netif), TAG, "dhcpc_stop");
        ESP_RETURN_ON_ERROR(esp_netif_set_ip_info(s.netif, &ip), TAG, "set_ip_info");
        if (cfg->dns.addr) {
            esp_netif_dns_info_t dns = { .ip = { .type = ESP_IPADDR_TYPE_V4, .u_addr.ip4 = cfg->dns } };
            ESP_RETURN_ON_ERROR(esp_netif_set_dns_info(s.netif, ESP_NETIF_DNS_MAIN, &dns), TAG, "dns");
        }
    }
    return ESP_OK;
}

esp_err_t usb_ncm_start(const usb_ncm_config_t *cfg, esp_netif_t **out_netif)
{
    ESP_RETURN_ON_FALSE(!s.netif, ESP_ERR_INVALID_STATE, TAG, "already started");
    s.mode = cfg->mode;

#if CONFIG_TINYUSB_MSC_ENABLED
    ESP_RETURN_ON_ERROR(usb_ncm_drive_init(cfg->drive_image, cfg->drive_len), TAG, "drive image");
#endif
    // Fixed addresses from the chip's MAC, one per end. Windows identifies the card by USB serial number (also the MAC)
    // and by the host-side address, so both stay the same on every plug-in.
    uint8_t dev_mac[6], host_mac[6];
    ESP_RETURN_ON_ERROR(esp_read_mac(dev_mac, ESP_MAC_ETH), TAG, "read mac");
    ESP_RETURN_ON_ERROR(esp_derive_local_mac(host_mac, dev_mac), TAG, "derive mac");

    uint32_t caps = MALLOC_CAP_INTERNAL | MALLOC_CAP_8BIT;
#if CONFIG_USB_NCM_TX_QUEUE_SPIRAM
    caps = MALLOC_CAP_SPIRAM | MALLOC_CAP_8BIT;
#endif
    s.txq = xRingbufferCreateWithCaps(CONFIG_USB_NCM_TX_QUEUE_BYTES, RINGBUF_TYPE_NOSPLIT, caps);
    ESP_RETURN_ON_FALSE(s.txq, ESP_ERR_NO_MEM, TAG, "transmit queue");
    const esp_timer_create_args_t timer = { .callback = rx_timer_cb, .name = "usb_ncm_rx" };
    ESP_RETURN_ON_ERROR(esp_timer_create(&timer, &s.rx_timer), TAG, "timer");

    ESP_RETURN_ON_ERROR(create_netif(cfg), TAG, "netif");
    ESP_RETURN_ON_ERROR(esp_netif_set_mac(s.netif, dev_mac), TAG, "set mac");
    ESP_RETURN_ON_ERROR(esp_event_handler_register(USB_NCM_EVENT, ESP_EVENT_ANY_ID, on_link_event, NULL), TAG, "event handler");
    esp_netif_action_start(s.netif, 0, 0, 0);

    const tinyusb_net_config_t net = {
        .mac_addr = { host_mac[0], host_mac[1], host_mac[2], host_mac[3], host_mac[4], host_mac[5] },
    };
    const tinyusb_config_t tusb = {
        .port = TINYUSB_PORT_FULL_SPEED_0,
        .task = { .size = 4096, .priority = CONFIG_USB_NCM_TASK_PRIO, .xCoreID = CONFIG_USB_NCM_TASK_CORE },
        .event_cb = on_usb_event,
#if CONFIG_TINYUSB_MSC_ENABLED
        .descriptor = { .full_speed_config = s_config_desc },
#endif
    };
    // Keep this order: the install resets the string table, so a MAC string set before it is lost and Windows then refuses
    // the card (Code 10, problem status 0xC000090B). The host asks for strings 100 ms or more after the install.
    ESP_RETURN_ON_ERROR(tinyusb_driver_install(&tusb), TAG, "tinyusb_driver_install");
    ESP_RETURN_ON_ERROR(tinyusb_net_init(&net), TAG, "tinyusb_net_init");
    ESP_RETURN_ON_ERROR(usb_ncm_console_start(cfg->console_cb, cfg->console_ctx), TAG, "console");

    ESP_LOGI(TAG, "mac stick " MACSTR " host " MACSTR ", NTB in %dx%d out %dx%d, queue %d, task prio %d core %d",
             MAC2STR(dev_mac), MAC2STR(host_mac), CONFIG_TINYUSB_NCM_IN_NTB_BUFFS_COUNT, CONFIG_TINYUSB_NCM_IN_NTB_BUFF_MAX_SIZE,
             CONFIG_TINYUSB_NCM_OUT_NTB_BUFFS_COUNT, CONFIG_TINYUSB_NCM_OUT_NTB_BUFF_MAX_SIZE, CONFIG_USB_NCM_TX_QUEUE_BYTES,
             CONFIG_USB_NCM_TASK_PRIO, CONFIG_USB_NCM_TASK_CORE);
    if (out_netif) {
        *out_netif = s.netif;
    }
    return ESP_OK;
}

esp_netif_t *usb_ncm_get_netif(void)
{
    return s.netif;
}

bool usb_ncm_is_link_up(void)
{
    return atomic_load(&s.link);
}

void usb_ncm_replug(uint32_t ms)
{
    tud_disconnect();
    vTaskDelay(pdMS_TO_TICKS(ms));
    tud_connect();
}

void usb_ncm_get_stats(usb_ncm_stats_t *out)
{
    *out = (usb_ncm_stats_t) {
        .tx_frames = atomic_load(&s.tx_frames), .tx_bytes = atomic_load(&s.tx_bytes),
        .tx_drop_full = atomic_load(&s.tx_drop_full), .tx_drop_link = atomic_load(&s.tx_drop_link),
        .tx_ntb_busy = atomic_load(&s.tx_ntb_busy), .tx_queue_used = atomic_load(&s.tx_queued),
        .tx_queue_peak = atomic_load(&s.tx_peak), .tx_queue_size = CONFIG_USB_NCM_TX_QUEUE_BYTES,
        .rx_frames = atomic_load(&s.rx_frames), .rx_bytes = atomic_load(&s.rx_bytes), .rx_drop = atomic_load(&s.rx_drop),
        .rx_stalls = atomic_load(&s.rx_stalls), .rx_inflight = atomic_load(&s.rx_inflight),
        .rx_inflight_peak = atomic_load(&s.rx_peak), .link_ups = atomic_load(&s.ups), .link_downs = atomic_load(&s.downs),
    };
}
