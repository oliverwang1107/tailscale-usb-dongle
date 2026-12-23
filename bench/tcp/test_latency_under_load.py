"""Test of latency_under_load.py on this PC alone: a small stand-in for `iperf3 -s` on 127.0.0.1, pings to 127.0.0.1 and to
one of the PC's own addresses (some PCs do not answer pings to 127.0.0.1; both stay inside the PC).

    python test_latency_under_load.py
"""
import json, os, socket, struct, subprocess, sys, tempfile, threading, time, unittest
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import latency_under_load as lul


def exact(s, n):
    b = b''
    while len(b) < n:
        d = s.recv(n - len(b))
        if not d:
            raise OSError('closed')
        b += d
    return b


class FakeIperf3(threading.Thread):
    """Serves tests one after the other. refuse: answer ACCESS_DENIED like a busy server."""

    def __init__(self, refuse=False):
        super().__init__(daemon=True)
        self.refuse, self.tests = refuse, []
        self.s = socket.create_server(('127.0.0.1', 0))
        self.port = self.s.getsockname()[1]
        self.start()

    def run(self):
        while True:
            try:
                c, _ = self.s.accept()
            except OSError:
                return
            with c:
                cookie = exact(c, 37)
                if self.refuse:
                    c.sendall(b'\xff')
                    continue
                c.sendall(bytes([9]))
                params = json.loads(exact(c, struct.unpack('!I', exact(c, 4))[0]))
                self.tests.append('down' if params.get('reverse') else 'up')
                c.sendall(bytes([10]))
                d, _ = self.s.accept()
                with d:
                    assert exact(d, 37) == cookie
                    c.sendall(bytes([1])); c.sendall(bytes([2]))
                    n, t0 = 0, time.perf_counter()
                    c.setblocking(False); d.settimeout(0.05)
                    while True:
                        try:
                            if c.recv(1) == b'\x04':
                                break
                        except BlockingIOError:
                            pass
                        try:
                            if params.get('reverse'):
                                n += d.send(b'x' * 5000); time.sleep(0.01)
                            else:
                                n += len(d.recv(65536))
                        except socket.timeout:
                            pass
                    c.setblocking(True); c.sendall(bytes([13]))
                    exact(c, struct.unpack('!I', exact(c, 4))[0])
                    b = json.dumps({'streams': [{'id': 1, 'bytes': n, 'retransmits': 0, 'end_time': time.perf_counter() - t0}]}).encode()
                    c.sendall(struct.pack('!I', len(b)) + b); c.sendall(bytes([14]))
                    exact(c, 1)


def own_address():
    """An address of this PC, not one in 100.64.0.0/10 (Tailscale)."""
    for a in socket.gethostbyname_ex(socket.gethostname())[2]:
        b = [int(x) for x in a.split('.')]
        if b[0] != 127 and not (b[0] == 100 and 64 <= b[1] < 128):
            return a
    raise unittest.SkipTest('no address')


class Test(unittest.TestCase):
    def test_statistics(self):
        self.assertEqual([lul.percentile(range(1, 101), q) for q in (50, 95, 100)], [50, 95, 100])
        self.assertEqual(lul.percentile([7], 95), 7)
        self.assertEqual(lul.percentile([1, 2, 3], 50), 2)
        self.assertEqual(lul.summary([10.0] * 18 + [None] * 2), dict(n=20, lost=2, median=10.0, p95=2000, max=2000))
        self.assertEqual(lul.summary([])['n'], 0)

    def run_tool(self, port, *extra):
        with tempfile.TemporaryDirectory() as d:
            out = os.path.join(d, 'o.json')
            r = subprocess.run([sys.executable, lul.__file__, '127.0.0.1', '--port', str(port), '--seconds', '4', '--rounds', '1',
                                '--json', out, *extra], capture_output=True, text=True, encoding='utf-8', timeout=60)
            print(r.stdout, r.stderr)
            with open(out) as f:
                return r, json.load(f)

    def test_end_to_end(self):
        srv = FakeIperf3()
        r, o = self.run_tool(srv.port, '--also', own_address())
        self.assertEqual((r.returncode, srv.tests), (0, ['down', 'up']))
        self.assertTrue(all(t['mbps'] > 1 for t in o['transfers']))
        for host, rows in o['ping'].items():
            for load in ('idle', 'down', 'up'):
                self.assertIn(rows[load]['n'], range(37, 44))   # 2 s at 20 per second, answered or not
                if host != '127.0.0.1':
                    self.assertEqual(rows[load]['lost'], 0)
                    self.assertLess(rows[load]['median'], 20)

    def test_busy_server(self):
        r, o = self.run_tool(FakeIperf3(refuse=True).port)
        self.assertEqual(r.returncode, 1)
        self.assertIn('ACCESS_DENIED', r.stdout)
        self.assertEqual(o['ping']['127.0.0.1']['up']['n'], 0)
        self.assertIn(o['ping']['127.0.0.1']['idle']['n'], range(37, 44))


if __name__ == '__main__':
    unittest.main()
