# leaf.py <sample.txt> [thread-substring]: self samples per function (leaf frames) in one thread of a macOS `sample` report
import re, sys, collections
lines = open(sys.argv[1]).read().split('\n'); want = sys.argv[2] if len(sys.argv) > 2 else 'CPU'
st = lines.index('Call graph:') + 1; end = next(i for i in range(st, len(lines)) if lines[i].startswith('Total number'))
rx = re.compile(r'^([ +!:|]*?)(\d+) (.*)$')
rows = []
for l in lines[st:end]:
    m = rx.match(l)
    if m: rows.append((len(m.group(1)), int(m.group(2)), m.group(3)))
c = collections.Counter(); inth = False; tot = 0
for i, (d, n, f) in enumerate(rows):
    if d <= 4: inth = want in f; continue
    if not inth: continue
    nxt = rows[i + 1][0] if i + 1 < len(rows) else 0
    kids = 0; j = i + 1
    while j < len(rows) and rows[j][0] > d:
        if rows[j][0] == rows[i + 1][0]: kids += rows[j][1]
        j += 1
    self_ = n - kids
    if self_ > 0:
        name = re.sub(r'\s+\+ [\d,.]+.*$', '', f); name = re.sub(r'\s+\[0x[0-9a-f]+(,.*)?\].*$', '', name)
        if 'unknown binary' in name: name = 'JIT (generated code)'
        c[name] += self_; tot += self_
print('total', tot)
for k, v in c.most_common(int(sys.argv[3]) if len(sys.argv) > 3 else 30): print(f'{v:6d} {100*v/tot:5.1f}%  {k}')
