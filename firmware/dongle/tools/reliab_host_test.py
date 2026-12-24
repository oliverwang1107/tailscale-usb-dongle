"""Build and run the host unit test of package reliab (test/host/test_reliab.c): uplink supervisor, its STUN probe,
the waits after repeated crashes, the rule for replacing an expired node key, the status LED.

Usage: python reliab_host_test.py [build dir]     (default: build/host)
Compiler: MSYS2 UCRT64 gcc, UBSan in trap mode (MinGW has no ASan runtime), -Wall -Wextra -Werror. No ESP-IDF needed.
MicroLink's own retry and liveness rules (patches 0011-0013) are tested by its test/host: tools/host_tests.py.
"""
import os, pathlib, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parents[1]
GCC = pathlib.Path(r'C:\msys64\ucrt64\bin\gcc.exe')
out = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / 'build' / 'host'
out.mkdir(parents=True, exist_ok=True)
exe = out / 'test_reliab.exe'
link = HERE / 'components' / 'dongle_link'
led = HERE / 'components' / 'dongle_led'
cmd = [str(GCC), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
       '-fsanitize=undefined', '-fsanitize-undefined-trap-on-error',
       '-I', str(HERE / 'main'), '-I', str(link / 'include'), '-I', str(led / 'include'),
       '-I', str(HERE.parent / 'm2_ncm' / 'components' / 'usb_recovery' / 'include'),
       str(HERE / 'test' / 'host' / 'test_reliab.c'), str(link / 'link_sup.c'), str(link / 'link_stun.c'),
       str(led / 'led_pattern.c'),
       '-o', str(exe)]
env = dict(os.environ, PATH=str(GCC.parent) + os.pathsep + os.environ.get('PATH', ''))
print(' '.join(cmd), flush=True)
r = subprocess.run(cmd, env=env)
if r.returncode:
    sys.exit(r.returncode)
r = subprocess.run([str(exe)], env=env)
print(f'exit {r.returncode}')
sys.exit(r.returncode)
