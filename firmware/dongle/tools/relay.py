"""Test-only UDP relay on the PC (work package D, phase 4 part 3): the stick's WireGuard data crosses USB twice,
as in the product. Standard library only, no administrator rights, no firewall change.

  python relay.py PEER_IP PEER_PORT [--seconds 60] [--stick 192.168.78.1] [--json out.json]

1. Sends one byte to the stick's port 51820 from socket A first (so that Windows treats the stick's datagrams
   as replies), prints A's port. Then, on the stick: "relay 192.168.78.2 <that port>".
2. Datagrams from the stick (192.168.78.1:51820) to A go out of socket B to PEER_IP:PEER_PORT (the peer's
   WireGuard endpoint, which the stick's "relay" command prints); anything the peer sends back to B goes to the
   stick through A. Nothing else is forwarded: other sources are counted and dropped.
3. Stops after --seconds and prints the counts.
"""
import argparse, json, select, socket, sys, time

a = argparse.ArgumentParser()
a.add_argument('peer_ip'); a.add_argument('peer_port', type=int)
a.add_argument('--seconds', type=float, default=60)
a.add_argument('--stick', default='192.168.78.1'); a.add_argument('--stick-port', type=int, default=51820)
a.add_argument('--json')
o = a.parse_args()
stick, peer = (o.stick, o.stick_port), (o.peer_ip, o.peer_port)

sa = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)       # USB side
sb = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)       # peer side
for s in (sa, sb):
    s.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 1 << 20)
sa.sendto(b'\0', stick)                                     # the PC speaks first; implicit bind
print(f'RELAY_PORT {sa.getsockname()[1]}', flush=True)

c = dict(stick_to_peer=0, stick_to_peer_bytes=0, peer_to_stick=0, peer_to_stick_bytes=0, other_dropped=0, errors=0)
end, t_first, t_last = time.time() + o.seconds, None, None
while time.time() < end:
    r, _, _ = select.select([sa, sb], [], [], 0.5)
    for s in r:
        try:
            data, src = s.recvfrom(2048)
        except OSError:
            c['errors'] += 1
            continue
        try:
            if s is sa and src == stick:
                sb.sendto(data, peer)
                c['stick_to_peer'] += 1; c['stick_to_peer_bytes'] += len(data)
                t_first = t_first or time.time(); t_last = time.time()
            elif s is sb and src == peer:
                sa.sendto(data, stick)
                c['peer_to_stick'] += 1; c['peer_to_stick_bytes'] += len(data)
            else:
                c['other_dropped'] += 1
        except OSError:
            c['errors'] += 1
c['active_s'] = round(t_last - t_first, 1) if t_first else 0
print('RELAY_DONE', json.dumps(c), flush=True)
if o.json:
    json.dump(c, open(o.json, 'w'), indent=1)
