"""Back up a whole ESP32 flash. Usage: python backup_flash.py COM9 out.bin [size_hex]
64 KB pieces are saved as they arrive (out.bin.parts/), so a rerun continues where it stopped.
Some contents make esptool's fast stub reader stall ("Packet content transfer stopped"); those pieces are
read again through the chip's ROM loader, which is slow but reliable (seen on board B, 2026-12-21)."""
import os, sys, time, hashlib
from esptool.cmds import detect_chip, run_stub, attach_flash
port, out = sys.argv[1], sys.argv[2]
size = int(sys.argv[3], 16) if len(sys.argv) > 3 else 0x800000
STEP = 0x10000; parts = out + '.parts'; os.makedirs(parts, exist_ok=True)
name = lambda o: os.path.join(parts, f'{o:06x}.bin')
have = lambda o: os.path.exists(name(o)) and os.path.getsize(name(o)) == STEP
def save(o, d):
    assert len(d) == STEP; open(name(o) + '.tmp', 'wb').write(d); os.replace(name(o) + '.tmp', name(o))
def connect(stub):
    for t in range(5):
        try:
            e = detect_chip(port, connect_attempts=5)
            if stub: e = run_stub(e)
            attach_flash(e); return e
        except Exception as x: print('  reconnect:', x, flush=True); time.sleep(1.5)
    sys.exit('cannot connect')
def close(e):
    try: e._port.close()
    except Exception: pass
slow = []; e = connect(True); t0 = time.time()
for o in range(0, size, STEP):
    if have(o): continue
    if os.path.exists(name(o) + '.slow'): slow.append(o); continue      # stalled in an earlier run
    try: save(o, e.read_flash(o, STEP, None))
    except Exception as x:
        slow.append(o); open(name(o) + '.slow', 'w').close(); print(f'stub stalled at 0x{o:06x}: {x}', flush=True); close(e); e = connect(True)
print(f'fast pass {time.time()-t0:.0f}s, {len(slow)} pieces left', flush=True); close(e)
if slow:
    e = connect(False)
    for o in slow: t = time.time(); save(o, e.read_flash(o, STEP, None)); print(f'0x{o:06x} via ROM in {time.time()-t:.0f}s', flush=True)
else: e = connect(False)
e.hard_reset(); close(e)
data = b''.join(open(name(o), 'rb').read() for o in range(0, size, STEP)); assert len(data) == size
open(out, 'wb').write(data); print(f'OK {len(data)} bytes sha256 {hashlib.sha256(data).hexdigest()}')
