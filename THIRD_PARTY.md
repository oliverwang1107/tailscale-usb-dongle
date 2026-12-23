# 第三方程式

| 位置 | 來源 | 授權 |
| --- | --- | --- |
| `third_party/microlink/` | [MicroLink](https://github.com/CamM2325/microlink) v2.3.0，commit `ebfd26a`，沒有修改（來源見 `UPSTREAM.txt`） | MIT；內含的 wireguard-lwip 是 BSD-3-Clause，X25519 是 MIT。授權檔都在原位 |
| `patches/*.patch` | 我們對 MicroLink 的修改，編譯時才套用 | 和被修改的檔案相同 |
| `firmware/m2_ncm/components/usb_ncm_netif/` | 接法參考 ESP-IDF 的 `examples/network/sta2eth` | 範例是 Unlicense OR CC0-1.0 |

編譯時另外會下載 [ESP-IDF](https://github.com/espressif/esp-idf)（Apache-2.0）、`esp_tinyusb`（Apache-2.0）和 TinyUSB（MIT），這些不在這個專案裡。

其餘檔案採用 [MIT 授權](LICENSE)。
