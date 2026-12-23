# shellcheck shell=bash
# 隨身棒主機端腳本的共用函式。由 setup.sh / undo.sh / status.sh 載入，不要直接執行。

TAILNET="100.64.0.0/10"
DEF_HOST_IP="10.42.137.1"
DEF_DONGLE_IP="10.42.137.2"
PREFIX="24"
CON_NAME="ts-dongle"
CHAIN_FWD="TS-DONGLE-FWD"
CHAIN_NAT="TS-DONGLE-NAT"
NFT_TABLE="ts_dongle"
ESPRESSIF_VID="303a"

# TSD_ROOT 只給測試用：所有檔案改寫到這個目錄底下，並且不呼叫 systemctl / udevadm。
TSD_ROOT="${TSD_ROOT:-}"
STATE_DIR="$TSD_ROOT/var/lib/ts-dongle"
STATE_FILE="$STATE_DIR/state"
LIB_DIR="$TSD_ROOT/usr/local/lib/ts-dongle"
UNIT_FILE="$TSD_ROOT/etc/systemd/system/ts-dongle.service"
UDEV_FILE="$TSD_ROOT/etc/udev/rules.d/90-ts-dongle.rules"
DISPATCHER_FILE="$TSD_ROOT/etc/NetworkManager/dispatcher.d/90-ts-dongle"

CHECK="${CHECK:-0}"

say()  { printf '%s\n' "$*"; }
ok()   { printf '  [好] %s\n' "$*"; }
info() { printf '  [說明] %s\n' "$*"; }
warn() { printf '  [注意] %s\n' "$*" >&2; }
die()  { local code="$1"; shift; printf '\n[停止] %s\n' "$*" >&2; exit "$code"; }
have() { command -v "$1" >/dev/null 2>&1; }

# 會改變系統的指令一律經過 run，--check 時只印出來。
run() {
  if [ "$CHECK" = 1 ]; then
    local c="$*"; printf '  [會執行] %s\n' "${c/#ipt /iptables }"
  else
    "$@"
  fi
}

# ---------- 狀態檔（key=value，逐行解析，不用 source，避免執行到內容）----------
declare -A ST=()

state_load() {
  ST=()
  [ -r "$STATE_FILE" ] || return 1
  local line
  while IFS= read -r line; do
    case "$line" in
      [A-Z]*=*) ST["${line%%=*}"]="${line#*=}" ;;
    esac
  done < "$STATE_FILE"
  [ -n "${ST[VERSION]:-}" ]
}

state_save() {
  [ "$CHECK" = 1 ] && return 0
  mkdir -p "$STATE_DIR"
  chmod 700 "$STATE_DIR"
  local k tmp="$STATE_FILE.tmp"
  {
    echo "# ts-dongle：設定前的狀態，給 undo.sh 還原用。請勿手動修改。"
    for k in $(printf '%s\n' "${!ST[@]}" | sort); do
      printf '%s=%s\n' "$k" "${ST[$k]}"
    done
  } > "$tmp"
  mv "$tmp" "$STATE_FILE"
}

# ---------- 找隨身棒 ----------
norm_mac() { printf '%s' "$1" | tr 'A-F-' 'a-f:'; }

valid_mac() { [[ "$1" =~ ^([0-9a-f]{2}:){5}[0-9a-f]{2}$ ]]; }

valid_ip() {
  local IFS=. o
  [[ "$1" =~ ^[0-9]{1,3}(\.[0-9]{1,3}){3}$ ]] || return 1
  for o in $1; do [ "$((10#$o))" -le 255 ] || return 1; done
}

ip2int() { local IFS=. a b c d; read -r a b c d <<< "$1"; echo $(( (a<<24) + (b<<16) + (c<<8) + d )); }

# in_net IP NET/LEN
in_net() {
  local len="${2#*/}" mask
  mask=$(( len == 0 ? 0 : (0xFFFFFFFF << (32 - len)) & 0xFFFFFFFF ))
  [ $(( $(ip2int "$1") & mask )) -eq $(( $(ip2int "${2%/*}") & mask )) ]
}

net_of() {  # IP LEN -> NET/LEN
  local i mask
  mask=$(( (0xFFFFFFFF << (32 - $2)) & 0xFFFFFFFF ))
  i=$(( $(ip2int "$1") & mask ))
  echo "$(( i>>24 & 255 )).$(( i>>16 & 255 )).$(( i>>8 & 255 )).$(( i & 255 ))/$2"
}

SYS_NET="${TSD_SYS_NET:-/sys/class/net}"   # 測試時可以換成假的目錄

iface_by_mac() {
  local d
  for d in "$SYS_NET"/*; do
    [ -r "$d/address" ] || continue
    if [ "$(cat "$d/address" 2>/dev/null)" = "$1" ]; then basename "$d"; return 0; fi
  done
  return 1
}

# 列出由 Espressif USB 裝置提供的網卡：「介面 MAC VID:PID 驅動」
list_usb_candidates() {
  local d dev vid pid drv
  for d in "$SYS_NET"/*; do
    [ -e "$d/device" ] || continue
    dev="$(readlink -f "$d/device")"
    case "$dev" in */usb*) ;; *) continue ;; esac
    vid="$(cat "$dev/../idVendor" 2>/dev/null || true)"
    pid="$(cat "$dev/../idProduct" 2>/dev/null || true)"
    drv="$(basename "$(readlink -f "$dev/driver" 2>/dev/null)" 2>/dev/null || true)"
    printf '%s %s %s:%s %s\n' "$(basename "$d")" "$(cat "$d/address")" "${vid:-?}" "${pid:-?}" "${drv:-?}"
  done
}

# ---------- 防火牆 ----------
ipt() { iptables -w 5 "$@"; }

# 選防火牆工具。有 iptables 就用它：Docker 和 ufw 的規則在 iptables 的 FORWARD 鏈，
# 另開 nft 表的 accept 蓋不掉別人的 DROP，一定要插進同一條鏈才有用。
pick_fw() {
  if [ -n "${TSD_FW:-}" ]; then echo "$TSD_FW"   # 測試用
  elif have iptables; then echo iptables
  elif have nft; then echo nft
  else echo none
  fi
}

forward_policy() { ipt -S FORWARD 2>/dev/null | sed -n 's/^-P FORWARD //p'; }

# iptables 以外、會擋轉送的 nft 基礎鏈（例如自訂的 /etc/nftables.conf 或 firewalld）
foreign_nft_drop() {
  have nft || return 1
  nft list ruleset 2>/dev/null | awk '
    /^table / { tbl = $2 " " $3 }
    /^[ \t]*chain / { ch = $2 }
    /hook forward/ && /policy drop/ {
      if (tbl != "ip filter" && tbl != "ip6 filter") { print tbl " / " ch; found = 1 }
    }
    END { exit found ? 0 : 1 }'
}

firewalld_active() { have firewall-cmd && [ "$(firewall-cmd --state 2>/dev/null)" = running ]; }
ufw_active() { ipt -S ufw-user-forward >/dev/null 2>&1; }
docker_active() { ipt -S DOCKER-USER >/dev/null 2>&1 || ipt -S DOCKER-FORWARD >/dev/null 2>&1; }

# ipt_rules IFACE HOST_NET DONGLE_IP：iptables-restore 格式。宣告自己的鏈等於清空它再填，
# 每張表一次生效，所以重複執行結果一樣，中途也不會有「規則不完整」的空窗。
# 空窗很要命：隨身棒的 UDP 若在沒有 NAT 時通過，conntrack 會記住「不做 NAT」，
# 之後它每次 keepalive 都讓這筆紀錄續命，於是永遠連不上（測試時真的發生過）。
#
# 最後兩條 REJECT 是擋其他機器借道：打開 ip_forward 之後，同一個區網的人可以把
# 100.64.0.0/10 指向這台電腦，不擋的話就能經過隨身棒進 tailnet。
# （本機自己發出的連線不經過 FORWARD，不受影響。）
ipt_rules() {
  cat <<EOF
*nat
:$CHAIN_NAT - [0:0]
-A $CHAIN_NAT -s $2 ! -d $2 -j MASQUERADE
COMMIT
*filter
:$CHAIN_FWD - [0:0]
-A $CHAIN_FWD -i $1 -s $3/32 -j ACCEPT
-A $CHAIN_FWD -o $1 -d $3/32 -m conntrack --ctstate RELATED,ESTABLISHED -j ACCEPT
-A $CHAIN_FWD -o $1 -j REJECT --reject-with icmp-port-unreachable
-A $CHAIN_FWD -i $1 -j REJECT --reject-with icmp-port-unreachable
COMMIT
EOF
}

fw_apply_iptables() {
  local rules; rules="$(ipt_rules "$@")"
  if [ "$CHECK" = 1 ]; then
    say "  [會執行] iptables-restore --noflush，內容："; printf '%s\n' "$rules" | sed 's/^/      /'
  else
    printf '%s\n' "$rules" | iptables-restore --noflush --wait 5
  fi
  if [ "$CHECK" = 1 ] || ! ipt -t nat -C POSTROUTING -j "$CHAIN_NAT" 2>/dev/null; then
    run ipt -t nat -I POSTROUTING 1 -j "$CHAIN_NAT"
  fi
  if [ "$CHECK" = 1 ] || ! ipt -C FORWARD -j "$CHAIN_FWD" 2>/dev/null; then
    run ipt -I FORWARD 1 -j "$CHAIN_FWD"
  fi
}

fw_remove_iptables() {
  have iptables || return 0
  while ipt -C FORWARD -j "$CHAIN_FWD" 2>/dev/null; do
    run ipt -D FORWARD -j "$CHAIN_FWD"; [ "$CHECK" = 1 ] && break
  done
  if ipt -S "$CHAIN_FWD" >/dev/null 2>&1; then
    run ipt -F "$CHAIN_FWD"; run ipt -X "$CHAIN_FWD"
  fi
  while ipt -t nat -C POSTROUTING -j "$CHAIN_NAT" 2>/dev/null; do
    run ipt -t nat -D POSTROUTING -j "$CHAIN_NAT"; [ "$CHECK" = 1 ] && break
  done
  if ipt -t nat -S "$CHAIN_NAT" >/dev/null 2>&1; then
    run ipt -t nat -F "$CHAIN_NAT"; run ipt -t nat -X "$CHAIN_NAT"
  fi
}

nft_ruleset() {  # IFACE HOST_NET DONGLE_IP
  cat <<EOF
table ip $NFT_TABLE {
  chain forward {
    type filter hook forward priority filter; policy accept;
    iifname "$1" ip saddr $3 accept
    oifname "$1" ip daddr $3 ct state established,related accept
    oifname "$1" reject
    iifname "$1" reject
  }
  chain postrouting {
    type nat hook postrouting priority srcnat; policy accept;
    ip saddr $2 ip daddr != $2 masquerade
  }
}
EOF
}

fw_apply_nft() {
  local rules; rules="$(nft_ruleset "$@")"
  if [ "$CHECK" = 1 ]; then
    say "  [會執行] nft -f -，內容："; printf '%s\n' "$rules" | sed 's/^/      /'; return 0
  fi
  # add 再 delete：表不存在也不會出錯，整批一次生效
  printf 'add table ip %s\ndelete table ip %s\n%s\n' "$NFT_TABLE" "$NFT_TABLE" "$rules" | nft -f -
}

fw_remove_nft() {
  have nft || return 0
  nft list table ip "$NFT_TABLE" >/dev/null 2>&1 || return 0
  run nft delete table ip "$NFT_TABLE"
}

# 隨身棒有沒有「往外卻沒做 NAT」的連線紀錄（原因見 ipt_rules）。回傳 0 = 有
stale_flows() {  # DONGLE_IP HOST_IP
  [ -r /proc/net/nf_conntrack ] || return 1
  awk -v d="$1" -v h="$2" '
    { n = 0; split("", src); split("", dst)
      for (i = 1; i <= NF; i++) {
        if ($i ~ /^src=/) src[++n] = substr($i, 5)
        if ($i ~ /^dst=/) dst[n] = substr($i, 5)
      }
      if (src[1] == d && dst[1] != h && dst[2] == d) found = 1 }
    END { exit found ? 0 : 1 }' /proc/net/nf_conntrack
}

# ---------- 官方 Tailscale 用戶端 ----------
# 回傳 0 = 正在運作（會衝突）；1 = 沒有；2 = 有裝但沒有連線
tailscale_state() {
  if ip link show tailscale0 >/dev/null 2>&1 && [ -n "$(ip -4 -o addr show dev tailscale0 2>/dev/null)" ]; then return 0; fi
  if have iptables && ipt -S ts-input >/dev/null 2>&1; then return 0; fi
  if have nft && nft list chain ip filter ts-input >/dev/null 2>&1; then return 0; fi
  if have tailscaled || have tailscale; then return 2; fi
  return 1
}

explain_tailscale() {
  cat >&2 <<'EOF'

  這台電腦正在跑官方的 Tailscale，會和隨身棒衝突：
    1. 它的防火牆會丟掉「來源是 100.64.0.0/10、但不是從 tailscale0 進來」的封包
       （iptables 的 ts-input 鏈）。隨身棒送回來的回應正好符合，所以會全部消失。
    2. 它的路由表（table 52）優先於一般路由，往 tailnet 的流量根本不會走隨身棒。

  這台電腦已經在 tailnet 裡，通常不需要隨身棒。如果要改用隨身棒，請自己決定並執行：
       sudo tailscale down        # 暫時停用；之後用 sudo tailscale up 恢復
  再重新執行 setup.sh。本腳本不會自動改動 Tailscale 的任何設定。
EOF
}

# ---------- ip_forward ----------
# 改 net.ipv4.ip_forward 時，核心會連帶改掉每張網卡的 forwarding 和 conf.all.accept_redirects，
# 所以要一起存、一起還原。
PROC4=/proc/sys/net/ipv4

forwarding_snapshot() {
  local d out=""
  for d in "$PROC4"/conf/*; do out+="$(basename "$d"):$(cat "$d/forwarding") "; done
  printf '%s' "${out% }"
}

forwarding_restore() {  # SNAPSHOT ACCEPT_REDIRECTS
  local item name val
  echo 0 > "$PROC4/ip_forward"
  for item in $1; do
    name="${item%:*}"; val="${item##*:}"
    [ "$name" = all ] && continue
    if [ -w "$PROC4/conf/$name/forwarding" ]; then echo "$val" > "$PROC4/conf/$name/forwarding"; fi
  done
  [ -n "$2" ] && echo "$2" > "$PROC4/conf/all/accept_redirects"
  return 0
}

# ---------- 其他 ----------
nm_running() { have nmcli && [ "$(nmcli -t -f RUNNING general 2>/dev/null)" = running ]; }

route_dev() { ip -4 route get "$1" 2>/dev/null | sed -n 's/.* dev \([^ ]*\).*/\1/p' | head -n1; }
route_via() { ip -4 route get "$1" 2>/dev/null | sed -n 's/.* via \([^ ]*\).*/\1/p' | head -n1; }
