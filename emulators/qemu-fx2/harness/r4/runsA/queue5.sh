#!/bin/bash
# r4/runsA/queue5.sh: round-4 Runs A, NTSC retry with C1 later (SETTLE=25) and REC 100 s after C1, one emulator at a time. Before each start: pgrep empty, random 2-6 s wait,
# pgrep empty again, 1-min load average below 8, more than 25 GB free.
cd ~/fx2-work; L=r4/runsA/queue5.log; CFX=$HOME/sony-fx2-qemu-cfx; MAIN=$HOME/sony-fx2-qemu-11.1.3
guard() { while :; do
  while pgrep -f qemu-system-aarch64 >/dev/null; do sleep 10; done
  sleep $((RANDOM % 5 + 2)); pgrep -f qemu-system-aarch64 >/dev/null && continue
  l=$(sysctl -n vm.loadavg | awk '{print $2}'); [ "$(echo "$l < 8" | bc)" = 1 ] || { sleep 20; continue; }
  fr=$(df -g ~ | awk 'NR==2{print $4}'); [ "$fr" -gt 25 ] || { echo "$(date +%T) disk $fr GB: stop" >> $L; exit 1; }
  echo "$(date +%T) start $1 (load $l, free $fr GB)" >> $L; break; done; }
run() { local n=$1; shift; [ -f $n/DONE ] && { echo "$(date +%T) skip $n (DONE)" >> $L; return; }; guard $n; "$@"; echo "$(date +%T) end $n" >> $L; }
run r4_fb_ntsc4 env SETTLE=25 W1=100 BK=r2c/bk_ntsc_psoff.bin BTOFF=0 MCFPS=30000/1001 r4/fb4b.sh r4_fb_ntsc4 $CFX
echo "$(date +%T) QUEUE5 DONE" >> $L; touch r4/runsA/QUEUE5_DONE
