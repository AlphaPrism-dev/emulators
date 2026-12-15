#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r3/runs3/snap_cfa_dci.sh (Runs 3): snap_cfa.sh save without the C1 press: the camera must boot in movie mode by itself
# (Backup 0xa60d2 = 01 and PA2 keymap 66>71c9@2, so the boot-time switch report also says movie). It refuses to save
# when the boot opens dlg_set132_001 / dlg_set113_002 (the shooting-mode reboot dialogs).
# snap_cfa.sh: snap_cfx.sh with a CFexpress Type A card (nvme on pcie_m0, x-msi-only) instead of the SD card;
# the SD slot is empty (sd-slot=on, no if=sd drive). gpio17-in has no VMState, so every run sets it to
# CFexpress present (bit 20 low) itself, and the key values below keep bit 20 low.
# snap_cfa.sh save <snap>       : boot, set gpio17-in 0x244000 at start, wait for the CFexpress mount, press C1,
#                                 wait until the movie transition has ended, then savevm "prerec" and quit.
#                                 Disks are qcow2 overlays (they hold the snapshot): snaps/<snap>/{emmc,card}.qcow2
# snap_cfa.sh load <snap> <tag> [extra PA]: resume a copy of the snapshot (-S -loadvm prerec, gpio17-in, cont),
#                                 press REC, wait W2 s, press REC again (stop), wait W3 s, dump, read the card.
# Env: PA2 (extra plugin opts for save), ARGS (default args_pcidone.txt), W2 (30), W3 (20), CPDMM_N (allocs at savevm).
set -u
export FX2_QEMU_DIR="$HOME/sony-fx2-qemu-cfx"   # clone with the vmstate additions (snap_cfx.sh)
SP=$HOME/fx2-work; R="$FX2_REPO"
mode=$1; snap=$2; S="$SP/snaps/$snap"
INJ="inject=902808ad:90280964>8028017c@02000004000002+91170319>80020002/90bf0274@0600a3200000000000000000+9281074e:9092083f>80020002/90030001!90030001.4073@060040200000000000000000"
MCC="mccomp=92b4086f:9088076b:9092083f:9281074e@0:2:4:6:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a"
BASEPA=",$INJ,keymap=70f8>1ab:66>71c9=2:718c>1f0,noreplyw=9004015e@1@1003:1005,rtc=20261201120000,lpatch=38c7c68/f94002a0/x21+8/2=2040/$SP/msg_2040.bin,$MCC,ltrace=35bcca8/94119c87:35a4084/9411ffb4:35a40a8/9411ffbb:381ce68/97fffaab:3918304/9404275e:2b0faa8/b002db41:2a29a58/97fffe17"
X="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on,gpe-sprite=on,adc-model=on,gpio17-model=on,sd-slot=on,pcie-m0=on -accel tcg,thread=single"
CARDPRES=0x244000   # released keys 0x344000 with bit 20 (CFexpress detect, active low) clear
NVME() { echo "-drive if=none,id=cfa,format=qcow2,file=$1 -device nvme,bus=pcie-m0,addr=0,serial=FX2CFA0001,drive=cfa,x-msi-only=on"; }
T="-trace pci_nvme_err* -trace pci_nvme_post_load* -trace pci_nvme_pre_save*"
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
  # BACKUP_SRC=<image>: start from another Backup RAM image instead of firmware/Backup.bin, e.g. a dump the camera
  # wrote itself after a settings change that reboots it (NTSC/PAL Selector, snap_menu_w3.sh BKDUMP=1)
  python3 - "$BSRC" backup.bin <<'PY' || { echo "backup copy failed: snapshot NOT saved"; exit 1; }
import sys
d = bytearray(open(sys.argv[1], "rb").read()); assert d[0xC:0xF] == b"BK4"
assert d[0x7C703] in (0, 1); d[0x7C703] = 0
assert d[0x955AC] in (0, 1); d[0x955AC] = 0
open(sys.argv[2], "wb").write(d)
PY
  BACKUP="$S/backup.bin" FX2_GPE_DUMP="$S/surf.raw" EMMC="$S/emmc.qcow2" EMMC_FMT=qcow2 TIMEOUT=${MAX:-900} \
  QEMU_EXTRA="$X -qmp unix:qmp.sock,server,nowait -d unimp,guest_errors $(NVME $S/card.qcow2) $T -D $S/dbg.log -plugin $SP/libcp_responder_cur.dylib,log=$S/cp.log,$(cat "${ARGS:-$SP/args_pcidone.txt}")$BASEPA${PA2:-}" \
  "$R/emulators/qemu-fx2/run.sh" < /dev/null > con.log 2>&1 &
  until [ -S qmp.sock ] || ! kill -0 $! 2>/dev/null; do sleep 0.2; done
  python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" qmp.sock gpio17-in $CARDPRES && echo "gpio17-in $CARDPRES"
  t=0; until grep -aq "scr0008_0003 -> rep_shooting\|dlg_set132_001\|dlg_set113_002" con.log || ! kill -0 $! 2>/dev/null || [ $t -gt 400 ]; do sleep 2; t=$((t+2)); done
  # a boot that never mounts (e.g. the random im.elf SEGV seen in one re-save) must not become a snapshot
  grep -a "dlg_set1" con.log && { echo "reboot dialog at boot: snapshot NOT saved"; sleep 20; cp surf.raw dialog.raw; hmp quit; wait; exit 1; }
  grep -aq "scr0008_0003 -> rep_shooting" con.log || { echo "no CFexpress mount after ${t}s: snapshot NOT saved"; hmp quit; wait; exit 1; }
  echo "mounted ${t}s (no C1 press)"; w=0; sleep 40
  grep -a "dlg_set1\|dlg_rec_" con.log && { echo "reboot or card dialog after mount: snapshot NOT saved"; cp surf.raw dialog.raw; hmp quit; wait; exit 1; }
  # wait until the last mccomp line is a delivery: a completion still queued in the plugin at savevm is lost on load
  # (r3u_dci2/dci3 froze right after the load of a d2 saved with "mid=8 ... comp queued (1 pending)" as the last line)
  until grep -a "^mccomp" cp.log | tail -1 | grep -q "deliver" || [ $w -gt 240 ]; do sleep 2; w=$((w+2)); done
  echo "last mccomp line after ${w}s: $(grep -a '^mccomp' cp.log | tail -1)"
  # r4: after the 240 s timeout, or when a completion was queued in the 8 s before stop, refuse to save (exit 1)
  mcok() { grep -a "^mccomp" cp.log | tail -1 | grep -q "deliver"; }
  mcok || { echo "mccomp completion still pending after ${w}s: snapshot NOT saved"; hmp quit; wait; exit 1; }
  echo "movie ready after ${w}s"; sleep 8; hmp stop; dump 0
  mcok || { echo "mccomp completion queued before stop: snapshot NOT saved"; hmp quit; wait; exit 1; }
  # Refuse a snapshot taken while the camera's own power-off has begun (2026-12-02, f2 re-save after the reboot):
  # it then shuts down 13-38 s after every load ([Master][Shutdown] factor 0x11), so keys sent later do nothing.
  # Marker (from the ulog ring): the parent-child/ssh stop + REMOCON_START/STOP sequence after the movie-mode
  # entry with no REC pressed. Assumption: outside REC start this sequence only precedes a power-off.
  if grep -aq "scr0039_shutdown\|scr0039_0002" con.log || strings -n 5 ulog0.bin | tail -r | sed '/mpr_GetMovieRecFileName/q' | grep -q "stop_parentchild_func\|Shutdown\]"; then
    echo "power-off already started: snapshot NOT saved, run save again"; hmp quit; wait; exit 1
  fi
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
  QEMU_EXTRA="$X -qmp unix:qmp.sock,server,nowait -d unimp,guest_errors $(NVME $D/card.qcow2) $T -S -loadvm prerec -D $D/dbg.log -plugin $SP/libcp_responder_cur.dylib,log=$D/cp.log,$A$BASEPA$extra" \
  "$R/emulators/qemu-fx2/run.sh" < /dev/null > con.log 2>&1 &
  until [ -S qmp.sock ] || ! kill -0 $! 2>/dev/null; do sleep 0.2; done
  python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" qmp.sock gpio17-in $CARDPRES && echo "gpio17-in $CARDPRES"; hmp cont
  sleep ${SETTLE:-5}
  dump 0; key 0x044000; echo "REC pressed"; sleep ${W2:-30}; dump 1
  key 0x044000; echo "REC pressed (stop)"; sleep ${W3:-20}; dump 2
  hmp quit >/dev/null 2>&1; wait
  qemu-img convert -O raw card.qcow2 card.raw && "$SP/readcard.sh" card.raw; rm -f card.raw
  grep -a "SEGV\|ssert\|open screen" con.log | tail -5; exit 0
fi
echo "usage: snap_cfa.sh save <snap> | load <snap> <tag> [extra PA]"
