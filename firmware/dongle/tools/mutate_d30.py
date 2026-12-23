"""D30 mutation check: each variant of dongle_mtu.c / dongle_fwd.c must make test/host/test_dongle_net.c fail."""
import os, pathlib, shutil, subprocess, sys
HERE = pathlib.Path(__file__).resolve().parents[1]
IDF = pathlib.Path(os.environ.get('IDF_PATH', pathlib.Path.home() / 'esp/v5.5/esp-idf'))
GCC = r'C:\msys64\ucrt64\bin\gcc.exe'
W = HERE / 'build' / 'host' / 'mut30'
src = (HERE / 'components/dongle_net/dongle_mtu.c').read_text(encoding='utf-8')
fwd = (HERE / 'components/dongle_net/dongle_fwd.c').read_text(encoding='utf-8')
M = [
 ('raise MSS', 'mtu', '        if (mss <= max_mss) {\n            continue;\n        }\n', '        (void)mss;\n'),
 ('no checksum write-back', 'mtu', '    pbuf_take_at(p, t + 16, 2, (u16_t)(hlen + 16));\n', ''),
 ('one word only at odd offset', 'mtu', 'const int words = (o & 1) ? 2 : 1;', 'const int words = 1;'),
 ('first pbuf only', 'mtu', '        if (pbuf_take_at(p, t + o, 2, (u16_t)(hlen + o)) != ERR_OK) {\n            return DONGLE_MSS_MALFORMED;    // cannot happen after the length checks above\n        }',
  '        if (hlen + o + 2u <= p->len) memcpy((u8_t *)p->payload + hlen + o, t + o, 2);'),
 ('ICMP to the destination', 'mtu', '    ip4_addr_copy(src, iph->src);', '    ip4_addr_copy(src, iph->dest);'),
 ('next-hop MTU missing', 'mtu', '    b[6] = (u8_t)(mtu >> 8);\n    b[7] = (u8_t)mtu;\n', ''),
 ('no rate limit', 'mtu', 'if (!rate_ok()) {', 'if (0) {'),
 ('DF ignored', 'mtu', ' && (IPH_OFFSET(iph) & PP_HTONS(IP_DF));', ';'),
 ('ICMP checksum missing', 'mtu', '    memcpy(b + 2, &ck, 2);', '    (void)ck;'),
 ('ICMP about ICMP errors', 'mtu', 'type == ICMP_DUR || ', ''),
 ('frag check before D28', 'fwd', '    if (inp == ncm) {\n', '    if (inp == ncm && dongle_too_big_df(p, 1280)) { dongle_send_frag_needed(p, inp, 1280); return 0; }\n    if (inp == ncm) {\n'),
 ('no clamp WG->host', 'fwd', '            count_mss(dongle_mss_clamp(p, DONGLE_MSS_MAX), &s.mss_clamped_in);\n', ''),
]
env = dict(os.environ, PATH=r'C:\msys64\ucrt64\bin;' + os.environ['PATH'])
for name, which, old, new in M:
    shutil.rmtree(W, ignore_errors=True); W.mkdir(parents=True)
    a, b = src, fwd
    if which == 'mtu':
        assert old in a, name; a = a.replace(old, new)
    else:
        assert old in b, name; b = b.replace(old, new, 1)
    (W / 'dongle_mtu.c').write_text(a, encoding='utf-8'); (W / 'dongle_fwd.c').write_text(b, encoding='utf-8')
    cmd = [GCC, '-std=gnu11', '-O1', '-Wall', '-Wextra', '-Werror', '-Wno-unused-parameter', '-Wno-unused-function',
           '-fsanitize=undefined', '-fsanitize-undefined-trap-on-error', '-DIP_NAPT_TIMEOUT_MS_UDP=60000',
           '-I', str(HERE / 'test/host/include'), '-I', str(HERE / 'components/dongle_net/include'),
           '-I', str(HERE / 'components/dongle_net'), '-I', str(IDF / 'components/lwip/lwip/src/include'),
           str(HERE / 'test/host/test_dongle_net.c'), str(W / 'dongle_fwd.c'), str(W / 'dongle_mtu.c'),
           str(HERE / 'components/dongle_net/dongle_dhcps.c'), str(IDF / 'components/lwip/lwip/src/core/inet_chksum.c'),
           '-o', str(W / 't.exe')]
    r = subprocess.run(cmd, capture_output=True, text=True, env=env)
    if r.returncode:
        print(f'{name:32s} COMPILE ERROR', r.stderr[-300:]); continue
    r = subprocess.run([str(W / 't.exe')], capture_output=True, text=True, env=env)
    last = (r.stdout.strip().splitlines() or ['(crash)'])[-1]
    print(f'{name:32s} {"CAUGHT" if r.returncode else "NOT CAUGHT"}: {last}')
shutil.rmtree(W, ignore_errors=True)
