#!/bin/bash
# r3/runs3/queue4.sh: after queue3: one more S-I DCI load of d2 (r3u_dci2 froze right after the load).
cd ~/fx2-work; Q=r3/runs3; KM="keymap=70f8>1ab:66>71c9@2:718c>1f0"
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
until [ -f $Q/QUEUE3_DONE ]; do sleep 10; done
w; echo "$(date +%T) start r3u_dci3"
SETTLE=25 W2=30 W3=120 MAX=600 ./m14/run.sh r3u_dci3 d2 "" r2c/o_si_dci_l51.txt ",mcfps=24,$KM" r2c/si_dci_l51.bin
echo "$(date +%T) end r3u_dci3"; touch $Q/QUEUE4_DONE
