#!/bin/bash
# r4/fb4.sh <tag> <qemu tree>: r2/fb.sh with NOSINK=1 and MCCMD=0:1:3:4 fixed (the r3_fb_a recipe), run through
# r4/keyrun4.sh with rtcrun_ev.sh's plugin line, plus these round-4 options:
#   BK=<Backup image>  (default firmware/Backup.bin; passed to run.sh as BACKUP)
#   BTOFF=0            the image's Bluetooth byte 0x7C703 is already 0 (camera-written dumps), so BACKUP_BT=off is not set
#   ES=<mcsim ES>      (default es_match/h422_l51.bin)   MCFPS=<n/d> adds ,mcfps= (e.g. 30000/1001 for NTSC 29.97p)
#   CFA=1              CFexpress Type A card (nvme on pcie-m0, as snap_cfa.sh) instead of the SD card; cfx tree
#   SETTLE (10): wait after the boot pattern before C1
#   W1 (20) W2 (20) W3 (120) MAX (900): W1 = wait after C1, so W1=420 holds the camera idle in movie mode before REC
cd ~/fx2-work; t=$1; F=$HOME/fx2-work; ES=${ES:-es_match/h422_l51.bin}
EX=",lpatch=38c7c68/f94002a0/x21+8/2=2040/$F/msg_2040.bin,mccomp=92b4086f:9088076b:9092083f:9281074e@0:4:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a@0:1:3:4,mcsim=$F/$ES,mcahead=40,mcthm=$F/thm/main.jpg@$F/thm/small.jpg,ltrace=35bcca8/94119c87:35a4084/9411ffb4:35a40a8/9411ffbb${MCFPS:+,mcfps=$MCFPS}"
echo "extra PA: $EX" > $t.pa; echo "BK=${BK:-default} BTOFF=${BTOFF:-1} CFA=${CFA:-0} ES=$ES W1=${W1:-20} W2=${W2:-20} W3=${W3:-120}" >> $t.pa
img=$F/clones/card-$t.img; cp -c $F/card-mbr.img $img
if [ "${CFA:-0}" = 1 ]; then
  MX=",sd-slot=on,pcie-m0=on"; QX="-drive if=none,id=cfa,format=raw,file=$img -device nvme,bus=pcie-m0,addr=0,serial=FX2CFA0001,drive=cfa,x-msi-only=on"
  K1=0x204000; K2=0x044000; export CARDPRES=0x244000 BOOTPAT="scr0008_0003 -> rep_shooting" BOOTMAX=400
else MX=",sd-slot=on"; QX="-drive if=sd,index=2,format=raw,file=$img"; K1=0x304000; K2=0x144000; fi
[ -n "${BK:-}" ] && export BACKUP=$(realpath "$BK")
[ "${BTOFF:-1}" = 1 ] && export BACKUP_BT=off
t0=$(date +%s)
INJ2="+91170319>80020002/90bf0274@0600a3200000000000000000+9281074e:9092083f>80020002/90030001!90030001.4073@060040200000000000000000"
FX2_QEMU_DIR=$2 ARGS=$F/args_pcidone.txt BACKUP_XAVCS_NAMING=standard SETTLE=${SETTLE:-10} MAX=${MAX:-900} MX="$MX" QX="$QX" \
PA=",inject=902808ad:90280964>8028017c@02000004000002$INJ2,keymap=70f8>1ab:66>71c9=2:718c>1f0,noreplyw=9004015e@1@1003:1005,rtc=20261201120000$EX" \
r4/keyrun4.sh $t gpio17-in:$K1:0.4:${W1:-20} gpio17-in:$K2:0.4:${W2:-20} gpio17-in:$K2:0.4:${W3:-120} > $t.out 2>&1
echo "wall seconds: $(( $(date +%s) - t0 ))" >> $t.out
mp=$(mktemp -d "$F/fx2card.XXXX"); dev=$(hdiutil attach -readonly -imagekey diskimage-class=CRawDiskImage -nomount $img 2>/dev/null | awk 'NR==1{print $1}')
diskutil mount readOnly -mountPoint "$mp" ${dev}s1 >/dev/null && mkdir -p $t/card && find "$mp" \( -name "*.MP4" -o -name "*.XML" -o -name "*.JPG" \) -exec cp {} $t/card/ \;
diskutil unmount "$mp" >/dev/null 2>&1; hdiutil detach $dev >/dev/null 2>&1; rmdir "$mp"
rm -f $img clones/$t.img $t/ulog*.bin $t/dbg.log
r2/check.sh $t $ES > /dev/null
echo done > $t/DONE
