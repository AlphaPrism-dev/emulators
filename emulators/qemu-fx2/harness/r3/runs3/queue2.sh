#!/bin/bash
# r3/runs3/queue2.sh: Runs 3 part 2, after queue.sh: d2 again with the VPG200 policy (lset, as f2/n2), S-I DCI REC,
# ns1 NTSC HD retry that waits for the shooting screen, and a look at the movie Custom Key page (TC/UB type 3).
cd ~/fx2-work
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
Q=r3/runs3; F="MLLUUUUURRE."
until [ -f $Q/QUEUE_DONE ]; do sleep 10; done
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; echo "$(date +%T) start $t"; "$@"; echo "$(date +%T) end $t"; }
KM="keymap=70f8>1ab:66>71c9@2:718c>1f0"
w; echo "$(date +%T) save d2 (lset VPG200 + keymap @2)"
BACKUP_SRC=$HOME/fx2-work/r2c/bk_dci24_psoff.bin PA2=",lset=35f04/b9005281/x1=640,$KM" $Q/snap_cfa_dci.sh save d2 > $Q/save_d2b.out 2>&1
echo "$(date +%T) end save d2: $(grep -a 'NOT saved\|prerec' $Q/save_d2b.out | head -2 | tr '\n' ' ')"
if grep -q prerec $Q/save_d2b.out; then
  run r3u_dci2 env SETTLE=25 W2=30 W3=120 MAX=600 ./m14/run.sh r3u_dci2 d2 "" r2c/o_si_dci_l51.txt ",mcfps=24,$KM" r2c/si_dci_l51.bin
fi
run r3u_ns1_fh60 env SD=1 FX2_QEMU_DIR=$HOME/sony-fx2-qemu-11.1.3 WAITPCIE=1 WAITPAT="rep_shooting -> scr0132_0001" SETTLE=20 W2=60 W3=150 MAX=800 \
  $Q/run_w.sh r3u_ns1_fh60 ns1 ".${F}DE.DE.E.UUUE.DE.E." es_match/opts_fhd422_l42.txt ",mcfps=60000/1001" es_match/fhd422_l42.bin
# Setup > 3 Operation Customize > 2nd item (movie) Custom Key/Dial Set.: open it and move around, one surface per key
w; echo "$(date +%T) start r3t_ck"
SETTLE=3 NOREC=1 MAX=500 ./snap_menu_m14.sh n2 r3t_ck "MLLRDDRD.E.DDDRRRUUUL." "$(cat modes/o_fhd420_l51.txt),sinkpass=9281074e" > r3t_ck.out 2>&1
echo "$(date +%T) end r3t_ck"
echo "$(date +%T) queue2 done"; touch $Q/QUEUE2_DONE
