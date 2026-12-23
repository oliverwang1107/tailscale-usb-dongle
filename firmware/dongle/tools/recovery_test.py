"""Recovery on the board: `rebind`, then a crash loop. Needs an image with CONFIG_DONGLE_TEST_FAULTS=y.

  python recovery_test.py --mac M [--crash 3] [--no-rebind] LOGFILE

Keeps the console open over the re-plugs and prints the lines that show the recovery, with seconds since the
command. Every crash makes the stick re-appear on USB. Exit 0: connected again both times.
"""
import argparse, pathlib, re, sys, time

HERE = pathlib.Path(__file__).resolve().parent
sys.path.insert(0, str(HERE))
import board as dboard          # noqa: E402
import hwtest                   # noqa: E402

a = argparse.ArgumentParser()
a.add_argument('--mac', required=True)
a.add_argument('--crash', type=int, default=3, help='0: only rebind')
a.add_argument('--no-rebind', action='store_true')
a.add_argument('log')
o = a.parse_args()
SHOW = re.compile(r'BOOT |FAULT|CRASH LOOP|starting in|UPLINK (lost|reconnect|rec)|TAILNET state|LOGIN|console (gone|COM)|NVS CLOSED')
con = hwtest.Console(dboard.norm(o.mac), pathlib.Path(o.log))


def watch(command, done, limit, after=''):
    """Send, print the interesting lines, stop at `done` (once a line with `after` was seen). Seconds or None."""
    n, seen, last = len(con.lines), not after, ''
    if not con.send(command):
        raise SystemExit('no console')
    t0 = time.time()
    while time.time() - t0 < limit:
        with con.lock:
            new, n = con.lines[n:], len(con.lines)
        for l in new:
            seen = seen or after in l
            if SHOW.search(l) and l != last:
                print(f'{time.time() - t0:7.1f} s  {l[:150]}', flush=True)
                last = l
            if seen and re.search(done, l):
                return round(time.time() - t0, 1)
        time.sleep(0.05)
    return None


try:
    if con.wait_for('[hwtest] console', 15)[0] is None:
        raise SystemExit('stick console not found')
    time.sleep(0.5)
    r1 = r2 = 0
    if not o.no_rebind:
        print('== rebind')
        r1 = watch('rebind', r'state=CONNECTED', 60, after='reconnect')
        print('connected again after', r1, 's')
    if o.crash:
        print(f'== crash {o.crash}')
        r2 = watch(f'crash {o.crash}', r'state=CONNECTED', 100, after='console gone')
        print('connected again after', r2, 's')
    sys.exit(0 if r1 is not None and r2 is not None else 1)
finally:
    con.close()
