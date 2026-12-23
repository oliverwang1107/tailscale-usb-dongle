"""One board, found by MAC, for work package D (phase 2). Writes the app partition only.

  python board.py --mac M ports                      the board's USB ports right now
  python board.py --mac M log SECS OUT [--until T] [--send LINE ...] [--append]
                                                     console log of the TinyUSB image, redacted, follows re-plugs
  python board.py --mac M cmd "st" [--wait 2]        one console line, redacted answer
  python board.py --mac M download | touch           back to ROM download mode (console / 1200 baud), wait for it
  python board.py --mac M wait rom|tinyusb SECS
  python board.py --mac M app-flash BUILD_DIR [--download | --in-rom]
        Checks the 8 MB backup of this MAC, the MAC itself, and that the partition table on the board is the
        build's; then writes ONLY the app at its offset (0x20000). Never the bootloader, the partition table,
        otadata or NVS. --download first sends "download" if the TinyUSB image is running.

--mac is required on purpose (bench/usb/board.py defaults to board C). Port discovery, the console and the
1200-baud touch are work package B's code (bench/usb/board.py, imported unchanged). Everything printed or saved
from the board goes through firmware/m1_wifi/tools/capture.py's Redactor (D23), plus "chalpub" (not covered there).
"""
import argparse, glob, importlib.util, json, os, pathlib, re, subprocess, sys, tempfile, time

ROOT = pathlib.Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / 'firmware' / 'm1_wifi' / 'tools'))
# work package B's bench/usb/board.py, loaded under its own name (this file is also called board.py)
_spec = importlib.util.spec_from_file_location('bench_usb_board', ROOT / 'bench' / 'usb' / 'board.py')
bboard = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(bboard)
import serial                   # noqa: E402
from capture import Redactor    # noqa: E402  work package A (D23)

APP_OFFSET = 0x20000
PT_OFFSET, PT_SIZE = 0x8000, 0xC00


class Red(Redactor):
    def line(self, s):
        s = super().line(s)
        return re.sub(r'(chalpub:?\s*)[0-9a-fA-F]{8,}', r'\1<key>', s)


def norm(mac):
    m = mac.lower().replace('-', ':')
    if not re.fullmatch(r'([0-9a-f]{2}:){5}[0-9a-f]{2}', m):
        raise SystemExit(f'bad MAC {mac}')
    return m


def esptool(dev, *args, before='default-reset', after='no-reset'):
    cmd = [sys.executable, '-m', 'esptool', '--chip', 'esp32s3', '--port', dev, '--before', before, '--after', after,
           *args]
    return subprocess.run(cmd, capture_output=True, text=True)


def log(mac, seconds, out, until=None, send=(), append=False):
    red, end, start = Red(), time.time() + seconds, time.time()
    sent = False
    with open(out, 'a' if append else 'w', encoding='utf-8') as f:
        def w(text):
            f.write(f'{time.time() - start:8.2f} {text}\n'); f.flush(); print(text, flush=True)
        while time.time() < end:
            dev, _ = bboard.wait('tinyusb', min(5, max(0.1, end - time.time())), mac)
            if not dev:
                continue
            try:
                with bboard.open_port(dev, True) as s:
                    w(f'[board] console {dev} open')
                    if send and not sent:
                        time.sleep(0.3)
                        for line in send:
                            s.write(line.encode() + b'\r\n')
                            time.sleep(0.3)
                        sent = True
                    buf = b''
                    while time.time() < end:
                        buf += s.read(4096)
                        *lines, buf = buf.split(b'\n')
                        for raw in lines:
                            t = red.line(re.sub(r'\x1b\[[0-9;]*m', '', raw.decode('utf-8', 'replace')).rstrip())
                            w(t)
                            if until and until in t:
                                end = min(end, time.time() + 3)
            except (serial.SerialException, OSError) as e:
                w(f'[board] console gone ({type(e).__name__})')
                time.sleep(0.2)


def cmd(mac, line, wait_s):
    red = Red()
    text = bboard.command(line, wait_s, mac)
    for raw in text.splitlines():
        print(red.line(re.sub(r'\x1b\[[0-9;]*m', '', raw)))


def app_flash(mac, build, download, in_rom=False):
    build = pathlib.Path(build).resolve()
    backup = glob.glob(str(ROOT / 'backup' / f'*{mac.replace(":", "")}*.bin'))
    if not backup or os.path.getsize(backup[0]) != 8388608:
        raise SystemExit(f'no complete 8 MB backup for {mac}: not flashing')
    with open(build / 'flasher_args.json') as f:
        fa = json.load(f)
    app_off, app_file = int(fa['app']['offset'], 16), build / fa['app']['file']
    pt_file = build / fa['partition-table']['file']
    if app_off != APP_OFFSET or int(fa['partition-table']['offset'], 16) != PT_OFFSET:
        raise SystemExit(f'unexpected layout in {build}: app {hex(app_off)}')

    dev, _ = bboard.wait('rom', 1, mac)
    before = 'no-reset' if in_rom else 'default-reset'     # in_rom: already in ROM download mode, no extra reset
    if not dev:
        if not download:
            raise SystemExit('board not on USB-Serial-JTAG; use --download (or "download" on its console) first')
        tdev, _ = bboard.wait('tinyusb', 5, mac)
        if not tdev:
            raise SystemExit('board not found on USB at all')
        bboard.command('download', 1.0, mac)
        dev, t = bboard.wait('rom', 20, mac)
        if not dev:
            raise SystemExit('board did not come back on USB-Serial-JTAG within 20 s')
        print(f'download mode on {dev} after {t:.1f} s')
        before = 'no-reset'

    r = esptool(dev, 'read-mac', before=before)
    if r.returncode != 0 and before == 'no-reset':
        before = 'default-reset'
        r = esptool(dev, 'read-mac', before=before)
    if mac not in r.stdout.lower():
        raise SystemExit('MAC mismatch or no connection:\n' + r.stdout[-800:] + r.stderr[-800:])
    print(f'MAC {mac} confirmed on {dev}')

    with tempfile.TemporaryDirectory() as td:
        got = pathlib.Path(td) / 'pt.bin'
        r = esptool(dev, 'read-flash', hex(PT_OFFSET), hex(PT_SIZE), str(got), before='no-reset')
        if r.returncode != 0:
            raise SystemExit('could not read the partition table:\n' + r.stdout[-800:] + r.stderr[-800:])
        want = pt_file.read_bytes()
        have = got.read_bytes()[:len(want)]
        if have != want:
            raise SystemExit('the partition table on the board differs from the build: not flashing')
    print('partition table on the board = build')

    r = esptool(dev, '--baud', '921600', 'write-flash', hex(APP_OFFSET), str(app_file),
                before='no-reset', after='hard-reset')
    keep = [l for l in r.stdout.splitlines() if any(k in l for k in ('Wrote', 'erified', 'eset', 'rror', 'Hash'))]
    print('\n'.join(keep), r.stderr[-500:], f'exit {r.returncode}', time.strftime('%H:%M:%S'))
    return r.returncode


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--mac', required=True)
    a.add_argument('what')
    a.add_argument('args', nargs='*')
    a.add_argument('--until'); a.add_argument('--send', action='append', default=[])
    a.add_argument('--append', action='store_true'); a.add_argument('--download', action='store_true')
    a.add_argument('--in-rom', action='store_true', help='app-flash: the board is in ROM download mode already')
    a.add_argument('--wait', type=float, default=1.5)
    o = a.parse_args()
    mac = norm(o.mac)
    if o.what == 'ports':
        print(bboard.ports(mac))
    elif o.what == 'log':
        log(mac, float(o.args[0]), o.args[1], o.until, o.send, o.append)
    elif o.what == 'cmd':
        cmd(mac, o.args[0], o.wait)
    elif o.what == 'wait':
        dev, t = bboard.wait(o.args[0], float(o.args[1]), mac)
        print(dev, f'{t:.1f} s'); sys.exit(0 if dev else 1)
    elif o.what in ('download', 'touch'):
        t0 = time.time()
        if o.what == 'download':
            bboard.command('download', 1.0, mac)
        else:
            bboard.touch(mac)
        dev, t = bboard.wait('rom', 20, mac)
        print(f'{o.what}: USB-Serial-JTAG at {dev} after {time.time() - t0:.1f} s'); sys.exit(0 if dev else 1)
    elif o.what == 'app-flash':
        sys.exit(app_flash(mac, o.args[0], o.download, o.in_rom))
    else:
        raise SystemExit(__doc__)


if __name__ == '__main__':
    main()
