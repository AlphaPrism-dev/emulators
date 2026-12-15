#!/bin/bash
# r3/runs3/queue5.sh: after queue4: open the function list of Top key 4 (Multi-Slc Center Btn) in the movie
# Custom Key/Dial Set. and page through it (no function is chosen, no REC), to see whether TC/UB Disp. Switch is offered.
cd ~/fx2-work; Q=r3/runs3
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
until [ -f $Q/QUEUE4_DONE ]; do sleep 10; done
w; echo "$(date +%T) start r3t_ck2"
SETTLE=3 NOREC=1 MAX=500 ./snap_menu_m14.sh n2 r3t_ck2 "MLLRDDRD.E.DDDRRRUUE.DDDDDDDDRRRRR." "$(cat modes/o_fhd420_l51.txt),sinkpass=9281074e" > r3t_ck2.out 2>&1
echo "$(date +%T) end r3t_ck2"; touch $Q/QUEUE5_DONE
