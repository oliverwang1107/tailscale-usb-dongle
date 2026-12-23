"""Build and run the host unit test of components/dongle_dns (test/host/test_dongle_dns.c).

Usage: python dns_host_test.py [build dir] [--mutate]     (default: build/host)
Compiler and flags as net_host_test.py: MSYS2 UCRT64 gcc, real ESP-IDF lwIP headers, UBSan in trap mode, -Werror.
MicroLink's public header comes from the patched tree (.cache/D-microlink, patch 0030): it is made here if needed.

--mutate: also damages the sources one line at a time (MUTANTS below) and checks that the test notices every one.
"""
import os, pathlib, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parents[1]
ROOT = HERE.parents[1]
GCC = pathlib.Path(r'C:\msys64\ucrt64\bin\gcc.exe')
IDF = pathlib.Path(os.environ.get('IDF_PATH', pathlib.Path.home() / 'esp/v5.5/esp-idf'))
COMP = HERE / 'components' / 'dongle_dns'
env = dict(os.environ, PATH=str(GCC.parent) + os.pathsep + os.environ.get('PATH', ''))

MUTANTS = [
    ('dns_answer.c', 'if (qlen < HDR || qlen > cap || (m[2] & 0x80)) {', 'if (qlen < HDR || qlen > cap) {'),
    ('dns_answer.c', 'if (qlen < HDR || qlen > cap || (m[2] & 0x80)) {', 'if (qlen > cap || (m[2] & 0x80)) {'),
    ('dns_answer.c', 'if (m[2] & 0x78) {', 'if (0) {'),
    ('dns_answer.c', 'm[4] == 0 && m[5] == 1', 'm[5] == 1'),
    ('dns_answer.c', 'if (end >= qlen || end - HDR >= NAME_MAX) {', 'if (end >= cap || end - HDR >= NAME_MAX) {'),
    ('dns_answer.c', 'if (end >= qlen || end - HDR >= NAME_MAX) {', 'if (end >= qlen) {'),
    ('dns_answer.c', '} else if (m[end] > 63) {', '} else if (m[end] >= 0xC0) {'),
    ('dns_answer.c', '} else if (m[end] > 63) {', '} else if (0) {'),
    ('dns_answer.c', 'if (!good || qlen - end < 1 + 4) {', 'if (!good) {'),
    ('dns_answer.c', 'if (cls != CLASS_IN) {', 'if (0) {'),
    ('dns_answer.c', 'if (b < 64 || b > 127) {', 'if (b < 0) {'),
    ('dns_answer.c', "(len > 1 && label[1] == '0')", '0'),
    ('dns_answer.c', 'return v <= 255 ? v : -1;', 'return v;'),
    ('dns_answer.c', 'before == 3 && c >= 0 && d >= 0', 'before >= 3 && c >= 0 && d >= 0'),
    ('dns_answer.c', 'before == 1 ? by_label', 'before >= 1 ? by_label'),
    ('dns_answer.c', 'if (h->len == len && same_name(label', 'if (h->len >= len && same_name(label'),
    ('dns_answer.c', "return c >= 'A' && c <= 'Z' ? c + 32 : c;", 'return c;'),
    ('dns_answer.c', 'if (t->n >= t->cap || ip == 0) return false;', 'if (ip == 0) return false;'),
    ('dns_answer.c', 'if (t->n >= t->cap || ip == 0) return false;', 'if (t->n >= t->cap) return false;'),
    ('dns_answer.c', 'ours = (left == want || cut) &&', 'ours = (left == want) &&'),
    ('dns_answer.c', 'ours = (left == want || cut) &&', 'ours = (left <= want) &&'),
    ('dns_answer.c', '            if (h->online) return h;\n            if (!hit) hit = h;\n        }\n    }\n    return hit;\n}\n\nstatic const dns_host_t *by_ip',
                     '            return h;\n        }\n    }\n    return hit;\n}\n\nstatic const dns_host_t *by_ip'),
    ('dns_answer.c', 'total == 0 || total > DNS_SUFFIX_MAX', 'total == 0'),
    ('dongle_dns.c', 'ip_current_input_netif() == s_netif && ', ''),
    ('dongle_dns.c', 'ip4_addr_cmp(ip4_current_dest_addr(), netif_ip4_addr(s_netif)) &&', ''),
    ('dongle_dns.c', 'qlen <= DNS_MSG_MAX) {', '1) {'),
    ('dongle_dns.c', 'heap_caps_free(old);', '(void)old;'),
    ('dongle_dns.c', '    if (tcpip_callback(swap_in_tcpip, t) != ERR_OK) {\n        heap_caps_free(t);\n    }', '    tcpip_callback(swap_in_tcpip, t);'),
    ('dongle_dns.c', 'udp_bind_netif(s_pcb, s_netif);', ''),
]


def build_and_run(out, comp, quiet=False):        # quiet: a mutant; it may leave something unused
    exe = out / 'test_dongle_dns.exe'
    cmd = [str(GCC), '-std=gnu11', '-O1', '-g', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter',
           '-fsanitize=undefined', '-fsanitize-undefined-trap-on-error',
           '-I', str(HERE / 'test' / 'host' / 'include'), '-I', str(COMP / 'include'), '-I', str(COMP),
           '-I', str(ROOT / '.cache' / 'D-microlink' / 'components' / 'microlink' / 'include'),
           '-I', str(IDF / 'components' / 'lwip' / 'lwip' / 'src' / 'include'),
           str(HERE / 'test' / 'host' / 'test_dongle_dns.c'), str(HERE / 'test' / 'host' / 'guard_page.c'),
           str(comp / 'dns_answer.c'), str(comp / 'dongle_dns.c'), '-o', str(exe)] + (['-Wno-unused', '-Wno-error'] if quiet else [])
    if not quiet:
        print(' '.join(cmd), flush=True)
    r = subprocess.run(cmd, env=env, capture_output=quiet)
    if r.returncode:
        return 'does not build' if quiet else r.returncode
    try:
        return subprocess.run([str(exe)], env=env, capture_output=quiet, timeout=120).returncode
    except subprocess.TimeoutExpired:
        return 'timeout'


def main():
    args = [a for a in sys.argv[1:] if a != '--mutate']
    out = pathlib.Path(args[0]) if args else HERE / 'build' / 'host'
    out.mkdir(parents=True, exist_ok=True)
    subprocess.run([sys.executable, str(ROOT / 'patches' / 'apply_patches.py'), '--src', str(ROOT / 'third_party' / 'microlink'),
                    '--patches', str(ROOT / 'patches'), '--out', str(ROOT / '.cache' / 'D-microlink')], check=True)
    rc = build_and_run(out, COMP)
    print(f'exit {rc}')
    if rc or '--mutate' not in sys.argv:
        sys.exit(rc)
    missed = 0
    for i, (name, old, new) in enumerate(MUTANTS):
        mdir = out / 'mutant'
        mdir.mkdir(exist_ok=True)
        for f in ('dns_answer.c', 'dongle_dns.c', 'dns_answer.h'):
            text = (COMP / f).read_text(encoding='utf-8')
            if f == name:
                assert text.count(old) == 1, (i, text.count(old), old)
                text = text.replace(old, new)
            (mdir / f).write_text(text, encoding='utf-8')
        rc = build_and_run(mdir, mdir, quiet=True)
        caught = rc not in (0, 'does not build')
        missed += not caught
        print(f'mutant {i:2} {"caught" if caught else "NOT CAUGHT"} ({rc}): {old.strip().splitlines()[0][:70]}', flush=True)
    print(f'{len(MUTANTS) - missed}/{len(MUTANTS)} mutants caught')
    sys.exit(missed != 0)


if __name__ == '__main__':
    main()
