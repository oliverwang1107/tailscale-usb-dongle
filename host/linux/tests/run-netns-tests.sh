#!/usr/bin/env bash
# 在拋棄式的命名空間裡測 setup.sh / undo.sh / status.sh。不需要 root，也碰不到真正的網路：
# 整個測試跑在 unshare 出來的 user + net + mount + pid 命名空間裡，結束就全部消失。
#
#   用法：bash run-netns-tests.sh [--fw iptables|nft]
#   需要：unshare、ip、ping、python3，以及 iptables 或 nft
#   IPT_PATH=<目錄>：iptables 沒有安裝時，從這個目錄找執行檔
#
#   stick（假隨身棒）── usb0 host（PC）eth0 ── inet（區網路由器兼網際網路）── peer（遠端的 tailnet 節點）
#   10.42.137.2   10.42.137.1   203.0.113.10   203.0.113.1                  198.51.100.7
#
#   stick 和 peer 之間有一條 UDP 41641 的假隧道（ts0），封包要經過 host 的 NAT 才出得去。
#   stick 的 tailnet 位址是 100.99.99.99；peer 的是 100.64.1.1 和 100.127.255.254，
#   inet 沒有這些位址的路由，所以除了隧道以外沒有別的路可以到。
set -uo pipefail
SELF="$(readlink -f "${BASH_SOURCE[0]}")"
DIR="$(dirname "$SELF")"
if [ "${1:-}" != --inside ]; then
  exec unshare --user --map-root-user --net --mount --pid --fork --kill-child --mount-proc \
    bash "$SELF" --inside "$@"
fi
shift
FW_WANT=iptables
[ "${1:-}" = --fw ] && FW_WANT="$2"
export TSD_FW="$FW_WANT"   # 讓 lib.sh 用指定的防火牆工具
[ -n "${IPT_PATH:-}" ] && export PATH="$IPT_PATH:$PATH"

mount -t tmpfs tmpfs /run && mkdir -p /run/netns /run/t
T=/run/t
PASS=0 FAIL=0
sec()  { printf '\n### %s\n' "$*"; }
pass() { PASS=$((PASS+1)); printf 'ok   %s\n' "$*"; }
fail() { FAIL=$((FAIL+1)); printf 'FAIL %s\n' "$*"; }
t()    { local d="$1"; shift; if "$@" >"$T/out" 2>&1; then pass "$d"; else fail "$d"; sed 's/^/     | /' "$T/out"; fi; }
tn()   { local d="$1"; shift; if "$@" >"$T/out" 2>&1; then fail "$d"; sed 's/^/     | /' "$T/out"; else pass "$d"; fi; }
H()    { ip netns exec host "$@"; }
S()    { ip netns exec stick "$@"; }
I()    { ip netns exec inet "$@"; }
P()    { ip netns exec peer "$@"; }

MAC=02:e5:32:00:00:01
export TSD_ROOT="$T/root"
mkdir -p "$TSD_ROOT"
if [ "$FW_WANT" = nft ]; then
  command -v nft >/dev/null || { echo "SKIP：沒有 nft"; exit 77; }
fi
setup()  { H bash "$DIR/../setup.sh" --mac "$MAC" "$@"; }
undo()   { H bash "$DIR/../undo.sh" "$@"; }
status() { H bash "$DIR/../status.sh" "$@"; }

plug() {  # 插上隨身棒，主機側介面名稱可變，MAC 固定
  ip link add name "$1" type veth peer name ncm0
  ip link set "$1" address "$MAC"
  ip link set "$1" netns host; ip link set ncm0 netns stick
  S ip addr add 10.42.137.2/24 dev ncm0
  S ip link set ncm0 up
  S ip route add default via 10.42.137.1
}

build() {
  local n
  for n in host stick inet peer; do ip netns add "$n"; ip -n "$n" link set lo up; done
  ip link add name eth0 type veth peer name lan0
  ip link set eth0 netns host; ip link set lan0 netns inet
  H ip addr add 203.0.113.10/24 dev eth0; H ip link set eth0 up
  H ip route add default via 203.0.113.1 dev eth0
  I ip addr add 203.0.113.1/24 dev lan0; I ip link set lan0 up
  ip link add name wan0 type veth peer name up0
  ip link set wan0 netns inet; ip link set up0 netns peer
  I ip addr add 198.51.100.1/24 dev wan0; I ip link set wan0 up
  P ip addr add 198.51.100.7/24 dev up0; P ip link set up0 up; P ip route add default via 198.51.100.1
  plug usb0
  H ip link set usb0 down
  I sysctl -qw net.ipv4.ip_forward=1
  S sysctl -qw net.ipv4.ip_forward=1
  P python3 "$DIR/udp_tunnel.py" peer ts0 198.51.100.7 "$T/seen" >"$T/peer.log" 2>&1 &
  S python3 "$DIR/udp_tunnel.py" stick ts0 0.0.0.0 - 198.51.100.7 >"$T/stick.log" 2>&1 &
  for _ in $(seq 50); do grep -q ready "$T/peer.log" && grep -q ready "$T/stick.log" && break; sleep 0.1; done
  P ip link set ts0 up mtu 1280; P ip addr add 100.64.1.1/32 dev ts0; P ip addr add 100.127.255.254/32 dev ts0
  P ip route add 100.99.99.99/32 dev ts0
  S ip link set ts0 up mtu 1280; S ip addr add 100.99.99.99/32 dev ts0
  S ip route add 100.64.0.0/10 dev ts0
  # 隨身棒上的 NAPT（韌體裡由 lwIP 做）
  if command -v iptables >/dev/null; then S iptables -t nat -A POSTROUTING -o ts0 -j MASQUERADE
  else S nft -f - <<<'table ip n { chain p { type nat hook postrouting priority srcnat; oifname "ts0" masquerade; }; }'; fi
}

# 主機命名空間的完整狀態，用來比對還原前後
snap() {
  {
    # qdisc 在網卡第一次啟用後就固定了（noop → noqueue），沒有辦法改回去，也沒有影響
    echo "-- link";  H ip -o link | sed -E 's/ (qlen [0-9]+|state [A-Z]+|qdisc [a-z]+)//g'
    echo "-- addr";  H ip -o addr | grep -v 'scope link' | sed -E 's/ +valid_lft.*//'
    echo "-- route"; H ip -4 route show table all | sort
    echo "-- rule";  H ip rule
    echo "-- sysctl"
    H sh -c 'for f in /proc/sys/net/ipv4/ip_forward /proc/sys/net/ipv4/conf/*/forwarding /proc/sys/net/ipv4/conf/*/accept_redirects /proc/sys/net/ipv4/conf/*/rp_filter; do echo "$f $(cat $f)"; done'
    echo "-- firewall"
    if command -v iptables-save >/dev/null; then H iptables-save | grep -v '^#' | sed -E 's/\[[0-9]+:[0-9]+\]//'; fi
    if command -v nft >/dev/null; then H nft list ruleset; fi
    echo "-- files"; find "$TSD_ROOT" -mindepth 1 -type f | sort
  } > "$1"
}
same() { diff -u "$1" "$2"; }
dev_for() { H ip route get "$1" | grep -oE 'dev [^ ]+' | head -1; }
goes() { [ "$(dev_for "$1")" = "dev $2" ]; }
stick_works() { H ping -c 2 -W 1 100.64.1.1; }
reset_fw() {
  H iptables -P FORWARD ACCEPT; H iptables -F; H iptables -X; H iptables -t nat -F; H iptables -t nat -X
}

echo "核心 $(uname -r)，防火牆 $FW_WANT：$(command -v iptables >/dev/null && iptables --version || nft --version)"
build

sec "0. 設定前的基準"
t  "host 能上網（ping 198.51.100.7）" H ping -c 1 -W 1 198.51.100.7
tn "host ping 不到 tailnet 節點 100.64.1.1" H ping -c 1 -W 1 100.64.1.1
tn "stick 的加密 UDP 出不去（對端沒看到任何封包）" test -s "$T/seen"
# iptables（nf_tables 版）第一次寫入時會建立空的 filter / nat 表，之後刪不掉，也沒有影響。
# 先讓它們出現，比對才看得出真正的差異。
command -v iptables >/dev/null && { H iptables -P FORWARD ACCEPT; H iptables -t nat -P POSTROUTING ACCEPT; }
snap "$T/before"

fake="$T/sys/usb1/1-2"; mkdir -p "$fake/1-2:1.2" "$T/sys/drv/cdc_ncm" "$T/sys/net/enx1" "$T/sys/net/wlan0"
echo 303a > "$fake/idVendor"; echo 4001 > "$fake/idProduct"; ln -s "$T/sys/drv/cdc_ncm" "$fake/1-2:1.2/driver"
echo da:3b:da:00:00:cf > "$T/sys/net/enx1/address"; ln -s "$fake/1-2:1.2" "$T/sys/net/enx1/device"
echo aa:aa:aa:aa:aa:aa > "$T/sys/net/wlan0/address"; mkdir "$T/sys/net/wlan0/device"
GOT="$(TSD_SYS_NET="$T/sys/net" bash -c '. "$1"; list_usb_candidates' _ "$DIR/../lib.sh")"
t "從 sysfs 找出 Espressif USB 網卡（得到：$GOT）" test "$GOT" = "enx1 da:3b:da:00:00:cf 303a:4001 cdc_ncm"

sec "1. --check 不改任何東西"
setup --check > "$T/check.txt" 2>&1; RC=$?
sed 's/^/     | /' "$T/check.txt"
t "結束碼 0" test "$RC" = 0
snap "$T/after"; t "狀態完全沒變" same "$T/before" "$T/after"

sec "2. setup"
setup > "$T/setup.txt" 2>&1; RC=$?
sed 's/^/     | /' "$T/setup.txt"
t "結束碼 0" test "$RC" = 0
H ip -4 route | sed 's/^/     route | /'

U="$TSD_ROOT/etc/systemd/system/ts-dongle.service"; R="$TSD_ROOT/etc/udev/rules.d/90-ts-dongle.rules"
if command -v systemd-analyze >/dev/null; then
  sed "s#/usr/local#$TSD_ROOT/usr/local#" "$U" > "$T/ts-dongle.service"
  t "systemd 單元檔語法（systemd-analyze verify）" systemd-analyze verify --man=no "$T/ts-dongle.service"
fi
if udevadm verify --help >/dev/null 2>&1; then t "udev 規則語法（udevadm verify）" udevadm verify "$R"; fi

sec "3. 分流：只有 100.64.0.0/10 走隨身棒"
for a in 100.64.0.0 100.64.1.1 100.100.100.100 100.127.255.255; do t "$a → usb0" goes "$a" usb0; done
for a in 100.63.255.255 100.128.0.0 198.51.100.7 8.8.8.8; do t "$a → eth0" goes "$a" eth0; done
t "預設路由沒變" test "$(H ip -4 route show default)" = "default via 203.0.113.1 dev eth0 "

sec "4. NAT 兩個方向"
sleep 1.5
t "隨身棒的 UDP 出得去（對端收到封包）" test -s "$T/seen"
printf '     對端看到的外層來源：%s\n' "$(cat "$T/seen" 2>/dev/null)"
t "外層來源已換成 host 的 203.0.113.10" grep -q '^203\.0\.113\.10:' "$T/seen"
t "host → tailnet 節點 100.64.1.1（含回程）" stick_works
grep -E 'bytes from|packets' "$T/out" | sed 's/^/     | /'
t "host → tailnet 節點 100.127.255.254" H ping -c 1 -W 1 100.127.255.254
t "tailnet 節點 → 隨身棒的 100.99.99.99" P ping -c 1 -W 1 -I 100.64.1.1 100.99.99.99
t "隨身棒能上網（ping 198.51.100.7）" S ping -c 1 -W 1 198.51.100.7
P python3 -c '
import socket
s=socket.create_server(("100.64.1.1",8080)); c,a=s.accept()
n=0
while True:
    d=c.recv(65536)
    if not d: break
    n+=len(d)
c.sendall(b"%d from %s" % (n, a[0].encode()))
c.close()' & SRV=$!
sleep 0.5
TCP="$(H timeout 10 python3 -c '
import socket
s=socket.create_connection(("100.64.1.1",8080),5); s.sendall(b"x"*300000); s.shutdown(1); print(s.recv(100).decode())' 2>&1)"
kill "$SRV" 2>/dev/null
t "TCP 300000 bytes 送達，來源是隨身棒的 100.x（得到：$TCP）" test "$TCP" = "300000 from 100.99.99.99"

sec "5. 一般流量沒有漏到隨身棒"
if command -v iptables >/dev/null; then
  S iptables -t raw -N OTHER
  S iptables -t raw -A OTHER -d 100.64.0.0/10 -j RETURN
  S iptables -t raw -A OTHER -d 10.42.137.0/24 -j RETURN
  S iptables -t raw -A OTHER -d 224.0.0.0/4 -j RETURN
  S iptables -t raw -A OTHER -j ACCEPT
  S iptables -t raw -I PREROUTING -i ncm0 -j OTHER
  H ping -c 3 -i 0.2 -W 1 198.51.100.7 >/dev/null; H ping -c 1 -W 1 8.8.8.8 >/dev/null; stick_works >/dev/null
  N="$(S iptables -t raw -nvxL OTHER | awk '$3=="ACCEPT"{print $1}')"
  t "隨身棒收到目的地不是 tailnet 的封包數 = $N" test "$N" = 0
fi

sec "6. 安全：區網鄰居不能借這台電腦進 tailnet"
I ip route add 100.64.0.0/10 via 203.0.113.10
I ip route add 10.42.137.0/24 via 203.0.113.10
tn "鄰居 → 10.42.137.2（隨身棒）被擋" I ping -c 1 -W 1 -I 203.0.113.1 10.42.137.2
tn "鄰居 → tailnet 節點 100.64.1.1 被擋" I ping -c 1 -W 1 -I 203.0.113.1 100.64.1.1
if command -v iptables >/dev/null && [ "$FW_WANT" = iptables ]; then
  H iptables -D TS-DONGLE-FWD 4; H iptables -D TS-DONGLE-FWD 3
  t "（對照）拿掉兩條 REJECT，鄰居就進得了 tailnet，證明規則是必要的" I ping -c 1 -W 1 -I 203.0.113.1 100.64.1.1
  setup >/dev/null 2>&1
fi
I ip route del 100.64.0.0/10; I ip route del 10.42.137.0/24

sec "7. 重複執行"
snap "$T/s1"; setup > "$T/out2" 2>&1; RC=$?
t "第二次 setup 結束碼 0" test "$RC" = 0
snap "$T/s2"; t "狀態和第一次完全相同" same "$T/s1" "$T/s2"
setup --dongle-ip 10.42.137.9 >"$T/out2" 2>&1; t "參數不同時拒絕（結束碼 4）" test $? = 4
status > "$T/status.txt" 2>&1; RC=$?
sed 's/^/     | /' "$T/status.txt"
t "status.sh 結束碼 0" test "$RC" = 0

sec "8. 拔掉再插，介面名稱變成 usb7"
H ip link del usb0; sleep 0.3
status >/dev/null 2>&1; t "拔掉時 status.sh 回報異常" test $? = 1
t "拔掉後沒有殘留的 100.64.0.0/10 路由" test -z "$(H ip -4 route show exact 100.64.0.0/10)"
plug usb7
# 執行 systemd 單元裡的那一行（udev 觸發本身在這裡測不到）
CMD="$(sed -n 's/^ExecStart=//p' "$TSD_ROOT/etc/systemd/system/ts-dongle.service")"
printf '     單元指令：%s\n' "$CMD"
CMD="${CMD/\/usr\/local/$TSD_ROOT/usr/local}"
# shellcheck disable=SC2086
H bash $CMD > "$T/hook.txt" 2>&1; RC=$?
[ "$RC" = 0 ] || sed 's/^/     | /' "$T/hook.txt"
t "自動套用結束碼 0" test "$RC" = 0
t "100.64.1.1 → usb7" goes 100.64.1.1 usb7
sleep 1.2
t "host → tailnet 節點恢復" stick_works

sec "9. undo（插著 usb7）"
undo > "$T/undo.txt" 2>&1; RC=$?
sed 's/^/     | /' "$T/undo.txt"
t "結束碼 0" test "$RC" = 0
# 網卡換過一張，名稱和編號本來就不同；先換回 usb0 再比
H ip link del usb7; plug usb0; H ip link set usb0 down
norm() { sed -E 's/^[0-9]+: //; s/@if[0-9]+//; s/link-netns(id)? [^ ]+//' "$1" | sort; }
snap "$T/after"; norm "$T/before" > "$T/b.n"; norm "$T/after" > "$T/a.n"
t "和設定前完全相同（忽略介面編號）" same "$T/b.n" "$T/a.n"
tn "host 又 ping 不到 tailnet 節點" H ping -c 1 -W 1 100.64.1.1
undo > "$T/out2" 2>&1; t "再執行一次 undo 也沒事" test $? = 0

sec "10. 同一張網卡：setup → undo 逐字比對"
snap "$T/before"; setup >/dev/null 2>&1; undo >/dev/null 2>&1; snap "$T/after"
t "完全相同（含介面編號）" same "$T/before" "$T/after"
setup >/dev/null 2>&1; undo >/dev/null 2>&1; setup >/dev/null 2>&1; sleep 0.5
t "setup → undo → 馬上再 setup，仍然通（沒有留下未做 NAT 的連線紀錄）" stick_works
status >/dev/null 2>&1; t "status.sh 正常" test $? = 0
H iptables -t nat -F TS-DONGLE-NAT; S python3 -c '
import socket; s=socket.socket(socket.AF_INET,socket.SOCK_DGRAM); s.bind(("",5555)); s.sendto(b"x",("198.51.100.7",5555))'
status > "$T/status.txt" 2>&1; t "（對照）故意製造沒做 NAT 的連線，status.sh 抓得到" grep -q '沒做 NAT' "$T/status.txt"
undo >/dev/null 2>&1
H sysctl -qw net.ipv4.ip_forward=1 net.ipv4.conf.all.accept_redirects=0; H ip link set usb0 up
H ip addr add 10.42.137.1/24 dev usb0
snap "$T/before"; setup >/dev/null 2>&1; undo >/dev/null 2>&1; snap "$T/after"
t "原本就開著 ip_forward、已有位址的主機：undo 不會多拆" same "$T/before" "$T/after"
H ip addr del 10.42.137.1/24 dev usb0; H ip link set usb0 down
H sysctl -qw net.ipv4.ip_forward=0

if command -v iptables >/dev/null; then
sec "11. Docker：FORWARD DROP"
H iptables -P FORWARD DROP
H iptables -N DOCKER-USER; H iptables -N DOCKER-FORWARD
H iptables -A FORWARD -j DOCKER-USER; H iptables -A FORWARD -j DOCKER-FORWARD
H iptables -A DOCKER-FORWARD -i docker0 -j ACCEPT
snap "$T/before"
setup --no-persist > "$T/setup.txt" 2>&1; RC=$?
grep -E 'FORWARD|好' "$T/setup.txt" | sed 's/^/     | /'
t "setup 結束碼 0" test "$RC" = 0
sleep 1.2; t "host → tailnet 節點" stick_works
H iptables -D FORWARD -j TS-DONGLE-FWD
tn "（對照）拿掉放行規則就不通，證明規則是必要的" stick_works
setup >/dev/null 2>&1; sleep 1.2; t "重跑 setup 補回規則後恢復" stick_works
# Docker 重啟時會把自己的鏈重新插到最前面
for c in DOCKER-FORWARD DOCKER-USER; do H iptables -D FORWARD -j $c; H iptables -I FORWARD 1 -j $c; done
t "Docker 重啟、自己的鏈排到最前面之後仍然通" stick_works
undo >/dev/null 2>&1; snap "$T/after"; t "undo 後 Docker 的規則原封不動" same "$T/before" "$T/after"
reset_fw

sec "12. ufw：FORWARD DROP，最後一條是 REJECT"
H iptables -P FORWARD DROP
for c in ufw-before-forward ufw-user-forward ufw-reject-forward; do H iptables -N $c; H iptables -A FORWARD -j $c; done
H iptables -A ufw-reject-forward -j REJECT
snap "$T/before"
setup --no-persist > "$T/setup.txt" 2>&1; RC=$?
t "setup 結束碼 0，訊息提到 ufw" grep -q 'ufw 設的' "$T/setup.txt"
sleep 1.2; t "host → tailnet 節點" stick_works
undo >/dev/null 2>&1; snap "$T/after"; t "undo 後 ufw 的規則原封不動" same "$T/before" "$T/after"
reset_fw

sec "13. 官方 Tailscale 正在運作"
H ip link add name tailscale0 type dummy 2>/dev/null || H ip tuntap add tailscale0 mode tun
H ip link set tailscale0 up; H ip addr add 100.80.80.80/32 dev tailscale0
H iptables -N ts-input; H iptables -A ts-input '!' -i tailscale0 -s 100.64.0.0/10 -j DROP
H iptables -I INPUT -j ts-input
snap "$T/before"
setup > "$T/setup.txt" 2>&1; RC=$?
t "setup 拒絕並以結束碼 3 結束" test "$RC" = 3
sed -n '/正在跑官方/,$p' "$T/setup.txt" | sed 's/^/     | /'
snap "$T/after"; t "沒有任何變更" same "$T/before" "$T/after"
H ip link del tailscale0; H iptables -D INPUT -j ts-input; H iptables -F ts-input; H iptables -X ts-input
setup --no-persist >/dev/null 2>&1; sleep 1.2; t "（對照）停用後重跑 setup 就通" stick_works
H iptables -A INPUT '!' -i tailscale0 -s 100.64.0.0/10 -j DROP
tn "（對照）只加回那條 DROP 規則就不通，證明衝突是真的" stick_works
H iptables -D INPUT 1; undo >/dev/null 2>&1
fi

sec "14. 其他衝突"
H ip addr add 10.42.137.77/24 dev eth0
setup >"$T/out2" 2>&1; t "網段重疊時拒絕（結束碼 4）" test $? = 4
H ip addr del 10.42.137.77/24 dev eth0
H ip route add 100.64.0.0/10 via 203.0.113.1
setup >"$T/out2" 2>&1; t "已有別人的 100.64.0.0/10 路由時拒絕（結束碼 4）" test $? = 4
H ip route del 100.64.0.0/10
H ip link del usb0
setup >"$T/out2" 2>&1; t "沒插隨身棒時結束碼 5" test $? = 5
plug usb0; H ip link set usb0 down
snap "$T/before"
mkdir -p "$T/fake"; printf '#!/bin/sh\ncase "$*" in *"route add"*) exit 1;; esac\nexec %s "$@"\n' "$(command -v ip)" > "$T/fake/ip"; chmod +x "$T/fake/ip"
PATH="$T/fake:$PATH" setup --no-persist >"$T/out2" 2>&1; t "中途失敗時結束碼不是 0" test $? != 0
snap "$T/after"; t "中途失敗會自動還原" same "$T/before" "$T/after"

S ip addr add 192.168.137.2/24 dev ncm0; S ip route replace default via 192.168.137.1
snap "$T/before"
setup --host-ip 192.168.137.1 --dongle-ip 192.168.137.2 >"$T/out2" 2>&1; t "改用和 Windows 相同的網段 192.168.137.0/24" test $? = 0
sleep 0.5; t "host → tailnet 節點" stick_works
undo >/dev/null 2>&1; snap "$T/after"; t "還原後完全相同" same "$T/before" "$T/after"
S ip route replace default via 10.42.137.1; S ip addr del 192.168.137.2/24 dev ncm0

if command -v iptables >/dev/null; then
sec "15. NetworkManager 模式（nmcli 是模擬的：只驗證腳本邏輯，不代表真的 NetworkManager 會照做）"
reset_fw
mkdir -p "$T/nm"; cp "$DIR/mock-nmcli" "$T/nm/nmcli"; chmod +x "$T/nm/nmcli"; ln -sf /bin/true "$T/nm/dnsmasq"
export MOCK_NM="$T/nm/state"; mkdir -p "$MOCK_NM"
nmset() { PATH="$T/nm:$PATH" setup "$@"; }
nmundo() { PATH="$T/nm:$PATH" undo; }
snap "$T/before"
nmset > "$T/setup.txt" 2>&1; RC=$?; sed 's/^/     | /' "$T/setup.txt"
t "setup 自動選 nm 模式，結束碼 0" test "$RC" = 0
grep -h 'connection add' "$MOCK_NM/log" | sed 's/^/     nmcli | /'
sleep 1.2; t "host → tailnet 節點" stick_works
t "用不到 dispatcher 就不裝" test ! -e "$TSD_ROOT/etc/NetworkManager/dispatcher.d/90-ts-dongle"
nmset >/dev/null 2>&1; t "重複執行不會多出設定檔" test "$(ls "$MOCK_NM"/con.* | wc -l)" = 1
nmundo > "$T/undo.txt" 2>&1; t "undo 結束碼 0" test $? = 0
snap "$T/after"; t "還原後完全相同" same "$T/before" "$T/after"
H iptables -P FORWARD DROP; H iptables -N DOCKER-USER; H iptables -A FORWARD -j DOCKER-USER
snap "$T/before"; nmset > "$T/setup.txt" 2>&1
t "有 Docker 時安裝 dispatcher" test -x "$TSD_ROOT/etc/NetworkManager/dispatcher.d/90-ts-dongle"
t "dispatcher 的語法正確" sh -n "$TSD_ROOT/etc/NetworkManager/dispatcher.d/90-ts-dongle"
sleep 1.2; t "有 Docker 時 host → tailnet 節點" stick_works
nmundo >/dev/null 2>&1; snap "$T/after"; t "還原後完全相同（含 Docker 的規則）" same "$T/before" "$T/after"
reset_fw; snap "$T/before"
MOCK_NO_ROUTE=1 nmset > "$T/setup.txt" 2>&1; t "設定檔的路由沒生效時，改由 dispatcher 補上" test $? = 0
MOCK_NO_ROUTE=1 nmundo >/dev/null 2>&1; snap "$T/after"; t "還原後完全相同" same "$T/before" "$T/after"
fi

printf '\n結果：%d 通過，%d 失敗\n' "$PASS" "$FAIL"
[ "$FAIL" = 0 ]
