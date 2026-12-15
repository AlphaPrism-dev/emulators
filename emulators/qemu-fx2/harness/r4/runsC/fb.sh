#!/bin/bash
# r4/runsC/fb.sh: r2/fb.sh with MAX=${MAX:-900} (the QEMU timeout) instead of a fixed 900, for a long hold after the stop.
# r2/fb.sh <tag> <qemu tree>: full boot (no snapshot) REC with the fb1 recipe (STATUS.md, "full-boot REC writes a
# clip", run fb1: rtcrun_ev.sh, W1=20 W2=20, args_pcidone.txt, BACKUP_XAVCS_NAMING=standard, lpatch + mccomp @1:3 +
# mcsim), with these additions: mcsim = es_match/h422_l51.bin (matches the default 4K 25p 140M 4:2:2 mode so the
# avcC check can pass), mcahead=40 + mcthm= (decodable thumbnail), sinkpass=9281074e, and ltrace 35a4084/35a40a8 so
# keyrun_ev.sh's "movie ready" wait sees its trigger instead of running into its 300 s limit. W3=120 instead of 200.
# INJ2 = the two extra inject rules of snap.sh (0x91170319 ee_cap notify, 0x2040 arm): the fb1 bullet does not list
# them and the first try without them (r2_fb_sd_fail1) stopped at scr0039_shutdown, 0 encoder frames.
# Then the card is read (read-only attach), the card and eMMC clones are deleted, and r2/check.sh runs.
cd ~/fx2-work; t=$1; F=$HOME/fx2-work
EX=",lpatch=38c7c68/f94002a0/x21+8/2=2040/$F/msg_2040.bin,mccomp=92b4086f:9088076b:9092083f:9281074e@0:4:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a@1:3,mcsim=$F/es_match/h422_l51.bin,mcahead=40,mcthm=$F/thm/main.jpg@$F/thm/small.jpg,sinkpass=9281074e,ltrace=35bcca8/94119c87:35a4084/9411ffb4:35a40a8/9411ffbb"
[ "${NOSINK:-0}" = 1 ] && EX=${EX/,sinkpass=9281074e/}   # NOSINK=1: no sinkpass= (diagnosis)
[ -n "${MCCMD:-}" ] && EX=${EX/@1:3,/@$MCCMD,}         # MCCMD=0:1:3:4: third mccomp list as menu_extra14.txt
echo "extra PA: $EX" > $t.pa
t0=$(date +%s)
INJ2="+91170319>80020002/90bf0274@0600a3200000000000000000+9281074e:9092083f>80020002/90030001!90030001.4073@060040200000000000000000" FX2_QEMU_DIR=$2 ARGS=$F/args_pcidone.txt BACKUP_XAVCS_NAMING=standard W1=20 W2=20 W3=${W3:-120} MAX=${MAX:-900} ./rtcrun_ev.sh $t "$EX" > $t.out 2>&1
echo "wall seconds: $(( $(date +%s) - t0 ))" >> $t.out
img=clones/card-$t.img
mp=$(mktemp -d "$F/fx2card.XXXX"); dev=$(hdiutil attach -readonly -imagekey diskimage-class=CRawDiskImage -nomount $img 2>/dev/null | awk 'NR==1{print $1}')
diskutil mount readOnly -mountPoint "$mp" ${dev}s1 >/dev/null && mkdir -p $t/card && find "$mp" \( -name "*.MP4" -o -name "*.XML" -o -name "*.JPG" \) -exec cp {} $t/card/ \;
diskutil unmount "$mp" >/dev/null 2>&1; hdiutil detach $dev >/dev/null 2>&1; rmdir "$mp"
rm -f $img clones/$t.img $t/ulog*.bin $t/dbg.log
r2/check.sh $t es_match/h422_l51.bin > /dev/null
echo done > $t/DONE
