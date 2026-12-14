#!/bin/bash
# r3/apo_hold.sh <snap> <tag> <hold s>: load an SD snapshot (cfx tree) with snap_menu_m14_hold.sh, no keys, no REC,
# keep it idle until the guest uptime is >= the first guest time after the load + <hold s>, log scr0039 / Shutdown
# lines every 30 s into <tag>/hold.log, then MENU (x1.png, proves the UI is alive) and stop.
cd ~/fx2-work; s=$1; t=$2; H=$3; D=$HOME/fx2-work/$t
gt() { grep -ao '^\[ *[0-9.]*\]' $D/con.log | tail -1 | tr -d '[] '; }
SD=1 NOREC=1 HOLD=1 SETTLE=5 MAX=$((H+400)) ./snap_menu_m14_hold.sh $s $t "" "$(sed "s|[$]HOME|$HOME|g" menu_extra14.txt)" > $t.out 2>&1 & p=$!
until [ -S $D/qmp.sock ] || ! kill -0 $p 2>/dev/null; do sleep 1; done
# r4: wait for the first kernel timestamp after the load; con.log has none for the first ~90 s (r3_a1_hold: [206.05]),
# and an empty g0 broke the hold-time stop
g0=; until [ -n "$g0" ] || ! kill -0 $p 2>/dev/null; do sleep 2; g0=$(gt); done
echo "first guest time after load: $g0" > $D/hold.log
while kill -0 $p 2>/dev/null; do
  g=$(gt); echo "$(date +%H:%M:%S) guest=$g scr0039=$(grep -ac scr0039 $D/con.log) Shutdown=$(grep -ac 'Shutdown\]' $D/con.log) uipc=$(grep -ac uipc_stat $D/con.log)" >> $D/hold.log
  [ -n "$g" ] && [ -n "$g0" ] && [ "$(echo "$g >= $g0 + $H" | bc)" = 1 ] && break; sleep 30
done
echo "hold end: guest $(gt) (first $g0)" >> $D/hold.log
if [ -S $D/qmp.sock ] && kill -0 $p 2>/dev/null; then ./sdkey.sh $D M >> $D/hold.log; else echo "VM already gone (MAX reached?): no MENU key" >> $D/hold.log; fi
touch $D/stop; wait $p
echo "end: scr0039=$(grep -ac scr0039 $D/con.log) Shutdown=$(grep -a 'Shutdown\]' $D/con.log | head -2 | tr '\n' ' ')" >> $D/hold.log
rm -f $D/dbg.log $D/ulog*.bin; echo done > $D/DONE
