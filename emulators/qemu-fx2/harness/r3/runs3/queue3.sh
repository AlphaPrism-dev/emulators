#!/bin/bash
# r3/runs3/queue3.sh: after queue2: FHD 119.88p again with an ltrace at NotifyMovieRecError entry (0xd89d0: w0, w1, lr = caller).
cd ~/fx2-work; Q=r3/runs3
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
until [ -f $Q/QUEUE2_DONE ]; do sleep 10; done
w; echo "$(date +%T) start r3u_lt30y"
DT=1 ACCEL="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on" DBGOPT="" SETTLE=3 W2=30 W3=120 MAX=600 \
  ./r2b/runb.sh r3u_lt30y n1 "MLLUUUUURRE.DE.DE.E.E." $Q/o_fhd420_l51_lt2.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
echo "$(date +%T) end r3u_lt30y"; touch $Q/QUEUE3_DONE
