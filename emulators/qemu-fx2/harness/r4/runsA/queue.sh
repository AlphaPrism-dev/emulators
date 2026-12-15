#!/bin/bash
# r4/runsA/queue.sh: round-4 Runs A, one emulator at a time. Before each start: pgrep empty, random 2-6 s wait,
# pgrep empty again, 1-min load average below 8, more than 25 GB free.
cd ~/fx2-work; L=r4/runsA/queue.log; CFX=$HOME/sony-fx2-qemu-cfx; MAIN=$HOME/sony-fx2-qemu-11.1.3
guard() { while :; do
  while pgrep -f qemu-system-aarch64 >/dev/null; do sleep 10; done
  sleep $((RANDOM % 5 + 2)); pgrep -f qemu-system-aarch64 >/dev/null && continue
  l=$(sysctl -n vm.loadavg | awk '{print $2}'); [ "$(echo "$l < 8" | bc)" = 1 ] || { sleep 20; continue; }
  fr=$(df -g ~ | awk 'NR==2{print $4}'); [ "$fr" -gt 25 ] || { echo "$(date +%T) disk $fr GB: stop" >> $L; exit 1; }
  echo "$(date +%T) start $1 (load $l, free $fr GB)" >> $L; break; done; }
run() { local n=$1; shift; [ -f $n/DONE ] && { echo "$(date +%T) skip $n (DONE)" >> $L; return; }; guard $n; "$@"; echo "$(date +%T) end $n" >> $L; }
run r4_fb_main  env NOSINK=1 MCCMD=0:1:3:4 r2/fb.sh r4_fb_main $MAIN
run r4_fb_cfx_a env NOSINK=1 MCCMD=0:1:3:4 r2/fb.sh r4_fb_cfx_a $CFX
run r4_fb_cfx_b env NOSINK=1 W3=200 r2/fb.sh r4_fb_cfx_b $CFX
run r4_fb_apo   env BK=r4/bk_fw_apo_off.bin W1=420 MAX=1200 r4/fb4.sh r4_fb_apo $CFX
run r4_fb_cfa   env CFA=1 r4/fb4.sh r4_fb_cfa $CFX
run r4_fb_ntsc  env BK=r2c/bk_ntsc_psoff.bin BTOFF=0 MCFPS=30000/1001 r4/fb4.sh r4_fb_ntsc $CFX
run r4_a1_hold  r3/apo_hold.sh a1 r4_a1_hold 600
echo "$(date +%T) QUEUE DONE" >> $L; touch r4/runsA/QUEUE_DONE
