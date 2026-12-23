"""Phase-4 throughput run (work package D): iperf3 to the one peer the user allowed, with the stick's perf counters.

  python tput.py --mac M --dir up|down [--runs 3] [--seconds 10] [--label X] OUTDIR

Per run: "perf start" on the stick's console, ping 1/s to the peer in parallel, one iperf3 test
(bench/tcp/iperf3_client.py, port 5201 only), "perf show". Never two throughput tests at once. Writes
OUTDIR/<label>_<dir>.json and the console lines; prints a summary. Reads the PC's state only.
"""
import argparse, json, pathlib, re, subprocess, sys, threading, time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import board as dboard          # noqa: E402
import hwtest                   # noqa: E402

CLIENT = HERE.parents[2] / 'bench' / 'tcp' / 'iperf3_client.py'


def ping_bg(n, out):
    r = {}

    def run():
        cmd = ['ping', '-n', str(n), '-w', '1000', hwtest.PEER]
        text = subprocess.run(cmd, capture_output=True).stdout.decode('mbcs', 'replace')
        out.write_text(text, encoding='utf-8')
        t = [int(m.group(1)) for l in text.splitlines() if 'TTL=' in l for m in [re.search(r'[=<]\s*(\d+)\s*ms', l)] if m]
        r.update(sent=n, replies=len(t), avg=round(sum(t) / len(t), 1) if t else None, max=max(t, default=None))
    th = threading.Thread(target=run, daemon=True)
    th.start()
    return th, r


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--mac', required=True)
    a.add_argument('--dir', choices=['up', 'down'], required=True)
    a.add_argument('--runs', type=int, default=3)
    a.add_argument('--seconds', type=int, default=10)
    a.add_argument('--label', default='run')
    a.add_argument('--no-ping', action='store_true')
    a.add_argument('out')
    o = a.parse_args()
    out = pathlib.Path(o.out)
    out.mkdir(parents=True, exist_ok=True)
    tag = f'{o.label}_{o.dir}'
    con = hwtest.Console(dboard.norm(o.mac), out / f'{tag}_console.log')
    res = {'label': o.label, 'dir': o.dir, 'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'runs': []}
    try:
        if con.wait_for('[hwtest] console', 15)[0] is None:
            raise SystemExit('stick console not found')
        time.sleep(0.5)
        for i in range(o.runs):
            if i:
                time.sleep(1.5)                     # the server re-opens its socket between tests
            con.grab('perf start', 'PERF started', 0.8)
            th, pr = (None, {}) if o.no_ping else ping_bg(o.seconds, out / f'{tag}_{i}_ping.txt')
            jf = out / f'{tag}_{i}_iperf.json'
            subprocess.run([sys.executable, str(CLIENT), hwtest.PEER, '--dir', o.dir, '--seconds', str(o.seconds),
                            '--runs', '1', '--json', str(jf)], capture_output=True, timeout=o.seconds + 60)
            if th:
                th.join(15)
            lines = con.grab('perf show', '', 2.5)
            (out / f'{tag}_{i}_perf.txt').write_text('\n'.join(lines) + '\n', encoding='utf-8')
            try:
                ip = json.loads(jf.read_text())[0]
            except (OSError, ValueError, IndexError):
                ip = {'error': 'no result'}
            run = {'iperf': ip, 'ping': pr, 'perf': [l for l in lines if 'PERF' in l or 'HEAP' in l]}
            res['runs'].append(run)
            print(f"{tag} run {i}: {ip.get('mbps', ip.get('error'))} Mbit/s stall {ip.get('longest_stall_ms')} ms "
                  f"retr {ip.get('server_retransmits')} | ping {pr.get('replies')}/{pr.get('sent')} avg {pr.get('avg')} "
                  f"max {pr.get('max')}", flush=True)
    finally:
        con.close()
        (out / f'{tag}.json').write_text(json.dumps(res, indent=1, ensure_ascii=False), encoding='utf-8')
    m = [r['iperf'].get('mbps') for r in res['runs'] if r['iperf'].get('mbps')]
    if m:
        print(f'{tag}: mean {sum(m) / len(m):.2f} Mbit/s, min {min(m)}, max {max(m)} over {len(m)} runs')


if __name__ == '__main__':
    main()
