#!/bin/bash
# r3/runs3/queue.sh: Runs 3 (round 3): TC/UB display types, SD coverage, S-I DCI 4K boot test, FHD 119.88p EncStop trace.
# One emulator at a time (w waits until no qemu-system-aarch64 runs). Runner m14/run.sh. Log: r3/runs3/queue.log.
cd ~/fx2-work
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
R=./m14/run.sh; F="MLLUUUUURRE."; Q=r3/runs3
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; echo "$(date +%T) start $t"; "$@"; echo "$(date +%T) end $t"; }
# TC/UB Disp. Setting = Setup > 8 Display Option > first item (found in r3t_menu2 k11). On n2 the menu opens at Setup 1.
# Keys: M L L (tab column, Setup) R (section 1) D x7 (section 8) R (item page) E (open list) U/D E (choose) M (close).
TC="MLLRDDDDDDDR.E."
H4=es_match/opts_h422_l51.txt; H4E=es_match/h422_l51.bin   # n2 stored mode: 4K 29.97p 4:2:2 [inference: same dump as ns1]
run r3u_tc0 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3u_tc0 n2 "${TC}UE.M." $H4 ",mcfps=30000/1001" $H4E
run r3u_tc2 env SETTLE=3 W2=30 W3=120 MAX=600 $R r3u_tc2 n2 "${TC}DE.M." $H4 ",mcfps=30000/1001" $H4E
# SD coverage, c2 (PAL SD, APO Off; same backup.bin as f2 except Power Save, so f2's key paths)
run r3u_c2_fh50 env SD=1 WAITPCIE=1 W2=40 W3=150 MAX=700 $R r3u_c2_fh50 c2 "${F}DE.DE.E.UUE.DE.E." es_match/opts_fhd422_l42.txt ",mcfps=50" es_match/fhd422_l42.bin
run r3u_c2_sihd50 env SD=1 WAITPCIE=1 W2=30 W3=120 MAX=600 $R r3u_c2_sihd50 c2 ".${F}DDD.E.DE.E.E." r2c/o_si_hd_l42.txt ",mcfps=50" r2c/si_hd_l42.bin
run r3u_c2_hs420 env SD=1 WAITPCIE=1 W2=40 W3=150 MAX=700 $R r3u_c2_hs420 c2 "${F}U.E.E.DE.DE.DE." modes/o_hs420.txt ",mcfps=50" eshevc/h420.bin hevc
# ns1 (NTSC SD, 11.1.3 tree), SETTLE=40, keys as c_nfh60m on n1 plus a look at Record Setting
run r3u_ns1_fh60 env SD=1 FX2_QEMU_DIR=$HOME/sony-fx2-qemu-11.1.3 SETTLE=40 W2=60 W3=150 MAX=800 $R r3u_ns1_fh60 ns1 "${F}DE.DE.E.UUUE.DE.E." es_match/opts_fhd422_l42.txt ",mcfps=60000/1001" es_match/fhd422_l42.bin
# S-I DCI 4K: snapshot d2 from the camera-written 24.00p Backup (r2c/bk_dci24_psoff.bin, 0xa60d2 = 01 movie) with the
# existing keymap '@' form, so input.ko's boot-time report of key 0x66 also says switch = movie (value 2).
if [ ! -f snaps/d2/backup.bin ] || ! grep -q prerec $Q/save_d2.out 2>/dev/null; then
  w; echo "$(date +%T) save d2"
  BACKUP_SRC=$HOME/fx2-work/r2c/bk_dci24_psoff.bin PA2=",keymap=70f8>1ab:66>71c9@2:718c>1f0" $Q/snap_cfa_dci.sh save d2 > $Q/save_d2.out 2>&1
  echo "$(date +%T) end save d2: $(grep -a 'NOT saved\|prerec' $Q/save_d2.out | head -2 | tr '\n' ' ')"
fi
if grep -q prerec $Q/save_d2.out; then
  run r3u_dci env SETTLE=25 W2=30 W3=120 MAX=600 $R r3u_dci d2 "" r2c/o_si_dci_l51.txt ",mcfps=24,keymap=70f8>1ab:66>71c9@2:718c>1f0" r2c/si_dci_l51.bin
fi
# FHD 119.88p ~16 s stop: the static note's 5-point EncStop trace (diagnostic only, the clip is expected to fail)
sed 's/,ltrace=\([^,]*\)/,ltrace=\1:d845c\/97fe8b9d:d85d0\/97fe8b40:d8bcc\/97fe89c1:da04c\/97fe84a1:da7b0\/97fe82c8:12b88c\/35000060:1209c8\/1e281821/' modes/o_fhd420_l51.txt > $Q/o_fhd420_l51_lt.txt
run r3u_lt30x env DT=1 ACCEL="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on" DBGOPT="" SETTLE=3 W2=30 W3=120 MAX=600 \
  ./r2b/runb.sh r3u_lt30x n1 "MLLUUUUURRE.DE.DE.E.E." $Q/o_fhd420_l51_lt.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
echo "$(date +%T) queue done"; touch $Q/QUEUE_DONE
