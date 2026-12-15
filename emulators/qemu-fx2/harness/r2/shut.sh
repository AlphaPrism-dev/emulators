#!/bin/bash
# r2/shut.sh <tag>: re-make the lost shut2 evidence. Load f2 (Power Save Start Time = 1 Min) with snap_menu_w3_sd.sh
# NOREC=1 HOLD=1 BKDUMP=1 (CFexpress, cfx tree, thread=single), shared plugin, menu_extra14.txt WITHOUT sinkpass=.
# Keys (STATUS.md shutdown section): MLUUURLDDDDDDDDR = Setup > Power Setting Option, DEUUUUE = Power Save Start Time
# list -> Off (opens dlg_uud018), U.E = confirm, then M to close the menu. Pool log every 55 s as r2/long.sh; stop
# 30 s after "uipc_stat_kernel.txt Created." (the oom) appears, or when MAX ends.
cd ~/fx2-work; t=$1; F=$HOME/fx2-work; D=$F/$t
hmp() { python3 $F/qmpc.py $D/qmp.sock "$1"; }
gt() { grep -ao '^\[ *[0-9.]*\]' $D/con.log | tail -1 | tr -d '[] '; }
NOREC=1 HOLD=1 BKDUMP=1 MAX=${MAX:-1100} ./snap_menu_w3_sd.sh f2 $t "MLUUURLDDDDDDDDR..DEUUUUE.U.E..M." "$(sed -e 's/,sinkpass=9281074e//' -e "s|[$]HOME|$HOME|g" menu_extra14.txt)" > $t.out 2>&1 &
sleep 3; until [ -S $D/qmp.sock ]; do sleep 1; done; sleep 10
echo "first guest time after load: $(gt)" > $D/pool.log
while kill -0 $! 2>/dev/null; do
  p=$(hmp "x /2wx 0xffffff80005d7730" 2>/dev/null | tr -d '\r' | head -1)
  echo "$(date +%H:%M:%S) guest=$(gt) pool(+0x30 free,+0x34 min)=$p scr0039=$(grep -ac scr0039 $D/con.log) oom=$(grep -ac 'uipc_stat_kernel' $D/con.log)" >> $D/pool.log
  if grep -aq 'uipc_stat_kernel' $D/con.log; then echo "oom line: $(grep -a 'uipc_stat_kernel' $D/con.log | head -1)" >> $D/pool.log; sleep 30; touch $D/stop; break; fi
  sleep 20
done
wait; echo "end: $(date +%H:%M:%S)" >> $D/pool.log
rm -f $D/dbg.log $D/ulog*.bin; echo done > $D/DONE
