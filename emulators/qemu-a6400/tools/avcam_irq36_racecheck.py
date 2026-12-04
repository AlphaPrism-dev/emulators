"""avcam_irq36_racecheck.py <dw.txt>... (E0824) : find IRQ-36 delegate calls on an object torn down after the dispatcher copied it.

A dispatch window on CPU c runs from DCOPY (lock 0x13 released, copies taken) to DDONE.  If a TDOWN of
object X on another CPU falls inside the window, and the window then calls the delegate on X (ENTER this=X),
that call used a copy taken before the teardown.  Reported with the +0x48 value the call saw.
"""
import re
import sys
from collections import Counter

ev = re.compile(r'\s*\d+ (\w+) cpu=(\d+)(.*)')
for path in sys.argv[1:]:
    open_win = {}          # cpu -> list of torn-down objects seen during the window
    stats = Counter()
    hits = []
    for line in open(path, errors='replace'):
        m = ev.match(line)
        if not m:
            continue
        kind, cpu, rest = m.group(1), int(m.group(2)), m.group(3)
        if kind == 'DCOPY':
            open_win[cpu] = []
            stats['dispatch'] += 1
        elif kind == 'DDONE':
            open_win.pop(cpu, None)
        elif kind == 'TDOWN':
            this = re.search(r'this=(0x[0-9a-f]+)', rest).group(1)
            stats['teardown ' + this] += 1
            for c, lst in open_win.items():
                if c != cpu:
                    lst.append(this)
                    stats['teardown inside another CPU window'] += 1
        elif kind == 'ENTER' and cpu in open_win:
            this = re.search(r'this=(0x[0-9a-f]+)', rest).group(1)
            p48 = re.search(r'\+48=(0x[0-9a-f]+)', rest).group(1)
            if this in open_win[cpu]:
                hits.append((this, p48, line.strip()[:120]))
    print(f'== {path}')
    for k, v in sorted(stats.items()):
        print(f'   {k}: {v}')
    print(f'   delegate called after its object was torn down in the same window: {len(hits)}')
    for h in hits[:10]:
        print('     ', h)
