#!/bin/bash
# r4/runsB/queue.sh: Round 4 Runs B (recording coverage). One emulator at a time: before each start pgrep must be empty,
# then a random 2-6 s wait, pgrep empty again, and the 1-min load average below 8. Each run writes <tag>.cmd (its command).
cd ~/fx2-work; Q=r4/runsB
w() { while :; do while pgrep -q -f qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q -f qemu-system-aarch64 && continue
      l=$(sysctl -n vm.loadavg | awk '{print $2}'); awk -v l=$l 'BEGIN{exit !(l < 8)}' && break; echo "$(date +%T) load $l, waiting"; sleep 20; done; }
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; { echo "$*"; declare -f "$1" 2>/dev/null; } > $t.cmd
        echo "$(date +%T) start $t (load $(sysctl -n vm.loadavg))"; "$@"; echo "$(date +%T) end $t"; }
F="MLLUUUUURRE."
# 1. TC continuity: n2 (stored mode 4K 29.97p 140M 4:2:2), no menu keys, REC twice in one session (C0001, C0002)
run r4b_tc env REC2=1 SETTLE=3 W2=30 W3=120 MAX=900 $Q/run_b.sh r4b_tc n2 "" es_match/opts_h422_l51.txt ",mcfps=30000/1001" es_match/h422_l51.bin
# 2. c2 (PAL SD): keys as the f2 runs mo_p4k50b, mo_pfh100, mo_phs100 (c2 = f2's Backup except Power Save)
run r4b_c2_4k50 env SD=1 WAITPCIE=1 W2=40 W3=150 MAX=700 ./m14/run.sh r4b_c2_4k50 c2 "${F}E.DE.E.UE.DE.DE." modes/o_h420_l52.txt ",mcfps=50" es_modes/h420_l52.bin
run r4b_c2_fh100 env SD=1 WAITPCIE=1 W2=40 W3=150 MAX=700 ./m14/run.sh r4b_c2_fh100 c2 "${F}DE.DE.E.E." modes/o_fhd420_l51.txt ",mcfps=100" esfhd/mcsim_fhd.bin
run r4b_c2_hs100 env SD=1 WAITPCIE=1 W2=40 W3=150 MAX=700 ./m14/run.sh r4b_c2_hs100 c2 "${F}U.E.E.DE.DE.DDE.E." modes/o_hs422.txt ",mcfps=50" eshevc/h422.bin hevc
# ns1 (NTSC SD, main tree): XAVC HS 4K 59.94p 200M 4:2:2 (keys as mo_nhs60 on n2, plus the leading wait), shooting-screen wait
run r4b_ns1_hs60 env SD=1 FX2_QEMU_DIR=$HOME/sony-fx2-qemu-11.1.3 WAITPCIE=1 WAITPAT="rep_shooting -> scr0132_0001" SETTLE=20 W2=60 W3=150 MAX=800 \
  r3/runs3/run_w.sh r4b_ns1_hs60 ns1 ".${F}U.E.E.DE.E.E." modes/o_hs422.txt ",mcfps=60000/1001" eshevc/h422.bin hevc
# 3. S-I 4K on SD (c2): select only (File Format DD from XAVC S 4K = XAVC S-I 4K)
si4k() { SD=1 WAITPCIE=1 NOREC=1 MAX=400 ./snap_menu_m14.sh c2 r4b_c2_si4k "${F}DD.E..." "$(cat modes/o_si51c4.txt),sinkpass=9281074e" > r4b_c2_si4k.out 2>&1; }
run r4b_c2_si4k si4k
[ -d r4b_c2_si4k ] && echo done > r4b_c2_si4k/DONE
# 4. NTSC S-I DCI 4K on n2: select it, then D E on dlg_set112_002 (the PAL runs c_sidci_p/c_dcibk: D E = confirm), then watch 130 s
ndci() { NOREC=1 MAX=600 ./snap_menu_m14.sh n2 r4b_ndci "${F}DDDD.E.DE.........................." "$(cat modes/o_si51c4.txt),sinkpass=9281074e" > r4b_ndci.out 2>&1; }
run r4b_ndci ndci
[ -d r4b_ndci ] && echo done > r4b_ndci/DONE
echo "$(date +%T) queue done"; touch $Q/QUEUE_DONE
