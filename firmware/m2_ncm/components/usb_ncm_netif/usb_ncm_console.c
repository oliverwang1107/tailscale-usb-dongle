// CDC-ACM console: log output, line commands, way back to download mode.
// All TinyUSB calls run in the TinyUSB task; any task may write.
#include "usb_ncm_priv.h"

#include <inttypes.h>
#include <stdatomic.h>
#include <stdio.h>
#include <string.h>
#include "device/usbd_pvt.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "tinyusb.h"
#include "tinyusb_cdc_acm.h"
#include "usb_recovery.h"

static char s_buf[CONFIG_USB_NCM_CONSOLE_BUF];
static size_t s_head, s_used;           // oldest byte, byte count
static portMUX_TYPE s_lock = portMUX_INITIALIZER_UNLOCKED;
static atomic_bool s_kick;
static bool s_ready;
static usb_ncm_console_cb_t s_cb;
static void *s_cb_ctx;
static struct { const char *word; usb_ncm_console_cb_t cb; void *ctx; } s_cmd[4];
static atomic_uint s_cmds;

static void drain(void)                 // TinyUSB task
{
    char chunk[64];
    while (tud_cdc_n_connected(0)) {
        size_t n = tud_cdc_n_write_available(0);
        if (n > sizeof(chunk)) {
            n = sizeof(chunk);
        }
        portENTER_CRITICAL(&s_lock);
        if (n > s_used) {
            n = s_used;
        }
        for (size_t i = 0; i < n; i++) {
            chunk[i] = s_buf[(s_head + i) % sizeof(s_buf)];
        }
        s_head = (s_head + n) % sizeof(s_buf);
        s_used -= n;
        portEXIT_CRITICAL(&s_lock);
        if (n == 0) {
            break;
        }
        tud_cdc_n_write(0, chunk, n);
    }
    tud_cdc_n_write_flush(0);
}

static void kick_cb(void *arg)
{
    atomic_store(&s_kick, false);
    drain();
}

static void put(const char *s, size_t len)
{
    if (len > sizeof(s_buf)) {
        s += len - sizeof(s_buf);
        len = sizeof(s_buf);
    }
    portENTER_CRITICAL(&s_lock);
    const size_t over = s_used + len > sizeof(s_buf) ? s_used + len - sizeof(s_buf) : 0;
    s_head = (s_head + over) % sizeof(s_buf);       // drop the oldest
    s_used -= over;
    for (size_t i = 0; i < len; i++) {
        s_buf[(s_head + s_used + i) % sizeof(s_buf)] = s[i];
    }
    s_used += len;
    portEXIT_CRITICAL(&s_lock);
    if (s_ready && tud_cdc_n_connected(0) && !atomic_exchange(&s_kick, true)) {
        usbd_defer_func(kick_cb, NULL, false);
    }
}

static int console_vprintf(const char *fmt, va_list ap)
{
    char line[256];
    int n = vsnprintf(line, sizeof(line), fmt, ap);
    if (n >= (int)sizeof(line)) {
        n = sizeof(line) - 1;
        line[n - 1] = '\n';
    }
    if (n > 0) {
        put(line, n);
    }
    return n;
}

void usb_ncm_console_printf(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    console_vprintf(fmt, ap);
    va_end(ap);
}

void tud_cdc_tx_complete_cb(uint8_t itf)
{
    drain();
}

static void print_stats(void)
{
    usb_ncm_stats_t s;
    usb_ncm_get_stats(&s);
    usb_ncm_console_printf("link %s, up %" PRIu32 " down %" PRIu32 "\r\n", usb_ncm_is_link_up() ? "up" : "down", s.link_ups, s.link_downs);
    usb_ncm_console_printf("tx frames %" PRIu32 " drop_full %" PRIu32 " drop_link %" PRIu32 " ntb_busy %" PRIu32 " queue %" PRIu32 "/%" PRIu32 " peak %" PRIu32 "\r\n",
                           s.tx_frames, s.tx_drop_full, s.tx_drop_link, s.tx_ntb_busy, s.tx_queue_used, s.tx_queue_size, s.tx_queue_peak);
    usb_ncm_console_printf("rx frames %" PRIu32 " drop %" PRIu32 " stalls %" PRIu32 " inflight %" PRIu32 " peak %" PRIu32 "\r\n",
                           s.rx_frames, s.rx_drop, s.rx_stalls, s.rx_inflight, s.rx_inflight_peak);
}

esp_err_t usb_ncm_console_add(const char *word, usb_ncm_console_cb_t cb, void *ctx)
{
    const unsigned n = atomic_load(&s_cmds);
    if (n >= sizeof(s_cmd) / sizeof(s_cmd[0])) {
        return ESP_ERR_NO_MEM;
    }
    s_cmd[n].word = word;
    s_cmd[n].cb = cb;
    s_cmd[n].ctx = ctx;
    atomic_store(&s_cmds, n + 1);           // the entry is complete before the TinyUSB task looks at it
    return ESP_OK;
}

static bool added_command(const char *line)
{
    const size_t len = strcspn(line, " ");
    for (unsigned i = 0; i < atomic_load(&s_cmds); i++) {
        if (strlen(s_cmd[i].word) == len && !strncmp(line, s_cmd[i].word, len)) {
            s_cmd[i].cb(line, s_cmd[i].ctx);
            return true;
        }
    }
    return false;
}

static void handle_line(char *line)
{
    char reply[64];
    if (usb_recovery_command(line, reply, sizeof(reply))) {
        usb_ncm_console_printf("%s\r\n", reply);
    } else if (!strcmp(line, "help")) {
        usb_ncm_console_printf("download | reboot | timer <s> | stats | help\r\n");
    } else if (!strcmp(line, "stats")) {
        print_stats();
    } else if (added_command(line)) {
        // done
    } else if (s_cb) {
        s_cb(line, s_cb_ctx);
    } else {
        usb_ncm_console_printf("ERR unknown command\r\n");
    }
}

static void on_rx(int itf, cdcacm_event_t *event)
{
    static char line[128];
    static size_t len;
    uint8_t buf[64];
    size_t n;
    while (tinyusb_cdcacm_read(itf, buf, sizeof(buf), &n) == ESP_OK && n > 0) {
        for (size_t i = 0; i < n; i++) {
            if (buf[i] == '\r' || buf[i] == '\n') {
                if (len > 0 && len < sizeof(line)) {    // an overlong line is dropped
                    line[len] = '\0';
                    handle_line(line);
                }
                len = 0;
            } else if (len < sizeof(line)) {
                line[len++] = buf[i];
            }
        }
    }
}

static void on_line_state(int itf, cdcacm_event_t *event)
{
    usb_recovery_line_state(event->line_state_changed_data.dtr);
    drain();
}

static void on_line_coding(int itf, cdcacm_event_t *event)
{
    usb_recovery_line_coding(event->line_coding_changed_data.p_line_coding->bit_rate);
}

esp_err_t usb_ncm_console_start(usb_ncm_console_cb_t cb, void *ctx)
{
    s_cb = cb;
    s_cb_ctx = ctx;
    const tinyusb_config_cdcacm_t acm = {
        .cdc_port = TINYUSB_CDC_ACM_0,
        .callback_rx = on_rx,
        .callback_line_state_changed = on_line_state,
        .callback_line_coding_changed = on_line_coding,
    };
    esp_err_t err = tinyusb_cdcacm_init(&acm);
    if (err != ESP_OK) {
        return err;
    }
    s_ready = true;
    esp_log_set_vprintf(console_vprintf);
    return ESP_OK;
}
