#!/bin/bash
# r3/runs2/queue.sh: Runs 2 (round 3), offered-but-unrecorded settings, one emulator at a time (m14/run.sh per line).
# NTSC CF = snapshot n2 (n1 + Power Save Start Time Off), SETTLE=3; PAL CF = f3, WAITPCIE=1.
cd ~/fx2-work
# queue3.sh = queue.sh restarted after r3s_nhs24_100 failed under host load (load average 16.5): adds a host-load gate
# (1-min load average below 8 before each start), an uptime log per run (<tag>/uptime.log), the r3s_nhs24_100 retry
# and the r3s_n4k60_150 run from queue2.sh. Runs with a DONE file are skipped.
until [ -f r3s_nhs24_50h/DONE ]; do sleep 10; done   # started by queue.sh before the restart
lg() { sysctl -n vm.loadavg | awk '{print $2}'; }
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; until [ "$(lg | awk '{print ($1<8)}')" = 1 ]; do sleep 15; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
R=./m14/run.sh; F="MLLUUUUURRE."; Q=r3/runs2
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; echo "$(date +%T) start $t (load $(lg))"
  ( while :; do echo "$(date +%T) $(sysctl -n vm.loadavg)" >> $t.uptime; sleep 10; done ) & up=$!
  "$@"; kill $up; mv $t.uptime $t/uptime.log 2>/dev/null
  echo "$(date +%T) end $t (load 1-min min/max $(awk '{print $3}' $t/uptime.log | sort -n | sed -n '1p;$p' | tr '\n' ' '))"; }
run r3s_nhs24_100 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_100 n2 "${F}U.E.E.DE.E.DE.DE.DE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc
run r3s_nhs24_50 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_50 n2 "${F}U.E.E.DE.E.DE.DE.DDDE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc
run r3s_nhs24_30 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_30 n2 "${F}U.E.E.DE.E.DE.DE.DDDDE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc
run r3s_n4k30_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k30_60 n2 "${F}E.DE.DE.DDE." modes/o_h420_l51.txt ",mcfps=30000/1001" mcsim_es.bin
run r3s_n4k24_100 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k24_100 n2 "${F}E.DE.E.DE.DE.DE." modes/o_h420_l51.txt ",mcfps=24000/1001" mcsim_es.bin
run r3s_n4k24_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k24_60 n2 "${F}E.DE.E.DE.DE.DDE." modes/o_h420_l51.txt ",mcfps=24000/1001" mcsim_es.bin
run r3s_nfh120_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh120_60 n2 "${F}DE.DE.DE.DE." modes/o_fhd420_l51.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
run r3s_nfh60_25 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh60_25 n2 "${F}DE.DE.E.UUUE.DE.DDE." modes/o_fhd420_l42.txt ",mcfps=60000/1001" es_modes/fhd420_l42.bin
run r3s_nfh30_422 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh30_422 n2 "${F}DE.DE.E.UUE.DE.UE." modes/o_fhd422_l41.txt ",mcfps=30000/1001" es_modes/fhd422_l41.bin
run r3s_nfh30_16 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh30_16 n2 "${F}DE.DE.E.UUE.DE.DE." es_match/opts_fhd_l41.txt ",mcfps=30000/1001" es_match/fhd_l41.bin
run r3s_nfh24_422 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh24_422 n2 "${F}DE.DE.E.UE.DE.UE." modes/o_fhd422_l41.txt ",mcfps=24000/1001" es_modes/fhd422_l41.bin
run r3s_nsihd30 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3s_nsihd30 n2 "${F}DDD.E.DE.E.DE." r2c/o_si_hd_l41.txt ",mcfps=30000/1001" r2c/si_hd_l41.bin
run r3s_nsihd24 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3s_nsihd24 n2 "${F}DDD.E.DE.E.DDE." r2c/o_si_hd_l41.txt ",mcfps=24000/1001" r2c/si_hd_l41.bin
run r3s_pfh25_16 env WAITPCIE=1 W2=40 W3=150 MAX=700 $R r3s_pfh25_16 f3 "${F}DE.DE.E.UE.DE.DE." es_match/opts_fhd_l41.txt ",mcfps=25" es_match/fhd_l41.bin
run r3s_n4k60_150 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k60_150 n2 "${F}E.DE.E.UE.DE.DE." modes/o_h420_l52.txt ",mcfps=60000/1001" es_modes/h420_l52.bin
echo "$(date +%T) queue done"; touch $Q/QUEUE_DONE
