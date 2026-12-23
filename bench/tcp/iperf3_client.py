"""Minimal iperf3 TCP client (one stream), Python 3 standard library only, so nothing has to be downloaded
on this PC. Speaks the control protocol of ESnet iperf3 to a normal `iperf3 -s` that the user started.

    python iperf3_client.py 100.101.102.103 --probe              # is this an iperf3 server?
    python iperf3_client.py 100.101.102.103 --dir up --runs 3 --seconds 10 [--json out.json]
    python iperf3_client.py 100.101.102.103 --dir down ...

mbps is payload measured by the RECEIVING side: the server's own result for up, this program for down.
"""
import argparse, json, os, socket, struct, sys, time
sys.stdout.reconfigure(encoding='utf-8', errors='replace')

START, RUNNING, END, PARAMS, STREAMS, RESULTS, DISPLAY, DONE = 1, 2, 4, 9, 10, 13, 14, 16
NAMES = {255: 'server busy (ACCESS_DENIED)', 254: 'SERVER_ERROR', 11: 'SERVER_TERMINATE'}

p = argparse.ArgumentParser()
p.add_argument('host'); p.add_argument('--port', type=int, default=5201)
p.add_argument('--probe', action='store_true'); p.add_argument('--dir', choices=['up', 'down'], default='up')
p.add_argument('--seconds', type=int, default=10); p.add_argument('--runs', type=int, default=3)
p.add_argument('--json')
a = p.parse_args()

def exact(s, n):
    b = b''
    while len(b) < n:
        d = s.recv(n - len(b))
        if not d: raise OSError(f'closed by the server after {len(b)} of {n} bytes')
        b += d
    return b

def expect(s, *want):
    while True:
        st = exact(s, 1)[0]
        if st == want[-1]: return
        if st not in want: raise OSError(f'server state {st} {NAMES.get(st, "")}, expected {want[-1]}')

def send_json(s, o): b = json.dumps(o).encode(); s.sendall(struct.pack('!I', len(b)) + b)
def recv_json(s): return json.loads(exact(s, struct.unpack('!I', exact(s, 4))[0]))

def run(down):
    r = {'dir': 'down' if down else 'up'}
    cookie = os.urandom(18).hex().encode() + b'\0'
    with socket.create_connection((a.host, a.port), timeout=10) as c:
        c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
        c.sendall(cookie); expect(c, PARAMS)
        if a.probe: return 'iperf3 server: yes'
        o = dict(tcp=True, omit=0, time=a.seconds, num=0, blockcount=0, parallel=1, len=131072,
                 pacing_timer=1000, client_version='3.12')
        if down: o['reverse'] = True
        send_json(c, o); expect(c, STREAMS)
        with socket.create_connection((a.host, a.port), timeout=10) as d:
            d.sendall(cookie); expect(c, START, RUNNING)
            try: r['mss'] = d.getsockopt(socket.IPPROTO_TCP, 4)
            except OSError: r['mss'] = None
            d.settimeout(0.5); n = 0; last = t0 = time.perf_counter(); gap = 0.0; block = b'\x5a' * 16384
            while (now := time.perf_counter()) - t0 < a.seconds:
                try: k = len(d.recv(65536)) if down else d.send(block)
                except socket.timeout: k = 0
                if k: now = time.perf_counter(); gap = max(gap, now - last); last = now; n += k
            sec = time.perf_counter() - t0; gap = max(gap, time.perf_counter() - last)
            c.settimeout(30); c.sendall(bytes([END]))
            if down:                                   # keep draining so the server can finish
                d.setblocking(False)
            def drain():
                try:
                    while down and d.recv(65536): pass
                except OSError: pass
            c.settimeout(0.2); t = time.perf_counter()
            while True:
                drain()
                try: st = c.recv(1)
                except socket.timeout:
                    if time.perf_counter() - t > 30: raise OSError('server did not finish the test within 30 s')
                    continue
                if st and st[0] == RESULTS: break
                raise OSError(f'unexpected end state {st!r}')
            c.settimeout(20)
            send_json(c, dict(cpu_util_total=0, cpu_util_user=0, cpu_util_system=0, sender_has_retransmits=0,
                              streams=[dict(id=1, bytes=n, retransmits=-1, jitter=0, errors=0, packets=0,
                                            start_time=0, end_time=sec)]))
            srv = recv_json(c)['streams'][0]
            expect(c, DISPLAY); c.sendall(bytes([DONE]))
    got = n if down else srv['bytes']; dur = sec if down else (srv.get('end_time') or sec)
    r.update(received=got, seconds=round(dur, 2), mbps=round(got * 8 / dur / 1e6, 2), longest_stall_ms=round(gap * 1000),
             server_retransmits=srv.get('retransmits') if down else None)
    return r

out, bad = [], 0
for i in range(1 if a.probe else a.runs):
    if i: time.sleep(1.5)                              # the server re-opens its socket between tests
    try: r = run(a.dir == 'down')
    except (OSError, ValueError, KeyError) as e: r = {'dir': a.dir, 'error': f'{type(e).__name__}: {e}'}; bad = 1
    out.append(r); print(r, flush=True)
if a.json: json.dump(out, open(a.json, 'w'), indent=1)
sys.exit(bad)
