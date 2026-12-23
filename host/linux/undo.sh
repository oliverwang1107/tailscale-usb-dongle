#!/usr/bin/env bash
# 還原 setup.sh 做過的事。依照設定前記下的狀態還原，只動自己加的東西。
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
# shellcheck source=lib.sh
. "$HERE/lib.sh"

while [ $# -gt 0 ]; do
  case "$1" in
    --check) CHECK=1; shift ;;
    --help|-h) say "用法：sudo bash undo.sh [--check]"; exit 0 ;;
    *) die 2 "不認得的參數：$1" ;;
  esac
done
if [ "$(id -u)" != 0 ]; then die 1 "需要 root：請用 sudo 執行（狀態檔只有 root 能讀）"; fi
if ! state_load; then say "沒有找到設定紀錄（$STATE_FILE），沒有東西要還原。"; exit 0; fi
[ "$CHECK" = 1 ] && say "== 檢查模式：只列出會做的事 =="

MAC="${ST[MAC]}" HOST_IP="${ST[HOST_IP]}" BACKEND="${ST[BACKEND]}"
IFC="$(iface_by_mac "$MAC" || true)"
DEF_BEFORE="$(ip -4 route show default)"
FAILED=0
step() { "$@" || { warn "這一步失敗：$*"; FAILED=1; }; }

# 先拿掉自動套用，避免還原到一半又被加回來
if [ "${ST[PERSIST]:-0}" = 1 ]; then
  say "移除開機與插拔時的自動套用"
  step run rm -f "$UNIT_FILE" "$UDEV_FILE"
  # 這個目錄可能就是正在執行的腳本所在處；bash 已經讀入函式，刪掉檔案不影響
  step run rm -f "$LIB_DIR/lib.sh" "$LIB_DIR/setup.sh" "$LIB_DIR/undo.sh" "$LIB_DIR/status.sh"
  [ -d "$LIB_DIR" ] && step run rmdir "$LIB_DIR"
  if [ -z "$TSD_ROOT" ] && [ "$CHECK" = 0 ]; then
    step systemctl daemon-reload; step udevadm control --reload
  fi
fi

if [ "$BACKEND" = nm ]; then
  say "移除 NetworkManager 設定檔"
  if [ -n "${ST[NM_UUID]:-}" ] && nmcli -g connection.uuid connection show "${ST[NM_UUID]}" >/dev/null 2>&1; then
    # 先停用（dispatcher 會收到 down）再刪除；刪除時 NetworkManager 會收掉位址、路由和共享規則
    if [ "$CHECK" = 1 ]; then run nmcli connection down uuid "${ST[NM_UUID]}"
    else nmcli connection down uuid "${ST[NM_UUID]}" >/dev/null 2>&1 || true; fi
    step run nmcli connection delete uuid "${ST[NM_UUID]}"
  fi
  if [ -n "${ST[DISPATCHER]:-}" ]; then
    step run rm -f "$DISPATCHER_FILE"
    step fw_remove_iptables
  fi
  if [ -n "${ST[BEFORE_NM_UUID]:-}" ] && [ -n "$IFC" ] \
     && nmcli -g connection.uuid connection show "${ST[BEFORE_NM_UUID]}" >/dev/null 2>&1; then
    run nmcli connection up uuid "${ST[BEFORE_NM_UUID]}" ifname "$IFC" \
      || warn "原本的設定檔沒有立刻啟用成功（例如隨身棒不發 DHCP），設定檔本身沒有被改過"
  fi
else
  if [ -n "$IFC" ]; then
    say "移除 $IFC 的路由和位址"
    if [ "${ST[BEFORE_ROUTE]}" = 0 ] && ip -4 route show exact "$TAILNET" | grep -q " dev $IFC\b"; then
      step run ip route del "$TAILNET" dev "$IFC"
    fi
    if [ "${ST[BEFORE_ADDR]}" = 0 ] && ip -4 -o addr show dev "$IFC" | grep -qF " $HOST_IP/$PREFIX "; then
      step run ip addr del "$HOST_IP/$PREFIX" dev "$IFC"
    fi
    if [ "${ST[BEFORE_LINK_UP]}" = 0 ]; then step run ip link set dev "$IFC" down; fi
  else
    info "隨身棒沒有插著，它的位址和路由已經跟著消失"
  fi
fi

# NetworkManager 共享模式也會打開 ip_forward，而且停用後不一定會關
if [ "${ST[BEFORE_IP_FORWARD]}" = 0 ] && [ "$(cat "$PROC4/ip_forward")" = 1 ]; then
  if [ "${ST[BEFORE_DOCKER]}" = 0 ] && have iptables && docker_active; then
    warn "設定之後這台裝了或啟動了 Docker，它需要 ip_forward，所以保留為 1"
  elif [ "$CHECK" = 1 ]; then
    say "  [會執行] 把 net.ipv4.ip_forward 和各網卡的 forwarding 還原成設定前的值"
  else
    say "還原 ip_forward"
    step forwarding_restore "${ST[BEFORE_FORWARDING]}" "${ST[BEFORE_ACCEPT_REDIRECTS]}"
  fi
fi

# 防火牆最後才拆：先拆 NAT 的話，轉送還開著的空窗會留下「沒做 NAT」的連線紀錄，下次設定會連不上
if [ "$BACKEND" = ip ]; then
  say "移除防火牆規則"
  step fw_remove_iptables
  step fw_remove_nft
fi

if [ "$CHECK" = 1 ]; then say "檢查完成，沒有改任何東西。"; exit 0; fi
if [ "$(ip -4 route show default)" != "$DEF_BEFORE" ]; then warn "還原前後的預設路由不同，請用 ip route 確認"; FAILED=1; fi
if [ "$FAILED" = 1 ]; then die 1 "有步驟沒完成。紀錄保留在 $STATE_FILE，排除後可以再執行一次"; fi
rm -f "$STATE_FILE"; rmdir "$STATE_DIR" 2>/dev/null || true
say "已還原到設定前的狀態。"
