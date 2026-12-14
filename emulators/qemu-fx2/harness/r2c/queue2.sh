#!/bin/bash
# r2c/queue2.sh: Runs C stage 2 (after stage 1): S-I HD PAL 50p/25p with matching ES and rate; DCI 4K Backup RAM dump.
cd ~/fx2-work; w() { until [ -f r2c/Q1_DONE ]; do sleep 10; done; while pgrep -q qemu-system; do sleep 5; done; }
R=./r2c/runc.sh; F="MLLUUUUURRE."
w; echo "$(date +%T) c_sihd50"; WAITPCIE=1 W2=30 W3=120 MAX=600 $R c_sihd50 f2 ".${F}DDD.E.DE.E.E." r2c/o_si_hd_l42.txt ",mcfps=50" r2c/si_hd_l42.bin
w; echo "$(date +%T) c_sihd25"; WAITPCIE=1 W2=30 W3=120 MAX=600 $R c_sihd25 f2 ".${F}DDD.E.DE.E.DE." r2c/o_si_hd_l41.txt ",mcfps=25" r2c/si_hd_l41.bin
w; echo "$(date +%T) c_dcibk"; BKDUMP=1 NOREC=1 MAX=400 ./snap_menu_w3.sh f2 c_dcibk ".${F}DDDD.E.DE.......E." "$(sed "s|[$]HOME|$HOME|g" r2c/o_si_dci_l51.txt)" > c_dcibk.out 2>&1
echo "$(date +%T) done"; echo done > r2c/Q2_DONE
