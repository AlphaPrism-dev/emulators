#!/bin/bash
# r3/runs3/queue8.sh: after queue7: TC/UB type 3 try. Movie Custom Key/Dial Set. > MOVIE Button > function list >
# group 6 Display Option > first item (expected TC/UB Disp. Switch; checked on the k*.png), ENTER, MENU x2, then REC.
# If our REC input (gpio17 0x144000 -> 0x1f0) is the MOVIE Button, REC toggles the TC/UB display instead of recording.
cd ~/fx2-work; Q=r3/runs3
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
until [ -f $Q/QUEUE7_DONE ]; do sleep 10; done
w; echo "$(date +%T) start r3u_tc3"
SETTLE=3 W2=20 W3=60 MAX=500 ./m14/run.sh r3u_tc3 n2 "MLLRDDRD.E.DDDRRRUUE.LDDDDDR.E.M.M." es_match/opts_h422_l51.txt ",mcfps=30000/1001" es_match/h422_l51.bin
echo "$(date +%T) end r3u_tc3"; touch $Q/QUEUE8_DONE
