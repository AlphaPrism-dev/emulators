#!/bin/bash
# Boot the captured FX2 (CXD90057) nflasha3 kernel + initrd on the
# sony-fx2 QEMU machine to a serial console. The real cxd90057.dtb is
# passed with -dtb; QEMU rewrites only its /memory and /chosen nodes.
#
# Env: FX2_QEMU_DIR (QEMU checkout), MEM (guest RAM, default 4G = kemco mem=4G),
#      SMP (cpus, default 4), TIMEOUT (seconds, 0=none),
#      APPEND (extra kernel cmdline), DEBUG (qemu -d list), TRACE (qemu -trace pattern),
#      QEMU_EXTRA (extra QEMU options, e.g. "-accel tcg,thread=single"),
#      EMMC (raw eMMC image; default: artifacts/qemu-fx2/emmc-fixture.img from
#      tools/build_emmc_fixture.py if present, else a sparse blank image; git-ignored).
#      EMMC_FMT (format of EMMC, default raw; qcow2 for an overlay that can hold savevm snapshots).
set -euo pipefail
E="$(cd "$(dirname "$0")" && pwd)"
REPO="$(cd "$E/../.." && pwd)"
Q="${FX2_QEMU_DIR:-$HOME/sony-fx2-qemu-11.1.3}"
QEMU="$Q/build/qemu-system-aarch64"
[ -x "$QEMU" ] || { echo "Build QEMU first: $E/setup-qemu.sh" >&2; exit 1; }

FW="$REPO/firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked"
K="$FW/0700_part_image/dev/nflasha3_unpacked/vmlinux.bin"
I="$FW/0700_part_image/dev/nflasha3_unpacked/initrd.img"
DTB="$FW/0800_appli/setting/cxd90057.dtb"
KEMCO="$FW/0800_appli/setting/kemco.txt"
for f in "$K" "$I" "$DTB" "$KEMCO"; do [ -f "$f" ] || { echo "missing input: $f" >&2; exit 1; }; done

FIXTURE="$REPO/artifacts/qemu-fx2/emmc-fixture.img"
[ -f "$FIXTURE" ] && DEFAULT_EMMC="$FIXTURE" || DEFAULT_EMMC="$REPO/artifacts/qemu-fx2/emmc.img"
EMMC="${EMMC:-$DEFAULT_EMMC}"
if [ ! -f "$EMMC" ]; then mkdir -p "$(dirname "$EMMC")"; truncate -s 8G "$EMMC"; fi
# SMP=4 (default): the stock rc scripts pin kernel threads to CPU3 (cpuset
# err=-28 and a usb_portMonitor kernel exception with fewer CPUs). The earlier
# SMP rootfs corruption was the SDHCI ADMA split across timer ticks
# (patches/qemu-v11.1.3-sdhci-adma-one-shot.patch); the spinlock livelock was
# WFE not yielding (patches/qemu-v11.1.3-wfe-exclusive-yield.patch).
MEM="${MEM:-4G}"; SMP="${SMP:-4}"; TIMEOUT="${TIMEOUT:-60}"
# Round-robin TCG by default for SMP > 1: deterministic ordering for traces;
# multi-threaded TCG also boots to the same point (set QEMU_EXTRA to choose).
if [ "$SMP" -gt 1 ] && [ -z "${QEMU_EXTRA+x}" ]; then QEMU_EXTRA="-accel tcg,thread=single"; fi
APPEND="${APPEND:-}"
# Bootloader handover of the backup image: backup.ko is loaded with
# Backup_load=0, so it does not read /setting/Backup.bin; it maps the RAM copy
# the bootloader left at the address in the file's first word (0x04000000 ->
# p32_to_p64 -> PA 0x4_0400_0000, the kemco memrsv=0x00600000@0x404000000)
# and Data_init() rejects it if that RAM is empty (backup_init file_load).
# BACKUP= camera dump (firmware/Backup.bin, git-ignored); BACKUP=none skips it.
# r4: an explicitly set BACKUP that does not exist is an error (it used to boot silently with no Backup)
if [ -n "${BACKUP:-}" ] && [ "$BACKUP" != none ] && [ ! -f "$BACKUP" ]; then
  echo "run.sh: BACKUP=$BACKUP does not exist" >&2; exit 1
fi
BACKUP="${BACKUP:-$REPO/firmware/Backup.bin}"
BACKUP_DEV=()
# Opt-in BACKUP_BT=off (emulator policy): load a temporary copy of the backup image with the
# Bluetooth setting (Backup id 0x019e0012, the byte at file offset 0x7c703 of this BK4 record,
# found by diffing RAM around `bk.elf w 0x019e0012 0x00`) set to 0. With no Bluetooth
# controller, Bluetooth "on" is what makes ~40% of boots end in "System Error" (STATUS.md,
# "The random System Error: cause"). The camera's own file is not changed.
# Opt-in BACKUP_XAVCS_NAMING=standard (emulator policy, changes a user setting in the temporary
# copy): File Name Format (Backup id 0x02cf02a1 = BKID_APP_SETTING_XAVCS_AUTO_NAMING, 1 byte at
# file offset 0x955ac of this BK4 image; REEL = 1, STANDARD = 0) set to Standard. With
# "Camera ID + Reel" the emulated Still->Movie switch leaves the reel-number check RUNNING
# (the transition snapshots it before change_exposure_mode commits RUNNING), which inhibits
# movie REC start (STATUS.md Milestone 12, "reel-number flag").
if { [ "${BACKUP_BT:-}" = off ] || [ "${BACKUP_XAVCS_NAMING:-}" = standard ]; } && [ -f "$BACKUP" ]; then
  BT_COPY="$(mktemp -t fx2-backup-copy)"
  python3 - "$BACKUP" "$BT_COPY" "${BACKUP_BT:-}" "${BACKUP_XAVCS_NAMING:-}" <<'PY' || { echo "BACKUP_BT/BACKUP_XAVCS_NAMING: unexpected byte in this backup image" >&2; exit 1; }
import sys
d = bytearray(open(sys.argv[1], "rb").read())
assert d[0xC:0xF] == b"BK4"
if sys.argv[3] == "off":
    assert d[0x7C703] == 1
    d[0x7C703] = 0
if sys.argv[4] == "standard":
    assert d[0x955AC] in (0, 1)
    d[0x955AC] = 0
open(sys.argv[2], "wb").write(d)
PY
  BACKUP="$BT_COPY"
fi
if [ "$BACKUP" != none ] && [ -f "$BACKUP" ]; then
  BACKUP_DEV=(-device "loader,file=$BACKUP,addr=0x404000000,force-raw=on")
fi
# Bootloader handover of the LIRO image: liro.ko maps its function table at
# 0xffffffc001000000 (PA 0x401000000, kemco memrsv=0x01000000@0x401000000:ex)
# and checks the "ORIL" magic at +8 ("Magic unmatched 0 != 4c49524f" when the
# RAM is empty). av-cam.bin from the update (nflasha3) starts with exactly that
# table. AVCAM=none skips it.
AVCAM="${AVCAM:-$FW/0700_part_image/dev/nflasha3_unpacked/av-cam.bin}"
if [ "$AVCAM" != none ] && [ -f "$AVCAM" ]; then
  BACKUP_DEV+=(-device "loader,file=$AVCAM,addr=0x401000000,force-raw=on")
fi
# Kernel cmdline = the real Sony /setting/kemco.txt (the board code writes it
# as the "kemco" block at RAM base + 0x1000, where setup_arch() reads it).
# Only changes, both for observability: console=ttynull0 -> console=ttyAMA0,
# plus earlycon on the dtb PL011. Its memrsv=...:uc lines register the
# uncached DRAM carve-outs drivers such as dma330 need.
# FX2_SHELL=1 swaps init=/sbin/init for init=/bin/sh (BusyBox shell, bypassing
# the Sony rc scripts that load .ko drivers).
CMDLINE="$(sed -e '1{/^kemco$/d;}' -e '/^\*$/d' "$KEMCO" | tr '\n' ' ' \
  | sed -e 's/console=ttynull0/console=ttyAMA0 earlycon=pl011,0xf1000000/' -e 's/  */ /g')"
[ "${FX2_SHELL:-}" = "1" ] && CMDLINE="${CMDLINE/init=\/sbin\/init/init=/bin/sh}"
CMDLINE="$CMDLINE $APPEND"

set -x
exec ${TIMEOUT:+timeout "$TIMEOUT"} "$QEMU" \
  -M sony-fx2 -smp "$SMP" -m "$MEM" \
  -kernel "$K" -initrd "$I" -dtb "$DTB" \
  -drive if=sd,index=0,format="${EMMC_FMT:-raw}",file="$EMMC" \
  -append "$CMDLINE" ${BACKUP_DEV[@]+"${BACKUP_DEV[@]}"} \
  -nographic -no-reboot ${QEMU_EXTRA:-} ${DEBUG:+-d "$DEBUG" -D "$E/qemu-dbg.log"} ${TRACE:+-trace "$TRACE" -D "$E/qemu-dbg.log"}
