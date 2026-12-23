// Console command for CONFIG_DONGLE_TCPWIN:
//     lat         the setting and its counters
//     lat <ms>    delay that large transfers may add, until reboot; 0 = off. Takes effect at once.
// Runs in the TinyUSB task: sets one variable, never blocks.
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include "dongle_net.h"
#include "dongle_tcpwin.h"
#include "usb_ncm_netif.h"

#define LAT_MAX_MS 500

static void on_lat(const char *line, void *ctx)
{
    const char *arg = line + strcspn(line, " ");
    arg += strspn(arg, " ");
    if (*arg) {
        char *end;
        const unsigned long ms = strtoul(arg, &end, 10);
        if (*end || ms > LAT_MAX_MS) {
            usb_ncm_console_printf("ERR lat <0-%d>\r\n", LAT_MAX_MS);
            return;
        }
        dongle_tcpwin_set_delay((uint32_t)ms);
    }
    dongle_fwd_stats_t s;
    dongle_fwd_get_stats(&s);
    usb_ncm_console_printf("LAT delay=%" PRIu32 " ms%s | large=%" PRIu32 " limit=%" PRIu32 " B rtt=%" PRIu32
                           " ms | connections=%" PRIu32 " windows_lowered=%" PRIu32 " untracked=%" PRIu32 "\r\n",
                           s.win_delay_ms, s.win_delay_ms ? "" : " (off)", s.win_bulk, s.win_limit, s.win_rtt_ms,
                           s.win_flows, s.win_lowered, s.win_untracked);
}

void dongle_lat_cmd_start(void)
{
    ESP_ERROR_CHECK_WITHOUT_ABORT(usb_ncm_console_add("lat", on_lat, NULL));
}
