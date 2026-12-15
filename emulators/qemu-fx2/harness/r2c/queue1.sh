#!/bin/bash
# r2c/queue1.sh: Runs C stage 1, one emulator at a time; starts only after Runs B's queue is done (r2b/QUEUE_DONE).
cd ~/fx2-work; w() { until [ -f r2b/QUEUE_DONE ]; do sleep 10; done; while pgrep -q qemu-system; do sleep 5; done; }
R=./r2c/runc.sh; F="MLLUUUUURRE."; MAIN=$HOME/sony-fx2-qemu-11.1.3
w; echo "$(date +%T) c_sihd_p"; WAITPCIE=1 W2=30 W3=120 MAX=600 $R c_sihd_p f2 ".${F}DDD.E.DE.E.E." r2c/o_si_hd_l41.txt ",mcfps=25" r2c/si_hd_l41.bin
w; echo "$(date +%T) c_sidci_p"; WAITPCIE=1 W2=30 W3=120 MAX=600 $R c_sidci_p f2 ".${F}DDDD.E.DE.E.E." r2c/o_si_dci_l51.txt ",mcfps=25" r2c/si_dci_l51.bin
w; echo "$(date +%T) save ns1"; FX2_QEMU_DIR=$MAIN BACKUP_SRC=$HOME/fx2-work/r2c/bk_ntsc_psoff.bin MAX=900 ./snap_shut_bk.sh save ns1 > r2c/ns1_save.log 2>&1
w; echo "$(date +%T) c_nsd30"; SD=1 FX2_QEMU_DIR=$MAIN SETTLE=8 W2=60 W3=120 MAX=600 $R c_nsd30 ns1 "${F}E.DE.DE.E." es_match/opts_h422_l51.txt ",mcfps=30000/1001" es_match/h422_l51.bin
echo "$(date +%T) done"; echo done > r2c/Q1_DONE
