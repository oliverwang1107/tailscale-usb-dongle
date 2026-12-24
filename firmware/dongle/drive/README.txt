Tailscale USB 隨身棒

第一次在這台電腦使用（Windows 11）
  1. 點兩下「Setup」，Windows 詢問時按「是」。
  2. 等它顯示「設定完成，可以用了」。
  每台電腦只要做一次，之後插上就能用。

要連線
  ssh 帳號@機器名稱，或用機器的 100.x 位址。

不想再用
  插著隨身棒，點兩下「Undo」。

注意
  - 電腦上的 VPN 和官方 Tailscale 要先斷線。
  - 公司或學校的電腦，先確認規定允許。
  - 換一種方式上網之後（例如從 Wi-Fi 換成有線），再點一次「Setup」。
  - 這個磁碟是唯讀的，不能存檔案。
  - 隨身棒遺失時，請馬上到 Tailscale 後台移除這個節點。

專案：https://github.com/oliverwang1107/tailscale-usb-dongle
