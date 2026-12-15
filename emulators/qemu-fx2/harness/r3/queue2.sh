#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r3/queue2.sh: Runs 1 step 3. NTSC CFexpress snapshot n2 = n1's recipe with Power Save Start Time = Off
# (r2c/bk_ntsc_psoff.bin = bk_ntsc_ntx4.bin + byte 0x91e02 = 0), Backup diff vs n1, then 4K 59.94p REC (as x_n4k60).
cd ~/fx2-work; T="$FX2_REPO/emulators/qemu-fx2/tools"
w() { while pgrep -q qemu-system-aarch64; do sleep 5; done; }
w; echo "$(date +%T) save n2"
BACKUP_SRC=$HOME/fx2-work/r2c/bk_ntsc_psoff.bin PA2=",lset=35f04/b9005281/x1=640" ./snap_cfa.sh save n2 > r3/save_n2.out 2>&1
{ echo "cmp -l snaps/n1/backup.bin snaps/n2/backup.bin (offset decimal, octal bytes n1 n2):"; cmp -l snaps/n1/backup.bin snaps/n2/backup.bin
  echo "byte 0x91e02: n1=$(xxd -s 0x91e02 -l 1 -p snaps/n1/backup.bin) n2=$(xxd -s 0x91e02 -l 1 -p snaps/n2/backup.bin)"; } > r3/n2_backup_diff.txt 2>&1
grep -q prerec r3/save_n2.out || { echo "n2 save failed"; touch r3/Q2_DONE; exit 1; }
w; echo "$(date +%T) r3_n2_4k60"
SETTLE=3 W2=90 W3=150 MAX=800 ./m14/run.sh r3_n2_4k60 n2 "MLLUUUUURRE.E.DE.E.UE." es_match/opts_h422_l52.txt ",mcfps=60000/1001" es_match/h422_l52.bin
for k in 19 21 22; do python3 "$T/gpe_surface_png.py" r3_n2_4k60/k$k.raw r3_n2_4k60/k$k.png >/dev/null 2>&1; done
cp r3_n2_4k60/k22.png r3_n2_4k60/menu_setting.png 2>/dev/null
echo "$(date +%T) done"; touch r3/Q2_DONE
