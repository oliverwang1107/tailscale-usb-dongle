"""Markdown tables from usb_bench.py result files.  python summarize.py results/*.jsonl"""
import json, sys, collections

METRIC = {'down': ['down'], 'up': ['up'], 'both': ['down', 'up', 'sum'], 'echo': ['echoed'], 'tunnel': ['tunnel'],
          'udpdown': ['udpdown'], 'udpup': ['udpup']}
rows = collections.defaultdict(list)
cfgs = {}
for path in sys.argv[1:]:
    for line in open(path):
        r = json.loads(line)
        rows[(r['tag'], r['test'])].append(r['result'])
        c = r['config']
        cfgs[r['tag']] = f"{c['in_n']}x{c['in_size']} / {c['out_n']}x{c['out_size']}"
print('| setting (NTB in / out) | test | Mbit/s per run | mean | notes |')
print('| --- | --- | --- | --- | --- |')
for (tag, test), res in rows.items():
    for m in METRIC[test]:
        vals = [r.get(m) for r in res if m in r]
        notes = []
        for k in ('lost', 'tx_drop_full', 'rx_drop', 'rx_stalls', 'tx_drop_link', 'link_downs', 'error'):
            v = [r[k] for r in res if r.get(k)]
            if v: notes.append(f'{k} {"/".join(map(str, v))}')
        if test == 'both' and m != 'sum': notes = []
        cpu = [r['cpu'] for r in res if 'cpu' in r]
        if m == METRIC[test][-1] and cpu: notes.append('cpu ' + '; '.join(c.replace('cpu0 ', '').replace(' cpu1 ', '/') for c in cpu))
        mean = sum(vals) / len(vals) if vals else 0
        print(f"| {tag} {cfgs[tag]} | {test}{'.' + m if test == 'both' else ''} | {' / '.join(f'{v:.2f}' for v in vals)} | {mean:.2f} | {', '.join(notes)} |")
