#!/bin/bash
# Compare im.elf threads of a co-sim AP with the camera snapshot. usage: tools/imdiff.sh <run>/ap
cd "$(dirname "$0")/.."
python3 tools/gsh.py "$1" 'cat /proc/uptime; P=$(pidof im.elf); for t in /proc/$P/task/*; do echo "$(cat $t/comm)|$(cat $t/syscall)"; done' 12 > "$1/im_syscalls.txt"
head -1 "$1/im_syscalls.txt"
python3 - "$1/im_syscalls.txt" <<'PY'
import collections, sys
def names(p): return collections.Counter(l.split('|')[0].strip() for l in open(p) if '|' in l)
e = names(sys.argv[1]); c = names('inputs/camera/im_syscalls.txt')
print('emu', sum(e.values()), 'cam', sum(c.values()))
print('missing:', sorted((c - e).elements()))
print('extra:', sorted((e - c).elements()))
PY
