#!/bin/bash
# m14/queue_speed.sh: the two speed-mode confirmation runs on the final trees (after m14/queue.sh)
cd ~/fx2-work
until [ -f m14/QUEUE_DONE ]; do sleep 10; done
w() { while pgrep -q qemu-system-aarch64; do sleep 5; done; }
SPEED="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on"; F="MLLUUUUURRE."
w; ACCEL="$SPEED" DBGOPT="" SETTLE=55 W2=90 W3=150 MAX=800 ./m14/run.sh x_sp50 f2 "${F}E.DE.E.UE." es_match/opts_h422_l52.txt ",mcfps=50" es_match/h422_l52.bin
w; ACCEL="$SPEED" DBGOPT="" SETTLE=3 W2=14 W3=120 MAX=600 ./m14/run.sh x_sp120 n1 "${F}DE.DE.E.E." modes/o_fhd420_l51.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
echo done > m14/SPEED_DONE
