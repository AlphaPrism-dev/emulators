#!/bin/bash
# r2b/queue.sh: Runs B steps 1, 2, 5, one emulator at a time (waits while any qemu-system runs).
# Card MP4 copies are deleted after each check except r2b_sp50 (saved to artifacts by hand after review).
cd ~/fx2-work; w() { while pgrep -q qemu-system; do sleep 5; done; }
R=./r2b/runb.sh; F="MLLUUUUURRE."; SPEED="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on"
del() { rm -f $1/card/C0001.MP4; }
# step 1: speed re-run after the cpwidget fix (same lines as m14/queue_speed.sh)
w; ACCEL="$SPEED" DBGOPT="" SETTLE=55 W2=90 W3=150 MAX=800 $R r2b_sp50 f2 "${F}E.DE.E.UE." es_match/opts_h422_l52.txt ",mcfps=50" es_match/h422_l52.bin
w; ACCEL="$SPEED" DBGOPT="" SETTLE=3 W2=14 W3=120 MAX=600 $R r2b_sp120 n1 "${F}DE.DE.E.E." modes/o_fhd420_l51.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin; del r2b_sp120
w; NOCPW=1 ACCEL="$SPEED" DBGOPT="" SETTLE=55 W2=90 W3=150 MAX=800 $R r2b_sp50n f2 "${F}E.DE.E.UE." es_match/opts_h422_l52.txt ",mcfps=50" es_match/h422_l52.bin; del r2b_sp50n
# step 2: FHD 119.88p long take, DT=1 so W2 is exact to 1 s
for s in 30 17 15; do
w; DT=1 ACCEL="$SPEED" DBGOPT="" SETTLE=3 W2=$s W3=120 MAX=600 $R r2b_lt$s n1 "${F}DE.DE.E.E." modes/o_fhd420_l51.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin; del r2b_lt$s
done
# step 5: x_nfh60 recipe (thread=single) x3
for i in 1 2 3; do
w; SETTLE=3 W2=90 W3=150 MAX=800 $R r2b_nfh60_$i n1 "${F}DE.DE.E.UUUE.DE.DE." modes/o_fhd420_l42.txt ",mcfps=60000/1001" es_modes/fhd420_l42.bin; del r2b_nfh60_$i
done
echo done > r2b/QUEUE_DONE
