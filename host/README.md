# 電腦端設定

每台電腦設定一次，做兩件事：把電腦的網路分享給隨身棒，以及把 `100.64.0.0/10` 交給隨身棒。
**電腦的預設路由和 DNS 不會變**，一般上網不經過隨身棒。不用安裝任何軟體，但需要管理員權限。

## 位址

韌體要用固定 IP，並且和電腦端一致：

| 系統 | 電腦 | 隨身棒（韌體） | 隨身棒的閘道 |
| --- | --- | --- | --- |
| Windows | 192.168.137.1（系統固定） | **192.168.137.2/24** | 192.168.137.1 |
| Linux | 10.42.137.1 | **10.42.137.2/24** | 10.42.137.1 |
| macOS（未測） | 192.168.2.1（預設，以實際為準） | 192.168.2.2/24 | 192.168.2.1 |

Linux 的網段可以改。想讓韌體只用一組位址時，加上
`--host-ip 192.168.137.1 --dongle-ip 192.168.137.2`，就和 Windows 相同。

## Linux

```bash
cd host/linux
sudo bash setup.sh --check     # 只看會做什麼
sudo bash setup.sh             # 設定；自動找不到隨身棒時加 --mac <隨身棒的 MAC>
sudo bash status.sh --ping 100.x.y.z   # 檢查，並 ping 一個 tailnet 節點
sudo bash undo.sh              # 還原
```

有 NetworkManager 時自動用它，否則用 `ip` 指令加 iptables 或 nftables（`--backend nm|ip` 可以指定）。

| | NetworkManager 模式 | ip 模式 |
| --- | --- | --- |
| 位址、路由 | 設定檔 `ts-dongle`，綁 MAC | 直接下 `ip` 指令 |
| NAT | NetworkManager 的共享模式 | 自己的鏈 `TS-DONGLE-NAT`、`TS-DONGLE-FWD`（或 nft 表 `ts_dongle`） |
| 重開機、重新插拔 | NetworkManager 自動套用 | udev 規則加 `ts-dongle.service`（`--no-persist` 可以不裝） |
| 需要 | `dnsmasq` | `iptables` 或 `nft` |

兩種都會打開 `net.ipv4.ip_forward`。原始狀態存在 `/var/lib/ts-dongle/state`，`undo.sh` 依它還原。
iptables 的 nf_tables 版會留下空的 `filter`、`nat` 表，沒有作用。

會遇到的狀況：

- **Docker、ufw**：它們預設丟棄轉送封包。腳本會在最前面加一條只放行隨身棒的規則，不動它們的規則。
  設定之後才裝 Docker 的話，重跑一次 `setup.sh`。
- **firewalld**：NetworkManager 模式不用處理。ip 模式會停下來，列出要自己執行的指令。
- **官方 Tailscale 正在連線**：會衝突，腳本停止並說明原因，不會動 Tailscale。
- **安全**：打開轉送後，同一個區網的人可以借這台電腦進 tailnet，腳本有加規則擋掉。
  因此這台電腦上的容器和虛擬機也不能經過隨身棒。

## Windows 11

插上隨身棒，打開它顯示的小磁碟 `TS-DONGLE`（或這裡的 `host\windows` 資料夾，內容相同）：

- **點兩下「Setup.cmd」（設定）**，Windows 詢問時按「是」。它會設定、檢查，還沒通就自動修復一次，最後告訴你能不能用。
- 要還原就點兩下「Undo.cmd」。

第一次用短名稱（例如 `ssh 機器名稱`）可能要等約 3 秒，之後就很快：Windows 會同時在區網上找這個名字，等到沒有回應才結束。用完整名稱不用等。

每台電腦設定一次。過程存在同一個資料夾的 `dongle.log`，從隨身棒執行時改存在暫存資料夾（視窗最後會顯示位置）。裡面有 tailnet 名稱，不要公開貼出來。

想自己下指令的話，用「以系統管理員身分執行」開啟 PowerShell，並插著隨身棒：

```powershell
cd <專案資料夾>\host\windows
powershell -ExecutionPolicy Bypass -File .\Setup-Dongle.ps1 -Check   # 只看會做什麼，不需要管理員
powershell -ExecutionPolicy Bypass -File .\Setup-Dongle.ps1          # 設定
powershell -ExecutionPolicy Bypass -File .\Test-Dongle.ps1 -Target 100.x.y.z   # 檢查
powershell -ExecutionPolicy Bypass -File .\Undo-Dongle.ps1           # 還原（隨身棒要插著）
```

分享的是目前上網用的那張網卡，有線或 Wi-Fi 都可以；`-SourceAdapter 'Ethernet'` 可以指定。
**換一種方式上網之後（例如從 Wi-Fi 換成有線）要重跑一次 `Setup-Dongle.ps1`。**

會改的東西：

1. 網際網路連線共用（ICS）：對外是上網的網卡，對內是隨身棒。隨身棒的網卡會變成 192.168.137.1。
2. 永久路由 `100.64.0.0/10 → 192.168.137.2`。
3. 重開機後保留共用（KB4055559）：`HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\SharedAccess`
   的 `EnableRebootPersistConnection` 設為 1，`SharedAccess` 服務改成自動啟動。
4. 原始狀態存在 `C:\Program Files\TsDongle\state.json`，`Undo-Dongle.ps1` 依它還原。

ICS 同時只能有一張對內網卡。網路共用**現在或以前**給別張網卡用過時，腳本會停下來說明，不會自己搶：

- 現在有別的共用：加 `-TakeOverIcs` 才會關掉它，`Undo-Dongle.ps1` 會把它開回來。
- 以前的共用留下的殘留：例如沒接線的網卡還留著固定位址 192.168.137.1（登錄檔裡會有紀錄）。加 `-TakeOverIcs` 才會清掉，原本的登錄檔值存進狀態檔，`Undo-Dongle.ps1` 原樣寫回
  （作用中的位址要等那張網卡下次啟用才會出現）。
- 行動熱點、或正在連線的網卡用著 192.168.137.x：一律停止，請自己先關掉。

### 拔掉再插上

| 項目 | 會留著嗎 |
| --- | --- |
| 網卡的身分（GUID） | 會，前提是韌體的 USB 序號和 MAC 固定 |
| 共用的設定、192.168.137.1 | 設定會留著，但可能看起來有開、實際不通 |
| 永久路由 | 會；網卡拿回 192.168.137.1 後才重新生效 |

不通的時候執行 `Setup-Dongle.ps1 -Repair`，它會把共用關掉再打開。
想要自動修復，設定時加 `-InstallRepairTask`（預設不裝），它會建立排程工作「TsDongle Repair」：
開機和隨身棒重新插上時，以 SYSTEM 身分執行一次修復。`Undo-Dongle.ps1` 會一併移除。

## macOS（完全沒有測過）

1. 系統設定 → 一般 → 共享 →「網際網路共享」，來源選上網的介面，分享給隨身棒。
2. 執行 `ifconfig bridge100` 看電腦端的位址。不是 192.168.2.1 的話，下面和韌體的位址都要跟著改。
3. `sudo route -n add -net 100.64.0.0/10 192.168.2.2`（重開機會消失）
4. 檢查：`route -n get 100.64.0.1` 應該走 `bridge100`，`route -n get default` 應該和設定前一樣。
5. 還原：`sudo route -n delete -net 100.64.0.0/10`，並關掉網際網路共享。

## 測試腳本

- `linux/tests/run-netns-tests.sh`：在拋棄式的命名空間裡跑完整流程，不需要 root，碰不到真正的網路。
  NetworkManager 的部分用模擬的 `nmcli`。
- `windows/tests/Easy.Tests.ps1`：點兩下的流程（`Easy-Dongle.ps1` 和兩個 `.cmd`），也不需要管理員權限。
- `windows/tests/Mock.Tests.ps1`：用假的系統函式跑完整流程，不需要管理員權限。

## 主機名稱（`ssh nas`）

隨身棒的韌體會回答 tailnet 裡的主機名稱（`components/dongle_dns`）：只回答自己這個 tailnet 的字尾，其他一律拒絕，
也不會轉送，所以電腦其他的 DNS 和它無關。

**Windows**：`Setup-Dongle.ps1` 會自己向隨身棒問字尾，然後加兩個設定，`Undo-Dongle.ps1` 只移除這兩個：

1. 一條 NRPT 規則：`.<tailnet 名稱>.ts.net` → 192.168.137.2。其他名稱照舊。
2. 隨身棒那張網卡的 DNS 尾碼，讓只打 `nas` 也找得到。拔掉隨身棒就跟著失效。

要知道的事：

- 不想要的話加 `-NoNames`。字尾不是 `<名稱>.ts.net`（自架的 Headscale）時，用 `-TailnetSuffix` 指定。
- 檢查：`Test-Dongle.ps1 -Name nas`。`nslookup` 不看 NRPT，要用 `Resolve-DnsName` 或直接 `ssh`。
- 只要有 NRPT 規則，Chrome、Edge、Firefox 就不會「自動」升級成加密 DNS。自己手動指定加密 DNS 的瀏覽器，
  則查不到 tailnet 的名稱（ssh 不受影響）。
- 隨身棒拔掉時，完整名稱（`nas.<tailnet 名稱>.ts.net`）要等約 10 秒才會失敗；短名稱和其他名稱不受影響。
- 區網裡有同名的機器時，只打短名稱可能連到 tailnet 的那台。要確定就用完整名稱。
- 最多 16 台（韌體的節點上限）。從別的 tailnet 分享來的機器沒有名稱，用 100.x 位址。
- 已經有別的規則管同一個字尾，或群組原則有 NRPT 規則時，腳本只說明，不會改。
- 要改用官方 Tailscale 之前，先執行 `Undo-Dongle.ps1`。它也會為同一個字尾加規則。

**Linux**（沒有測過，腳本不會做；有 systemd-resolved 才能用，拔掉隨身棒就消失）：

```sh
sudo resolvectl dns <網卡> 10.42.137.2
sudo resolvectl domain <網卡> <tailnet 名稱>.ts.net    # 只想用完整名稱的話，前面加 ~
sudo resolvectl default-route <網卡> no
```
