"""Recovery test on the board that is plugged in (work package D, phase 2). Run this before anything else.

  python recovery_test.py --mac M --build ..\\build\\test OUTDIR [--first-download]

Steps, each timed (the board is found by MAC every time; only the app partition is ever written):
  1. app-flash BUILD (--first-download: the board runs a TinyUSB image now, e.g. B's, so send "download" first)
  2. boot: wait for the console, read BOOT / NODE / TAILNET lines
  3. console "download"     -> ROM download mode (USB-Serial-JTAG) ; app-flash again ; boot
  4. 1200-baud touch        -> ROM download mode ; app-flash again ; boot (board A: same tailnet address?)
  5. boot timer: console "timer 60" -> ROM download mode after 60 s ; app-flash again ; boot
The board ends on BUILD, running. Console output is redacted (D23). OUTDIR gets console.log and summary.json.
"""
import argparse, json, pathlib, re, sys, time

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import board as dboard          # noqa: E402
from hwtest import Console      # noqa: E402
bboard = dboard.bboard


def main():
    a = argparse.ArgumentParser()
    a.add_argument('--mac', required=True)
    a.add_argument('--build', required=True)
    a.add_argument('--first-download', action='store_true')
    a.add_argument('out')
    o = a.parse_args()
    mac, out = dboard.norm(o.mac), pathlib.Path(o.out)
    out.mkdir(parents=True, exist_ok=True)
    res = {'mac_suffix': mac[-8:], 'steps': []}
    con = None

    def step(name, fn):
        t0 = time.time()
        try:
            r = fn()
        except SystemExit as e:
            r = f'FAILED: {e}'
        res['steps'].append({'step': name, 'seconds': round(time.time() - t0, 1), 'result': r})
        print(f'== {name}: {r} ({time.time() - t0:.1f} s)', flush=True)
        if isinstance(r, str) and r.startswith('FAILED'):
            raise SystemExit(r)
        return r

    def flash(download=False):
        rc = dboard.app_flash(mac, o.build, download)
        if rc:
            raise SystemExit(f'app-flash exit {rc}')
        return 'written'

    def boot():
        nonlocal con
        dev, t = bboard.wait('tinyusb', 30, mac)
        if not dev:
            raise SystemExit('no TinyUSB console within 30 s of the reset')
        if con is None:
            con = Console(mac, out / 'console.log')
        m = con.mark()
        con.wait_for('[hwtest] console', 10, m)
        got = {'console_after_s': round(t, 1)}
        for key in ('BOOT profile', 'NODE hostname', 'TAILNET ip='):
            i, line = con.wait_for(key, 40 if key.startswith('TAILNET') else 10, m)
            got[key.split()[0]] = re.sub(r'^.*?\) dongle: ', '', line) if line else None
            if key == 'NODE hostname' and line and 'node_key_in_nvs=0' in line:
                got['note'] = 'no node key: MicroLink waits for the console command "register" (not sent)'
                break
        return got

    def to_rom(how):
        def go():
            t0 = time.time()
            if how == 'download':
                con.send('download')
            elif how == 'touch':
                con.stop = True                 # free the port for the 1200-baud open
                time.sleep(0.5)
                bboard.touch(mac)
            elif how == 'timer':
                con.send('timer 60')
            dev, _ = bboard.wait('rom', 90 if how == 'timer' else 20, mac)
            if not dev:
                raise SystemExit('no USB-Serial-JTAG')
            return f'ROM download mode on {dev} after {time.time() - t0:.1f} s'
        return go

    def reopen():
        nonlocal con
        if con is not None:
            con.close()
        con = None

    try:
        step('1 app-flash', lambda: flash(o.first_download))
        step('2 boot', boot)
        for how in ('download', 'touch', 'timer'):
            step(f'{how}: back to ROM', to_rom(how))
            reopen()
            step(f'{how}: app-flash', flash)
            step(f'{how}: boot', boot)
    finally:
        if con is not None:
            con.close()
        (out / 'summary.json').write_text(json.dumps(res, indent=1, ensure_ascii=False), encoding='utf-8')


if __name__ == '__main__':
    main()
