# encl.py <lib> <hexoff>...: nearest preceding defined symbol (nm -D, then nm) for each offset
import sys, subprocess
lib = sys.argv[1]
syms = []
for flag in (['-D'], []):
    out = subprocess.run(['xcrun', 'llvm-nm', '-C', '--defined-only'] + flag + [lib], capture_output=True, text=True).stdout
    for l in out.splitlines():
        p = l.split(None, 2)
        if len(p) == 3 and p[1] in 'tTwW':
            syms.append((int(p[0], 16), p[2]))
syms.sort()
for a in sys.argv[2:]:
    a = int(a, 16); best = None
    for v, n in syms:
        if v <= a: best = (v, n)
        else: break
    print(hex(a), best and '%s+0x%x' % (best[1], a - best[0]))
