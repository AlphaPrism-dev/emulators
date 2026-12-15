#!/bin/bash
# r4/runsC/queue.sh: diagnostic traces (no clips), one emulator at a time.
# c1 = task 2 (c2 S-I HD select, RateCheck), c2 = task 1 (n1 FHD 119.88p writer wait), c3/c4 = task 3 (d2 vs f2 REC start),
# c6/c5 = task 4 (full boot with / without sinkpass, uipc_stat at the oom).
cd ~/fx2-work; Q=r4/runsC; F="MLLUUUUURRE."; KM="keymap=70f8>1ab:66>71c9@2:718c>1f0"
T1="381ce68/97fffaab:3918304/9404275e:fdd54/a9bb7bfd:d8bcc/97fe89c1:11ebe8/f90073a0:11ef04/97fd84f3:11f2ec/34ffd220:11ed38/aa1b03e0:11ecc0/54007ba9:11fc34/b9016bbf:11ed00/72001c1f:11ef80/b90ba3bf:11f158/35000080"
T2="1057b8/97fffd10@0:105854/97fffce9@0:105178/721e7802:10507c/d2800004:105104/d2800004:1058bc/97ffff7a:1058c0/794543a1:1058d4/52880000:2f380/b9005281:2f414/b9005280"
T3="35bcca8/94119c87:35a4084/9411ffb4:35a40a8/9411ffbb:2a29a58/97fffe17:381ce68/97fffaab:3918304/9404275e:ddda0/a9b27bfd:de414/f9432721:de094/97fe859f:de0c8/97fe74ae:d30d4/a9a47bfd:dc960/d1400bff:cbc20/d10743ff:27e0e0/d10283ff:27e264/d102c3ff:27c880/d10203ff:cf240/a9ba7bfd:cd044/a9bd7bfd"
w() { while :; do while pgrep -q -f qemu-system-aarch64; do sleep 5; done; sleep $((RANDOM % 5 + 2)); pgrep -q -f qemu-system-aarch64 && continue
      l=$(sysctl -n vm.loadavg | awk '{print $2}'); awk -v l=$l 'BEGIN{exit !(l < 8)}' && break; echo "$(date +%T) load $l, waiting"; sleep 20; done; }
run() { t=$1; shift; [ -f $t/DONE ] && { echo "$(date +%T) skip $t (DONE)"; return; }; w; echo "$*" > $t.cmd
        echo "$(date +%T) start $t (load $(sysctl -n vm.loadavg))"; "$@"; echo "$(date +%T) end $t"; }
run r4c_c2_sihd env SD=1 WAITPCIE=1 NOREC=1 MAX=400 ./snap_menu_m14.sh c2 r4c_c2_sihd "${F}DDD.E..." "$(cat modes/o_si51c4.txt),sinkpass=9281074e,ltrace=$T2"
run r4c_fh120 env DT=1 ACCEL="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on" DBGOPT="" SETTLE=3 W2=30 W3=120 MAX=600 ./r2b/runb.sh r4c_fh120 n1 "MLLUUUUURRE.DE.DE.E.E." $Q/o_fhd_lt_c.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
run r4c_d2 env SETTLE=25 W2=30 W3=120 MAX=600 ./m14/run.sh r4c_d2 d2 "" r2c/o_si_dci_l51.txt ",mcfps=24,$KM,ltrace=$T3" r2c/si_dci_l51.bin
run r4c_f2si env WAITPCIE=1 W2=30 W3=120 MAX=600 ./m14/run.sh r4c_f2si f2 ".${F}DD.E." modes/o_si51c4.txt ",ltrace=$T3" esi422/mcsim_es_si.bin
run r4c_fb_sink env MCCMD=0:1:3:4 W3=200 $Q/fbpool.sh r4c_fb_sink $HOME/sony-fx2-qemu-cfx
run r4c_fb_nosink env NOSINK=1 MCCMD=0:1:3:4 W3=1000 MAX=1500 $Q/fbpool.sh r4c_fb_nosink $HOME/sony-fx2-qemu-cfx
echo "$(date +%T) queue done"; touch $Q/QUEUE_DONE
