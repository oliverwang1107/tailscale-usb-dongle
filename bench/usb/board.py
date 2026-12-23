"""Find, watch and talk to one board over USB, by MAC, whatever COM number it has right now.

  python board.py ports                 ports that belong to the board
  python board.py log 20                print its serial output for 20 s (does not reset it)
  python board.py cmd "stats"           send one line to the TinyUSB console and print the answer
  python board.py download              back to ROM download mode through the console, then wait for the port
  python board.py touch                 the same with a 1200-baud touch
  python board.py flash <build_dir>     check MAC and backup, write bootloader + partitions + app, boot the app
  python board.py wait rom|tinyusb 60   wait for USB-Serial-JTAG (303A:1001) or the TinyUSB device

USB-Serial-JTAG (303A:1001) is there both when a non-TinyUSB app runs and in ROM download mode.
"""
import argparse, glob, json, os, subprocess, sys, time
import serial
from serial.tools import list_ports

BOARD_C = 'd8:3b:da:00:00:cc'

def ports(mac=BOARD_C):
    want = mac.replace(':', '').lower()
    found = []
    for p in list_ports.comports():
        if p.vid == 0x303A and (p.serial_number or '').replace(':', '').lower() == want:
            found.append((p.device, 'usj' if p.pid == 0x1001 else 'tinyusb', f'{p.vid:04X}:{p.pid:04X}'))
    return found

def wait(kind, timeout, mac=BOARD_C):
    kind = 'usj' if kind == 'rom' else kind
    t0 = time.time()
    while time.time() - t0 < timeout:
        for dev, k, _ in ports(mac):
            if k == kind:
                return dev, time.time() - t0
        time.sleep(0.1)
    return None, time.time() - t0

def open_port(dev, dtr, baud=115200):
    s = serial.Serial()
    s.port, s.baudrate, s.timeout, s.write_timeout = dev, baud, 0.1, 2
    s.dtr = dtr
    s.rts = False       # on USB-Serial-JTAG, RTS without DTR is a reset
    s.open()
    return s

def log(seconds, mac=BOARD_C, out=sys.stdout):
    end, text = time.time() + seconds, ''
    while time.time() < end:
        p = ports(mac)
        if not p:
            time.sleep(0.1); continue
        try:
            with open_port(p[0][0], p[0][1] == 'tinyusb') as s:
                print(f'--- {p[0]} {time.strftime("%H:%M:%S")}', file=out, flush=True)
                while time.time() < end:
                    d = s.read(4096).decode('utf-8', 'replace')
                    if d:
                        text += d; out.write(d); out.flush()
        except (serial.SerialException, OSError) as e:
            print(f'--- port gone {time.strftime("%H:%M:%S")} ({type(e).__name__})', file=out, flush=True)
            time.sleep(0.2)
    return text

def command(line, wait_s=1.0, mac=BOARD_C):
    dev, _ = wait('tinyusb', 5, mac)
    if not dev:
        raise SystemExit('no TinyUSB console')
    text = ''
    with open_port(dev, True) as s:
        time.sleep(0.2)
        s.reset_input_buffer()
        s.write(line.encode() + b'\r\n')
        end = time.time() + wait_s
        while time.time() < end:
            try:
                text += s.read(4096).decode('utf-8', 'replace')
            except (serial.SerialException, OSError):
                break       # the board left, as it should after "download"
    return text

def touch(mac=BOARD_C):
    dev, _ = wait('tinyusb', 5, mac)
    if not dev:
        raise SystemExit('no TinyUSB console')
    s = open_port(dev, True, 1200)
    time.sleep(0.2)
    try:
        s.dtr = False
        s.close()
    except (serial.SerialException, OSError):
        pass

def esptool(dev, *args, after='hard-reset', **kw):
    return subprocess.run([sys.executable, '-m', 'esptool', '--chip', 'esp32s3', '--port', dev, '--after', after, *args],
                          capture_output=True, text=True, **kw)

def flash(build, mac=BOARD_C):
    """Needs USB-Serial-JTAG: a non-TinyUSB app or ROM download mode. Never flashes a board whose MAC or backup is wrong."""
    root = os.path.join(os.path.dirname(os.path.abspath(__file__)), '..', '..')
    backup = glob.glob(os.path.join(root, 'backup', f'*{mac.replace(":", "")}*.bin'))
    if not backup or os.path.getsize(backup[0]) != 8388608:
        raise SystemExit('no complete backup of this board')
    dev, _ = wait('rom', 10, mac)
    if not dev:
        raise SystemExit('board not on USB-Serial-JTAG; send "download" first')
    r = esptool(dev, 'read-mac', after='no-reset')
    if mac not in r.stdout.lower():
        raise SystemExit('MAC mismatch or no connection:\n' + r.stdout + r.stderr)
    with open(os.path.join(build, 'flasher_args.json')) as f:
        files = json.load(f)['flash_files']
    args = [x for off, name in files.items() for x in (off, os.path.join(build, name))]
    r = esptool(dev, '--baud', '921600', 'write-flash', *args)
    lines = [l for l in r.stdout.splitlines() if 'Wrote' in l or 'verified' in l or 'eset' in l or 'rror' in l]
    print('\n'.join(lines), r.stderr[-500:], f'exit {r.returncode}', time.strftime('%H:%M:%S'))
    return r.returncode

if __name__ == '__main__':
    a = argparse.ArgumentParser()
    a.add_argument('what'); a.add_argument('arg', nargs='?'); a.add_argument('secs', nargs='?', type=float, default=30)
    a.add_argument('--mac', default=BOARD_C)
    o = a.parse_args()
    if o.what == 'ports': print(ports(o.mac))
    elif o.what == 'log': log(float(o.arg or 10), o.mac)
    elif o.what == 'cmd': print(command(o.arg, mac=o.mac))
    elif o.what == 'flash': sys.exit(flash(o.arg, o.mac))
    elif o.what == 'wait':
        dev, t = wait(o.arg, o.secs, o.mac); print(dev, f'{t:.1f} s'); sys.exit(0 if dev else 1)
    elif o.what in ('download', 'touch'):
        print(command('download', mac=o.mac) if o.what == 'download' else touch(o.mac) or 'touched')
        gone = time.time()
        dev, t = wait('rom', 20, o.mac); print('USB-Serial-JTAG at', dev, f'after {t:.1f} s'); sys.exit(0 if dev else 1)
