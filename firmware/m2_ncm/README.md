# m2_ncm: USB CDC-NCM network card on XIAO ESP32-S3 (work package B)

Components for reuse: `components/usb_ncm_netif` (see its README) and `components/usb_recovery`.
`main/` is a bench app: BENCH address mode (stick 192.168.77.1, host gets 192.168.77.2 by DHCP, no router, no DNS)
plus the throughput services in `main/bench_server.h`.

## Build

```powershell
.\build.ps1 -Variant final      # build_final\   image left on board C: no dead-man timer
.\build.ps1 -Variant bench      # build_bench\   development: dead-man timer 600 s
.\build.ps1 -Variant ntb4x4800  # any sdkconfig.test_<name> on top of sdkconfig.defaults + sdkconfig.usb_ncm
```

A changed Kconfig option is not always picked up by an existing build folder: delete `build_<name>\sdkconfig` then.

## Flash and the way back (board C, MAC d8:3b:da:00:00:cc)

With TinyUSB running, the board is a composite device 303A:4001, serial D83BDA0000cC: COM port "Dongle console"
(COM11 here) + network card "ESP32 tailnet USB net". USB-Serial-JTAG (303A:1001, COM10) exists only in ROM download
mode or in an image without TinyUSB.

1. Back to ROM download mode, any of:
   * console: open the TinyUSB COM port, type `download` + Enter. `python bench\usb\board.py download` does it and waits
     for COM10 (0.8-1.8 s).
   * 1200-baud touch: open the TinyUSB COM port at 1200 baud and close it. `python bench\usb\board.py touch`.
   * bench image only: `python bench\usb\usb_bench.py ctl download` (UDP 192.168.77.1:5000).
   * automatic: 3 panics or watchdog resets in a row (crash count is cleared after 60 s up); dead-man timer in
     development images (`timer <s>` on the console or UDP extends it, `timer 0` stops it).
2. Flash: `python bench\usb\board.py flash firmware\m2_ncm\build_final` (checks the MAC and that the 8 MB backup
   exists). Any esptool command works on COM10 with `--before no-reset`. esptool's default `--after hard-reset` clears
   the force-download bit, and the app boots again.
3. The board stays in download mode until something resets it (seen for more than 3 hours).
