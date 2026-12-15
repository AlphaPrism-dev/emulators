#!/bin/bash
# r4/runsC/fbpool.sh: r3/fbpool.sh calling r4/runsC/fb.sh (MAX passed through).
# r3/fbpool.sh <tag> <qemu tree>: r2/fb.sh (env NOSINK MCCMD W3 passed through) plus a pool log as r2/long.sh
# (osal "normal vblock" pool, HMP x at 0xffffff80005d7720: +0x20 size, +0x30 free bytes, +0x34 low-water mark;
# the address is the one the shutdown track found for snapshots [assumption: same in a full boot; +0x20 must read
# 0x80000]) every 30 s into <tag>/pool.log, and at the first "uipc_stat_kernel.txt Created" a dump of all guest RAM
# (4 GiB at PA 0x400000000) searched for the "oom triggered by qid" text, kept as <tag>/uipc_stat_kernel.txt.
cd ~/fx2-work; t=$1; D=$HOME/fx2-work/$t
r4/runsC/fb.sh $t $2 & fb=$!
until [ -S $D/qmp.sock ] || ! kill -0 $fb 2>/dev/null; do sleep 1; done
hmp() { python3 ~/fx2-work/qmpc.py $D/qmp.sock "$1"; }
gt() { grep -ao '^\[ *[0-9.]*\]' $D/con.log | tail -1 | tr -d '[] '; }
got=0; last=0
while kill -0 $fb 2>/dev/null && [ -S $D/qmp.sock ]; do
  now=$(date +%s)
  if [ $((now-last)) -ge 30 ]; then last=$now
    echo "$(date +%H:%M:%S) guest=$(gt) pool(+0x20 size,+0x24,+0x30 free,+0x34 min)=$(hmp 'x /6wx 0xffffff80005d7720' | tr -d '\r' | tr '\n' ' ') oom=$(grep -ac oom $D/con.log) scr0039=$(grep -ac scr0039 $D/con.log)" >> $D/pool.log
  fi
  if [ $got = 0 ] && grep -aq "uipc_stat_kernel.txt Created" $D/con.log; then got=1; sleep 3
    echo "$(date +%H:%M:%S) oom seen at guest $(gt): dumping RAM" >> $D/pool.log
    # HMP pmemsave: relative file name (an absolute path is parsed as an expression) and at most 4 GiB - 1 per call
    for i in 0 1 2 3; do hmp "pmemsave $((0x400000000 + i*0x40000000)) 0x40000000 ram$i.bin" >/dev/null; done; cat $D/ram[0-3].bin > $D/ram.bin; rm -f $D/ram[0-3].bin
    python3 - $D/ram.bin $D/uipc_stat_kernel.txt <<'PY'
import sys, mmap
f = open(sys.argv[1], 'rb'); m = mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ); out = open(sys.argv[2], 'w')
p = 0; n = 0
while n < 8:
    p = m.find(b'oom triggered by qid', p)
    if p < 0: break
    end = m.find(b'\0', p, p + 65536); end = end if end > 0 else p + 65536
    out.write('=== copy %d at RAM offset 0x%x (PA 0x%x)\n' % (n, p, 0x400000000 + p)); out.write(m[p:end].decode('latin-1')); out.write('\n')
    p = end; n += 1
print('copies found:', n)
PY
    rm -f $D/ram.bin
    echo "$(date +%H:%M:%S) uipc_stat_kernel copies: $(grep -c '^=== copy' $D/uipc_stat_kernel.txt)" >> $D/pool.log
  fi
  sleep 3
done
wait $fb
echo "end: $(grep -a 'summary\|passed dst=9281074e' $D/cp.log | tr '\n' ' ')" >> $D/pool.log
