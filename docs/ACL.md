# 限制隨身棒的權限

節點金鑰以明文存在隨身棒裡。撿到它的人插上自己的電腦，就能進你的 tailnet，直到你移除這個節點。
所以先限制它能連到哪裡。這裡的例子是**你自己的所有機器，只有 SSH**。

2026-12-24 在一個原本使用預設規則的 tailnet 上實測：SSH 可以登入，其他連接埠被擋住，重新啟動隨身棒後仍然有效。

## 開始之前

- 下面的規則會**取代整份政策**，只適合還在用預設規則的 tailnet。已經有 `tagOwners`、`groups`、`hosts`，
  或把機器分享給別人的話，要自己合併。先把原本的內容存一份。
- **開了 Tailscale SSH 的機器會連不到。** 有標籤的裝置只能用 Tailscale SSH 連到同樣有標籤的機器。
  要讓隨身棒連那台，就關掉它的 Tailscale SSH，改用一般的 sshd。
- 標籤貼上後，後台不能拿掉最後一個，只能換成別的，或讓裝置重新登入。

## 1. 存規則

後台的 [Access controls](https://console.tailscale.com/admin/acls) → JSON editor。
把 `100.101.102.103` 換成你的一台機器，隨身棒要連得到它的 SSH：

```jsonc
{
	"tagOwners": {
		"tag:usb-stick": ["autogroup:admin"],
	},

	"acls": [
		// 你自己的裝置：和預設一樣，全部可以連
		{"action": "accept", "src": ["autogroup:member"], "dst": ["*:*"]},

		// 隨身棒：你自己的所有機器，只有 SSH。加服務就在 22 後面加，例如 "autogroup:member:22,443"
		{"action": "accept", "src": ["tag:usb-stick"], "proto": "tcp", "dst": ["autogroup:member:22"]},
	],

	// Tailscale 的預設值
	"ssh": [
		{
			"action": "check",
			"src":    ["autogroup:member"],
			"dst":    ["autogroup:self"],
			"users":  ["autogroup:nonroot", "root"],
		},
	],

	// 存檔時自動檢查，不符合就不能存
	"tests": [
		{
			"src":    "tag:usb-stick",
			"proto":  "tcp",
			"accept": ["100.101.102.103:22"],
			"deny":   ["100.101.102.103:5201"],
		},
	],
}
```

- 規則只會相加，沒有「拒絕」。所以一定要把預設的「全部放行」（`"src": ["*"]`）改成 `autogroup:member`，標籤的限制才有作用。
- 不要寫成 `"*:22"`。實測它會放行**任何位址**的 22 埠，包括別台機器分享出來的區網（subnet router）和 exit node。
- `autogroup:member` 不包含有標籤的機器。要連那些機器，另外加上它們的標籤，例如 `"tag:server:22"`。

## 2. 貼標籤

後台的 [Machines](https://console.tailscale.com/admin/machines) → **隨身棒那一台** → 選單 → Edit tags → 加上 `tag:usb-stick` → Save。

**先核對名稱和 100.x 位址。** 電腦自己的官方 Tailscale 也在清單裡，很容易貼錯；貼錯的那台會變成只能用 SSH。
沒有貼到隨身棒上，限制就不會生效，所以一定要做第 3 步的檢查。

## 3. 檢查

插著隨身棒，在電腦上執行。`-BlockedPort` 選一個那台機器上有開、但不該讓隨身棒連到的連接埠：

```powershell
powershell -ExecutionPolicy Bypass -File firmware\dongle\tools\acl_check.ps1 -Peer 100.101.102.103 -BlockedPort 5201
```

貼標籤**之前**先執行一次，應該會看到 `WRONG port ... connected`；之後再執行，應該是 `all ok`。
只看之後的結果不夠：那台的防火牆本來就擋住的話，看起來也一樣。

ping 仍然會通，這是正常的：Tailscale 允許連線的兩台機器之間，也會允許 ping。

## 標籤貼錯了

在貼錯的那台電腦上，用自己的帳號重新登入，標籤就會消失。在 Windows 上實測，Tailscale 位址不變：

```powershell
tailscale up --force-reauth --advertise-tags=
```

原本有改過的設定要一起寫上，例如 `--accept-dns=false`；漏掉的話，它會停下來並列出完整的指令。
只用 `tailscale login --advertise-tags=` 沒有用：它直接沿用舊的登入資料，標籤還在。

如果這台電腦正在用隨身棒，登入後再執行 `tailscale down`，官方 Tailscale 和隨身棒不能同時連線。
