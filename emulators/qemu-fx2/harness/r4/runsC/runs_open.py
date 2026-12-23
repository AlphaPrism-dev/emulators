# runs_open.py <cp.log>: scheduler runs started (ltrace +35a4084, x0 = id) without a matching end (+35a40a8), with line and host t
import sys, re, collections
st = collections.defaultdict(list); en = collections.Counter()
for n, l in enumerate(open(sys.argv[1], errors='replace'), 1):
    m = re.match(r'ltrace \+(35a4084|35a40a8) \S+ (cpu\d+) t=(\d+) x0=(\w+)', l)
    if not m: continue
    i = int(m.group(4), 16)
    if m.group(1) == '35a4084': st[i].append((n, m.group(2), m.group(3)))
    else: en[i] += 1
for i, v in st.items():
    if len(v) > en[i]: print('open run %x: %d starts, %d ends, last start line %d %s t=%s' % (i, len(v), en[i], *v[-1]))
