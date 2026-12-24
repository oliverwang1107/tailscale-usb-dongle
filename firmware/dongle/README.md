# firmware/dongle (work package D)

Phase 1: MicroLink patches (`patches/`, report `docs/reports/D1-microlink-patches.md`); the phase-1 test app is
`main/phase1_tests.c` (not built any more), its build is `build/` itself.

Phase 2: USB CDC-NCM card (work package B's `firmware/m2_ncm/components`, unchanged) + MicroLink + NAPT on the USB
netif only (D4/D5) + forwarding limited to USB <-> tunnel (D28, `components/dongle_net`).

## Images (`build.ps1`, output in `build\<name>\`, log `build\<name>.log`)

| name | command | what |
| --- | --- | --- |
| test | `.\build.ps1` | test profile (D27): Wi-Fi uplink, USB 192.168.78.1/24, DHCP gives the host .2, no router, no DNS, **no route**; boot timer 600 s |
| test121 | `.\build.ps1 -Name test121 -Route 121` | the same, DHCP also sends 100.64.0.0/10 via 192.168.78.1 (option 121) |
| final | `.\build.ps1 -Name final -Timer 0` | test profile, no boot timer, no route: the image to leave on the board |
| product | `.\build.ps1 -Profile product` | product profile (D9): no Wi-Fi, USB static 192.168.137.2/24, gateway/DNS .1, entropy from the start of app_main (D29), read-only USB drive with the Windows setup files (D42) |

`-Flash` writes the image to the board right after the build (`tools\board.py app-flash`: app partition only,
after checking the MAC, the 8 MB backup and that the board's partition table equals the build's).
`-Mac` selects the board (default board A).

**Route on again (one command, persistent):** `.\build.ps1 -Name final -Timer 0 -Route 121 -Flash`
Until the next reboot only: `python tools\board.py --mac <MAC> cmd "route 121"`
(the stick re-plugs itself for 1.5 s and the host asks DHCP again; `route none` takes it away the same way).

## Identity

Board A (`d8:3b:da:00:00:a0`) keeps `esp32-tail-dev` and its node key in NVS. Any other board calls itself
`esp32-tail-<last 3 MAC bytes>` and, having no node key, does **not** register until the console command
`register` (the auth key may work only once), unless built with `CONFIG_DONGLE_REGISTER_NEW_NODE=y`.

## Console (TinyUSB CDC "Dongle console"; `tools\board.py --mac M cmd "<line>"`)

`st` counters (FWD per direction and drops by reason, MTU: MSS clamps and "fragmentation needed" sent, NAPT
table, D6 queue, USB, lwIP, DHCP server, heap) · `stack` · `peers` · `sping [count] [size] [interval_ms]` the
stick's own ping · `route none|121|249|both` · `mtu <0|576-1500>` DHCP option 26 until reboot (test images;
Windows 11 ignores it, docs/reports/D3-mtu.md) · `register` · `rebind` make all tailnet connections again now · from B's component: `download`, `reboot`, `timer <s>`, `stats`, `help`. The 1200-baud touch also
enters ROM download mode.

## Status LED

`components/dongle_led`, the user LED of the XIAO ESP32-S3 (`CONFIG_DONGLE_LED_GPIO`, -1 = none). `st` prints the state as `led=`.
Console, until the next reboot: `led 8` brightness in percent while connected, `led 8 50` also of the blinking, `led attention 5` shows a
state for 5 s. `tools\led_try.ps1` does the same with a menu.

| `led=` | LED | Meaning |
| --- | --- | --- |
| `connected` | on | tailnet connected |
| `no-internet` | slow blink | the PC does not share its internet, or has none |
| `connecting`, `start` | fast blink | on the way to the tailnet; just powered, the PC has not taken the network card yet (15 s at most) |
| `attention` | two short blinks, pause | no node key, login wanted, refused, NVS closed, or waiting after repeated crashes |
| `off` | off | the PC sleeps or does not use the card |

## Tools

* `tools\board.py` find the board by MAC; console, log (redacted, D23), download/touch, app-only flash.
* `tools\recovery_test.py` the recovery sequence (download, touch, boot timer, each followed by an app flash).
* `tools\make_drive.py` makes the drive: the two `.cmd` files of `host\windows` and `drive\README.txt` (all names ASCII, see its header) are visible, the
  scripts behind them hidden. The build runs it; `tools\drive_host_test.py` reads the result back with ESP-IDF's FatFs.
* `tools\drive_check.ps1 -Mac M` card, console and drive as Windows sees them, and the drive's content.
* `tools\acl_check.ps1 [-Peer IP] [-BlockedPort n]` does the tailnet policy limit the stick? Run it before and after the
  limit: a peer's own firewall looks the same.
* `tools\crash_test.py` `rebind` and a crash loop; needs an image built with `CONFIG_DONGLE_TEST_FAULTS=y`.
* `tools\hwtest.py` PC-side measurements: adapter, first ping after boot (D6), PC vs stick ping, DF/MTU, load.
* `tools\netstate.ps1` read-only snapshot of routes, DNS servers, adapters, Tailscale state.
* `tools\tunnel_iperf.ps1` TCP throughput through the tunnel and the MSS clamp under real TCP; needs
  `iperf3 -s -1 -B 100.101.102.103` on the peer (user only) and iperf3 on the PC.
* `tools\mtutest.py`, `tools\p3steps.py` phase-3 (D30) measurements and console steps.
* `tools\reliab_host_test.py` host unit test of the product's recovery rules (uplink supervisor, crash waits, key).
* `tools\dns_host_test.py [--mutate]` host unit test of `components/dongle_dns` (the names responder; what it answers:
  `dongle_dns.h`). `test\host\dns_loopback_server.c` puts the same code behind a loopback socket for real clients.
* `tools\net_host_test.py` host unit test of `components/dongle_net` (forwarding decisions, DHCP replies, MSS
  clamp and "fragmentation needed" with checksums checked against a full recomputation).

## Recovery (product profile)

* Repeated crashes: from the 3rd in a row on, the next start waits 10 s, 20 s ... 10 min with the console up
  (`CONFIG_USB_RECOVERY_CRASH_BACKOFF`); the test profile still goes to ROM download mode.
* Uplink: `components/dongle_link` sends a STUN request every 5 s and makes MicroLink reconnect when the answers come
  back after a gap or show another public address. `st` prints an `UPLINK` line.
* Refused registration: asked again after 1, 2, 5, then every 10 min. Expired node key: replaced, then the console
  shows the login page (`CONFIG_DONGLE_REKEY_EXPIRED`).
* To test it: `.\build.ps1 -Profile product -Name rel_fault -Set CONFIG_DONGLE_TEST_FAULTS=y` adds the console command
  `crash [more boots] [early]`.

## Traffic above 1280 bytes (D30, `components/dongle_net/dongle_mtu.c`)

Forwarded TCP SYN / SYN-ACK get MSS <= 1240 in both directions (never raised). A DF packet from the host larger
than the tunnel MTU gets ICMP "fragmentation needed", next-hop MTU 1280, from the stick's USB address, quoting the
packet as the host sent it (before NAPT); 10 per second. Fragmented replies from a peer (UDP/ICMP above 1280)
still do not get through NAPT: known limit, no reassembly. The USB link stays at MTU 1500.
