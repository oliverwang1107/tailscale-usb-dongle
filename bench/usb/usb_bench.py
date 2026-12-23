"""Throughput client for the bench server in firmware/m2_ncm (ports: main/bench_server.h).

  python usb_bench.py all --runs 3 --secs 12 --out results.jsonl
  python usb_bench.py down up both echo tunnel udpdown udpup --runs 1
  python usb_bench.py ctl "timer 600"

Mbit/s are payload (goodput). down = stick to PC, up = PC to stick.
"""
import argparse, json, socket, struct, threading, time

HOST = '192.168.77.1'

def ctl(line, timeout=2.0):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as s:
        s.settimeout(timeout)
        for _ in range(3):
            s.sendto(line.encode(), (HOST, 5000))
            try:
                return s.recv(2048).decode()
            except socket.timeout:
                pass
    raise SystemExit(f'no answer from {HOST} to {line!r}')

def tcp(port):
    s = socket.create_connection((HOST, port), timeout=5)
    s.settimeout(20)
    return s

def mbps(n, secs):
    return round(n * 8 / secs / 1e6, 3) if secs > 0 else 0.0

def down(secs):
    with tcp(5002) as s:
        s.sendall(b'%d\n' % secs)
        n, t0 = len(s.recv(65536)), time.perf_counter()     # the first block only starts the clock
        n = 0; t1 = t0
        while (d := s.recv(65536)):
            n += len(d); t1 = time.perf_counter()
    return {'down': mbps(n, t1 - t0)}

def up(secs):
    block = bytes(16384)
    with tcp(5001) as s:
        end = time.perf_counter() + secs
        while time.perf_counter() < end:
            s.sendall(block)
        s.shutdown(socket.SHUT_WR)
        n, us = map(int, s.recv(100).split())               # counted and timed on the stick
    return {'up': mbps(n, us / 1e6)}

def both(secs):
    out, err = {}, []
    def run(f):
        try: out.update(f(secs))
        except Exception as e: err.append(repr(e))
    ts = [threading.Thread(target=run, args=(f,)) for f in (down, up)]
    [t.start() for t in ts]; [t.join() for t in ts]
    if err: raise RuntimeError(err)
    out['sum'] = round(out['down'] + out['up'], 3)
    return out

def echo(secs):
    got = [0, 0.0, 0.0]
    with tcp(5003) as s:
        def rx():
            while (d := s.recv(65536)):
                now = time.perf_counter()
                if not got[1]: got[1] = now
                else: got[0] += len(d)
                got[2] = now
        t = threading.Thread(target=rx, daemon=True); t.start()
        block, sent, end = bytes(8192), 0, time.perf_counter() + secs
        while time.perf_counter() < end:
            s.sendall(block); sent += len(block)
        s.shutdown(socket.SHUT_WR); t.join()
    return {'echoed': mbps(got[0], got[2] - got[1]), 'sent_bytes': sent, 'back_bytes': got[0]}

def tunnel(secs):
    """Tunnel model: plain TCP in, 1340-byte UDP out for every 1240 bytes. Rate counts the 1240."""
    u = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    u.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
    u.bind(('', 0)); u.settimeout(0.5)
    seen, t, stop = [0, -1], [0.0, 0.0], threading.Event()
    def rx():
        while True:
            try: d = u.recv(2048)
            except socket.timeout:
                if stop.is_set(): return
                continue
            now = time.perf_counter()
            if not t[0]: t[0] = now
            else: seen[0] += 1
            t[1] = now; seen[1] = max(seen[1], struct.unpack('<I', d[:4])[0])
    th = threading.Thread(target=rx, daemon=True); th.start()
    with tcp(5004) as s:
        s.sendall(b'%d\n' % u.getsockname()[1]); s.recv(1)
        block, end = bytes(12400), time.perf_counter() + secs
        while time.perf_counter() < end:
            s.sendall(block)
        s.shutdown(socket.SHUT_WR)
        try: s.recv(1)
        except OSError: pass
    stop.set(); th.join(); u.close()
    return {'tunnel': mbps(seen[0] * 1240, t[1] - t[0]), 'lost': seen[1] - seen[0]}

def udpdown(secs, size=1472):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as u:
        u.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 1 << 20)
        u.settimeout(3)
        u.sendto(b'%d %d 0' % (size, secs), (HOST, 5006))
        n, t0, t1 = 0, 0.0, 0.0
        while True:
            d = u.recv(2048)
            if d[:4] == b'DONE':
                sent = int(d[4:].split()[0]); break
            t1 = time.perf_counter(); t0 = t0 or t1; n += 1
    return {'udpdown': mbps((n - 1) * size, t1 - t0), 'sent': sent, 'lost': sent - n, 'size': size}

def udpup(secs, size=1472, offered=12e6):
    with socket.socket(socket.AF_INET, socket.SOCK_DGRAM) as u:
        u.settimeout(2)
        u.sendto(b'RSET', (HOST, 5005)); u.recv(100)
        pad, n, t0 = bytes(size - 8), 0, time.perf_counter()
        while (now := time.perf_counter() - t0) < secs:
            if n * size * 8 / offered > now: continue
            u.sendto(b'DATA' + struct.pack('<I', n) + pad, (HOST, 5005)); n += 1
        for _ in range(5):
            time.sleep(0.5); u.sendto(b'STAT', (HOST, 5005))
            try: cnt, by, us = map(int, u.recv(100).split()); break
            except socket.timeout: pass
    return {'udpup': mbps(by, us / 1e6), 'sent': n, 'lost': n - cnt, 'size': size}

TESTS = {f.__name__: f for f in (down, up, both, echo, tunnel, udpdown, udpup)}
KEEP = ('tx_drop_full', 'tx_drop_link', 'tx_ntb_busy', 'rx_drop', 'rx_stalls', 'link_downs')

if __name__ == '__main__':
    a = argparse.ArgumentParser()
    a.add_argument('tests', nargs='+'); a.add_argument('--runs', type=int, default=3); a.add_argument('--secs', type=int, default=12)
    a.add_argument('--out'); a.add_argument('--tag', default='')
    o = a.parse_args()
    if o.tests[0] == 'ctl':
        print(ctl(o.tests[1])); raise SystemExit
    cfg = json.loads(ctl('config')); print('config', cfg)
    for name in (TESTS if o.tests == ['all'] else o.tests):
        for run in range(1, o.runs + 1):
            b = json.loads(ctl('stats')); ctl('cpu')
            try: r = TESTS[name](o.secs)
            except (OSError, RuntimeError, ValueError) as e: r = {'error': repr(e)}
            cpu = ctl('cpu'); e = json.loads(ctl('stats'))
            r |= {k: e[k] - b[k] for k in KEEP if e[k] != b[k]}
            r |= {'tx_queue_peak': e['tx_queue_peak'], 'heap_min': e['heap_min'], 'cpu': cpu}
            print(f'{o.tag} {name} #{run}', r, flush=True)
            if o.out:
                with open(o.out, 'a') as f:
                    f.write(json.dumps({'tag': o.tag, 'test': name, 'run': run, 'secs': o.secs, 'config': cfg, 'result': r}) + '\n')
            time.sleep(0.5)
