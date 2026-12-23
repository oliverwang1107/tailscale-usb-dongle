"""PC-side measurements for work package D, phase 2 (the PC reaches the tailnet through the stick).

  python hwtest.py --mac M adapter                  the stick's Windows adapter: address, routes, DNS
  python hwtest.py --mac M first-ping OUTDIR [--boot-already]
                                                    reboot the stick (or not: it has just been flashed), ping the
                                                    peer as soon as the stick is on the tailnet (D6)
  python hwtest.py --mac M compare N OUTDIR         N pings from the PC and N from the stick at the same time
  python hwtest.py --mac M mtu OUTDIR               DF pings: 1252/1253 bytes, then the largest size that passes
  python hwtest.py --mac M load SECS OUTDIR         4 x ping -l 1252 for SECS seconds; stacks and heap from the stick

Only ICMP echo to CONFIG_DONGLE_PING_TARGET (default 100.101.102.103): no ports or services on tailnet peers.
Reads routes (Find-NetRoute / Get-NetRoute); never changes anything on this PC. The stick's console output is
redacted (board.py -> capture.py's Redactor, D23). Raw outputs go to OUTDIR, a summary to OUTDIR/summary.json.
"""
import argparse, json, pathlib, re, subprocess, sys, threading, time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import board as dboard          # noqa: E402  (also puts bench/usb and capture.py on sys.path)
bboard = dboard.bboard
import serial                   # noqa: E402

PEER = '100.101.102.103'
SIZE_MAX_EXPECTED = 1280 - 28   # WireGuard netif MTU 1280 minus IP + ICMP headers


def host_mac(mac):
    """MAC of the host side of the USB link: B's component uses ESP_MAC_ETH (base + 3) with the local bit set."""
    b = [int(x, 16) for x in mac.split(':')]
    b[5] = (b[5] + 3) & 0xff
    b[0] |= 0x02
    return '-'.join(f'{x:02X}' for x in b)


def ps(cmd):
    r = subprocess.run(['powershell', '-NoProfile', '-Command', cmd], capture_output=True, text=True)
    return r.stdout.strip()


def adapter(mac):
    hm = host_mac(mac)
    alias = ps(f"(Get-NetAdapter | Where-Object MacAddress -eq '{hm}').Name")
    if not alias:
        return {'host_mac': hm, 'alias': None}
    q = f"'{alias}'"
    return {
        'host_mac': hm, 'alias': alias,
        'status': ps(f"(Get-NetAdapter -Name {q}).Status"),
        'ipv4': ps(f"Get-NetIPAddress -InterfaceAlias {q} -AddressFamily IPv4 -EA SilentlyContinue | "
                   f"ForEach-Object {{ \"$($_.IPAddress)/$($_.PrefixLength) $($_.PrefixOrigin)\" }}"),
        'routes': ps(f"Get-NetRoute -InterfaceAlias {q} -AddressFamily IPv4 -EA SilentlyContinue | "
                     f"ForEach-Object {{ \"$($_.DestinationPrefix) via $($_.NextHop) metric $($_.RouteMetric) "
                     f"$($_.Protocol)\" }}").splitlines(),
        'dns': ps(f"(Get-DnsClientServerAddress -InterfaceAlias {q} -AddressFamily IPv4).ServerAddresses -join ','"),
        'route_to_peer': ps(f"Find-NetRoute -RemoteIPAddress {PEER} -EA SilentlyContinue | Where-Object NextHop | "
                            f"Select-Object -First 1 | ForEach-Object {{ \"$($_.DestinationPrefix) via "
                            f"$($_.NextHop) if '$($_.InterfaceAlias)'\" }}"),
        'default_route': ps("Get-NetRoute -DestinationPrefix 0.0.0.0/0 | ForEach-Object { "
                            "\"via $($_.NextHop) if '$($_.InterfaceAlias)'\" }").splitlines(),
    }


def ping(n, size=32, df=False, wait_ms=4000, out=None):
    """Windows ping. Parsed by TTL= and time=/<N ms so that a localized Windows works too."""
    cmd = ['ping', '-n', str(n), '-l', str(size), '-w', str(wait_ms)] + (['-f'] if df else []) + [PEER]
    t0 = time.time()
    r = subprocess.run(cmd, capture_output=True)
    text = r.stdout.decode('mbcs', 'replace')
    if out:
        pathlib.Path(out).write_text(f'# {" ".join(cmd)}  started {time.strftime("%H:%M:%S", time.localtime(t0))}\n'
                                     + text, encoding='utf-8')
    times = [int(m.group(1)) for line in text.splitlines() if 'TTL=' in line
             for m in [re.search(r'[=<]\s*(\d+)\s*ms', line)] if m]
    replies = sum('TTL=' in line for line in text.splitlines())
    # one result line per request follows the header line; the first tells whether request 1 got its reply
    results = [l for l in text.splitlines()[2:] if l.strip()][:n]
    first_ok = bool(results) and 'TTL=' in results[0]
    return {'sent': n, 'replies': replies, 'loss_pct': round(100 * (n - replies) / n, 1),
            'min': min(times, default=None), 'avg': round(sum(times) / len(times), 1) if times else None,
            'max': max(times, default=None), 'first_request_answered': first_ok, 'seconds': round(time.time() - t0, 1)}


class Console:
    """The stick's TinyUSB console, kept open across re-plugs; redacted lines go to a file and a list."""

    def __init__(self, mac, path):
        self.mac, self.red, self.f = mac, dboard.Red(), open(path, 'a', encoding='utf-8')
        self.lines, self.lock, self.port, self.stop = [], threading.Lock(), None, False
        self.t0 = time.time()
        threading.Thread(target=self._run, daemon=True).start()

    def _run(self):
        while not self.stop:
            dev, _ = bboard.wait('tinyusb', 1, self.mac)
            if not dev:
                continue
            try:
                with bboard.open_port(dev, True) as s:
                    self.port = s
                    self._add(f'[hwtest] console {dev} open')
                    buf = b''
                    while not self.stop:
                        buf += s.read(4096)
                        *ls, buf = buf.split(b'\n')
                        for raw in ls:
                            self._add(self.red.line(re.sub(r'\x1b\[[0-9;]*m', '', raw.decode('utf-8', 'replace')).rstrip()))
            except (serial.SerialException, OSError) as e:
                self.port = None
                self._add(f'[hwtest] console gone ({type(e).__name__})')
                time.sleep(0.2)

    def _add(self, text):
        with self.lock:
            self.lines.append(text)
            self.f.write(f'{time.time() - self.t0:8.2f} {text}\n')
            self.f.flush()

    def send(self, line, timeout=10):
        end = time.time() + timeout
        while time.time() < end:
            p = self.port
            if p:
                try:
                    p.write(line.encode() + b'\r\n')
                    return True
                except (serial.SerialException, OSError):
                    pass
            time.sleep(0.2)
        return False

    def wait_for(self, text, timeout, start=0):
        end = time.time() + timeout
        while time.time() < end:
            with self.lock:
                for i in range(start, len(self.lines)):
                    if text in self.lines[i]:
                        return i, self.lines[i]
            time.sleep(0.05)
        return None, None

    def mark(self):
        with self.lock:
            return len(self.lines)

    def grab(self, line, prefix, settle=2.0):
        """Send a command and return the console lines starting with `prefix` that follow it."""
        m = self.mark()
        self.send(line)
        time.sleep(settle)
        with self.lock:
            return [l for l in self.lines[m:] if prefix in l]

    def close(self):
        self.stop = True
        time.sleep(0.3)
        self.f.close()


def keep_timer(con, need_s):
    """Extend the stick's boot (dead-man) timer only if it is running and would fire during the measurement.
    An image without the timer (final) must stay without it: "timer <s>" would start one."""
    h = con.grab('st', 'HEALTH', 2.0)
    m = re.search(r'recovery_timer=(\d+)s', h[-1]) if h else None
    left = int(m.group(1)) if m else 0
    if 0 < left < need_s + 60:
        con.send('timer 3600')
        return f'timer was {left} s: extended to 3600 s'
    return f'timer {left} s: left alone'


def route_ready(timeout):
    end = time.time() + timeout
    while time.time() < end:
        r = ps(f"Find-NetRoute -RemoteIPAddress {PEER} -EA SilentlyContinue | Where-Object NextHop | "
               f"Select-Object -First 1 | ForEach-Object {{ $_.DestinationPrefix }}")
        if r.strip() == '100.64.0.0/10':
            return True
        time.sleep(0.5)
    return False


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--mac', required=True)
    a.add_argument('what')
    a.add_argument('args', nargs='*')
    a.add_argument('--boot-already', action='store_true', help='first-ping: the stick has just booted, no reboot')
    o = a.parse_args()
    mac = dboard.norm(o.mac)
    if o.what == 'adapter':
        print(json.dumps(adapter(mac), indent=1, ensure_ascii=False))
        return
    out = pathlib.Path(o.args[-1])
    out.mkdir(parents=True, exist_ok=True)
    con = Console(mac, out / 'console.log')
    con.wait_for('[hwtest] console', 10)
    res = {'what': o.what, 'time': time.strftime('%Y-%m-%d %H:%M:%S'), 'adapter_before': adapter(mac)}
    try:
        if o.what == 'first-ping':
            m = 0
            if not o.boot_already:
                m = con.mark()
                con.send('reboot')
            i, line = con.wait_for('ready for forwarding', 90, m)
            res['tailnet_ready'] = line
            res['route_ready'] = route_ready(20)
            res['ping'] = ping(10, out=out / 'first_ping.txt')
            res['st'] = con.grab('st', ' dongle: ', 3.0)
            res['peers'] = [l for l in con.grab('peers', 'PEER', 2.0) if PEER in l or 'PEERS' in l]
        elif o.what == 'compare':
            n = int(o.args[0])
            res['timer'] = keep_timer(con, n)
            st0 = con.grab('st', ' FWD ')
            m = con.mark()
            con.send(f'sping {n} 32 1000')
            res['pc'] = ping(n, out=out / f'pc_ping_{n}.txt')
            i, line = con.wait_for('SPING ' + PEER + ' replies', 30, m)
            res['stick'] = line
            res['fwd_before'], res['fwd_after'] = st0, con.grab('st', ' FWD ')
            res['d6_napt_after'] = con.grab('st', ' NAPT ') + con.grab('st', ' D6 ')
        elif o.what == 'mtu':
            res['st_before'] = con.grab('st', 'LWIP')
            res['df_1252'] = ping(4, 1252, True, 2000, out / 'df_1252.txt')
            res['df_1253'] = ping(4, 1253, True, 2000, out / 'df_1253.txt')
            lo, hi = 1000, 1472             # largest DF size that passes, by bisection (2 pings per probe)
            while lo < hi:
                mid = (lo + hi + 1) // 2
                if ping(2, mid, True, 1500)['replies']:
                    lo = mid
                else:
                    hi = mid - 1
            res['df_largest'] = lo
            res['df_largest_expected'] = SIZE_MAX_EXPECTED
            res['nodf_1400'] = ping(4, 1400, False, 2000, out / 'nodf_1400.txt')
            res['st_after'] = con.grab('st', 'LWIP') + con.grab('st', ' FWD ')
        elif o.what == 'load':
            secs = int(o.args[0])
            res['timer'] = keep_timer(con, secs)
            res['stack_before'] = con.grab('stack', 'STACK ') + con.grab('stack', 'HEAP ')
            procs = [subprocess.Popen(['ping', '-n', str(secs), '-l', '1252', '-w', '2000', PEER],
                                      stdout=subprocess.PIPE) for _ in range(4)]
            time.sleep(secs / 2)
            res['stack_mid'] = con.grab('stack', 'STACK ') + con.grab('stack', 'HEAP ')
            outs = [p.communicate()[0].decode('mbcs', 'replace') for p in procs]
            (out / 'load_pings.txt').write_text('\n'.join(outs), encoding='utf-8')
            res['load_replies'] = [sum('TTL=' in l for l in t.splitlines()) for t in outs]
            res['stack_after'] = con.grab('stack', 'STACK ') + con.grab('stack', 'HEAP ')
            res['st_after'] = con.grab('st', ' ', 3.0)
        else:
            raise SystemExit(__doc__)
    finally:
        res['adapter_after'] = adapter(mac)
        con.close()
        (out / 'summary.json').write_text(json.dumps(res, indent=1, ensure_ascii=False), encoding='utf-8')
        print(json.dumps({k: v for k, v in res.items() if not k.startswith('adapter')}, indent=1, ensure_ascii=False))


if __name__ == '__main__':
    main()
