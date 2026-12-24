# usb_ncm_netif

USB CDC-NCM network card plus a CDC-ACM console, attached to lwIP as an `esp_netif` with if_key `ETH_NCM`.
Windows 10/11 (UsbNcm), Linux (cdc_ncm) and macOS bind it without a driver.

## Use

```c
ESP_ERROR_CHECK(esp_netif_init());
ESP_ERROR_CHECK(esp_event_loop_create_default());
usb_recovery_init();                              // components/usb_recovery: way back to ROM download mode
usb_ncm_config_t cfg = USB_NCM_CONFIG_DEFAULT();  // mode and addresses from Kconfig
cfg.console_cb = my_console_line;                 // optional: lines the console does not know itself
esp_netif_t *netif;
ESP_ERROR_CHECK(usb_ncm_start(&cfg, &netif));
```

Add `components/usb_ncm_netif/sdkconfig.usb_ncm` to `SDKCONFIG_DEFAULTS` (see the project CMakeLists.txt). The file
switches on NCM + CDC in esp_tinyusb and turns off `CONFIG_LWIP_DHCPS_ADD_DNS`, which would otherwise make the DHCP server
offer the stick itself as DNS server. The component refuses to build without it.

## Behaviour

* Address modes (Kconfig `USB_NCM_ADDR_*`): BENCH = DHCP server for the host with no router and no DNS option;
  DHCP client; STATIC address/mask/gateway/DNS.
* Link up = USB configured, not suspended, and the host driver selected alternate setting 1 of the data interface.
  The netif follows through `esp_netif_action_connected/disconnected`, called from the default event loop
  (event base `USB_NCM_EVENT`). In BENCH mode the DHCP server is started at the first link-up and then kept.
* TX: frames are copied into a byte queue (`USB_NCM_TX_QUEUE_BYTES`, default 24 KB). The TinyUSB task moves them into
  NTBs whenever the queue gets a frame and whenever an NTB has gone out. Only a full queue refuses a frame
  (`ESP_ERR_NO_MEM`, lwIP TCP retries), counted in `tx_drop_full`.
* RX: frames are copied to internal heap. If that would leave less than `USB_NCM_RX_MIN_FREE_HEAP` free, the datagram
  stays in its NTB and the host is NAKed (frames up to 128 bytes, such as TCP ACKs, always get in); after 250 ms that one frame is dropped (`rx_drop`) and the next one gets a new
  grace period. (A limit on frames inside lwIP was tried first and deadlocked TCP: the held frames were waiting in a
  socket whose task was blocked on the ACK that could not get in.)
* TinyUSB task priority `USB_NCM_TASK_PRIO` (default 19, above the lwIP task at 18, which is where forwarded packets are
  encrypted) and core `USB_NCM_TASK_CORE`.
* Fixed identity: USB serial number = base MAC (esp_tinyusb default); stick-side MAC = `ESP_MAC_ETH`; host-side MAC =
  the same with the locally-administered bit set. Both stay the same on every plug-in, so Windows keeps the same adapter.
* Console commands: `download`, `reboot`, `timer <s>`, `stats`, `help`; anything else goes to `console_cb`.
  A 1200-baud open/close also enters download mode. Logs go to the console (last `USB_NCM_CONSOLE_BUF` bytes are kept
  until a terminal opens).

## Read-only drive (optional)

With `CONFIG_TINYUSB_MSC_ENABLED=y` the stick also shows a small USB drive: `cfg.drive_image` / `cfg.drive_len`, a FAT12/16
image that stays in flash. The S3 has five IN endpoints including endpoint 0, one too few for card, console and drive, so
the console then has no notification endpoint. Windows 11's usbser.sys accepts that (tried); Linux' cdc_acm probably does
not, which costs the console there but not the card. Set `CONFIG_TINYUSB_DESC_CUSTOM_PID=0x4001` so that PCs that know the
stick without the drive keep the same network adapter. "Eject" in Explorer removes only the drive, until the next plug-in.

## How it hooks in

esp_tinyusb's `tinyusb_net.c` drops frames when the NTBs are full and has no back-pressure. Instead of patching it, the
component wraps five symbols at link time (`-Wl,--wrap`, see CMakeLists.txt): `tud_network_recv_cb`,
`tud_network_xmit_cb`, `netd_xfer_cb`, `netd_control_xfer_cb`, `netd_reset`. Neither managed component is modified.
The drive replaces esp_tinyusb's storage layer (`tinyusb_msc.c`) the same way.

## Order of calls that matters

`tinyusb_net_init()` must come after `tinyusb_driver_install()`: the install resets the string table, and a MAC string
set before it is lost. Windows then refuses the card with Code 10, problem status 0xC000090B (STATUS_BAD_DATA from the
MAC parser). `usb_ncm_start()` does it in the right order.
