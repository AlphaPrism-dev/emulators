#!/bin/bash
# r2c/queue3.sh: DCI 24.00p snapshot d1 (camera-written Backup RAM after the DCI 4K change, Power Save Start Time = Off byte), DCI REC, S-I HD 25p retry.
cd ~/fx2-work; w() { while pgrep -q qemu-system; do sleep 5; done; }
R=./r2c/runc.sh; F="MLLUUUUURRE."
w; echo "$(date +%T) save d1"; BACKUP_SRC=$HOME/fx2-work/r2c/bk_dci24_psoff.bin PA2=",lset=35f04/b9005281/x1=640" MAX=900 ./snap_cfa.sh save d1 > r2c/d1_save.log 2>&1
w; echo "$(date +%T) c_dci"; SETTLE=25 W2=30 W3=120 MAX=600 $R c_dci d1 "${F}E.DE.E.E." r2c/o_si_dci_l51.txt ",mcfps=24" r2c/si_dci_l51.bin
w; echo "$(date +%T) c_sihd25b"; WAITPCIE=1 W2=30 W3=120 MAX=600 $R c_sihd25b f2 ".${F}DDD.E.DE.E.DE." r2c/o_si_hd_l41.txt ",mcfps=25" r2c/si_hd_l41.bin
echo "$(date +%T) done"; echo done > r2c/Q3_DONE
