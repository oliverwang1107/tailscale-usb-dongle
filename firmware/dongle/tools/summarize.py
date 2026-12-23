"""Summarise a (redacted) capture of the dongle's phase-1 test run.

Usage: python summarize.py logs/run.log
Prints identity, D6, PHASE lines, handshake log lines per phase, heap minima,
the last stack table and anything that looks like a crash.
"""
import re
import sys

text = open(sys.argv[1], encoding='utf-8', errors='replace').read().splitlines()
pick = re.compile(r'BOOT #|Our VPN IP|TAILNET (ip|state)|Generated new|Connecting to DERP|DERP handshake complete|'
                  r'STUN primary|entropy|D6 |PHASE |TESTS done|Guru|panic|abort\(|assert|rst:0x|Backtrace|'
                  r'REFUSED|stack overflow|WIFI lost')
for line in text:
    if pick.search(line):
        print(line)

print('\n-- handshakes (wg log lines) per phase --')
phase, counts = 'boot', {}
for line in text:
    m = re.search(r'PHASE (\S+) start', line)
    if m:
        phase = m.group(1)
    m = re.search(r'PHASE (\S+) done', line)
    if m:
        phase = 'after_' + m.group(1)
    if 'Handshake complete (initiator)' in line:
        counts.setdefault(phase, [0, 0])[0] += 1
    if 'Handshake initiation accepted (responder)' in line:
        counts.setdefault(phase, [0, 0])[1] += 1
for k, (i, r) in counts.items():
    print(f'{k:28s} initiator={i} responder={r}')

print('\n-- heap --')
mins = {}
for line in text:
    m = re.search(r'HEAP internal free=(\d+) min=(\d+) largest=(\d+) \| psram free=(\d+) min=(\d+)', line)
    if m:
        v = list(map(int, m.groups()))
        for k, x in zip(('int_free', 'int_min', 'int_largest', 'psram_free', 'psram_min'), v):
            mins.setdefault(k, []).append(x)
for k, v in mins.items():
    print(f'{k:12s} first={v[0]} last={v[-1]} lowest={min(v)} samples={len(v)}')
for line in text:
    if 'HEAP before MicroLink' in line:
        print(line.strip())

print('\n-- stacks (lowest unused per task over the run) --')
low = {}
for line in text:
    m = re.search(r'STACK (\S+)\s+prio=\S+\s+unused_min=(\d+)', line)
    if m:
        low[m.group(1)] = min(low.get(m.group(1), 1 << 30), int(m.group(2)))
for k in sorted(low):
    print(f'{k:16s} {low[k]}')
