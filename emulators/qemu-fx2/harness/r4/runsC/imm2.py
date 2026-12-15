# imm2.py <lo16 hex> <file>...: movz wN,#lo then movk wN,#hi,lsl16 within 8 insns (or the reverse); prints file, offset, full constant
import sys, struct, collections
lo = int(sys.argv[1], 16); c = collections.Counter(); where = collections.defaultdict(set)
for fn in sys.argv[2:]:
    try: b = open(fn, 'rb').read()
    except Exception: continue
    n = len(b) // 4; w = struct.unpack('<%dI' % n, b[:n*4])
    for i, x in enumerate(w):
        if (x & 0x7fffffe0) == (0x52800000 | (lo << 5)):
            rd = x & 31
            for j in range(i + 1, min(i + 9, n)):
                y = w[j]
                if (y & 0x7fe0001f) == (0x72a00000 | rd):
                    v = ((y >> 5) & 0xffff) << 16 | lo; c[v] += 1; where[v].add(fn.split('/')[-1]); break
for v, k in c.most_common(30):
    print('%08x %d %s' % (v, k, ' '.join(sorted(where[v]))[:200]))
