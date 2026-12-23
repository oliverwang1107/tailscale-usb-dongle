// Way back to the ROM download mode on boards whose only USB port is taken over by TinyUSB.
// This component does not depend on TinyUSB.
#pragma once

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

// Call first in app_main(). Counts crashes (panic, interrupt/task/other watchdog) in RTC memory and, at
// CONFIG_USB_RECOVERY_CRASH_LIMIT in a row, goes to download mode instead of returning. Also starts the dead-man timer
// (CONFIG_USB_RECOVERY_TIMER_S) and the healthy timer that clears the crash count.
// With CONFIG_USB_RECOVERY_CRASH_BACKOFF it never goes to download mode by itself: see the two functions below. If the
// last crash came before the host had the USB device running, this call restarts once more and then blocks for the wait,
// with the port on USB-Serial-JTAG.
void usb_recovery_init(void);

// CONFIG_USB_RECOVERY_CRASH_BACKOFF: seconds the application should still wait before it starts what may crash again
// (0 = go on; always 0 without the option). Start USB and the console first, so that "download" works meanwhile.
uint32_t usb_recovery_backoff_left_s(void);
// Call when the host has the USB device running. Tells the next boot, should this one crash, that waiting with the
// console up will work.
void usb_recovery_usb_works(void);

// Hand the USB PHY back to the USB-Serial-JTAG block and restart into ROM download mode. Does not return.
// Must run in task context, with the scheduler running. Blocks about 0.4 s so the host sees a disconnect.
void usb_recovery_enter_download(void) __attribute__((noreturn));

// Same, from the esp_timer task after delay_ms. Callable from any task, including the TinyUSB task.
void usb_recovery_request(uint32_t delay_ms);

// (Re)start the dead-man timer, or stop it with 0.
esp_err_t usb_recovery_timer_set(uint32_t seconds);
uint32_t usb_recovery_timer_left_s(void);   // 0 = off

// Feed these from the CDC-ACM callbacks.
// 1200-baud touch: the host opened the port at 1200 baud and dropped DTR.
void usb_recovery_line_coding(uint32_t baud);
void usb_recovery_line_state(bool dtr);
// Returns true if `line` (without line ending) was a recovery command: "download", "timer <seconds>", "reboot".
// `reply` gets a short answer.
bool usb_recovery_command(const char *line, char *reply, size_t reply_len);

uint32_t usb_recovery_crash_count(void);
const char *usb_recovery_reset_reason(void);

#ifdef __cplusplus
}
#endif
