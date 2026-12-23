#!/bin/bash
# r2c/queue6.sh: NTSC S-I HD 59.94p with the level-50 ES (the mode's avcC level measured in c_nsihd60).
cd ~/fx2-work; w() { until [ -f r2c/Q5_DONE ]; do sleep 10; done; while pgrep -q qemu-system; do sleep 5; done; }
R=./r2c/runc.sh; F="MLLUUUUURRE."
w; echo "$(date +%T) c_nsihd60b"; SETTLE=3 W2=30 W3=120 MAX=600 $R c_nsihd60b n1 "${F}DDD.E.DE.E.UUUE." r2c/o_si_hd_l50.txt ",mcfps=60000/1001" r2c/si_hd_l50.bin
echo "$(date +%T) done"; echo done > r2c/Q6_DONE
