#!/bin/bash
# r4/runsC/queue2.sh: after queue.sh. c7 = task 1 follow-up (which wait the FHD 119.88p writer sat in);
# c8 = task 3: re-save the S-I DCI boot as a NEW snapshot d3 with the REC runs' mccomp third list @0:1:3:4 (d2 was saved
# without it and its scheduler run 0xf6 never ended), then one REC on d3 only if run 0xf6 ended in the save.
cd ~/fx2-work; Q=r4/runsC; KM="keymap=70f8>1ab:66>71c9@2:718c>1f0"
T3="35bcca8/94119c87:35a4084/9411ffb4:35a40a8/9411ffbb:2a29a58/97fffe17:381ce68/97fffaab:3918304/9404275e:ddda0/a9b27bfd:de414/f9432721:de094/97fe859f:de0c8/97fe74ae:d30d4/a9a47bfd:dc960/d1400bff:cbc20/d10743ff:27e0e0/d10283ff:27e264/d102c3ff:27c880/d10203ff:cf240/a9ba7bfd:cd044/a9bd7bfd"
until [ -f $Q/QUEUE_DONE ]; do sleep 10; done
w() { while :; do while pgrep -q -f qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q -f qemu-system-aarch64 && continue
      l=$(sysctl -n vm.loadavg | awk '{print $2}'); awk -v l=$l 'BEGIN{exit !(l < 8)}' && break; echo "$(date +%T) load $l, waiting"; sleep 20; done; }
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; echo "$*" > $t.cmd
        echo "$(date +%T) start $t (load $(sysctl -n vm.loadavg))"; "$@"; echo "$(date +%T) end $t"; }
run r4c_fh120b env DT=1 ACCEL="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on" DBGOPT="" SETTLE=3 W2=30 W3=120 MAX=600 ./r2b/runb.sh r4c_fh120b n1 "MLLUUUUURRE.DE.DE.E.E." $Q/o_fhd_lt_c2.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
w; echo "$(date +%T) start save d3"
BACKUP_SRC=$HOME/fx2-work/r2c/bk_dci24_psoff.bin PA2=",lset=35f04/b9005281/x1=640,$KM,mccomp=92b4086f:9088076b:9092083f:9281074e@0:4:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a@0:1:3:4" r3/runs3/snap_cfa_dci.sh save d3 > $Q/save_d3.out 2>&1; rc=$?   # rc right away: $? after $(date) is the date status
echo "$(date +%T) end save d3: exit $rc"; python3 $Q/runs_open.py snaps/d3/cp.log | tee $Q/save_d3_open.txt
if [ -f snaps/d3/emmc.qcow2 ] && grep -q "prerec" $Q/save_d3.out && ! grep -q "open run f6" $Q/save_d3_open.txt; then
  run r4c_d3 env SETTLE=25 W2=30 W3=120 MAX=600 ./m14/run.sh r4c_d3 d3 "" r2c/o_si_dci_l51.txt ",mcfps=24,$KM,ltrace=$T3" r2c/si_dci_l51.bin
else echo "$(date +%T) d3 not usable: no REC"; fi
echo "$(date +%T) queue2 done"; touch $Q/QUEUE2_DONE
