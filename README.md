# Tailscale USB 隨身棒（ESP32-S3）

把一塊 ESP32-S3 開發板做成 USB 隨身棒。插上電腦後，這台電腦就能連到你的 tailnet，**電腦上不用安裝 Tailscale 或任何驅動程式**。

> **English:** Firmware that turns an ESP32-S3 board into a USB network stick which is a Tailscale node. The PC sees a
> driverless network card (CDC-NCM), shares its internet with the stick, and routes only `100.64.0.0/10` through it.
> One-time setup with admin rights per PC. About 3.5 Mbps, meant for SSH and remote administration. Experimental.
> Docs are in Traditional Chinese, code comments in English.

這是個人的實驗專案，和 Tailscale Inc. 沒有關係，也沒有經過安全審查。

## 運作方式

```mermaid
flowchart LR
    app[電腦上的程式] -->|其他流量| net[電腦原本的網路]
    app -->|只有 100.64.0.0/10| usb[USB 網卡]
    usb --> stick[隨身棒<br>NAPT + WireGuard]
    stick -->|加密後的封包<br>經電腦分享的網路| net
    net --> tailnet[tailnet 上的機器]
```

- 隨身棒自己是一個 tailnet 節點，使用 [MicroLink](https://github.com/CamM2325/microlink)。
- 電腦要把網路分享給隨身棒，並加一條路由。Windows 和 Linux 有設定與還原腳本，每台電腦用管理員權限設定一次。
- 電腦的預設路由和 DNS 不會變，一般上網不經過隨身棒。

## 目前狀態

在 XIAO ESP32-S3（8 MB flash、8 MB PSRAM）和 Windows 11 上實測，2026-12-23 和 12-24：

| 項目 | 結果 |
| --- | --- |
| 下載／上傳 | 約 3.4／3.7 Mbps，瓶頸是 USB full-speed（資料要過兩次） |
| 沒有傳輸時 ping 對端 | 約 9 ms |
| 傳大檔時 ping 對端 | 約 42 ms（沒有延遲限制時是 128–146 ms） |
| 閒置 35 分鐘的 TCP 連線 | 還能用 |
| 拔掉再插回同一個孔 | 自己恢復 |
| 連續當機 | 自己重試並恢復，間隔逐次拉長 |
| 從隨身棒的磁碟點兩下設定 | 成功 |
| 重新啟動隨身棒 | 約 10 秒後恢復連線 |
| tailnet 的主機名稱 | Windows 上完整名稱和短名稱都查得到，也能用短名稱 SSH 登入 |
| 用標籤限制隨身棒只能 SSH | 有效，其他連接埠被擋住 |

連續傳輸 30 分鐘（加入磁碟之前的版本）：151 次傳輸沒有失敗，上傳平均 3.68、下載 3.42 Mbps；ping 對端 1830/1830，平均 37 ms，最大 129 ms；沒有重開機或斷線。

**還沒測：** 睡眠喚醒、電腦重開機後的連線、換 Wi-Fi、Linux 實機（腳本只在隔離環境測過）、macOS、用登入網址登記新板子。

## 限制

- 只能連到各節點本身，不能用別人宣告的子網路由或 exit node。最多 16 個節點。
- 大於 1280 bytes 又允許分片的 UDP 和 ping 不通；TCP 正常。
- 不能和電腦上開著的 VPN（實測 ProtonVPN）同時用，也不能和連線中的官方 Tailscale 同時用。
- 節點金鑰以**明文**存在 flash。拿到隨身棒的人可以讀出來。遺失時請立刻到 Tailscale 後台移除這個節點，
  並先[用標籤和 ACL 限制它能連到哪裡](docs/ACL.md)。加密 NVS 的程式在 `components/dongle_nvs`，預設關閉，還沒在硬體上測過。
- 能連到隨身棒序列埠的程式可以用 `download` 指令換掉韌體。
- 公司或學校的電腦，使用前先確認規定。

## 編譯

目前的編譯腳本是 Windows PowerShell，需要 **ESP-IDF v5.5.0**，工具裝在 `C:\Espressif`，另外要有系統的 Python 和 `esptool` v5。
ESP-IDF 不在 `%USERPROFILE%\esp\v5.5\esp-idf` 時，先設定 `$env:DONGLE_IDF55`。

```powershell
copy secrets\tailnet.env.example secrets\tailnet.env
cd firmware\dongle
.\build.ps1 -Profile product
```

`tailnet.env` 不會進版控。正式版（product）的韌體裡沒有 Wi-Fi 密碼和 auth key，用範例檔原本的內容就能編譯。
測試版（`.\build.ps1`）會自己連 Wi-Fi 並用 auth key 登記，才需要填真的值。

## 燒錄新的板子

1. 先備份原本的韌體。按住 BOOT 再插上，然後：
   `python -m esptool --chip esp32s3 -p COMx read-flash 0 0x800000 original.bin`
2. 第一次先清空，再寫入整套（bootloader、分割表、程式）。**板子原本的內容會全部消失。** 在 `build\product` 裡執行：
   `python -m esptool --chip esp32s3 -p COMx erase-flash`
   `python -m esptool --chip esp32s3 -p COMx write-flash "@flash_args"`
3. 重新插拔，執行下一節的電腦設定，讓隨身棒能上網。
4. 用序列埠程式打開隨身棒的主控台，輸入 `register`。隨身棒會顯示登入網址，打開它並核准。
   （這一步還沒在硬體上驗證；我們的板子是用測試版加 auth key 登記的。）
5. 輸入 `st` 看狀態，出現 `state=CONNECTED` 就完成了。

主控台指令、更新韌體和測試工具見 [firmware/dongle/README.md](firmware/dongle/README.md)。

## 設定電腦

Windows 11：插上隨身棒，打開它顯示的小磁碟 `TS-DONGLE`（唯讀，裡面就是 `host\windows` 的檔案，不用另外下載）：

- **點兩下「Setup.cmd」（設定）**，Windows 詢問時按「是」。它會設定、檢查，還沒通就自動修復一次，最後告訴你能不能用。
- 要還原就點兩下「Undo.cmd」。

每台電腦設定一次。過程存在暫存資料夾的 `dongle.log`（視窗最後會顯示位置），裡面有 tailnet 名稱，不要公開貼出來。

想自己下指令的話，用管理員 PowerShell：

```powershell
cd host\windows
powershell -ExecutionPolicy Bypass -File .\Setup-Dongle.ps1 -Check   # 只看會做什麼
powershell -ExecutionPolicy Bypass -File .\Setup-Dongle.ps1          # 設定
powershell -ExecutionPolicy Bypass -File .\Undo-Dongle.ps1           # 還原
```

它會改到的每一項，以及 Linux 的做法，見 [host/README.md](host/README.md)。

## 燈號

| 燈 | 意思 |
| --- | --- |
| 亮著不閃 | 已連上 tailnet |
| 慢閃（一秒亮、一秒暗） | 電腦沒有把網路分享給它，或電腦沒有網路 |
| 快閃 | 剛插上，或正在連線 |
| 連閃兩下，停一下 | 需要處理：還沒登記、要重新登入、被拒絕，或一直當機。主控台會說明 |
| 不亮 | 電腦在睡眠，或沒有在用這張網卡 |

用的是 XIAO ESP32-S3 的使用者 LED（GPIO 21）。其他板子改 `CONFIG_DONGLE_LED_GPIO`，沒有 LED 就設成 -1。亮度可以用 `firmware\dongle\tools\led_try.ps1` 邊看邊調。

## 限制權限

開始日常使用之前，先限制隨身棒能連到哪裡：遺失時，撿到的人就只能嘗試 SSH。規則範例和檢查方法見 [docs/ACL.md](docs/ACL.md)。

## 資料夾

| 路徑 | 內容 |
| --- | --- |
| `firmware/dongle` | 正式的韌體 |
| `firmware/m2_ncm` | USB 網卡元件和它的測試程式 |
| `firmware/m1_wifi` | 最早的 Wi-Fi 測試程式，日誌遮蔽工具也在這裡 |
| `host` | 電腦端的設定、檢查、還原腳本 |
| `patches` | 對 MicroLink 的修改，編譯時套用到副本 |
| `bench` | 量速度和延遲的工具 |
| `docs/ACL.md` | 用標籤和 ACL 限制隨身棒的權限 |
| `docs/PLAN.md` | 設計決策和理由（程式註解裡的 D1、D2… 指的就是這份） |

## 授權

[MIT](LICENSE)。第三方程式見 [THIRD_PARTY.md](THIRD_PARTY.md)。
