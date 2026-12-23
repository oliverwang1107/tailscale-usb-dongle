"""Read the board's serial log for a limited time; redact before anything is printed or saved.

Usage: python capture.py COM4 180 logs/run1.log [--reset] [--until TEXT]
Only redacted text reaches the disk or the screen.
"""
import argparse, ipaddress, pathlib, re, sys, time
import serial

ROOT = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'tools'))
from gen_secrets import load_env  # noqa: E402

PRIVATE = [ipaddress.ip_network(n) for n in
           ('10.0.0.0/8', '172.16.0.0/12', '192.168.0.0/16', '100.64.0.0/10', '127.0.0.0/8', '0.0.0.0/8', '255.0.0.0/8')]
NAME = re.compile(r'(?:peer|added|removed|evict|for|to|of|dropping|offline|online|add):? '
                  r'([A-Za-z0-9][\w-]*(?:\.[\w-]+)*\.ts\.net|[A-Za-z0-9][\w-]*(?= \(100\.))', re.I)
FIELD = re.compile(r'( - (?:Domain|\w*Name|\w*URL) \(string\): ).*')


class Redactor:
    def __init__(self):
        env = load_env(ROOT / 'secrets' / 'tailnet.env')
        words = {v for k, v in env.items() if k in ('WIFI_SSID', 'WIFI_PASSWORD', 'TS_AUTHKEY') and v}
        words |= {p for p in env.get('TS_AUTHKEY', '').split('-') if len(p) >= 8}
        self.words = sorted(words, key=len, reverse=True)
        self.peers = {}

    def ip(self, m):
        try:
            a = ipaddress.ip_address(m.group(0))
        except ValueError:
            return m.group(0)
        return m.group(0) if any(a in n for n in PRIVATE) else '<public-ip>'

    def line(self, s):
        for w in self.words:
            s = s.replace(w, '***')
        s = re.sub(r'tskey-[\w-]+', '***', s)
        for m in NAME.finditer(s):
            full = m.group(1).rstrip('.')
            for n in {full, full.split('.')[0]}:
                if len(n) > 2 and n not in ('esp32-tail-dev',):
                    self.peers.setdefault(n, f'<peer{len(self.peers) + 1}>')
        for n in sorted(self.peers, key=len, reverse=True):
            s = re.sub(r'(?<![\w-])' + re.escape(n) + r'(?![\w-])', self.peers[n], s)
        s = re.sub(r'(bytes \(hex\): ).*', r'\1<redacted>', s)
        s = re.sub(r'[\w-]+\.ts\.net', '<tailnet>', s)
        s = re.sub(r'[\w.+-]+@[\w.-]+', '<account>', s)
        s = FIELD.sub(r'\1<redacted>', s)
        s = re.sub(r'(nodekey|discokey|mkey|challenge):?\s*[0-9a-f]{8,}', r'\1:<key>', s)
        s = re.sub(r'\b(?:[0-9a-f]{2}:){5}[0-9a-f]{2}\b', '<mac>', s, flags=re.I)
        s = re.sub(r'\b\d{1,3}(?:\.\d{1,3}){3}\b', self.ip, s)
        s = re.sub(r'\b(?:2[0-9a-f]{3}):[0-9a-f:]{4,}', '<public-ip6>', s, flags=re.I)
        return s


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('port')
    ap.add_argument('seconds', type=float)
    ap.add_argument('out')
    ap.add_argument('--reset', action='store_true', help='reset the chip through RTS first')
    ap.add_argument('--until', help='stop 5 s after a line containing this text')
    ap.add_argument('--quiet', action='store_true')
    a = ap.parse_args()
    red = Redactor()
    out = pathlib.Path(a.out)
    out.parent.mkdir(parents=True, exist_ok=True)
    port = serial.Serial()
    port.port, port.baudrate, port.timeout = a.port, 115200, 0.5
    port.dtr = port.rts = False  # opening must not reset the chip or enter download mode
    port.open()
    if a.reset:
        # usbser.sys only sends a new RTS state together with a DTR write (esptool does the same)
        port.rts = True
        port.dtr = port.dtr
        time.sleep(0.2)
        port.rts = False
        port.dtr = port.dtr
    end, buf, start = time.time() + a.seconds, b'', time.time()
    with out.open('w', encoding='utf-8') as f:
        while time.time() < end:
            try:
                buf += port.read(4096)
            except serial.SerialException as e:
                f.write(f'[capture] port lost: {type(e).__name__}\n')
                port.close()
                time.sleep(1)
                try:
                    port.open()
                except serial.SerialException:
                    pass
                continue
            *lines, buf = buf.split(b'\n')
            for raw in lines:
                s = red.line(re.sub(r'\x1b\[[0-9;]*m', '', raw.decode('utf-8', 'replace')).rstrip())
                f.write(f'{time.time() - start:8.2f} {s}\n')
                if not a.quiet:
                    print(s, flush=True)
                if a.until and a.until in s:
                    end = min(end, time.time() + 5)
            f.flush()
    port.close()


if __name__ == '__main__':
    main()
