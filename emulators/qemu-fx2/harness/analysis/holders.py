# holders.py <sample.txt>: samples spent inside MMIO handlers (BQL held), by the handler called from memory_region_{read,write}_accessor
import re, sys, collections
lines = open(sys.argv[1]).read().split('\n')
st = lines.index('Call graph:') + 1; end = next(i for i in range(st, len(lines)) if lines[i].startswith('Total number'))
rx = re.compile(r'^([ +!:|]*?)(\d+) (\S+)')
c = collections.Counter(); prev = None
for l in lines[st:end]:
    m = rx.match(l)
    if not m: continue
    d, n, f = len(m.group(1)), int(m.group(2)), m.group(3)
    if prev and prev[1] in ('memory_region_read_accessor', 'memory_region_write_accessor') and d > prev[0]:
        c[f] += n
    prev = (d, f)
for k, v in c.most_common(15): print(v, k)
