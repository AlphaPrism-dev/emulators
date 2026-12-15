#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r2/long.sh <tag> [hold s, default 950]: long uptime with the SHARED plugin (libcp_responder_cur.dylib) and
# menu_extra14.txt (sinkpass=9281074e on). Loads f3 with snap_menu_w3_sd.sh NOREC=1 HOLD=1 (CFexpress, cfx tree,
# thread=single), logs the osal "normal vblock" pool every 55 s (HMP x at 0xffffff80005d7700 +0x30 free bytes,
# +0x34 low-water mark, the shutdown track's address for these snapshots) with the guest time and scr0039/oom counts,
# until the guest uptime is >= the first guest time + <hold s>; then MENU (sdkey.sh, screenshot x1.png), MENU again
# to close it (x2.png), REC 30 s (CFexpress REC value 0x044000), stop, wait 120 s, touch stop (the script reads the card).
cd ~/fx2-work; t=$1; H=${2:-950}; F=$HOME/fx2-work; D=$F/$t
R="$FX2_REPO"
hmp() { python3 $F/qmpc.py $D/qmp.sock "$1"; }
gt() { grep -ao '^\[ *[0-9.]*\]' $D/con.log | tail -1 | tr -d '[] '; }
NOREC=1 HOLD=1 MAX=$((H+600)) ./snap_menu_w3_sd.sh f3 $t "" "$(sed "s|[$]HOME|$HOME|g" menu_extra14.txt),cpwidget=$D/cpw.raw" > $t.out 2>&1 &
sleep 3; until [ -S $D/qmp.sock ]; do sleep 1; done; sleep 10
g0=$(gt); echo "first guest time after load: $g0" > $D/pool.log
while :; do
  g=$(gt); p=$(hmp "x /2wx 0xffffff80005d7730" | tr -d '\r' | head -1)
  echo "$(date +%H:%M:%S) guest=$g pool(+0x30 free,+0x34 min)=$p scr0039=$(grep -ac scr0039 $D/con.log) oom=$(grep -ac oom $D/con.log) shutdown=$(grep -ac -i 'shutdown' $D/con.log)" >> $D/pool.log
  [ $(echo "$g >= $g0 + $H" | bc) = 1 ] && break
  kill -0 $! 2>/dev/null || { echo "qemu gone" >> $D/pool.log; exit 1; }
  sleep 55
done
echo "hold reached: guest $(gt) (first $g0)" >> $D/pool.log
./sdkey.sh $D M >> $D/pool.log; ./sdkey.sh $D M >> $D/pool.log
python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" $D/qmp.sock gpio17-in 0x044000 0.4; echo "REC pressed at guest $(gt)" >> $D/pool.log
for i in 1 2 3 4 5 6; do sleep 5; cp $D/surf.raw $D/r$i.raw; cp $D/cpw.raw $D/c$i.raw 2>/dev/null; done
python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" $D/qmp.sock gpio17-in 0x044000 0.4; echo "REC stop pressed at guest $(gt)" >> $D/pool.log
sleep 120; p=$(hmp "x /2wx 0xffffff80005d7730" | tr -d '\r' | head -1)
echo "end guest=$(gt) pool=$p scr0039=$(grep -ac scr0039 $D/con.log) oom=$(grep -ac oom $D/con.log)" >> $D/pool.log
touch $D/stop; wait
for r in $D/r*.raw; do i=${r##*/r}; i=${i%.raw}; python3 "$R/emulators/qemu-fx2/tools/gpe_surface_png.py" $r $D/rec$i.png --cp $D/c$i.raw >/dev/null 2>&1; done
rm -f $D/dbg.log $D/ulog*.bin
r2/check.sh $t es_match/h422_l51.bin > /dev/null; echo done > $D/DONE
