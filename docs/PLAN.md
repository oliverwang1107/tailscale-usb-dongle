# 設計決策

程式註解裡的 D1、D2… 指的就是這張表。`docs/reports/…` 是內部的測試報告，沒有公開。

標記：〔實測〕在硬體上跑過；〔確認〕讀過原始碼；〔報告〕別人的紀錄；〔推論〕還沒驗證。

## 目標

XIAO ESP32-S3 插上電腦就是一張免驅動的 USB 網卡（CDC-NCM），本身是 Tailscale 節點。
電腦把網路分享給它，並把 `100.64.0.0/10` 指向它。只有往 tailnet 的流量走隨身棒。

## 架構決策

| # | 決策 | 理由 |
| --- | --- | --- |
| D1 | 用原版 MicroLink v2.3.0（commit `ebfd26a`），搭配 **ESP-IDF v5.5.0** | fugo101 分支不強制執行 ACL，DERP 也不驗證憑證；原版在 IDF 6 有未修的 panic〔確認〕 |
| D2 | MicroLink 以固定 commit 放進 `third_party/`，我們的修改存成 `patches/*.patch` | 看得出改了什麼，之後容易跟上游 |
| D3 | NCM 做成正規 `esp_netif`，if_key 取名 `ETH_NCM` | MicroLink 只認 `WIFI_STA*` 和 `ETH*`，這樣取名就不用改它〔確認：microlink.c:989〕 |
| D4 | 用 lwIP NAPT：NCM 介面開、WireGuard 介面關。**不宣告子網路由** | 宣告路由會讓 MicroLink 在 WG 上也開 NAPT，PC→tailnet 方向就不會轉換〔確認〕 |
| D5 | NAPT 的 UDP 逾時由 2 秒改成至少 60 秒 | 預設 2 秒，閒置一下回程封包就進不來〔確認：lwip_napt.h〕 |
| D6 | 轉發封包遇到「對端沒有 session」時，要限速觸發握手 | 現況直接丟包（wireguardif.c:355），症狀是時通時不通〔確認〕 |
| D7 | 沒有 session 時不可把 WG netif 設成 link down | 否則路由退回 NCM 而被丟棄（wireguardif.c:1454、ip4.c:313）〔確認〕 |
| D8 | 不開 Wi-Fi 的版本，硬體熵源（`bootloader_random_enable`）**全程開著** | 每次握手、控制連線和 DISCO 都會取亂數，不只產生長期金鑰時〔確認，工作包 A〕。開著 Wi-Fi 的版本不需要 |
| D9 | 各系統共用一組位址：隨身棒 `192.168.137.2/24`，閘道（主機）`192.168.137.1` | Windows ICS 固定用這段；Linux 腳本加參數就能用同一段，已在隔離環境實測〔實測，工作包 C〕。韌體只需要一組設定 |
| D10 | 系統順序：Linux → Windows 11 → macOS | macOS 查不到可靠資料，只能實機測 |
| D11 | DERP 區域 20（香港） | 本地 TCP 連線中位數 31 ms，東京 42–60 ms、新加坡 80–88 ms〔實測，工作包 A〕 |
| D12 | 程式不寫死 S3：腳位、USB 速度、Wi-Fi 相關都經由 Kconfig | 之後可能換 ESP32-P4 |
| D13 | USB 用 `espressif/esp_tinyusb ^3.0.1` | 報告指出 Windows 更新 KB5124008 會讓舊版 TinyUSB 的 NCM 出現 Code 10〔報告，未實測〕 |
| D14 | NCM 接 lwIP 的寫法參考 IDF 6.1.1 的 `examples/network/sta2eth/main/usb_ncm_iface.c` | `tusb_ncm` 範例只做 Wi-Fi 橋接，沒有接 lwIP〔報告〕 |
| D15 | 送往 USB 的封包要有自己的佇列；TinyUSB task 優先權高於 WireGuard | 範例在緩衝滿時直接丟包；T-Dongle 也踩過優先權的問題〔報告〕 |
| D16 | USB 序號和兩端 MAC 固定，裝置端與主機端 MAC 不同 | 避免 Windows 每次都當成新網卡，使分享和路由設定失效〔推論〕 |
| D17 | USB 組態為 NCM + CDC-ACM | S3 的 5 個 IN 端點剛好用滿〔報告〕，CDC 兼作日誌與退路。正式版再加一個唯讀磁碟，見 D42 |
| D18 | 沿用 MicroLink 內建的加密程式，只把編譯旗標由 `-O2` 改成 `-O3` | 單核加密 27→35 Mbps〔實測〕，4 Mbps 只用掉單核約 13–17%〔推算〕。不值得換實作。見 `docs/reports/E-crypto.md`。**必須搭配 D31**：單獨測很快，整合後卻因為擠滿指令快取變成瓶頸〔實測，工作包 D〕 |
| D19 | 送往 USB 的佇列至少能放 16 個封包 | 換金鑰時有約 31 ms 的連續運算，4 Mbps 下會積約 12 個封包〔推算〕 |
| D20 | 隨身棒的 keepalive 要能從「NAT 卡住」中恢復：連不上時換本地 UDP 埠重試 | 主機若先開轉送才加 NAT，conntrack 會把連線記成不轉換，keepalive 又讓紀錄一直續命〔實測，工作包 C〕。腳本已改順序，韌體也要防 |
| D21 | lwIP 執行緒（tiT）堆疊至少 6144 bytes | 目前 3072 只剩 1056，還沒加轉送和 NAPT〔實測，工作包 A〕 |
| D22 | 加上被動 keepalive（收到資料 10 秒內沒有要送的就回一個 keepalive） | 現在只有固定 25 秒一次，對端每 15 秒就重新握手，25 分鐘多了 23 次〔實測，工作包 A〕 |
| D23 | 擷取的日誌一律經 `firmware/m1_wifi/tools/capture.py` 遮蔽 | MicroLink 的日誌會印出 Wi-Fi 名稱、節點名稱、帳號 ID、公網 IP、nodekey〔實測，工作包 A〕 |
| D24 | NTB 用元件預設的 3×3200，上限 8128 bytes | 2×2048 到 6×6400 差距在 3% 以內，瓶頸是 USB 匯流排；S3 硬體一次最多 127 個封包〔實測，工作包 B〕 |
| D25 | TinyUSB task 優先權 19，高於 lwIP（18）和 MicroLink（7）；**不開** `LWIP_TCPIP_CORE_LOCKING_INPUT` | 否則轉發封包的加密會跑進 TinyUSB task〔工作包 B〕 |
| D26 | 開 core dump to flash | TinyUSB 接管 USB 後看不到 panic 訊息〔工作包 B〕。板子 A 的分割表沒有 coredump 分割區又不能改，所以 A 上不做，留給正式版的分割表 |
| D27 | 整合測試用「Wi-Fi 上行 + USB BENCH 模式」：隨身棒的 DHCP 用 option 121 發 `100.64.0.0/10` 路由給 PC | 不需要管理員權限就能測轉送、NAPT 和握手觸發；只是測試手段，正式版仍是 PC 分享網路（D9）。Windows 免管理員就接受 option 121，回覆裡沒有 121 時會自動移除路由〔實測，工作包 D〕 |
| D28 | 用 `LWIP_HOOK_IP4_CANFORWARD` 限制轉送：只放行 NCM→WG，以及 NAPT 還原後的 WG→NCM | 開了 IP_FORWARD 後任兩個介面之間都會轉送，現在只靠 MicroLink 的封包過濾擋〔確認，工作包 D〕 |
| D29 | 不開 Wi-Fi 的版本在 `app_main` 一開頭就開熵源 | lwIP 初始化時就會取亂數〔工作包 D〕 |
| D30 | 轉送的 TCP SYN 兩個方向都把 MSS 夾到 1240；「需要分段」的 ICMP 要送給 NAPT 之前的來源，下一跳 MTU 填 1280。不用 DHCP option 26 | 原本超過 1280 的封包兩個方向都不通，PC 也收不到通知〔實測〕。修正後 PC 收得到通知，並記住路徑 MTU 1280〔實測〕；MSS clamp 已用真正的 TCP 驗證，協商結果 1240〔實測〕。Windows 不要求 option 26，送了也沒用〔實測，工作包 D〕 |
| D31 | 加解密放進 IRAM、指令快取改 32 KB、mbedTLS 配置改用 PSRAM、lwIP UDP 接收 mailbox 改 16 | 下載 4.50→7.31 Mbps，內部 RAM 最低剩餘由 35 KB 變 43–49 KB〔實測〕。加解密是否真的在 IRAM 目前靠人工用 `nm` 確認，要改成編譯時自動檢查 |
| D32 | USB 傳送佇列維持 24 KB | 減半可讓上傳延遲由 103 降到 70 ms，但下載少 3.6%、重傳變多〔實測〕。吞吐量優先 |
| D33 | Windows 設定和還原都要檢查 ICS 的兩處舊紀錄：WMI `HNet_ConnectionProperties` 和登錄檔 `SharedAccess` 的 `PublicIndex`／`PrivateIndex` | 共用來源的網卡（例如 VPN）先消失、共用才關掉時會留下，之後開共用一律失敗 0x80040201；清掉登錄檔的編號後就成功〔實測，`docs/reports/G-product-ics.md`〕 |
| D34 | 主要用途是 SSH 和遠端管理。優先順序改成：連線不斷、延遲低、好連，再來才是吞吐量。留在 S3，不換 P4 | 4 Mbps 對 SSH 夠用。ProtonVPN 只是偶爾開，共存不優先。D32 是以吞吐量優先決定的，之後要重新比較滿載延遲 |
| D35 | NAPT 的 TCP 閒置逾時由 30 分鐘改成 24 小時 | 預設值下，閒置超過 30 分鐘的連線會被刪掉，之後的封包直接丟棄而且不通知，SSH 會卡死〔確認：ip4_napt.c〕。表滿時仍會淘汰最舊的。閒置 35 分鐘後連線仍然能用〔實測〕 |
| D36 | 正式版韌體不放 auth key。需要重新登入時，在序列埠顯示登入網址，由使用者開網頁核准 | 原本的正式版含有 auth key 明文〔確認〕。已登記的板子只靠 NVS 裡的節點金鑰。細節見 `docs/SECURITY-RELIABILITY.md`。重開機後照樣連上〔實測〕；登入網址那條路還沒測 |
| D37 | 限制大量傳輸同時在路上的資料量，讓多出來的延遲約 30 ms（`CONFIG_DONGLE_TCPWIN`）。取代 D32 原本要做的「重新比較傳送佇列大小」 | 滿載時 ping 中位數：下載 128 → 43 ms，上傳 146 → 42 ms；下載速度少約 11%，上傳少約 3%〔實測〕。延遲主要不在隨身棒的佇列（`txq_peak` 只有一個封包〔實測〕），應該在電腦的 USB 驅動〔推論〕。主控台指令 `lat <ms>` 可即時調整，0 是關閉，重開機恢復預設 |
| D38 | 正式版自己恢復：上行中斷或公開位址改變就重新連線；連續當機改成等 10 秒、20 秒……最多 10 分鐘再試；登入被拒後 1、2、5 分鐘，之後每 10 分鐘再試 | 重新連線約 3 秒，連續當機後 39 秒自己恢復〔實測〕。正式版不再於連續三次當機後停在下載模式。到期後自動換節點金鑰先關閉，它會刪除板子上的金鑰，要先在備用板試 |
| D39 | 隨身棒回答自己 tailnet 的主機名稱，電腦只把這個字尾的查詢送給它（一條 NRPT 規則加上網卡的 DNS 尾碼） | 其他名稱一律拒絕，不影響電腦的 DNS〔實測〕。副作用：瀏覽器不會自動改用加密 DNS；不想要就用 `-NoNames` |
| D40 | NVS 加密先合併、功能關閉。燒 eFuse 之前要使用者同意，而且先在備用板試 | 搬移後舊韌體不能再用，屬於不能回頭的步驟 |
| D41 | 先維持「借電腦的網路」（D9），不做隨身棒自己連 Wi-Fi 的正式版（2026-12-24 決定） | Wi-Fi 版插上就能用，不需要管理員權限（D27 已實測 option 121 的路由），但要把 Wi-Fi 密碼存進隨身棒，而且不支援 5 GHz 和網頁登入式 Wi-Fi。之後要做的話，兩種上網方式並存，韌體不放 auth key |
| D42 | 正式版同時顯示一個唯讀小磁碟，內容是 `host/windows` 的設定檔（包在韌體裡，不改分割表）。序列埠拿掉通知端點，讓出 IN 端點給磁碟。USB 產品編號和網卡的介面編號都不變 | Windows 不讓 USB 裝置自己執行程式，改網路設定也一定要有人按「是」，所以做到「插上、點兩下、按是」為止。Windows 11 接受沒有通知端點的序列埠〔實測〕；Linux 的 `cdc_acm` 可能不接受，序列埠會不見，網卡不受影響〔推論〕。介面編號不變，設定過的電腦才不會把它當成新網卡 |
| D43 | 用板子上唯一的 LED（GPIO 21）顯示狀態：連上時亮著不閃，沒有網路慢閃，剛插上和連線中快閃，需要使用者處理時連閃兩下，電腦睡眠時不亮 | 不用打開主控台就知道是電腦沒分享網路，還是隨身棒的問題。判斷和閃法是純邏輯，可以在電腦上測 |

## 已知限制（不是臭蟲，先記著）

- NAT 表 512 筆；同一個 UDP 來源埠同時連多個對端會掉回包；ICMP 只支援 ping〔確認〕
- WG MTU 1280：不准分片的大封包會收到通知（D30）；允許分片的仍不通，因為對端回覆的分段過不了 NAPT〔實測〕。主要影響大的 UDP 和 ICMP 封包
- `host/linux` 的預設位址是 10.42.137.x，和 D9 不同，韌體目前要靠參數配合，之後要把預設值改成 192.168.137.x
- 不能使用別人宣告的子網路由或 exit node，只能連到各節點本身〔確認〕
- 隨身棒會妨礙 Windows 進入低耗電待機：蓋上螢幕後 Windows 記錄「耗電裝置」（USBHUB3 事件 196）並反覆移除再接回〔實測，2026-12-21 08:30〕。正式版要支援 USB selective suspend，並確認喚醒後隧道能恢復
- 不能和開著的 ProtonVPN 同時使用：它會在本機擋下往隨身棒的封包（WinError 10013）〔實測〕。設定腳本已改成優先選實體網卡當共用來源（只有模擬測試過）
- 金鑰以明文存在 flash，正式版要開 flash encryption〔確認〕
- S3 隧道吞吐量（改善後）：Wi-Fi 上行、資料只過一次 USB 時，下載 7.3 Mbps；上傳 3.3–6.4，隨 Wi-Fi 變動。正式版要過兩次 USB：上傳 4.05、下載 4.07 Mbps〔實測，`docs/reports/G-product-ics.md`〕。瓶頸是 USB full-speed，CPU 還有約七成餘裕，S3 上再改善的空間很小〔實測，`docs/reports/D4-throughput.md`〕
- P4 若要買，選 ESP32-P4X（晶片 v3.1 以上），需 IDF 5.5.3 以上或 6.x〔報告〕；本機的 5.5.0 不支援
