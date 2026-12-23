#!/usr/bin/env bash
# 只讀不改：檢查隨身棒的主機端設定。全部正常時結束碼是 0，有問題是 1。
set -uo pipefail
HERE="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
# shellcheck source=lib.sh
. "$HERE/lib.sh"

PING_TARGET=""
while [ $# -gt 0 ]; do
  case "$1" in
    --ping) PING_TARGET="${2:-}"; shift 2 || die 2 "--ping 後面要接 tailnet 節點的 100.x 位址" ;;
    --help|-h) say "用法：sudo bash status.sh [--ping 100.x.y.z]"; exit 0 ;;
    *) die 2 "不認得的參數：$1" ;;
  esac
done

BAD=0
bad() { printf '  [異常] %s\n' "$*"; BAD=1; }

[ "$(id -u)" = 0 ] || warn "不是 root，讀不到狀態檔和防火牆，建議用 sudo 執行"
if ! state_load; then
  say "還沒有設定過（找不到 $STATE_FILE）。"
  say "目前的 USB 網卡（介面 MAC VID:PID 驅動）："
  list_usb_candidates | sed 's/^/  /'
  exit 1
fi
MAC="${ST[MAC]}" HOST_IP="${ST[HOST_IP]}" DONGLE_IP="${ST[DONGLE_IP]}" BACKEND="${ST[BACKEND]}"
say "模式 $BACKEND，隨身棒 $MAC，$HOST_IP → $DONGLE_IP"

if ! IFC="$(iface_by_mac "$MAC")"; then bad "找不到隨身棒，沒有插上或還沒開好機"; exit 1; fi
ok "網卡 $IFC"
if ip -4 -o addr show dev "$IFC" | grep -qF " $HOST_IP/$PREFIX "; then ok "主機位址 $HOST_IP/$PREFIX"
else bad "$IFC 上沒有 $HOST_IP/$PREFIX，請重新執行 setup.sh"; fi

for p in 100.64.0.1 100.127.255.254; do
  if [ "$(route_dev "$p")" = "$IFC" ]; then ok "$p 走隨身棒"
  else bad "$p 沒有走隨身棒：$(ip -4 route get "$p" 2>&1 | head -n1)"; fi
done
D="$(route_dev 1.1.1.1)"
if [ -z "$D" ]; then bad "這台電腦沒有對外網路"
elif [ "$D" = "$IFC" ]; then bad "一般上網的流量走到隨身棒了"
else ok "一般上網走 $D，不經過隨身棒"; fi

if [ "$(cat "$PROC4/ip_forward")" = 1 ]; then ok "ip_forward 已開啟"; else bad "ip_forward 是 0，隨身棒連不出去"; fi

if [ "$(id -u)" = 0 ]; then
  if [ "$BACKEND" = ip ]; then
    if [ "${ST[FW]}" = iptables ]; then
      if ipt -C FORWARD -j "$CHAIN_FWD" 2>/dev/null && ipt -t nat -C POSTROUTING -j "$CHAIN_NAT" 2>/dev/null; then
        ok "轉送和 NAT 規則都在"
      else bad "iptables 規則不見了（可能被其他防火牆工具清掉），請重新執行 setup.sh"; fi
    elif nft list table ip "$NFT_TABLE" >/dev/null 2>&1; then ok "nft 規則在"
    else bad "nft 規則不見了，請重新執行 setup.sh"; fi
  elif have iptables && [ "$(forward_policy)" = DROP ] \
       && ! ipt -S FORWARD | grep -qE -- "-j (nm-sh-fw-|$CHAIN_FWD)"; then
    bad "FORWARD 預設是 DROP（Docker 或 ufw 在設定之後才裝？），請重新執行 setup.sh"
  fi
fi
if stale_flows "$DONGLE_IP" "$HOST_IP"; then
  bad "隨身棒有連線卡在沒做 NAT 的狀態，連不到外面。拔掉隨身棒，等 3 分鐘再插回去（或執行 conntrack -D -s $DONGLE_IP）"
fi
if tailscale_state; then bad "官方 Tailscale 正在運作，會和隨身棒衝突"; explain_tailscale; fi

if have ping; then
  if ping -c 2 -W 2 "$DONGLE_IP" >/dev/null 2>&1; then ok "ping 得到隨身棒"
  else bad "ping 不到隨身棒 $DONGLE_IP（韌體還沒好，或固定 IP 不符）"; fi
  if [ -n "$PING_TARGET" ]; then
    if ping -c 3 -W 3 "$PING_TARGET" >/dev/null 2>&1; then ok "ping 得到 tailnet 節點 $PING_TARGET"
    else bad "ping 不到 $PING_TARGET（先看隨身棒的日誌：是否已登入、ACL 是否允許）"; fi
  fi
fi
if [ "$BAD" = 0 ]; then say "全部正常。"; else say "有異常，見上面。"; fi
exit "$BAD"
