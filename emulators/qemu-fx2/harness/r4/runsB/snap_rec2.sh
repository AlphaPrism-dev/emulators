#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r3/runs3/snap_menu_w.sh (Runs 3) = snap_menu_m14.sh with WAITPAT=<con.log text> for WAITPCIE=1 (default "Remove PCIe RC"),
# r4/runsB/snap_rec2.sh = r3/runs3/snap_menu_w.sh plus REC2=1: after the first REC stop and W3, a second REC (W2) and stop (W3) in the same session (clip C0002).
# e.g. WAITPAT="rep_shooting -> scr0132_0001" waits for the shooting screen after an SD snapshot load (ns1).
# snap_menu_counter.sh: snap_menu.sh plus PLUG=<plugin dylib> and, during REC, a surface (r<n>.raw) and cpwidget plane (c<n>.raw) copy every DT s (default 5).
# snap_menu_m14.sh (Milestone 14 regression runner) = snap_menu_counter.sh plus, all optional with the old values as defaults:
#   FX2_QEMU_DIR (default ~/sony-fx2-qemu-cfx), WAITPCIE=1 (wait for the pcie_n removal before the keys, as snap_menu_w3.sh),
#   ACCEL (default "-accel tcg,thread=single"), DBGOPT (default "-d unimp,guest_errors").
# snap_menu.sh <snap> <tag> <keys> [extra PA]: load a snapshot like snap_cfa.sh load (CFexpress) or, with SD=1,
# like snap_cfx.sh load (SD card), then press menu keys before REC. Keys (nav.sh letters): M(enu) E(nter)
# U D L R, '.' = wait 5 s. After each key the surface is kept as k<n>.raw and the new screens are logged.
# Then REC (W2 s), REC stop (W3 s), dump, read the card. Env as snap_cfa.sh (W2, W3, MAX, SETTLE), NOREC=1 skips REC.
set -u
SP=$HOME/fx2-work; R="$FX2_REPO"
snap=$1; tag=$2; keys=$3; extra=${4:-}; S="$SP/snaps/$snap"; D="$SP/$tag"
export FX2_QEMU_DIR="${FX2_QEMU_DIR:-$HOME/sony-fx2-qemu-cfx}"
INJ="inject=902808ad:90280964>8028017c@02000004000002+91170319>80020002/90bf0274@0600a3200000000000000000+9281074e:9092083f>80020002/90030001!90030001.4073@060040200000000000000000"
MCC="mccomp=92b4086f:9088076b:9092083f:9281074e@0:2:4:6:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a"
BASEPA=",$INJ,keymap=70f8>1ab:66>71c9=2:718c>1f0,noreplyw=9004015e@1@1003:1005,rtc=20261201120000,lpatch=38c7c68/f94002a0/x21+8/2=2040/$SP/msg_2040.bin,$MCC,ltrace=35bcca8/94119c87"
if [ "${SD:-0}" = 1 ]; then
  X="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on,gpe-sprite=on,adc-model=on,gpio17-model=on,sd-slot=on ${ACCEL:--accel tcg,thread=single}"
  DISK() { echo "-drive if=sd,index=2,format=qcow2,file=$1"; }; REL=0x344000; REC=0x144000
else
  X="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on,gpe-sprite=on,adc-model=on,gpio17-model=on,sd-slot=on,pcie-m0=on ${ACCEL:--accel tcg,thread=single}"
  DISK() { echo "-drive if=none,id=cfa,format=qcow2,file=$1 -device nvme,bus=pcie-m0,addr=0,serial=FX2CFA0001,drive=cfa,x-msi-only=on"; }; REL=0x244000; REC=0x044000
fi
T="-trace pci_nvme_err*"
key() { python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" qmp.sock "$@" || echo "qmp failed"; }
hmp() { python3 "$SP/qmpc.py" qmp.sock "$1"; }
dump() { hmp "pmemsave 0x405000000 0x778000 ulog$1.bin" >/dev/null 2>&1; cp surf.raw step$1.raw 2>/dev/null; }
rm -rf "$D"; mkdir -p "$D"; cd "$D"
cp -c "$S/emmc.qcow2" emmc.qcow2; cp -c "$S/card.qcow2" card.qcow2
qemu-img rebase -q -u -b "$S/emmc.raw" -F raw emmc.qcow2; qemu-img rebase -q -u -b "$S/card.raw" -F raw card.qcow2
N=$(printf %x $(cat "$S/cpdmm_n.txt"))
A="$(sed "s/cpdmm=\([^,]*\)/cpdmm=\1@$N/" "$SP/args_pcidone.txt")"
BACKUP="$S/backup.bin" FX2_GPE_DUMP="$D/surf.raw" EMMC="$D/emmc.qcow2" EMMC_FMT=qcow2 TIMEOUT=${MAX:-600} \
QEMU_EXTRA="$X -qmp unix:qmp.sock,server,nowait ${DBGOPT--d unimp,guest_errors} $(DISK $D/card.qcow2) $T -S -loadvm prerec -D $D/dbg.log -plugin ${PLUG:-$SP/libcp_responder_cur.dylib},log=$D/cp.log,$A$BASEPA$extra" \
"$R/emulators/qemu-fx2/run.sh" < /dev/null > con.log 2>&1 &
until [ -S qmp.sock ] || ! kill -0 $! 2>/dev/null; do sleep 0.2; done
key gpio17-in $REL; hmp cont; sleep ${SETTLE:-8}
if [ "${WAITPCIE:-0}" = 1 ]; then  # as snap_menu_w3.sh: the pcie_n removal closes an open menu
  t=0; until grep -aq "${WAITPAT:-Remove PCIe RC}" con.log || [ $t -gt 120 ]; do sleep 1; t=$((t+1)); done; sleep 3; echo "pcie_n removed after +${t}s"
fi
cp surf.raw k0.raw
n=0
for ((i=0;i<${#keys};i++)); do c=${keys:$i:1}; n=$((n+1)); before=$(grep -ac "open screen" con.log)
  case $c in
    M) key adc0-port6 0x2d 0.3; w=7;; E) key adc0-port0 0x2d 0.2; w=4;; U) key adc0-port0 0xb6 0.2; w=2;;
    D) key adc0-port0 0x207 0.2; w=2;; L) key adc0-port0 0x164 0.2; w=2;; R) key adc0-port0 0x2ae 0.2; w=2;;
    .) w=5;; *) continue;; esac
  sleep $w; cp surf.raw k$n.raw 2>/dev/null
  echo "key $n $c -> $(grep -a 'open screen' con.log | tail -n +$((before+1)) | sed 's/.*open screen: //' | tr '\n' ';')"
done
if [ "${NOREC:-0}" != 1 ]; then
  dump 0; cp cpw.raw cpw0.raw 2>/dev/null; key gpio17-in $REC 0.4; echo "REC pressed"; t=0; i=0
  while [ $t -lt ${W2:-30} ]; do sleep ${DT:-5}; t=$((t+${DT:-5})); i=$((i+1)); cp surf.raw r$i.raw 2>/dev/null; cp cpw.raw c$i.raw 2>/dev/null; echo "rec dump $i at +${t}s: $(grep -a "cpwidget drew" cp.log | tail -1)"; done; dump 1
  key gpio17-in $REC 0.4; echo "REC pressed (stop)"; sleep ${W3:-20}; dump 2
  if [ "${REC2:-0}" = 1 ]; then key gpio17-in $REC 0.4; echo "REC2 pressed"; t=0
    while [ $t -lt ${W2:-30} ]; do sleep ${DT:-5}; t=$((t+${DT:-5})); i=$((i+1)); cp surf.raw r$i.raw 2>/dev/null; cp cpw.raw c$i.raw 2>/dev/null; echo "rec2 dump $i at +${t}s: $(grep -a "cpwidget drew" cp.log | tail -1)"; done
    key gpio17-in $REC 0.4; echo "REC2 pressed (stop)"; sleep ${W3:-20}; fi
fi
hmp quit >/dev/null 2>&1; wait
if [ "${SD:-0}" = 1 ]; then qemu-img convert -O raw card.qcow2 card.raw; else qemu-img convert -O raw card.qcow2 card.raw; fi
"$SP/readcard.sh" card.raw | grep -v "DATABASE\|GENERAL\|SUB\|TAKE"
# keep the clip files (MP4, XML) for ffprobe; card and eMMC images are deleted
mp=$(mktemp -d "$SP/fx2card.XXXX"); dev=$(hdiutil attach -readonly -imagekey diskimage-class=CRawDiskImage -nomount card.raw 2>/dev/null | awk 'NR==1{print $1}')
diskutil mount readOnly -mountPoint "$mp" ${dev}s1 >/dev/null && mkdir -p card && find "$mp" \( -name "*.MP4" -o -name "*.XML" -o -name "*.JPG" \) -exec cp {} card/ \;
diskutil unmount "$mp" >/dev/null 2>&1; hdiutil detach $dev >/dev/null 2>&1; rmdir "$mp"
rm -f card.raw card.qcow2 emmc.qcow2
grep -a "SEGV\|ssert" con.log | tail -3; exit 0
