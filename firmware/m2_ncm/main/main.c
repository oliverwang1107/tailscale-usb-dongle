#include <inttypes.h>
#include <stdlib.h>
#include "esp_attr.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"
#include "usb_recovery.h"
#if !CONFIG_M2_RECOVERY_ONLY
#include "bench_server.h"
#include "esp_event.h"
#include "esp_netif.h"
#include "usb_ncm_netif.h"
#endif

static const char *TAG = "m2";
#if CONFIG_M2_RECOVERY_ONLY
#define ALIVE_MS 1000
#else
#define ALIVE_MS 10000
#endif

// Test of the crash counter: "crashloop" makes every boot panic a few seconds after start, until download mode clears it.
#define CRASH_MAGIC 0x43525348u
static RTC_NOINIT_ATTR struct {
    uint32_t magic, left;
} s_crash;

static void crash_cb(void *arg)
{
    s_crash.left--;
    ESP_LOGE(TAG, "deliberate panic for the recovery test");
    abort();
}

static void crash_in(uint32_t ms)
{
    esp_timer_handle_t t;
    const esp_timer_create_args_t a = { .callback = crash_cb, .name = "crash" };
    ESP_ERROR_CHECK(esp_timer_create(&a, &t));
    ESP_ERROR_CHECK(esp_timer_start_once(t, ms * 1000ULL));
}

void test_crash_arm(int count)
{
    s_crash.magic = CRASH_MAGIC;
    s_crash.left = count;
    crash_in(300);
}

#if !CONFIG_M2_RECOVERY_ONLY
static void console_line(const char *line, void *ctx)
{
    static char reply[700];
    bench_command(line, reply, sizeof(reply));
    usb_ncm_console_printf("%s\r\n", reply);
}

static void start_network(void)
{
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    usb_ncm_config_t cfg = USB_NCM_CONFIG_DEFAULT();
    cfg.console_cb = console_line;
    ESP_ERROR_CHECK(usb_ncm_start(&cfg, NULL));
    bench_server_start();
}
#endif

void app_main(void)
{
    usb_recovery_init();
    // Only after a panic does the counter mean anything; a flash or power-on ends the test.
    if (s_crash.magic == CRASH_MAGIC && s_crash.left && usb_recovery_crash_count()) {
        crash_in(6000);
    } else {
        s_crash.left = 0;
    }
#if !CONFIG_M2_RECOVERY_ONLY
    start_network();
#endif
    while (true) {
        ESP_LOGI(TAG, "alive %" PRId64 " s, download mode in %" PRIu32 " s", esp_timer_get_time() / 1000000, usb_recovery_timer_left_s());
        vTaskDelay(pdMS_TO_TICKS(ALIVE_MS));
    }
}
