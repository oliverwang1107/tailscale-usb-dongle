"""TCP speed test client, runs on this PC. The peer must be running tcp_server.py, started by the user.

    python tcp_client.py 100.101.102.103 [--seconds 20] [--runs 3] [--json result.json]

Speeds are payload Mbit/s measured by the receiving side. Exit code 1 if any run fails or stalls.
"""
import argparse, json, socket, sys, time

sys.stdout.reconfigure(encoding='utf-8', errors='replace')      # Windows error texts are localized

p = argparse.ArgumentParser()
p.add_argument('host'); p.add_argument('--port', type=int, default=5201)
p.add_argument('--seconds', type=int, default=20); p.add_argument('--runs', type=int, default=3)
p.add_argument('--json')
a = p.parse_args()

def run(up):
    r = {'direction': 'up' if up else 'down'}
    t = time.perf_counter()
    with socket.create_connection((a.host, a.port), timeout=10) as s:
        r['connect_ms'] = round((time.perf_counter() - t) * 1000, 1)
        try: r['mss'] = s.getsockopt(socket.IPPROTO_TCP, 4)          # TCP_MAXSEG on Windows
        except OSError: r['mss'] = None
        s.settimeout(15)                                             # no progress for 15 s = stalled
        if up:
            s.sendall(b'U'); end = time.perf_counter() + a.seconds
            while time.perf_counter() < end: s.sendall(b'\x5a' * 16384)
            s.shutdown(socket.SHUT_WR)
            s.settimeout(60)                                         # let the queued data drain
            n, sec = s.recv(100).split(); n, sec = int(n), float(sec)
        else:
            s.sendall(b'D' + bytes([min(60, a.seconds)])); n, t0, gap = 0, None, 0.0
            last = None
            while (d := s.recv(65536)):
                now = time.perf_counter(); t0 = t0 or now
                gap = max(gap, now - (last or now)); last = now; n += len(d)
            sec = last - t0 if t0 else 0; r['longest_gap_ms'] = round(gap * 1000)
    r.update(bytes=n, seconds=round(sec, 2), mbps=round(n * 8 / sec / 1e6, 2) if sec else 0)
    return r

out, bad = [], 0
for up in (True, False):
    for i in range(a.runs):
        try: r = run(up)
        except (OSError, ValueError) as e: r = {'direction': 'up' if up else 'down', 'error': repr(e)}
        bad += 'error' in r or not r['bytes']; out.append(r); print(r, flush=True)
if a.json: json.dump(out, open(a.json, 'w'), indent=1)
sys.exit(1 if bad else 0)
