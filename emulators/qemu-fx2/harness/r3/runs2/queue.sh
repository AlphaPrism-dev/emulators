#!/bin/bash
# r3/runs2/queue.sh: Runs 2 (round 3), offered-but-unrecorded settings, one emulator at a time (m14/run.sh per line).
# NTSC CF = snapshot n2 (n1 + Power Save Start Time Off), SETTLE=3; PAL CF = f3, WAITPCIE=1.
cd ~/fx2-work
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
R=./m14/run.sh; F="MLLUUUUURRE."; Q=r3/runs2
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; echo "$(date +%T) start $t"; "$@"; echo "$(date +%T) end $t"; }
# 0. NTSC XAVC S 4K 59.94p Record Setting list, opened once, no REC
w; echo "$(date +%T) start r3s_n4k60_list"; SETTLE=3 NOREC=1 MAX=400 ./snap_menu_m14.sh n2 r3s_n4k60_list "${F}E.DE.E.UE.DE." "$(cat es_match/opts_h422_l52.txt),sinkpass=9281074e" > r3s_n4k60_list.out 2>&1; echo "$(date +%T) end r3s_n4k60_list"
# 1-3. NTSC HS 4K 59.94p 100M 4:2:2, 75M 4:2:0, 45M 4:2:0 (list starts on 200M)
run r3s_nhs60_100 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs60_100 n2 "${F}U.E.E.DE.DE.DDE.E." modes/o_hs422.txt ",mcfps=60000/1001" eshevc/h422.bin hevc
run r3s_nhs60_75 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs60_75 n2 "${F}U.E.E.DE.DE.DDDE." modes/o_hs420.txt ",mcfps=60000/1001" eshevc/h420.bin hevc
run r3s_nhs60_45 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs60_45 n2 "${F}U.E.E.DE.DE.DDDDE." modes/o_hs420.txt ",mcfps=60000/1001" eshevc/h420.bin hevc
# 4-7. NTSC HS 4K 23.98p 100M 4:2:0, 50M 4:2:2, 50M 4:2:0, 30M 4:2:0 (list starts on 100M 4:2:2; level 150)
run r3s_nhs24_100 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_100 n2 "${F}U.E.E.DE.E.DE.DE.DE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc
run r3s_nhs24_50h env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_50h n2 "${F}U.E.E.DE.E.DE.DE.DDE.E." modes/o_hs422_l150.txt ",mcfps=24000/1001" es_modes/h422_l150.bin hevc
run r3s_nhs24_50 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_50 n2 "${F}U.E.E.DE.E.DE.DE.DDDE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc
run r3s_nhs24_30 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nhs24_30 n2 "${F}U.E.E.DE.E.DE.DE.DDDDE." $Q/o_hs420_l150.txt ",mcfps=24000/1001" $Q/h420_l150.bin hevc
# 8-10. NTSC XAVC S 4K 29.97p 60M, 23.98p 100M 4:2:0, 23.98p 60M 4:2:0
run r3s_n4k30_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k30_60 n2 "${F}E.DE.DE.DDE." modes/o_h420_l51.txt ",mcfps=30000/1001" mcsim_es.bin
run r3s_n4k24_100 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k24_100 n2 "${F}E.DE.E.DE.DE.DE." modes/o_h420_l51.txt ",mcfps=24000/1001" mcsim_es.bin
run r3s_n4k24_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_n4k24_60 n2 "${F}E.DE.E.DE.DE.DDE." modes/o_h420_l51.txt ",mcfps=24000/1001" mcsim_es.bin
# 11-15. NTSC XAVC S HD 119.88p 60M, 59.94p 25M, 29.97p 50M 4:2:2, 29.97p 16M, 23.98p 50M 4:2:2
run r3s_nfh120_60 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh120_60 n2 "${F}DE.DE.DE.DE." modes/o_fhd420_l51.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
run r3s_nfh60_25 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh60_25 n2 "${F}DE.DE.E.UUUE.DE.DDE." modes/o_fhd420_l42.txt ",mcfps=60000/1001" es_modes/fhd420_l42.bin
run r3s_nfh30_422 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh30_422 n2 "${F}DE.DE.E.UUE.DE.UE." modes/o_fhd422_l41.txt ",mcfps=30000/1001" es_modes/fhd422_l41.bin
run r3s_nfh30_16 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh30_16 n2 "${F}DE.DE.E.UUE.DE.DE." es_match/opts_fhd_l41.txt ",mcfps=30000/1001" es_match/fhd_l41.bin
run r3s_nfh24_422 env SETTLE=3 W2=40 W3=150 MAX=700 $R r3s_nfh24_422 n2 "${F}DE.DE.E.UE.DE.UE." modes/o_fhd422_l41.txt ",mcfps=24000/1001" es_modes/fhd422_l41.bin
# 16-17. NTSC XAVC S-I HD 29.97p, 23.98p (rate list starts on 59.94p and wraps); first try level 41
run r3s_nsihd30 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3s_nsihd30 n2 "${F}DDD.E.DE.E.DE." r2c/o_si_hd_l41.txt ",mcfps=30000/1001" r2c/si_hd_l41.bin
run r3s_nsihd24 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3s_nsihd24 n2 "${F}DDD.E.DE.E.DDE." r2c/o_si_hd_l41.txt ",mcfps=24000/1001" r2c/si_hd_l41.bin
# 18. PAL XAVC S HD 25p 16M (f3; 25p list starts on 50M 4:2:0)
run r3s_pfh25_16 env WAITPCIE=1 W2=40 W3=150 MAX=700 $R r3s_pfh25_16 f3 "${F}DE.DE.E.UE.DE.DE." es_match/opts_fhd_l41.txt ",mcfps=25" es_match/fhd_l41.bin
echo "$(date +%T) queue done"; touch $Q/QUEUE_DONE
