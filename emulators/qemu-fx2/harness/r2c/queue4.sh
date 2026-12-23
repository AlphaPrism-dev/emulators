#!/bin/bash
# r2c/queue4.sh: DCI REC on snapshot d1, S-I HD 25p retry on f2.
cd ~/fx2-work; w() { while pgrep -q qemu-system; do sleep 5; done; }
R=./r2c/runc.sh; F="MLLUUUUURRE."
w; echo "$(date +%T) c_dci"; SETTLE=25 W2=30 W3=120 MAX=600 $R c_dci d1 "${F}E.DE.E.E." r2c/o_si_dci_l51.txt ",mcfps=24" r2c/si_dci_l51.bin
w; echo "$(date +%T) c_sihd25b"; WAITPCIE=1 W2=30 W3=120 MAX=600 $R c_sihd25b f2 ".${F}DDD.E.DE.E.DE." r2c/o_si_hd_l41.txt ",mcfps=25" r2c/si_hd_l41.bin
echo "$(date +%T) done"; echo done > r2c/Q4_DONE
