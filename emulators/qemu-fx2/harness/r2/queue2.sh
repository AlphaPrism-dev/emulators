#!/bin/bash
# r2/queue2.sh: Runs A step 2, snapshots f3 and c2 with m14/run.sh and menu_extra14.txt, one at a time
cd ~/fx2-work; w() { while pgrep -q qemu-system-aarch64; do sleep 5; done; }
w; W2=60 W3=120 MAX=600 ./m14/run.sh r2_f3 f3 "" menu_extra14.txt "" es_match/h422_l51.bin
w; SD=1 W2=60 W3=120 MAX=600 ./m14/run.sh r2_c2 c2 "" menu_extra14.txt "" es_match/h422_l51.bin
echo done > r2/QUEUE2_DONE
