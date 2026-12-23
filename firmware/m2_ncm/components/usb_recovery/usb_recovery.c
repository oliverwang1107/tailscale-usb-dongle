#include "usb_recovery.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"
#include "usb_recovery_backoff.h"

#if CONFIG_IDF_TARGET_ESP32S3
#include "esp_private/periph_ctrl.h"
#include "hal/usb_wrap_ll.h"
#include "hal/wdt_hal.h"
#include "soc/rtc_cntl_reg.h"
#include "soc/rtc_cntl_struct.h"
#include "soc/usb_wrap_struct.h"
#endif

static const char *TAG = "usb_recovery";

#define RTC_MAGIC 0x52435633u   // "RCV3"
#define RTC_USB_WORKED  1u      // the host had the USB device running in this boot
#define RTC_WAIT        2u      // restarted on purpose: do the wait in usb_recovery_init()

// Survives panics and software resets; garbage after power-on.
static RTC_NOINIT_ATTR struct {
    uint32_t magic;
    uint32_t crashes;
    uint32_t flags;             // RTC_*, written in one boot and read in the next
} s_rtc;

static esp_timer_handle_t s_deadman, s_healthy, s_request;
static uint32_t s_baud;
static int64_t s_wait_until_us;

const char *usb_recovery_reset_reason(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_POWERON:   return "power-on";
    case ESP_RST_SW:        return "software";
    case ESP_RST_PANIC:     return "panic";
    case ESP_RST_INT_WDT:   return "interrupt watchdog";
    case ESP_RST_TASK_WDT:  return "task watchdog";
    case ESP_RST_WDT:       return "other watchdog";
    case ESP_RST_BROWNOUT:  return "brownout";
    case ESP_RST_USB:       return "usb";
    case ESP_RST_EXT:       return "external";
    case ESP_RST_DEEPSLEEP: return "deep sleep";
    default:                return "other";
    }
}

static bool last_reset_was_crash(void)
{
    switch (esp_reset_reason()) {
    case ESP_RST_PANIC:
    case ESP_RST_INT_WDT:
    case ESP_RST_TASK_WDT:
    case ESP_RST_WDT:
        return true;
    default:
        return false;
    }
}

uint32_t usb_recovery_crash_count(void)
{
    return s_rtc.magic == RTC_MAGIC ? s_rtc.crashes : 0;
}

// Gives the USB port back to USB-Serial-JTAG and restarts, into ROM download mode or normally.
static void __attribute__((noreturn)) restart_on_jtag_port(bool download)
{
#if CONFIG_IDF_TARGET_ESP32S3
    // 1. Take D+ down so the host sees the TinyUSB device leave. The OTG side only owns the pads if TinyUSB ran, in
    //    this boot or in the one before a crash (the PHY mux lives in the RTC domain and survives a panic reset).
    if (RTCCNTL.usb_conf.sw_hw_usb_phy_sel && RTCCNTL.usb_conf.sw_usb_phy_sel) {
        PERIPH_RCC_ATOMIC() {
            usb_wrap_ll_enable_bus_clock(true);
        }
        const usb_wrap_pull_override_vals_t off = { .dp_pu = false, .dm_pu = false, .dp_pd = true, .dm_pd = true };
        usb_wrap_ll_phy_enable_pull_override(&USB_WRAP, &off);
        vTaskDelay(pdMS_TO_TICKS(400));
    }

    portDISABLE_INTERRUPTS();

    // 2. Give the internal PHY back to USB-Serial-JTAG: eFuse/default routing instead of the software override.
    RTCCNTL.usb_conf.sw_usb_phy_sel = 0;
    RTCCNTL.usb_conf.sw_hw_usb_phy_sel = 0;

    if (download) {
        // 3. The RTC watchdog is not reset by a core reset; left armed it would pull the chip out of download mode.
        wdt_hal_context_t rwdt = RWDT_HAL_CONTEXT_DEFAULT();
        wdt_hal_write_protect_disable(&rwdt);
        wdt_hal_disable(&rwdt);
        wdt_hal_set_flashboot_en(&rwdt, false);
        wdt_hal_write_protect_enable(&rwdt);

        // 4. Ask the ROM for download mode. esptool clears this bit in its hard-reset, so the app boots after flashing.
        REG_WRITE(RTC_CNTL_OPTION1_REG, RTC_CNTL_FORCE_DOWNLOAD_BOOT);
    }
    // A core reset is used instead of esp_restart(), which resets only the CPUs and arms the RTC watchdog.
    esp_rom_software_reset_system();
#else
#warning "usb_recovery: no download-mode entry for this target yet; the board will only restart"
    esp_restart();
#endif
    while (true) { }
}

void usb_recovery_enter_download(void)
{
    ESP_LOGW(TAG, "entering ROM download mode");
    s_rtc.magic = RTC_MAGIC;
    s_rtc.crashes = 0;
    s_rtc.flags = 0;
    restart_on_jtag_port(true);
}

static void enter_download_cb(void *arg)
{
    ESP_LOGW(TAG, "%s", (const char *)arg);
    usb_recovery_enter_download();
}

static void healthy_cb(void *arg)
{
    if (s_rtc.crashes) {
        ESP_LOGI(TAG, "up for %d s, crash count cleared (was %" PRIu32 ")", CONFIG_USB_RECOVERY_HEALTHY_S, s_rtc.crashes);
    }
    s_rtc.crashes = 0;
}

void usb_recovery_init(void)
{
    if (s_rtc.magic != RTC_MAGIC) {
        s_rtc.magic = RTC_MAGIC;
        s_rtc.crashes = 0;
        s_rtc.flags = 0;
    }
    const uint32_t last_boot = s_rtc.flags;
    s_rtc.flags = 0;
    const bool wait_here = (last_boot & RTC_WAIT) && esp_reset_reason() == ESP_RST_SW;
    if (last_reset_was_crash()) {
        s_rtc.crashes++;
    } else if (!wait_here) {
        s_rtc.crashes = 0;
    }
    ESP_LOGI(TAG, "last reset: %s, crashes in a row: %" PRIu32, usb_recovery_reset_reason(), s_rtc.crashes);

#if CONFIG_USB_RECOVERY_CRASH_BACKOFF
    const uint32_t wait_s = usb_recovery_backoff_s(s_rtc.crashes, CONFIG_USB_RECOVERY_CRASH_LIMIT,
                                                   CONFIG_USB_RECOVERY_BACKOFF_FIRST_S, CONFIG_USB_RECOVERY_BACKOFF_MAX_S);
    if (wait_here) {
        for (uint32_t left = wait_s; left > 0;) {       // repeated: the host needs a moment to open the port
            ESP_LOGE(TAG, "%" PRIu32 " crashes in a row, the last one before USB was up: starting in %" PRIu32 " s. This is "
                     "the USB-Serial-JTAG port; esptool can flash the board now", s_rtc.crashes, left);
            const uint32_t step = left < 5 ? left : 5;
            vTaskDelay(pdMS_TO_TICKS(step * 1000));
            left -= step;
        }
    } else if (wait_s && !(last_boot & RTC_USB_WORKED)) {
        ESP_LOGE(TAG, "%" PRIu32 " crashes in a row before USB was up: restarting on the USB-Serial-JTAG port", s_rtc.crashes);
        s_rtc.flags = RTC_WAIT;
        restart_on_jtag_port(false);
    } else if (wait_s) {
        ESP_LOGE(TAG, "%" PRIu32 " crashes in a row: waiting %" PRIu32 " s", s_rtc.crashes, wait_s);
        s_wait_until_us = esp_timer_get_time() + wait_s * 1000000LL;
    }
#elif CONFIG_USB_RECOVERY_CRASH_LIMIT > 0
    if (s_rtc.crashes >= CONFIG_USB_RECOVERY_CRASH_LIMIT) {
        ESP_LOGE(TAG, "%" PRIu32 " crashes in a row", s_rtc.crashes);
        usb_recovery_enter_download();
    }
#endif

    const esp_timer_create_args_t deadman = { .callback = enter_download_cb, .arg = "dead-man timer expired", .name = "rcvr_deadman" };
    const esp_timer_create_args_t request = { .callback = enter_download_cb, .arg = "requested", .name = "rcvr_req" };
    const esp_timer_create_args_t healthy = { .callback = healthy_cb, .name = "rcvr_healthy" };
    ESP_ERROR_CHECK(esp_timer_create(&deadman, &s_deadman));
    ESP_ERROR_CHECK(esp_timer_create(&request, &s_request));
    ESP_ERROR_CHECK(esp_timer_create(&healthy, &s_healthy));
    // Healthy means running for that long after the wait
    ESP_ERROR_CHECK(esp_timer_start_once(s_healthy, (usb_recovery_backoff_left_s() + CONFIG_USB_RECOVERY_HEALTHY_S) * 1000000ULL));
    ESP_ERROR_CHECK(usb_recovery_timer_set(CONFIG_USB_RECOVERY_TIMER_S));
}

uint32_t usb_recovery_backoff_left_s(void)
{
    const int64_t left = s_wait_until_us - esp_timer_get_time();
    return s_wait_until_us && left > 0 ? (uint32_t)(left / 1000000) + 1 : 0;
}

void usb_recovery_usb_works(void)
{
    s_rtc.flags |= RTC_USB_WORKED;
}

void usb_recovery_request(uint32_t delay_ms)
{
    esp_timer_start_once(s_request, (uint64_t)delay_ms * 1000);   // fails harmlessly if already requested
}

esp_err_t usb_recovery_timer_set(uint32_t seconds)
{
    if (!s_deadman) {
        return ESP_ERR_INVALID_STATE;
    }
    esp_timer_stop(s_deadman);      // error only means it was not running
    if (seconds == 0) {
        ESP_LOGI(TAG, "dead-man timer off");
        return ESP_OK;
    }
    ESP_LOGI(TAG, "download mode in %" PRIu32 " s", seconds);
    return esp_timer_start_once(s_deadman, seconds * 1000000ULL);
}

uint32_t usb_recovery_timer_left_s(void)
{
    uint64_t at = 0;
    if (!s_deadman || !esp_timer_is_active(s_deadman) || esp_timer_get_expiry_time(s_deadman, &at) != ESP_OK) {
        return 0;
    }
    const int64_t left = (int64_t)at - esp_timer_get_time();
    return left > 0 ? (uint32_t)(left / 1000000) + 1 : 1;
}

void usb_recovery_line_coding(uint32_t baud)
{
    s_baud = baud;
}

void usb_recovery_line_state(bool dtr)
{
    static bool was_open;
    if (was_open && !dtr && s_baud == 1200) {
        ESP_LOGW(TAG, "1200-baud touch");
        usb_recovery_request(100);
    }
    was_open = dtr;
}

static void reboot_cb(void *arg)
{
    esp_restart();
}

bool usb_recovery_command(const char *line, char *reply, size_t reply_len)
{
    if (!strcmp(line, "download")) {
        snprintf(reply, reply_len, "OK entering ROM download mode");
        usb_recovery_request(200);
        return true;
    }
    if (!strncmp(line, "timer ", 6)) {
        char *end;
        const unsigned long s = strtoul(line + 6, &end, 10);
        if (end == line + 6 || *end || s > 86400) {
            snprintf(reply, reply_len, "ERR usage: timer <0..86400>");
        } else {
            usb_recovery_timer_set(s);
            snprintf(reply, reply_len, "OK timer %lu", s);
        }
        return true;
    }
    if (!strcmp(line, "reboot")) {
        static esp_timer_handle_t t;
        const esp_timer_create_args_t a = { .callback = reboot_cb, .name = "rcvr_reboot" };
        if (t || esp_timer_create(&a, &t) == ESP_OK) {
            esp_timer_start_once(t, 200000);
        }
        snprintf(reply, reply_len, "OK rebooting");
        return true;
    }
    return false;
}
