#!/bin/bash
# r3/queue1.sh: Runs 1, steps 1 and 2 (full boots, one emulator at a time).
cd ~/fx2-work; CFX=$HOME/sony-fx2-qemu-cfx
w() { while pgrep -q qemu-system-aarch64; do sleep 5; done; }
w; echo "$(date +%T) r3_fb_a"; NOSINK=1 MCCMD=0:1:3:4 r2/fb.sh r3_fb_a $CFX
w; echo "$(date +%T) r3_fb_b"; NOSINK=1 W3=200 r2/fb.sh r3_fb_b $CFX
w; echo "$(date +%T) r3_fb_sp"; MCCMD=0:1:3:4 W3=200 r3/fbpool.sh r3_fb_sp $CFX
echo "$(date +%T) done"; touch r3/Q1_DONE
