"""D30 measurements from the PC (work package D, phase 3). Reads only; ICMP echo to the peer only.

  python mtutest.py --mac M OUTDIR

Order matters: Windows caches the path MTU it learns from "fragmentation needed" (netsh ... destinationcache), so
the non-DF 1400 ping runs first, before any DF ping, and once more at the end.
"""
import argparse, json, pathlib, subprocess, sys, time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import board as dboard          # noqa: E402
import hwtest                   # noqa: E402

FRAG_TEXT = ('needs to be fragmented', '需要分段', 'DF')   # English / zh-TW Windows


def ping_raw(n, size, df, out):
    cmd = ['ping', '-n', str(n), '-l', str(size), '-w', '2000'] + (['-f'] if df else []) + [hwtest.PEER]
    r = subprocess.run(cmd, capture_output=True)
    text = r.stdout.decode('mbcs', 'replace')
    pathlib.Path(out).write_text(f'# {" ".join(cmd)}  {time.strftime("%H:%M:%S")}\n' + text, encoding='utf-8')
    lines = [l for l in text.splitlines()[2:] if l.strip()][:n]
    return {'size': size, 'df': df, 'replies': sum('TTL=' in l for l in lines),
            'frag_needed_reported': sum(any(k in l for k in FRAG_TEXT) and 'TTL=' not in l for l in lines),
            'timeouts': sum(('timed out' in l or '逾時' in l) for l in lines), 'sent': n}


def ps(cmd):
    return subprocess.run(['powershell', '-NoProfile', '-Command', cmd], capture_output=True, text=True).stdout.strip()


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--mac', required=True)
    a.add_argument('out')
    o = a.parse_args()
    mac, out = dboard.norm(o.mac), pathlib.Path(o.out)
    out.mkdir(parents=True, exist_ok=True)
    ad = hwtest.adapter(mac)
    alias = ad.get('alias')
    res = {'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'adapter': ad}
    res['if_mtu'] = ps(f"(Get-NetIPInterface -InterfaceAlias '{alias}' -AddressFamily IPv4).NlMtu") if alias else None
    con = hwtest.Console(mac, out / 'console.log')
    con.wait_for('[hwtest] console', 10)
    try:
        res['counters_before'] = con.grab('st', ' MTU ', 2.5) + con.grab('st', 'DHCPS', 2.5)
        res['nodf_1400_first'] = ping_raw(4, 1400, False, out / 'nodf_1400_first.txt')
        res['df_1252'] = ping_raw(4, 1252, True, out / 'df_1252.txt')
        res['df_1253'] = ping_raw(4, 1253, True, out / 'df_1253.txt')
        res['df_1400'] = ping_raw(4, 1400, True, out / 'df_1400.txt')
        res['nodf_1400_after'] = ping_raw(4, 1400, False, out / 'nodf_1400_after.txt')
        res['pmtu_cache'] = ps(f"netsh interface ipv4 show destinationcache address={hwtest.PEER}")
        res['regression_120'] = hwtest.ping(120, out=out / 'ping_120.txt')
        res['counters_after'] = con.grab('st', ' MTU ', 2.5) + con.grab('st', ' FWD ', 2.5) + \
            con.grab('st', 'LWIP', 2.5) + con.grab('st', 'HEALTH', 2.5)
    finally:
        con.close()
        (out / 'summary.json').write_text(json.dumps(res, indent=1, ensure_ascii=False), encoding='utf-8')
        print(json.dumps({k: v for k, v in res.items() if k != 'adapter'}, indent=1, ensure_ascii=False))


if __name__ == '__main__':
    main()
