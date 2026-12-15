#!/bin/bash
# r3/runs3/queue7.sh: after queue6: d2 saved again, waiting until no mccomp completion is pending, then one S-I DCI REC.
cd ~/fx2-work; Q=r3/runs3; KM="keymap=70f8>1ab:66>71c9@2:718c>1f0"
w() { while :; do while pgrep -q qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q qemu-system-aarch64 || break; done; }
until [ -f $Q/QUEUE6_DONE ]; do sleep 10; done
mkdir -p $Q/d2b_save; cp snaps/d2/cp.log snaps/d2/con.log $Q/d2b_save/ 2>/dev/null
w; echo "$(date +%T) save d2 (3rd: lset + keymap @2 + wait for mccomp delivery)"
BACKUP_SRC=$HOME/fx2-work/r2c/bk_dci24_psoff.bin PA2=",lset=35f04/b9005281/x1=640,$KM" $Q/snap_cfa_dci.sh save d2 > $Q/save_d2c.out 2>&1
echo "$(date +%T) end save d2: $(grep -a 'NOT saved\|prerec\|last mccomp' $Q/save_d2c.out | head -3 | tr '\n' ' ')"
if grep -q prerec $Q/save_d2c.out; then
  w; echo "$(date +%T) start r3u_dci4"
  SETTLE=25 W2=30 W3=120 MAX=600 ./m14/run.sh r3u_dci4 d2 "" r2c/o_si_dci_l51.txt ",mcfps=24,$KM" r2c/si_dci_l51.bin
  echo "$(date +%T) end r3u_dci4"
fi
touch $Q/QUEUE7_DONE
