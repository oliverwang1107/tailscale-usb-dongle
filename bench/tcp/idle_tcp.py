"""Does an idle TCP connection through the stick survive IDLE seconds without any packet?

  python idle_tcp.py HOST IDLE_S

Runs a 1 s reverse iperf3 test, then stays silent (no TCP keep-alive) at the point where the server waits for the
client's last byte (IPERF_DONE); iperf3 has no time limit there. After the idle time that byte is sent:
  ALIVE   the server closes the connection, i.e. the byte arrived and the answer came back
  DEAD    no answer: the packets were dropped on the way (forgotten NAPT entry)
  INVALID the server had already closed the connection while it was idle, so the run proves nothing
Exit code 0 / 1 / 2.
"""
import json, os, socket, struct, sys, time
START, RUNNING, END, PARAMS, STREAMS, RESULTS, DISPLAY, DONE = 1, 2, 4, 9, 10, 13, 14, 16
sys.stdout.reconfigure(encoding='utf-8', errors='replace')
host, idle = sys.argv[1], int(sys.argv[2])

def say(*x): print(time.strftime('%H:%M:%S'), *x, flush=True)
def exact(s, n):
    b = b''
    while len(b) < n:
        d = s.recv(n - len(b))
        if not d: raise OSError('closed by the server')
        b += d
    return b
def until(s, want):
    while (st := exact(s, 1)[0]) != want:
        if st > 16: raise OSError(f'server state {st}')
def send_json(s, o): b = json.dumps(o).encode(); s.sendall(struct.pack('!I', len(b)) + b)

cookie = os.urandom(18).hex().encode() + b'\0'
c = socket.create_connection((host, 5201), 10); c.settimeout(20)
c.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)
c.sendall(cookie); until(c, PARAMS)
send_json(c, dict(tcp=True, omit=0, time=1, num=0, blockcount=0, parallel=1, len=131072, pacing_timer=1000,
                  client_version='3.12', reverse=True))
until(c, STREAMS)
d = socket.create_connection((host, 5201), 10); d.sendall(cookie); until(c, RUNNING)
d.settimeout(0.2); n = 0; t0 = time.time()
while time.time() - t0 < 1:
    try: n += len(d.recv(65536))
    except socket.timeout: pass
c.sendall(bytes([END])); c.settimeout(0.2); d.setblocking(False); t = time.time()
while True:
    try:
        while d.recv(65536): pass
    except OSError: pass
    try: st = c.recv(1)
    except socket.timeout:
        if time.time() - t > 30: sys.exit('server did not finish')
        continue
    if st and st[0] == RESULTS: break
    sys.exit(f'unexpected state {st!r}')
c.settimeout(20)
send_json(c, dict(cpu_util_total=0, cpu_util_user=0, cpu_util_system=0, sender_has_retransmits=0,
                  streams=[dict(id=1, bytes=n, retransmits=-1, jitter=0, errors=0, packets=0, start_time=0, end_time=1)]))
exact(c, struct.unpack('!I', exact(c, 4))[0]); until(c, DISPLAY); d.close()
say(f'connection from {c.getsockname()}, silent for {idle} s')
time.sleep(idle)
c.setblocking(False)
try: early = c.recv(1)
except BlockingIOError: early = None
except OSError as e: say('INVALID: closed while idle', type(e).__name__); sys.exit(2)
if early is not None: say('INVALID: server closed it while idle', early); sys.exit(2)
c.settimeout(20); t = time.time()
try:
    c.sendall(bytes([DONE])); r = c.recv(1)
    say(f'ALIVE after {idle} s idle, answer {r!r} in {(time.time() - t) * 1000:.0f} ms'); sys.exit(0)
except OSError as e:
    say(f'DEAD after {idle} s idle: {type(e).__name__}, waited {time.time() - t:.0f} s'); sys.exit(1)
