"""How long does a small packet take while a large transfer runs through the stick? Python 3 standard library, Windows,
no administrator rights. Needs `iperf3 -s` on the peer and a peer that answers ping. Takes about one minute.

    python latency_under_load.py PEER                       # idle, then download and upload, twice
    python latency_under_load.py PEER --also 192.168.137.2  # the stick itself at the same time: splits the delay
    python latency_under_load.py PEER --json out.json

The transfer is iperf3_client.py (one TCP stream) in a process of its own, so its numbers compare with earlier runs.
The interactive connection is stood in for by ICMP echo, 20 per second on a fixed schedule: a slow answer does not hold
back the next one, so slow moments are not under-counted. A ping passes the same queues and the same tunnel as an SSH
packet, twice, like a key press and its echo.

What it does not show: ping is not TCP. A lost SSH packet is sent again only after 200 ms or more, a lost ping is just
counted (as TIMEOUT_MS in the percentiles). The time sshd and the shell need is not included, and a system on the way
may treat ICMP differently from TCP.
"""
import argparse, ctypes, json, os, socket, subprocess, sys, tempfile, threading, time

INTERVAL = 0.05         # s between pings to one address
TIMEOUT_MS = 2000
WORKERS = round(TIMEOUT_MS / 1000 / INTERVAL) + 1       # one thread per ping under way: none starts late, even if all are lost
SETTLE = 2.0            # s after the start of the transfer program that are not counted: its start, TCP slow start
HERE = os.path.dirname(os.path.abspath(__file__))


class Pinger:
    """Pings `host` until stop(). samples: (time sent, ms or None if lost)."""

    def __init__(self, host):
        self.host = host
        self.addr = int.from_bytes(socket.inet_aton(socket.gethostbyname(host)), 'little')
        self.dll = ctypes.WinDLL('iphlpapi')
        self.dll.IcmpCreateFile.restype = ctypes.c_void_p
        self.dll.IcmpCloseHandle.argtypes = [ctypes.c_void_p]
        self.dll.IcmpSendEcho.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_uint16,
                                          ctypes.c_void_p, ctypes.c_void_p, ctypes.c_uint32, ctypes.c_uint32]
        self.samples, self.lock, self.end = [], threading.Lock(), threading.Event()
        self.t0 = time.perf_counter()
        self.threads = [threading.Thread(target=self.work, args=(k,), daemon=True) for k in range(WORKERS)]
        for t in self.threads:
            t.start()

    def work(self, k):
        handle = self.dll.IcmpCreateFile()
        reply = ctypes.create_string_buffer(256)
        n = k
        while not self.end.wait(max(0.0, self.t0 + n * INTERVAL - time.perf_counter())):
            t = time.perf_counter()
            ok = self.dll.IcmpSendEcho(handle, self.addr, b'k' * 48, 48, None, reply, len(reply), TIMEOUT_MS)
            ms = (time.perf_counter() - t) * 1000
            # ICMP_ECHO_REPLY: address, status (0 = answered), ...
            ok = ok and int.from_bytes(reply.raw[4:8], 'little') == 0
            with self.lock:
                self.samples.append((t, ms if ok else None))
            n += WORKERS
        self.dll.IcmpCloseHandle(handle)

    def between(self, a, b):
        with self.lock:
            return [ms for t, ms in self.samples if a <= t < b]

    def stop(self):
        self.end.set()
        for t in self.threads:
            t.join(TIMEOUT_MS / 1000 + 1)


def percentile(values, q):
    """Nearest rank: the smallest value that at least q percent of the samples do not exceed."""
    v = sorted(values)
    return v[max(0, -(-len(v) * q // 100) - 1)]


def summary(samples):
    v = [TIMEOUT_MS if ms is None else ms for ms in samples]
    if not v:
        return dict(n=0, lost=0, median=None, p95=None, max=None)
    return dict(n=len(v), lost=samples.count(None), median=round(percentile(v, 50), 1), p95=round(percentile(v, 95), 1),
                max=round(max(v), 1))


def transfer(host, port, direction, seconds):
    """Runs one iperf3 test. Returns its result and the time span that lies inside the transfer."""
    fd, path = tempfile.mkstemp(suffix='.json')
    os.close(fd)
    try:
        t = time.perf_counter()
        subprocess.run([sys.executable, os.path.join(HERE, 'iperf3_client.py'), host, '--port', str(port), '--dir', direction,
                        '--runs', '1', '--seconds', str(seconds), '--json', path], stdout=subprocess.DEVNULL, check=False)
        took = time.perf_counter() - t
        with open(path) as f:
            text = f.read()
        r = json.loads(text)[0] if text else {'error': 'iperf3_client.py gave no result'}
    finally:
        os.unlink(path)
    # The transfer began at most `took - seconds` after t, so [t + that, t + seconds] is inside it
    r['setup_s'] = round(took - seconds, 2)
    return r, (t + max(SETTLE, took - seconds), t + seconds)


def main():
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument('host')
    p.add_argument('--port', type=int, default=5201)
    p.add_argument('--also', action='append', default=[], metavar='ADDRESS', help='ping this one too (can be repeated)')
    p.add_argument('--seconds', type=int, default=12, help='length of one transfer (default 12)')
    p.add_argument('--rounds', type=int, default=2)
    p.add_argument('--json')
    a = p.parse_args()
    if a.seconds <= SETTLE + 1:
        p.error(f'--seconds must be more than {SETTLE + 1:.0f}')

    pingers = [Pinger(h) for h in [a.host] + a.also]
    spans, runs = {'idle': [], 'down': [], 'up': []}, []
    time.sleep(0.5)
    t = time.perf_counter()
    time.sleep(max(2, a.seconds - SETTLE))
    spans['idle'].append((t, time.perf_counter()))
    for _ in range(a.rounds):
        for d in ('down', 'up'):
            r, span = transfer(a.host, a.port, d, a.seconds)
            runs.append(r)
            if 'error' in r:
                print(f'{d}: {r["error"]}', flush=True)
            elif span[1] - span[0] < 1:
                print(f'{d}: the transfer started too late ({r["setup_s"]} s), its pings are not counted', flush=True)
            else:
                spans[d].append(span)
            time.sleep(1.5)                                 # the server re-opens its socket; the queues run empty
    time.sleep(TIMEOUT_MS / 1000)
    for g in pingers:
        g.stop()

    result = {'transfers': runs, 'ping': {}}
    print(f'\n{"ping to":<16} {"load":<5} {"n":>4} {"lost":>4} {"median":>7} {"p95":>7} {"max":>7}   added (median / p95)')
    for g in pingers:
        rows = {k: summary([ms for s in v for ms in g.between(*s)]) for k, v in spans.items()}
        result['ping'][g.host] = rows
        for k, s in rows.items():
            if not s['n']:
                print(f'{g.host:<16} {k:<5}    0')
                continue
            added = '' if k == 'idle' or not rows['idle']['n'] else \
                f'   {s["median"] - rows["idle"]["median"]:+.0f} / {s["p95"] - rows["idle"]["p95"]:+.0f} ms'
            print(f'{g.host:<16} {k:<5} {s["n"]:>4} {s["lost"]:>4} {s["median"]:>7.1f} {s["p95"]:>7.1f} {s["max"]:>7.1f}{added}')
    for d in ('down', 'up'):
        v = [r['mbps'] for r in runs if r.get('dir') == d and 'mbps' in r]
        if v:
            print(f'transfer {d:<5} ' + ' '.join(f'{x:.2f}' for x in v) + f' Mbps, longest stall '
                  f'{max(r["longest_stall_ms"] for r in runs if r.get("dir") == d and "mbps" in r)} ms')
    if a.json:
        with open(a.json, 'w') as f:
            json.dump(result, f, indent=1)
    return 1 if any('error' in r for r in runs) or not all(spans.values()) else 0


if __name__ == '__main__':
    sys.stdout.reconfigure(encoding='utf-8', errors='replace')
    sys.exit(main())
