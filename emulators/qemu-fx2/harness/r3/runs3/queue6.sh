#!/bin/bash
# r3/runs3/queue6.sh: after queue5: FHD 119.88p with an ltrace at 0xfdd54 (the one-shot error callback that calls
# NotifyMovieRecError(0, 2)); its lr names the code that reports error 2.
cd ~/fx2-work; Q=r3/runs3
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
until [ -f $Q/QUEUE5_DONE ]; do sleep 10; done
w; echo "$(date +%T) start r3u_lt30z"
DT=1 ACCEL="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on" DBGOPT="" SETTLE=3 W2=30 W3=120 MAX=600 \
  ./r2b/runb.sh r3u_lt30z n1 "MLLUUUUURRE.DE.DE.E.E." $Q/o_fhd420_l51_lt3.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
echo "$(date +%T) end r3u_lt30z"; touch $Q/QUEUE6_DONE
