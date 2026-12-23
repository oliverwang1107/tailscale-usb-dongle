"""TCP speed test server, Python 3 standard library only. Runs on the tailnet peer, started by the user.

    python3 tcp_server.py 100.101.102.103

Listens on that one address only, never reads or writes files, and exits by itself after 15 idle minutes.
"""
import socket, sys, time

addr, port = sys.argv[1], int(sys.argv[2]) if len(sys.argv) > 2 else 5201
srv = socket.create_server((addr, port))
srv.settimeout(900)
print(f'listening on {addr}:{port}, Ctrl+C to stop', flush=True)
try:
    while True:
        c, peer = srv.accept()
        with c:
            try:
                c.settimeout(30)
                req = c.recv(1)                      # one byte: U = client sends, D = client receives
                if req == b'U':
                    n, t0, t1 = 0, None, None
                    while (d := c.recv(65536)):
                        t1 = time.perf_counter()
                        t0 = t0 or t1
                        n += len(d)
                    c.sendall(f'{n} {(t1 - t0) if t0 else 0:.6f}'.encode())
                elif req == b'D':
                    end = time.perf_counter() + min(60, c.recv(1)[0])
                    while time.perf_counter() < end:
                        c.sendall(b'\xa5' * 16384)
                print(f'{peer[0]} {req!r} done', flush=True)
            except (OSError, IndexError) as e:
                print(f'{peer[0]} {e!r}', flush=True)
except (socket.timeout, KeyboardInterrupt):
    print('stopped')
