#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# snap_shut_bk.sh (Runs C) = snap_shut.sh with the 0x7C703 assert relaxed to (0, 1) as in snap_cfa.sh, so BACKUP_SRC can be a camera-written dump.
# snap.sh save <snap>           : boot (card in slot 1, rtc, valid 0x2040, cpdmm, pcidone, mccomp), press C1,
#                                 wait until the movie transition has ended, then savevm "prerec" and quit.
#                                 Disks are qcow2 overlays (they hold the snapshot): snaps/<snap>/{emmc,card}.qcow2
# snap.sh load <snap> <tag> [extra PA]: resume a copy of the snapshot (-loadvm prerec), press REC, wait W2 s,
#                                 press REC again (stop), wait W3 s, dump ulog/klog, read the card. ~2-3 min.
# Env: PA2 (extra plugin opts for save), ARGS (default args_pcidone.txt), W2 (30), W3 (20), CPDMM_N (allocs at savevm).
set -u
SP="$(cd "$(dirname "$0")" && pwd)"; R="$FX2_REPO"
mode=$1; snap=$2; S="$SP/snaps/$snap"
INJ="inject=902808ad:90280964>8028017c@02000004000002+91170319>80020002/90bf0274@0600a3200000000000000000+9281074e:9092083f>80020002/90030001!90030001.4073@060040200000000000000000"
MCC="mccomp=92b4086f:9088076b:9092083f:9281074e@0:2:4:6:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a"
BASEPA=",$INJ,keymap=70f8>1ab:66>71c9=2:718c>1f0,noreplyw=9004015e@1@1003:1005,rtc=20261201120000,lpatch=38c7c68/f94002a0/x21+8/2=2040/$SP/msg_2040.bin,$MCC,ltrace=35bcca8/94119c87:35a4084/9411ffb4:35a40a8/9411ffbb:381ce68/97fffaab:3918304/9404275e:2b0faa8/b002db41:2a29a58/97fffe17"
X="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on,gpe-sprite=on,adc-model=on,gpio17-model=on,sd-slot=on -accel tcg,thread=single"
key() { python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" qmp.sock gpio17-in "$1" 0.4 || echo "qmp failed"; }
hmp() { python3 "$SP/qmpc.py" qmp.sock "$1"; }
dump() { hmp "pmemsave 0x405000000 0x778000 ulog$1.bin" >/dev/null 2>&1; hmp "pmemsave 0x400040000 0x40000 klog$1.bin" >/dev/null 2>&1; cp surf.raw step$1.raw 2>/dev/null; }

if [ "$mode" = save ]; then
  # r4: resolve BACKUP_SRC before the cd (and before rm -rf of the old snapshot); a relative or missing path used to boot
  # with no Backup (r3/save_n2_fail1.out)
  BSRC=$(realpath "${BACKUP_SRC:-$R/firmware/Backup.bin}") || { echo "Backup image not found: snapshot NOT saved"; exit 1; }
  rm -rf "$S"; mkdir -p "$S"; cd "$S"; rm -f qmp.sock
  cp -c "$R/artifacts/qemu-fx2/emmc-fixture.img" emmc.raw; cp -c "$SP/card-mbr.img" card.raw
  qemu-img create -q -f qcow2 -b emmc.raw -F raw emmc.qcow2; qemu-img create -q -f qcow2 -b card.raw -F raw card.qcow2
  # same edits run.sh makes for BACKUP_BT=off + BACKUP_XAVCS_NAMING=standard, kept with the snapshot
  python3 - "$BSRC" backup.bin <<'PY' || { echo "backup copy failed: snapshot NOT saved"; exit 1; }
import sys
d = bytearray(open(sys.argv[1], "rb").read()); assert d[0xC:0xF] == b"BK4"
assert d[0x7C703] in (0, 1); d[0x7C703] = 0
assert d[0x955AC] in (0, 1); d[0x955AC] = 0
open(sys.argv[2], "wb").write(d)
PY
  BACKUP="$S/backup.bin" FX2_GPE_DUMP="$S/surf.raw" EMMC="$S/emmc.qcow2" EMMC_FMT=qcow2 TIMEOUT=${MAX:-900} \
  QEMU_EXTRA="$X -qmp unix:qmp.sock,server,nowait -d unimp,guest_errors -drive if=sd,index=2,format=qcow2,file=$S/card.qcow2 -D $S/dbg.log -plugin $SP/libcp_responder_cur.dylib,log=$S/cp.log,$(cat "${ARGS:-$SP/args_pcidone.txt}")$BASEPA${PA2:-}" \
  "$R/emulators/qemu-fx2/run.sh" < /dev/null > con.log 2>&1 &
  t=0; until grep -aq "rep_shooting -> scr0132_0001" con.log || ! kill -0 $! 2>/dev/null || [ $t -gt 300 ]; do sleep 2; t=$((t+2)); done
  sleep 10; echo "boot ${t}s"; key 0x304000   # C1 = movie mode
  w=0; until { [ $(grep -c "+35a40a8 .* x0=30 " cp.log) -ge 2 ] && grep -aq "scr0008_0003" con.log; } || [ $w -gt 400 ]; do sleep 2; w=$((w+2)); done
  echo "movie ready after ${w}s"; sleep 8; dump 0
  grep -a "cpdmm alloc" cp.log | wc -l | tr -d ' ' > cpdmm_n.txt
  hmp stop; hmp "savevm prerec"; hmp "info snapshots"; hmp quit; wait
  ls -la "$S"; exit 0
fi

if [ "$mode" = load ]; then
  tag=$3; extra=${4:-}; D="$SP/$tag"; rm -rf "$D"; mkdir -p "$D"; cd "$D"
  cp -c "$S/emmc.qcow2" emmc.qcow2; cp -c "$S/card.qcow2" card.qcow2
  qemu-img rebase -q -u -b "$S/emmc.raw" -F raw emmc.qcow2; qemu-img rebase -q -u -b "$S/card.raw" -F raw card.qcow2
  N=${CPDMM_N:-$(printf %x $(cat "$S/cpdmm_n.txt"))}
  A="$(cat "${ARGS:-$SP/args_pcidone.txt}" | sed "s/cpdmm=\([^,]*\)/cpdmm=\1@$N/")"
  BACKUP="$S/backup.bin" FX2_GPE_DUMP="$D/surf.raw" EMMC="$D/emmc.qcow2" EMMC_FMT=qcow2 TIMEOUT=${MAX:-400} \
  QEMU_EXTRA="$X -qmp unix:qmp.sock,server,nowait -d unimp,guest_errors -drive if=sd,index=2,format=qcow2,file=$D/card.qcow2 -loadvm prerec -D $D/dbg.log -plugin $SP/libcp_responder_cur.dylib,log=$D/cp.log,$A$BASEPA$extra" \
  "$R/emulators/qemu-fx2/run.sh" < /dev/null > con.log 2>&1 &
  until [ -S qmp.sock ] || ! kill -0 $! 2>/dev/null; do sleep 1; done; sleep ${SETTLE:-5}
  dump 0; key 0x144000; echo "REC pressed"; sleep ${W2:-30}; dump 1
  key 0x144000; echo "REC pressed (stop)"; sleep ${W3:-20}; dump 2
  hmp quit >/dev/null 2>&1; wait
  qemu-img convert -O raw card.qcow2 card.raw && "$SP/readcard.sh" card.raw
  # keep the clip files (MP4, XML) for ffprobe from a read-only attach (same block as snap_menu.sh); images are deleted
  mp=$(mktemp -d "$SP/fx2card.XXXX"); dev=$(hdiutil attach -readonly -imagekey diskimage-class=CRawDiskImage -nomount card.raw 2>/dev/null | awk 'NR==1{print $1}')
  diskutil mount readOnly -mountPoint "$mp" ${dev}s1 >/dev/null && mkdir -p card && find "$mp" \( -name "*.MP4" -o -name "*.XML" -o -name "*.JPG" \) -exec cp {} card/ \;
  diskutil unmount "$mp" >/dev/null 2>&1; hdiutil detach $dev >/dev/null 2>&1; rmdir "$mp"
  rm -f card.raw card.qcow2 emmc.qcow2
  grep -a "SEGV\|ssert\|open screen" con.log | tail -5; exit 0
fi
echo "usage: snap.sh save <snap> | load <snap> <tag> [extra PA]"
