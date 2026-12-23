"""Phase-4 end check (work package D): alternating TCP load through the stick for MINUTES, no reboot.

  python soak.py --mac M [--minutes 20] [--also HOST ...] OUTDIR

iperf3 to the one allowed peer (port 5201): 10 s upload, 10 s download, alternating, 1.5 s apart (never two at
once). Ping 1/s to the peer the whole time, and to every --also host (the stick, the router): a transfer below 80 % of
the median is listed with the worst ping to each of them during it, which tells the stick from the network. Every 5 minutes and at the end: the stick's HEALTH/HEAP/USB counters
and task stack minimums. Writes OUTDIR/soak.json and the console log.
"""
import argparse, json, pathlib, re, subprocess, sys, threading, time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import board as dboard          # noqa: E402
import hwtest                   # noqa: E402

CLIENT = HERE.parents[2] / 'bench' / 'tcp' / 'iperf3_client.py'

a = argparse.ArgumentParser()
a.add_argument('--mac', required=True)
a.add_argument('--minutes', type=float, default=20)
a.add_argument('--also', action='append', default=[], help='also ping this host')
a.add_argument('out')
o = a.parse_args()
out = pathlib.Path(o.out)
out.mkdir(parents=True, exist_ok=True)
con = hwtest.Console(dboard.norm(o.mac), out / 'console.log')
res = {'start': time.strftime('%Y-%m-%d %H:%M:%S'), 'tests': [], 'snapshots': []}
n_ping = int(o.minutes * 60) + 30
T0 = time.time()
pings = {}                      # host -> [(seconds since T0, ms or None)]


def pinger(host, path):
    """One line per second; the time in front is when the answer (or the timeout) came."""
    with open(path, 'w', encoding='utf-8') as f, \
            subprocess.Popen(['ping', '-n', str(n_ping), '-w', '1000', host], stdout=subprocess.PIPE) as p:
        for n, raw in enumerate(p.stdout):
            text, now = raw.decode('mbcs', 'replace').rstrip(), time.time() - T0
            f.write(f'{now:8.1f} {text}\n')
            m = re.search(r'[=<]\s*(\d+)\s*ms', text) if 'TTL=' in text else None
            if m or (1 < n and len(pings[host]) < n_ping):
                pings[host].append((now, int(m.group(1)) if m else None))


def ping_summary(host, a=0, b=1e9):
    got = [ms for s, ms in pings[host] if a <= s <= b]
    ok = sorted(ms for ms in got if ms is not None)
    return {'sent': len(got), 'replies': len(ok), 'avg': round(sum(ok) / len(ok), 1) if ok else None,
            'median': ok[len(ok) // 2] if ok else None, 'max': ok[-1] if ok else None}


def snap(tag):
    lines = con.grab('st', '', 2.0) + con.grab('stack', 'STACK', 2.0)
    res['snapshots'].append({'tag': tag, 'time': time.strftime('%H:%M:%S'),
                             'lines': [l for l in lines if any(k in l for k in ('HEALTH', 'HEAP', 'USB tx', 'FWD',
                                                                                 'STACK', 'NAPT', 'LWIP', 'WIN', 'UPLINK', 'DNS',
                                                                                 'NVS'))]})


try:
    if con.wait_for('[hwtest] console', 15)[0] is None:
        raise SystemExit('stick console not found')
    time.sleep(0.5)
    th = []
    for host in [hwtest.PEER] + o.also:
        pings[host] = []
        th.append(threading.Thread(target=pinger, args=(host, out / f'ping_{host}.txt'), daemon=True))
        th[-1].start()
    snap('start')
    t0 = time.time()
    end = t0 + o.minutes * 60
    next_snap = t0 + 300
    i = 0
    while time.time() < end:
        d = 'up' if i % 2 == 0 else 'down'
        jf = out / f'test_{i:03d}_{d}.json'
        began = time.time() - T0
        subprocess.run([sys.executable, str(CLIENT), hwtest.PEER, '--dir', d, '--seconds', '10', '--runs', '1',
                        '--json', str(jf)], capture_output=True, timeout=90)
        try:
            r = json.loads(jf.read_text())[0]
        except (OSError, ValueError, IndexError):
            r = {'dir': d, 'error': 'no result'}
        r['t'], r['span'] = round(time.time() - t0), [round(began, 1), round(time.time() - T0, 1)]
        res['tests'].append(r)
        print(f"{r['t']:5d}s {d:4s} {r.get('mbps', r.get('error'))}", flush=True)
        i += 1
        if time.time() >= next_snap:
            snap(f'{round(time.time() - t0)}s')
            next_snap += 300
        time.sleep(1.5)
    snap('end')
    for x in th:
        x.join(n_ping + 10)
finally:
    con.close()
    res['ping'] = {h: ping_summary(h) for h in pings}
    for d in ('up', 'down'):
        m = [x['mbps'] for x in res['tests'] if x.get('dir') == d and x.get('mbps')]
        res[f'{d}_mbps'] = {'n': len(m), 'mean': round(sum(m) / len(m), 2) if m else None,
                            'min': min(m, default=None), 'max': max(m, default=None)}
    typical = {d: sorted(x['mbps'] for x in res['tests'] if x.get('dir') == d and x.get('mbps')) for d in ('up', 'down')}
    res['slow'] = [{'t': x['t'], 'dir': x['dir'], 'mbps': x['mbps'], 'ping': {h: ping_summary(h, *x['span']) for h in pings}}
                   for x in res['tests'] if x.get('mbps')
                   and x['mbps'] < 0.8 * typical[x['dir']][len(typical[x['dir']]) // 2]]
    res['errors'] = sum(1 for x in res['tests'] if 'error' in x)
    (out / 'soak.json').write_text(json.dumps(res, indent=1, ensure_ascii=False), encoding='utf-8')
    print(json.dumps({k: res[k] for k in ('up_mbps', 'down_mbps', 'errors', 'ping', 'slow')}, indent=1))
