"""測試用的假隧道：TUN <-> UDP。代替 WireGuard 的加密 UDP（這裡只做 XOR，沒有安全性）。

stick 端：固定來源埠 41641，每 20 ms 送一次 keepalive。故意送得很密，
設定過程中只要有「已轉送但還沒做 NAT」的空窗就會被抓到。
peer 端：回到最後看到的來源位址（和 Tailscale 的漫遊一樣），並把看到的外層位址寫到檔案。
"""
import fcntl
import os
import select
import socket
import struct
import sys
import time

TUNSETIFF, IFF_TUN, IFF_NO_PI = 0x400454CA, 0x0001, 0x1000


def xor(data):
    return bytes(b ^ 0x5A for b in data)


def main():
    role, ifname, bind_ip, seen_file = sys.argv[1:5]
    peer = (sys.argv[5], 41641) if role == "stick" else None

    tun = os.open("/dev/net/tun", os.O_RDWR)
    fcntl.ioctl(tun, TUNSETIFF, struct.pack("16sH22x", ifname.encode(), IFF_TUN | IFF_NO_PI))
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.bind((bind_ip, 41641))
    print("ready", flush=True)

    last_keepalive = 0.0
    while True:
        if role == "stick" and time.time() - last_keepalive > 0.02:
            last_keepalive = time.time()
            try:
                sock.sendto(b"K", peer)
            except OSError:
                pass
        readable, _, _ = select.select([tun, sock], [], [], 0.02)
        for src in readable:
            if src is tun:
                packet = os.read(tun, 2048)
                if peer:
                    try:
                        sock.sendto(b"D" + xor(packet), peer)
                    except OSError:
                        pass
            else:
                try:
                    data, addr = sock.recvfrom(4096)
                except OSError:
                    continue
                if role == "peer":
                    peer = addr
                    with open(seen_file, "w") as f:
                        f.write("%s:%d\n" % addr)
                if data[:1] == b"D":
                    try:
                        os.write(tun, xor(data[1:]))
                    except OSError:
                        pass


main()
