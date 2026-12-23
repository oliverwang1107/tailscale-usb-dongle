"""Build and run the host tests of dongle_nvs (nvsenc_core.c) against ESP-IDF's own NVS library.

Usage: python run.py [build dir]            build and run everything
       python run.py [build dir] --mutate   also check that the tests notice deliberate faults in nvsenc_core.c
Also reads a migrated partition with Espressif's Python tools (IDF Python environment, PC only, no board).
Compiler: MSYS2 UCRT64 gcc/g++, UBSan in trap mode. NVS and mbedTLS: unchanged sources from IDF_PATH.
"""
import concurrent.futures, os, pathlib, subprocess, sys, time

HERE = pathlib.Path(__file__).resolve().parent
COMP = HERE.parent
BIN = pathlib.Path(r'C:\msys64\ucrt64\bin')
IDF = pathlib.Path(os.environ.get('IDF_PATH', pathlib.Path.home() / 'esp/v5.5/esp-idf')) / 'components'
args = [a for a in sys.argv[1:] if not a.startswith('--')]
OUT = pathlib.Path(args[0]).resolve() if args else COMP.parents[1] / 'build' / 'host_nvsenc'
OUT.mkdir(parents=True, exist_ok=True)
ENV = dict(os.environ, PATH=str(BIN) + os.pathsep + os.environ.get('PATH', ''))

NVS = IDF / 'nvs_flash'
MBED = IDF / 'mbedtls' / 'mbedtls'
INC = ['-I', HERE / 'shim', '-I', HERE, '-I', COMP, '-I', NVS / 'include', '-I', NVS / 'private_include',
       '-I', NVS / 'src', '-I', IDF / 'esp_partition' / 'include', '-I', MBED / 'include']
DEF = ['-DESP_PLATFORM', '-DMBEDTLS_CONFIG_FILE="mbedtls_host_config.h"']
SAN = ['-fsanitize=undefined', '-fsanitize-undefined-trap-on-error']
WARN = ['-Wall', '-Wextra', '-Werror']
NVS_SRC = ['nvs_api', 'nvs_cxx_api', 'nvs_item_hash_list', 'nvs_page', 'nvs_pagemanager', 'nvs_storage',
           'nvs_handle_simple', 'nvs_handle_locked', 'nvs_partition', 'nvs_partition_lookup',
           'nvs_partition_manager', 'nvs_types', 'nvs_platform', 'nvs_encrypted_partition']


def call(cmd, **kw):
    return subprocess.run([str(c) for c in cmd], env=ENV, **kw)


def build(src, obj, flags):
    cxx = src.suffix == '.cpp'
    r = call([BIN / ('g++.exe' if cxx else 'gcc.exe'), '-std=gnu++17' if cxx else '-std=gnu11', '-O2', '-g', '-c',
              *flags, *DEF, *INC, src, '-o', obj])
    if r.returncode:
        sys.exit(f'{src.name}: does not compile')
    return obj


def link(core, exe, objs):
    if call([BIN / 'g++.exe', *objs, core, '-o', exe, '-static']).returncode:
        sys.exit('link failed')


objs = [build(NVS / 'src' / f'{n}.cpp', OUT / f'{n}.o', ['-w']) for n in NVS_SRC]
objs += [build(MBED / 'library' / f'{n}.c', OUT / f'mbed_{n}.o', ['-w']) for n in ('aes', 'sha256', 'platform_util', 'platform')]
objs += [build(HERE / f'{n}.cpp', OUT / f'{n}.o', WARN + SAN) for n in ('fake_flash', 'test_nvsenc')]
core = build(COMP / 'nvsenc_core.c', OUT / 'nvsenc_core.o', WARN + SAN)
exe = OUT / 'test_nvsenc.exe'
link(core, exe, objs)
t = time.time()
rc = call([exe]).returncode
print(f'exit {rc}, {time.time() - t:.0f} s')


def cross_check():
    """The encrypted image, decrypted by esp_idf_nvs_partition_gen, has the same live entries as the plain one."""
    py = pathlib.Path(os.environ.get('IDF_PYTHON_ENV_PATH', r'C:\Espressif\python_env\idf5.5_py3.11_env')) / 'Scripts' / 'python.exe'
    if not py.exists():
        print('cross-check skipped: no IDF Python')
        return 0
    d = OUT / 'dump'
    d.mkdir(exist_ok=True)
    if call([exe, 'dump', d.as_posix()]).returncode:
        return 1
    code = f"""
import pathlib
from esp_idf_nvs_partition_gen import nvs_partition_gen as g
d = pathlib.Path({str(d)!r})
plain, enc, key = (d / 'plain.bin').read_bytes(), (d / 'encrypted.bin').read_bytes(), (d / 'key.bin').read_bytes()
live = other = bad = 0
for page in range(len(plain) // 4096):
    p, e = plain[page * 4096:(page + 1) * 4096], enc[page * 4096:(page + 1) * 4096]
    bad += p[:64] != e[:64]
    for i in range(126):
        a, b = p[64 + 32 * i:96 + 32 * i], e[64 + 32 * i:96 + 32 * i]
        if p[32 + i // 4] >> (i % 4 * 2) & 3 == 2:
            live += 1
            bad += g.decrypt_data(b, key, page, i, 32) != a or a == b
        else:
            other += 1
            bad += b != bytes([b[0]]) * 32
print('  Espressif decrypt_data():', live, 'live entries,', other, 'others,', bad, 'differences')
raise SystemExit(bad != 0 or live < 50)
"""
    return call([py, '-c', code]).returncode


rc = rc or cross_check()
if rc or '--mutate' not in sys.argv:
    sys.exit(rc)

# Each fault must make at least one test fail
MUTANTS = [
    ('DONE is not checked for the key', '(v->nvs_is_image && v->key_match)', 'v->nvs_is_image'),
    ('the only copy in S is erased', 'v->stage_valid ? refuse(NVSENC_WHY_ONLY_STAGE, why) : NVSENC_DO_CLEAN', 'NVSENC_DO_CLEAN'),
    ('resume relies on the record it found', 'rc = add_record(io, REC_GO, &rec) < 0 ? -1 : 0;     // a fresh', 'rc = 0;     // a fresh'),
    ('scraps of a DONE stay while N is written', 'if (rc == 0) rc = void_done(io);', '(void)void_done;'),
    ('clean relies on the DONE it found', '(void)add_record(io, REC_DONE, &rec);  ', ''),
    ('GO is not checked for the key', 'if (!v->key_match) return refuse(NVSENC_WHY_STAGE_KEY, why);', ''),
    ('GO written before the image is verified', 'if (rc == 0 && memcmp(again, rec->sha, sizeof(again)) != 0) rc = -1;', 'rc = 0;'),
    ('stage header not erased first', 'int rc = erase_checked(io, NVSENC_AREA_STAGE, 0, c);', 'int rc = 0;'),
    ('copy starts without GO', 'if (step_stage(io, key, a, b, c, &rec, &go_tried) == 0) {', 'if (step_stage(io, key, a, b, c, &rec, &go_tried) == 0 && erase_checked(io, NVSENC_AREA_STAGE, 0, c) == 0) {'),
    ('no DONE record', 'if (rc == 0) rc = add_record(io, REC_DONE, rec) < 0 ? -1 : 0;', ''),
    ('records erased before the image', 'for (uint32_t i = io->sectors + 1; i-- > 0;) {', 'for (uint32_t i = 0; i < io->sectors + 1; i++) {'),
    ('erased entries copied as they are', 'memset(out + off, 0, ENTRY);    // erased', 'memcpy(out + off, in + off, ENTRY);    // erased'),
    ('unmarked entries copied as empty', '} else if (st != ST_EMPTY || i < dirty_end) {', '} else if (st != ST_EMPTY) {'),
    ('address not part of the encryption', 'memcpy(unit, &rel_addr, sizeof(rel_addr));', '(void)rel_addr;'),
    ('copy skips sectors that look right', 'if (rc == 0) rc = put_sector(io, NVSENC_AREA_NVS, base, a, b);',
     'if (rc == 0) rc = io->read(io->ctx, NVSENC_AREA_NVS, base, b, NVSENC_SECTOR);\n        if (rc == 0 && memcmp(a, b, NVSENC_SECTOR) != 0) rc = put_sector(io, NVSENC_AREA_NVS, base, a, b);'),
    ('an N wiped by a plain build is migrated', ': s->dead_enc >= WIPED_MIN ? NVSENC_N_WIPED', ''),
    ('no read-back after writing', 'memcmp(buf, data, NVSENC_SECTOR) == 0) {', 'true) {'),
    ('failed stage: GO may stay', 'r->open_plain = (!go_tried || erase_checked(io, NVSENC_AREA_STAGE, 0, c) == 0) &&\n                            nvsenc_stage_records(io, &go, &done) == 0 && !go;', 'r->open_plain = true; (void)go; (void)done; (void)go_tried;'),
]
text = (COMP / 'nvsenc_core.c').read_text(encoding='utf-8')
for name, old, new in MUTANTS:
    if text.count(old) != 1:
        sys.exit(f'mutant "{name}": the text to change was found {text.count(old)} times')


def try_mutant(i):
    _, old, new = MUTANTS[i]
    src, mexe = OUT / f'mutant{i}.c', OUT / f'mutant{i}.exe'
    src.write_text(text.replace(old, new), encoding='utf-8')
    link(build(src, OUT / f'mutant{i}.o', ['-w'] + SAN), mexe, objs)
    return call([mexe, 'quick'], stdout=subprocess.PIPE, text=True)


missed = 0
with concurrent.futures.ThreadPoolExecutor(4) as pool:
    for (name, _, _), r in zip(MUTANTS, pool.map(try_mutant, range(len(MUTANTS)))):
        first = next((l for l in r.stdout.splitlines() if l.startswith('FAIL')), f'exit code {r.returncode}')
        missed += r.returncode == 0
        print(f'{"MISSED " if r.returncode == 0 else "noticed"} {name}\n          {first[:150]}')
print(f'{len(MUTANTS) - missed} of {len(MUTANTS)} faults noticed')
sys.exit(1 if missed else 0)
