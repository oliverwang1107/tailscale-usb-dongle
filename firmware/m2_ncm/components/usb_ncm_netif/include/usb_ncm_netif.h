// USB CDC-NCM network card (plus CDC-ACM console) attached to lwIP as an esp_netif with if_key "ETH_NCM".
//
// Minimal use:
//     esp_netif_init(); esp_event_loop_create_default();
//     usb_recovery_init();                                  // way back to download mode, see usb_recovery.h
//     usb_ncm_config_t cfg = USB_NCM_CONFIG_DEFAULT();      // address mode and addresses from Kconfig
//     esp_netif_t *netif;
//     ESP_ERROR_CHECK(usb_ncm_start(&cfg, &netif));
// The project must add components/usb_ncm_netif/sdkconfig.usb_ncm to SDKCONFIG_DEFAULTS.
#pragma once

#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_event.h"
#include "esp_netif.h"
#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#define USB_NCM_IF_KEY "ETH_NCM"

typedef enum {
    USB_NCM_ADDR_BENCH,         // the stick has cfg.ip and runs a DHCP server; offers no router and no DNS server
    USB_NCM_ADDR_DHCP_CLIENT,   // the host runs the DHCP server
    USB_NCM_ADDR_STATIC,        // cfg.ip (address, mask, gateway) and cfg.dns
} usb_ncm_addr_mode_t;

// Called in the TinyUSB task with one line typed on the CDC console that the component did not handle itself.
// Must not block. Answer with usb_ncm_console_printf().
typedef void (*usb_ncm_console_cb_t)(const char *line, void *ctx);

typedef struct {
    usb_ncm_addr_mode_t mode;
    esp_netif_ip_info_t ip;         // not used by DHCP_CLIENT; gw is ignored by BENCH
    esp_ip4_addr_t dns;             // STATIC only, 0 = none
    int route_prio;                 // esp_netif default-route priority (Wi-Fi station is 100, Ethernet 50)
    usb_ncm_console_cb_t console_cb;
    void *console_ctx;
    // CONFIG_TINYUSB_MSC_ENABLED: FAT12/16 image shown as a read-only USB drive. It is not copied. May end before the
    // volume does; the rest reads as zeros.
    const uint8_t *drive_image;
    size_t drive_len;
} usb_ncm_config_t;

// Values from Kconfig ("USB NCM network interface").
#if CONFIG_USB_NCM_ADDR_BENCH
#define USB_NCM_DEFAULT_MODE USB_NCM_ADDR_BENCH
#elif CONFIG_USB_NCM_ADDR_DHCP_CLIENT
#define USB_NCM_DEFAULT_MODE USB_NCM_ADDR_DHCP_CLIENT
#else
#define USB_NCM_DEFAULT_MODE USB_NCM_ADDR_STATIC
#endif
#if CONFIG_USB_NCM_ADDR_DHCP_CLIENT
#define USB_NCM_DEFAULT_IP { .ip.addr = 0 }
#define USB_NCM_DEFAULT_DNS { .addr = 0 }
#else
#define USB_NCM_DEFAULT_IP { \
        .ip.addr = esp_ip4addr_aton(CONFIG_USB_NCM_IP), \
        .netmask.addr = esp_ip4addr_aton(CONFIG_USB_NCM_NETMASK), \
        .gw.addr = esp_ip4addr_aton(CONFIG_USB_NCM_GATEWAY) }
#define USB_NCM_DEFAULT_DNS { .addr = esp_ip4addr_aton(CONFIG_USB_NCM_DNS) }
#endif
#define USB_NCM_CONFIG_DEFAULT() { \
        .mode = USB_NCM_DEFAULT_MODE, \
        .ip = USB_NCM_DEFAULT_IP, \
        .dns = USB_NCM_DEFAULT_DNS, \
        .route_prio = CONFIG_USB_NCM_ROUTE_PRIO }

ESP_EVENT_DECLARE_BASE(USB_NCM_EVENT);
enum {
    USB_NCM_EVENT_LINK_UP,      // host driver opened the data interface
    USB_NCM_EVENT_LINK_DOWN,    // unplugged, suspended, or driver closed the data interface
};

// Counters since boot. tx = stick to host, rx = host to stick.
typedef struct {
    uint32_t tx_frames, tx_bytes;
    uint32_t tx_drop_full;      // queue full
    uint32_t tx_drop_link;      // link down, including frames flushed when it went down
    uint32_t tx_ntb_busy;       // times the queue had to wait for a free NTB (normal under load, not a drop)
    uint32_t tx_queue_used, tx_queue_peak, tx_queue_size;   // bytes
    uint32_t rx_frames, rx_bytes;
    uint32_t rx_drop;           // refused by lwIP (e.g. its queue full), link down, or given up after 250 ms without heap
    uint32_t rx_stalls;         // times the host was held back because internal heap was short
    uint32_t rx_inflight, rx_inflight_peak;
    uint32_t link_ups, link_downs;
} usb_ncm_stats_t;

// Installs TinyUSB, which takes the USB port away from USB-Serial-JTAG, and creates the netif. Call once.
esp_err_t usb_ncm_start(const usb_ncm_config_t *cfg, esp_netif_t **out_netif);
esp_netif_t *usb_ncm_get_netif(void);
bool usb_ncm_is_link_up(void);
void usb_ncm_get_stats(usb_ncm_stats_t *out);

// Soft unplug for `ms` milliseconds. Blocks the caller for that long; not from the TinyUSB task.
void usb_ncm_replug(uint32_t ms);

// CDC console. Never blocks; keeps the newest CONFIG_USB_NCM_CONSOLE_BUF bytes while no terminal is open.
void usb_ncm_console_printf(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
// A command of another component: `cb` gets every line that starts with `word` (as usb_ncm_console_cb_t: TinyUSB task,
// must not block). `word` must stay valid. At most 4; the component's own commands come first, console_cb last.
esp_err_t usb_ncm_console_add(const char *word, usb_ncm_console_cb_t cb, void *ctx);

#ifdef __cplusplus
}
#endif
