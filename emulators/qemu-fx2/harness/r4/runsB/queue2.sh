#!/bin/bash
# r4/runsB/queue2.sh: after queue.sh. TC continuity retry: same as r4b_tc but W3=300, so REC2 comes ~300 s after the first
# stop (r4b_tc: REC2 ~120 s after the stop, ~50 s after av-cam cmd 4; its sequence 0x41 never reached 0x381ce68).
cd ~/fx2-work; Q=r4/runsB
until [ -f $Q/QUEUE_DONE ]; do sleep 10; done
w() { while :; do while pgrep -q -f qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q -f qemu-system-aarch64 && continue
      l=$(sysctl -n vm.loadavg | awk '{print $2}'); awk -v l=$l 'BEGIN{exit !(l < 8)}' && break; echo "$(date +%T) load $l, waiting"; sleep 20; done; }
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; { echo "$*"; declare -f "$1" 2>/dev/null; } > $t.cmd
        echo "$(date +%T) start $t (load $(sysctl -n vm.loadavg))"; "$@"; echo "$(date +%T) end $t"; }
run r4b_tc2 env REC2=1 SETTLE=3 W2=30 W3=300 MAX=1200 $Q/run_b.sh r4b_tc2 n2 "" es_match/opts_h422_l51.txt ",mcfps=30000/1001" es_match/h422_l51.bin
echo "$(date +%T) queue2 done"; touch $Q/QUEUE2_DONE
