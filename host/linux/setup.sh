#!/usr/bin/env bash
# 把這台 Linux 的網路分享給隨身棒，並且只把 100.64.0.0/10 交給它。
# 預設路由和 DNS 不會變。還原用 undo.sh，檢查用 status.sh。
set -euo pipefail
HERE="$(cd "$(dirname "$(readlink -f "${BASH_SOURCE[0]}")")" && pwd)"
# shellcheck source=lib.sh
. "$HERE/lib.sh"

usage() {
  cat <<EOF
用法：sudo bash setup.sh [選項]

  --mac MAC          隨身棒在主機這一側的 MAC（建議指定；省略時只接受唯一一張
                     Espressif USB 網卡，VID $ESPRESSIF_VID）
  --host-ip IP       主機在 USB 網段的位址，預設 $DEF_HOST_IP（/$PREFIX）
  --dongle-ip IP     隨身棒的固定位址，預設 $DEF_DONGLE_IP
  --backend auto|nm|ip
                     nm = NetworkManager 共享模式；ip = ip 指令加 iptables/nftables
                     auto（預設）= NetworkManager 在執行而且有管理這張網卡就用 nm
  --no-persist       （只影響 ip 模式）不安裝開機、重新插拔時自動套用的 udev / systemd 設定
  --check            只檢查並列出會做的事，不改任何東西，不需要 root
  --help

結束碼：0 成功、1 失敗（已自動還原）、2 參數錯誤、3 官方 Tailscale 衝突、
        4 其他衝突、5 找不到隨身棒、6 缺少工具
EOF
}

MAC="" HOST_IP="$DEF_HOST_IP" DONGLE_IP="$DEF_DONGLE_IP" BACKEND=auto PERSIST=1 HOOK=0
need_arg() { [ $# -ge 2 ] && [ -n "$2" ] || die 2 "$1 後面要接值"; }
while [ $# -gt 0 ]; do
  case "$1" in
    --mac) need_arg "$@"; MAC="$(norm_mac "$2")"; shift 2 ;;
    --host-ip) need_arg "$@"; HOST_IP="$2"; shift 2 ;;
    --dongle-ip) need_arg "$@"; DONGLE_IP="$2"; shift 2 ;;
    --backend) need_arg "$@"; BACKEND="$2"; shift 2 ;;
    --no-persist) PERSIST=0; shift ;;
    --check) CHECK=1; shift ;;
    --hook) HOOK=1; shift ;;   # 內部用：由 systemd 在插入隨身棒時呼叫
    --help|-h) usage; exit 0 ;;
    *) usage >&2; die 2 "不認得的參數：$1" ;;
  esac
done
case "$BACKEND" in auto|nm|ip) ;; *) die 2 "--backend 只能是 auto、nm 或 ip" ;; esac
[ -z "$MAC" ] || valid_mac "$MAC" || die 2 "MAC 格式不對：$MAC"
valid_ip "$HOST_IP" || die 2 "IP 格式不對：$HOST_IP"
valid_ip "$DONGLE_IP" || die 2 "IP 格式不對：$DONGLE_IP"
HOST_NET="$(net_of "$HOST_IP" "$PREFIX")"
in_net "$DONGLE_IP" "$HOST_NET" || die 2 "隨身棒的位址 $DONGLE_IP 不在 $HOST_NET 裡"
[ "$HOST_IP" != "$DONGLE_IP" ] || die 2 "主機和隨身棒不能用同一個位址"
in_net "$HOST_IP" "$TAILNET" && die 2 "USB 網段不可以落在 $TAILNET 裡"

have ip || die 6 "找不到 ip 指令（套件 iproute2）"
if [ "$CHECK" = 0 ] && [ "$(id -u)" != 0 ]; then die 1 "需要 root：請用 sudo 執行，或加 --check 只看不改"; fi
[ "$CHECK" = 1 ] && say "== 檢查模式：以下只列出會做的事，不會改任何東西 =="

# ---------- 1. 找隨身棒 ----------
say "1. 尋找隨身棒"
if [ -z "$MAC" ]; then
  if state_load; then
    MAC="${ST[MAC]}"; info "沿用上次設定的 MAC：$MAC"
  else
    CANDS="$(list_usb_candidates)"
    ESP="$(printf '%s\n' "$CANDS" | grep " $ESPRESSIF_VID:" || true)"
    if [ -n "$ESP" ] && [ "$(printf '%s\n' "$ESP" | wc -l)" = 1 ]; then
      MAC="$(printf '%s' "$ESP" | cut -d' ' -f2)"
    else
      say "   目前的 USB 網卡（介面 MAC VID:PID 驅動）："
      printf '%s\n' "${CANDS:-（沒有）}" | sed 's/^/     /'
      die 5 "無法確定哪一張是隨身棒，請用 --mac 指定"
    fi
  fi
fi
IFC="$(iface_by_mac "$MAC")" || die 5 "找不到 MAC 為 $MAC 的網卡。隨身棒插好了嗎？（lsusb、ip link 可以查）"
ok "隨身棒是 $IFC（$MAC）"

# ---------- 2. 已經設定過了嗎 ----------
ALREADY=0
if state_load; then
  if [ "${ST[MAC]}" = "$MAC" ] && [ "${ST[HOST_IP]}" = "$HOST_IP" ] && [ "${ST[DONGLE_IP]}" = "$DONGLE_IP" ]; then
    if [ "$BACKEND" != auto ] && [ "$BACKEND" != "${ST[BACKEND]}" ]; then
      die 4 "已經用 ${ST[BACKEND]} 模式設定過。要換模式請先執行 undo.sh"
    fi
    ALREADY=1; BACKEND="${ST[BACKEND]}"
    info "之前設定過，這次只補上缺少的部分，原始狀態的紀錄不會被覆蓋"
  else
    die 4 "已經用不同的參數設定過（${ST[MAC]}，${ST[HOST_IP]} → ${ST[DONGLE_IP]}）。請先執行 undo.sh"
  fi
fi

# ---------- 3. 衝突檢查 ----------
say "2. 檢查衝突"
TS_RC=0; tailscale_state || TS_RC=$?
case "$TS_RC" in
  0) explain_tailscale
     if [ "$CHECK" = 1 ]; then warn "實際執行時會在這裡停止（結束碼 3）"; else die 3 "官方 Tailscale 正在運作，沒有做任何變更"; fi ;;
  2) warn "這台有裝官方 Tailscale 但目前沒有連線。之後一旦執行 tailscale up，隨身棒就會失效" ;;
  *) ok "沒有官方 Tailscale" ;;
esac

UPLINK="$(ip -4 route show default | sed -n 's/.* dev \([^ ]*\).*/\1/p' | head -n1)"
if [ -z "$UPLINK" ]; then
  warn "這台電腦目前沒有 IPv4 預設路由，設定會完成，但隨身棒暫時連不出去"
elif [ "$UPLINK" = "$IFC" ]; then
  die 4 "預設路由走的就是隨身棒（$IFC）。韌體不該發預設閘道，請先排除再設定"
else
  ok "對外網路是 $UPLINK"
fi

while read -r _ dev _ addr _; do
  if [ "$dev" != "$IFC" ] && in_net "${addr%/*}" "$HOST_NET"; then
    die 4 "$dev 已經在用 $addr，和 USB 網段 $HOST_NET 重疊。請用 --host-ip / --dongle-ip 換一個網段（韌體要跟著改）"
  fi
  if [ "$dev" != "$IFC" ] && in_net "${addr%/*}" "$TAILNET"; then
    warn "$dev 的位址 $addr 落在 $TAILNET（電信商 CGNAT 或其他 VPN）。那個網段會照舊，其餘的 100.64.0.0/10 會改走隨身棒"
  fi
done < <(ip -4 -o addr show)
EXIST_ROUTE="$(ip -4 route show exact "$TAILNET" | head -n1)"
if [ -n "$EXIST_ROUTE" ] && ! printf '%s' "$EXIST_ROUTE" | grep -q " dev $IFC\b"; then
  die 4 "已經有別的 $TAILNET 路由：$EXIST_ROUTE"
fi

# ---------- 4. 決定模式 ----------
NM=0; NM_STATE=""
if nm_running; then
  NM=1; NM_STATE="$(nmcli -g GENERAL.STATE device show "$IFC" 2>/dev/null || true)"
fi
nm_manages() { [ "$NM" = 1 ] && case "$NM_STATE" in 10\ *|"") false ;; *) true ;; esac; }
if [ "$BACKEND" = auto ]; then
  if nm_manages; then BACKEND=nm; else BACKEND=ip; fi
fi
if [ "$BACKEND" = nm ] && [ "$NM" = 0 ]; then die 6 "NetworkManager 沒有在執行，請改用 --backend ip"; fi
if [ "$BACKEND" = nm ] && ! nm_manages; then
  die 4 "NetworkManager 把 $IFC 設為不管理（unmanaged）。請用 --backend ip，或先改 NetworkManager 的設定"
fi
if [ "$BACKEND" = ip ] && nm_manages; then
  die 4 "NetworkManager 正在管理 $IFC，會清掉手動設定的位址。請用 --backend nm，或先執行：nmcli device set $IFC managed no"
fi
FW="$(pick_fw)"
ok "使用 $BACKEND 模式，防火牆工具：$FW"

if [ "$BACKEND" = ip ]; then
  [ "$FW" != none ] || die 6 "找不到 iptables 或 nft，請先安裝其中一個（套件 iptables 或 nftables）"
  if firewalld_active; then
    cat >&2 <<EOF

  firewalld 正在執行，它會擋下別人加的轉送規則。請先自己執行下面的指令再重跑：
    firewall-cmd --permanent --new-zone=tsdongle
    firewall-cmd --permanent --zone=tsdongle --change-interface=$IFC
    firewall-cmd --permanent --new-policy=tsdongle-out
    firewall-cmd --permanent --policy=tsdongle-out --add-ingress-zone=tsdongle
    firewall-cmd --permanent --policy=tsdongle-out --add-egress-zone=ANY
    firewall-cmd --permanent --policy=tsdongle-out --set-target=ACCEPT
    firewall-cmd --reload
  （還沒實測。一般有 firewalld 的系統也有 NetworkManager，用 --backend nm 會比較單純。）
EOF
    [ "$(firewall-cmd --get-zone-of-interface="$IFC" 2>/dev/null || true)" = tsdongle ] \
      || { [ "$CHECK" = 1 ] || die 4 "firewalld 還沒放行 $IFC，沒有做任何變更"; }
  fi
fi
if [ "$BACKEND" = nm ] && ! have dnsmasq; then
  die 6 "NetworkManager 的共享模式需要 dnsmasq（Debian/Ubuntu 套件 dnsmasq-base，Fedora/Arch 套件 dnsmasq）"
fi

# FORWARD 預設丟棄：Docker 和 ufw 都會這樣設
FWD_POLICY=""; [ "$FW" = iptables ] && FWD_POLICY="$(forward_policy)"
if [ "$FWD_POLICY" = DROP ]; then
  WHO="其他防火牆"; docker_active && WHO="Docker"; ufw_active && WHO="ufw"
  info "FORWARD 鏈預設是 DROP（看起來是 $WHO 設的）。會在最前面加一條只放行隨身棒的規則，其他規則不動"
fi
if F="$(foreign_nft_drop)"; then
  warn "有其他 nft 鏈預設丟棄轉送封包，本腳本不會改它，隨身棒可能連不出去："
  printf '%s\n' "$F" | sed 's/^/         /' >&2
fi
if [ "$CHECK" = 1 ] && [ "$(id -u)" != 0 ]; then warn "不是 root，防火牆和部分狀態讀不到，上面的判斷可能不完整"; fi

# ---------- 5. 記下原始狀態 ----------
DEF_BEFORE="$(ip -4 route show default)"
if [ "$ALREADY" = 0 ]; then
  ST=()
  ST[VERSION]=1; ST[MAC]="$MAC"; ST[HOST_IP]="$HOST_IP"; ST[DONGLE_IP]="$DONGLE_IP"; ST[BACKEND]="$BACKEND"
  ST[FW]="$FW"
  ST[BEFORE_LINK_UP]=0; ip link show "$IFC" | head -n1 | grep -q '[<,]UP[,>]' && ST[BEFORE_LINK_UP]=1
  ST[BEFORE_ADDR]=0; ip -4 -o addr show dev "$IFC" | grep -qF " $HOST_IP/$PREFIX " && ST[BEFORE_ADDR]=1
  ST[BEFORE_ROUTE]=0; [ -n "$EXIST_ROUTE" ] && ST[BEFORE_ROUTE]=1
  ST[BEFORE_IP_FORWARD]="$(cat "$PROC4/ip_forward")"
  ST[BEFORE_FORWARDING]="$(forwarding_snapshot)"
  ST[BEFORE_ACCEPT_REDIRECTS]="$(cat "$PROC4/conf/all/accept_redirects")"
  ST[BEFORE_DOCKER]=0; [ "$FW" = iptables ] && docker_active && ST[BEFORE_DOCKER]=1
  if [ "$BACKEND" = nm ]; then
    ST[BEFORE_NM_UUID]="$(nmcli -g GENERAL.CON-UUID device show "$IFC" 2>/dev/null || true)"
  fi
fi
ST[IFACE]="$IFC"
state_save

rollback() {
  local code=$?
  trap - EXIT
  [ "$code" = 0 ] && exit 0
  if [ "$CHECK" = 0 ] && [ "$ALREADY" = 0 ]; then
    printf '\n[失敗] 正在還原到設定前的狀態…\n' >&2
    bash "$HERE/undo.sh" >&2 || printf '[失敗] 自動還原沒有完成，請手動執行 undo.sh\n' >&2
  fi
  exit "$code"
}
trap rollback EXIT

# ---------- 6. 套用 ----------
say "3. 套用設定"

apply_ip() {
  # 順序很重要：先有完整的防火牆和 NAT，才設位址，最後才開轉送（原因見 lib.sh 的 ipt_rules）
  case "$FW" in
    iptables) fw_apply_iptables "$IFC" "$HOST_NET" "$DONGLE_IP" ;;
    nft) fw_apply_nft "$IFC" "$HOST_NET" "$DONGLE_IP" ;;
  esac
  # 清掉設定前留下、沒做 NAT 的連線紀錄（有 conntrack 工具才做得到）
  if [ "$CHECK" = 0 ] && have conntrack; then conntrack -D -s "$DONGLE_IP" >/dev/null 2>&1 || true; fi
  run ip link set dev "$IFC" up
  if ! ip -4 -o addr show dev "$IFC" | grep -qF " $HOST_IP/$PREFIX "; then
    run ip addr add "$HOST_IP/$PREFIX" dev "$IFC"
  fi
  if [ -z "$EXIST_ROUTE" ]; then
    run ip route add "$TAILNET" via "$DONGLE_IP" dev "$IFC" src "$HOST_IP"
  fi
  if [ "$(cat "$PROC4/ip_forward")" != 1 ]; then
    if [ "$CHECK" = 1 ]; then say "  [會執行] 把 net.ipv4.ip_forward 設成 1"; else echo 1 > "$PROC4/ip_forward"; fi
  fi
  if [ "$PERSIST" = 1 ] && [ "$HOOK" = 0 ]; then install_persist; fi
}

install_persist() {
  if [ -z "$TSD_ROOT" ] && ! [ -d /run/systemd/system ]; then
    warn "這台不是用 systemd 開機，重開機或重新插拔後要再執行一次 setup.sh"; return 0
  fi
  info "安裝開機與重新插拔時的自動套用：$UNIT_FILE、$UDEV_FILE、$LIB_DIR/"
  if [ "$CHECK" = 1 ]; then return 0; fi
  mkdir -p "$LIB_DIR" "$(dirname "$UNIT_FILE")" "$(dirname "$UDEV_FILE")"
  # 由 root 執行的腳本要放在一般使用者改不到的地方
  local f
  for f in lib.sh setup.sh undo.sh status.sh; do
    [ "$HERE/$f" -ef "$LIB_DIR/$f" ] || install -m 755 "$HERE/$f" "$LIB_DIR/$f"
  done
  cat > "$UNIT_FILE" <<EOF
# 由 ts-dongle setup.sh 產生，undo.sh 會移除
[Unit]
Description=Tailscale USB dongle: re-apply host network settings
After=network.target docker.service ufw.service

[Service]
Type=oneshot
ExecStart=/usr/local/lib/ts-dongle/setup.sh --hook --backend ip --mac $MAC --host-ip $HOST_IP --dongle-ip $DONGLE_IP
EOF
  cat > "$UDEV_FILE" <<EOF
# 由 ts-dongle setup.sh 產生，undo.sh 會移除
ACTION=="add", SUBSYSTEM=="net", ATTR{address}=="$MAC", TAG+="systemd", ENV{SYSTEMD_WANTS}+="ts-dongle.service"
EOF
  ST[PERSIST]=1; state_save
  if [ -z "$TSD_ROOT" ]; then systemctl daemon-reload; udevadm control --reload; fi
}

# 只有共享模式不夠用時才裝 dispatcher（NetworkManager 在連線啟用、停用時會執行它）
install_dispatcher() {  # WANT_FWD WANT_ROUTE
  info "安裝 $DISPATCHER_FILE（轉送規則：$1，路由：$2）"
  if [ "$CHECK" = 1 ]; then return 0; fi
  mkdir -p "$(dirname "$DISPATCHER_FILE")"
  cat > "$DISPATCHER_FILE" <<EOF
#!/bin/sh
# 由 ts-dongle setup.sh 產生，undo.sh 會移除
[ "\${CONNECTION_UUID:-}" = "${ST[NM_UUID]}" ] || exit 0
drop() {
  while iptables -w 5 -D FORWARD -j $CHAIN_FWD 2>/dev/null; do :; done
  iptables -w 5 -F $CHAIN_FWD 2>/dev/null && iptables -w 5 -X $CHAIN_FWD
  return 0
}
case "\$2" in
  up)
    if [ "$1" = 1 ]; then
      drop
      iptables -w 5 -N $CHAIN_FWD
      iptables -w 5 -A $CHAIN_FWD -i "\$1" -s $DONGLE_IP/32 -j ACCEPT
      iptables -w 5 -A $CHAIN_FWD -o "\$1" -d $DONGLE_IP/32 -m conntrack --ctstate ESTABLISHED,RELATED -j ACCEPT
      iptables -w 5 -A $CHAIN_FWD -o "\$1" -j REJECT --reject-with icmp-port-unreachable
      iptables -w 5 -A $CHAIN_FWD -i "\$1" -j REJECT --reject-with icmp-port-unreachable
      iptables -w 5 -I FORWARD 1 -j $CHAIN_FWD
    fi
    if [ "$2" = 1 ]; then ip route replace $TAILNET via $DONGLE_IP dev "\$1" src $HOST_IP; fi
    ;;
  down) if [ "$1" = 1 ]; then drop; fi ;;
esac
EOF
  chmod 755 "$DISPATCHER_FILE"
  ST[DISPATCHER]="fwd=$1 route=$2"; state_save
}

nm_up() {
  run nmcli connection up uuid "${ST[NM_UUID]:-（新設定檔）}" ifname "$IFC" >/dev/null || \
    die 1 "NetworkManager 無法啟用設定檔，原因請看：journalctl -u NetworkManager -n 50"
}

apply_nm() {
  local opts=(802-3-ethernet.mac-address "$MAC"
    connection.autoconnect yes connection.autoconnect-priority 50
    ipv4.method shared ipv4.addresses "$HOST_IP/$PREFIX" ipv4.routes "$TAILNET $DONGLE_IP"
    ipv6.method disabled)
  # 綁 MAC 而不綁介面名稱（ifname '*'）；沒有設閘道，所以不會產生預設路由
  if [ -n "${ST[NM_UUID]:-}" ] && nmcli -g connection.uuid connection show "${ST[NM_UUID]}" >/dev/null 2>&1; then
    run nmcli connection modify uuid "${ST[NM_UUID]}" "${opts[@]}"
  else
    if [ "$CHECK" = 0 ]; then ST[NM_UUID]="$(cat /proc/sys/kernel/random/uuid)"; state_save; fi
    run nmcli connection add type ethernet ifname '*' con-name "$CON_NAME" \
      connection.uuid "${ST[NM_UUID]:-（自動產生）}" "${opts[@]}" >/dev/null
  fi
  [ "$CHECK" = 1 ] && say "  [會執行] nmcli connection add … ${opts[*]}"
  nm_up
  if [ "$CHECK" = 1 ]; then
    [ "$FWD_POLICY" = DROP ] && install_dispatcher 1 0
    return 0
  fi
  local want_fwd=0 want_route=0
  # NetworkManager 用 nftables 時規則在自己的表裡，蓋不掉 iptables FORWARD 的 DROP
  if [ "$FWD_POLICY" = DROP ] && ! ipt -S FORWARD | grep -q -- "-j nm-sh-fw-"; then want_fwd=1; fi
  [ "$(route_dev 100.64.0.1)" = "$IFC" ] || want_route=1
  if [ "$want_fwd$want_route" != 00 ]; then
    install_dispatcher "$want_fwd" "$want_route"
    nm_up
    sleep 1
  fi
}

"apply_$BACKEND"
if [ "$CHECK" = 1 ]; then say; say "檢查完成，沒有改任何東西。"; trap - EXIT; exit 0; fi

# ---------- 7. 驗證 ----------
say "4. 驗證"
for probe in 100.64.0.1 100.127.255.254; do
  [ "$(route_dev "$probe")" = "$IFC" ] && [ "$(route_via "$probe")" = "$DONGLE_IP" ] \
    || die 1 "$probe 沒有走隨身棒：$(ip -4 route get "$probe" 2>&1 | head -n1)"
done
ok "$TAILNET 走 $IFC → $DONGLE_IP"
[ "$(ip -4 route show default)" = "$DEF_BEFORE" ] || die 1 "預設路由變了，這不應該發生"
ok "預設路由沒變：$(printf '%s' "$DEF_BEFORE" | head -n1)"
[ "$(cat "$PROC4/conf/$IFC/forwarding")" = 1 ] || die 1 "$IFC 沒有開啟轉送"
if have ping && ping -c 1 -W 2 "$DONGLE_IP" >/dev/null 2>&1; then
  ok "ping 得到隨身棒 $DONGLE_IP"
else
  warn "ping 不到 $DONGLE_IP。主機端設定已完成；請確認韌體的固定 IP 是 $DONGLE_IP/$PREFIX、閘道是 $HOST_IP"
fi
trap - EXIT
say
say "完成。檢查：sudo bash $HERE/status.sh；還原：sudo bash $HERE/undo.sh"
