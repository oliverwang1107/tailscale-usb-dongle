"""Build and run the host unit tests of components/dongle_net: test/host/test_dongle_net.c without and with
CONFIG_DONGLE_TCPWIN, test/host/test_dongle_tcpwin.c.

Usage: python net_host_test.py [build dir]     (default: build/host)
Compiler: MSYS2 UCRT64 gcc, real ESP-IDF lwIP headers, UBSan in trap mode (MinGW has no ASan runtime),
-Wall -Wextra -Werror. The lwIP/esp_netif calls are stubbed in the test file.
"""
import os, pathlib, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parents[1]
GCC = pathlib.Path(r'C:\msys64\ucrt64\bin\gcc.exe')
IDF = pathlib.Path(os.environ.get('IDF_PATH', pathlib.Path.home() / 'esp/v5.5/esp-idf'))
out = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / 'build' / 'host'
out.mkdir(parents=True, exist_ok=True)
NET = HERE / 'components' / 'dongle_net'
LWIP = IDF / 'components' / 'lwip' / 'lwip' / 'src'
FLAGS = ['-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
         '-fsanitize=undefined', '-fsanitize-undefined-trap-on-error',
         '-DIP_NAPT_TIMEOUT_MS_UDP=60000', '-DIP_NAPT_TIMEOUT_MS_ICMP=10000', '-DIP_NAPT_TIMEOUT_MS_TCP=7440000',
         '-I', str(HERE / 'test' / 'host' / 'include'), '-I', str(NET / 'include'), '-I', str(NET),
         '-I', str(LWIP / 'include')]
TCPWIN = ['-DCONFIG_DONGLE_TCPWIN=1', '-DCONFIG_DONGLE_TCPWIN_DELAY_MS=30', '-DCONFIG_DONGLE_TCPWIN_RATE_KBPS=4096']
BASE = ['dongle_fwd.c', 'dongle_dhcps.c', 'dongle_mtu.c']
WIN = ['dongle_tcpwin.c', 'dongle_lat_cmd.c']
CSUM = str(LWIP / 'core' / 'inet_chksum.c')     # lwIP's real checksum code
env = dict(os.environ, PATH=str(GCC.parent) + os.pathsep + os.environ.get('PATH', ''))


def run(name, test, sources, extra):
    exe = out / f'{name}.exe'
    cmd = [str(GCC), *FLAGS, *extra, str(HERE / 'test' / 'host' / test), *(str(NET / f) for f in sources), '-o', str(exe)]
    if test == 'test_dongle_net.c':
        cmd.insert(-2, CSUM)
    print(' '.join(cmd), flush=True)
    code = subprocess.run(cmd, env=env).returncode or subprocess.run([str(exe)], env=env).returncode
    print(f'{name}: exit {code}', flush=True)
    return code


sys.exit(run('test_dongle_net', 'test_dongle_net.c', BASE, []) or
         run('test_dongle_net_tcpwin', 'test_dongle_net.c', BASE + WIN, TCPWIN) or
         run('test_dongle_tcpwin', 'test_dongle_tcpwin.c', WIN, TCPWIN))
