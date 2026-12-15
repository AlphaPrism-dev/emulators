# imm.py <file>...: find 32-bit constant 0x00910042 as data words and as movz/movk pairs (same reg, within 8 insns)
import sys, struct
V = 0x00910042
for fn in sys.argv[1:]:
    try: b = open(fn, 'rb').read()
    except Exception: continue
    hits = []
    p = b.find(struct.pack('<I', V))
    while p >= 0:
        hits.append(('data', p)); p = b.find(struct.pack('<I', V), p + 1)
    n = len(b) // 4
    w = struct.unpack('<%dI' % n, b[:n*4])
    for i, x in enumerate(w):
        # movz w/x rd, #0x42 (hw=0): 0x52800000|imm16<<5|rd (32-bit) or 0xd2800000 (64-bit)
        if (x & 0x7fffffe0) == (0x52800000 | (0x42 << 5)):
            rd = x & 31
            for j in range(i + 1, min(i + 9, n)):
                y = w[j]
                if (y & 0x7fffffff) == (0x72a00000 | (0x91 << 5) | rd):
                    hits.append(('movz/movk', i * 4)); break
        # movz #0x91,lsl16 then movk #0x42
        if (x & 0x7fffffe0) == (0x52a00000 | (0x91 << 5)):
            rd = x & 31
            for j in range(i + 1, min(i + 9, n)):
                if (w[j] & 0x7fffffff) == (0x72800000 | (0x42 << 5) | rd):
                    hits.append(('movz/movk', i * 4)); break
    for k, o in hits:
        print('%s %s 0x%x' % (fn, k, o))
