"""Build the USB drive and read it back with ESP-IDF's FatFs through the firmware's own code (test/host/test_drive.c).

Usage: python drive_host_test.py [build dir]     (default: build/host)
Compiler: MSYS2 UCRT64 gcc. ESP-IDF v5.5.0: %DONGLE_IDF55% or %USERPROFILE%\\esp\\v5.5\\esp-idf
"""
import os, pathlib, re, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE / 'tools'))
import make_drive  # noqa: E402
GCC = pathlib.Path(r'C:\msys64\ucrt64\bin\gcc.exe')
IDF = pathlib.Path(os.environ.get('DONGLE_IDF55') or pathlib.Path.home() / 'esp/v5.5/esp-idf')
out = pathlib.Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / 'build' / 'host'
shim, got = out / 'drive_shim', out / 'drive_files'
for d in (shim, got):
    d.mkdir(parents=True, exist_ok=True)
fat = IDF / 'components/fatfs/src'
(shim / 'sdkconfig.h').write_text('''#define CONFIG_FATFS_LFN_HEAP 1
#define CONFIG_FATFS_MAX_LFN 255
#define CONFIG_FATFS_CODEPAGE 437
#define CONFIG_FATFS_API_ENCODING_UTF_8 1
#define CONFIG_FATFS_USE_LABEL 1
#define CONFIG_FATFS_USE_STRFUNC_NONE 1
#define CONFIG_FATFS_FS_LOCK 0
#define CONFIG_FATFS_VOLUME_COUNT 1
#define CONFIG_FATFS_TIMEOUT_MS 1000
#define CONFIG_WL_SECTOR_SIZE 512
''', 'ascii')
# FatFs without FreeRTOS: its sources with these options changed
conf = (fat / 'ffconf.h').read_text('utf-8')
for name, value in (('FF_MAX_SS', '512'), ('FF_MIN_SS', '512'), ('FF_FS_REENTRANT', '0'), ('FF_FS_TIMEOUT', '1000'),
                    ('FF_USE_DYN_BUFFER', '0'), ('FF_SS_SDCARD', '512'), ('FF_SS_WL', '512'), ('FF_MULTI_PARTITION', '0')):
    conf = re.sub(rf'(?m)^#define\s+{name}\b.*$', f'#define {name} {value}', conf)
conf = re.sub(r'(?m)^#include\s+["<](freertos/.*|sys/param\.h)[">].*$', '', conf)
(shim / 'ffconf.h').write_text(conf, 'utf-8')
for name in ('ff.c', 'ff.h', 'ffunicode.c', 'diskio.h'):
    (shim / name).write_bytes((fat / name).read_bytes())
files = make_drive.collect(HERE.parents[1] / 'host/windows', HERE / 'drive/README.txt')
img = make_drive.build(files)
assert img == make_drive.build(files), 'the image must not depend on when it is made'
(out / 'drive.img').write_bytes(img)
env = dict(os.environ, PATH=str(GCC.parent) + os.pathsep + os.environ.get('PATH', ''))
exe = out / 'test_drive.exe'
base = [str(GCC), '-std=gnu11', '-O1', '-g', '-isystem', str(shim),
        '-I', str(HERE.parent / 'm2_ncm/components/usb_ncm_netif')]
objs = []
for src, flags in ((HERE / 'test/host/test_drive.c', ['-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
                                                      '-fsanitize=undefined', '-fsanitize-undefined-trap-on-error']),
                   (shim / 'ff.c', ['-w']), (shim / 'ffunicode.c', ['-w'])):
    objs.append(str(out / ('drive_' + src.stem + '.o')))
    r = subprocess.run(base + flags + ['-c', str(src), '-o', objs[-1]], env=env)
    if r.returncode:
        sys.exit(r.returncode)
if subprocess.run([str(GCC), *objs, '-o', str(exe)], env=env).returncode:
    sys.exit(1)
r = subprocess.run([str(exe), str(out / 'drive.img'), str(got)], env=env, capture_output=True)
text = r.stdout.decode('utf-8')
print(text, end='')
bad = r.returncode != 0
seen = [ln.split(' ', 3) for ln in text.splitlines() if ln[:1].isdigit() and not ln.endswith('failures')]
want = [(name, 0x01 | (0x02 if hidden else 0), body) for name, body, hidden in files]
if [(s[3], int(s[1], 16) & 0x3F, int(s[2])) for s in seen] != [(n, a, len(b)) for n, a, b in want]:
    print('FAIL names, attributes or sizes differ from what went in')
    bad = True
for i, (name, _, body) in enumerate(want):
    f = got / f'FILE{i}'
    if not f.exists() or f.read_bytes() != body:
        print('FAIL content of file', i)
        bad = True
print('exit', int(bad))
sys.exit(bad)
