#!/bin/bash
# r3/runs2/queue2.sh: Runs 2 additions, after queue.sh (QUEUE_DONE). NTSC XAVC S 4K 59.94p 150M 4:2:0 (offered: list seen in r3s_n4k60_list).
cd ~/fx2-work
w() { until [ -f r3/runs2/QUEUE_DONE ]; do sleep 10; done; while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
R=./m14/run.sh; F="MLLUUUUURRE."; Q=r3/runs2
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; echo "$(date +%T) start $t"; "$@"; echo "$(date +%T) end $t"; }
run r3s_n4k60_150 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k60_150 n2 "${F}E.DE.E.UE.DE.DE." modes/o_h420_l52.txt ",mcfps=60000/1001" es_modes/h420_l52.bin
echo "$(date +%T) queue2 done"; touch $Q/QUEUE2_DONE
