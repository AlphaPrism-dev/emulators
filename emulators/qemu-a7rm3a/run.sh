#!/bin/bash
# Boot the stock Sony ILCE-7RM3A firmware on the sony-a7rm3a QEMU machine.
#
#   ./run.sh                    boot; camera console (kernel log + root shell) on
#                               stdio, screen in a QEMU window when a desktop is
#                               available (WSLg / X11 / Wayland)
#   A7RM3A_DISPLAY=none|gtk|sdl    force the display backend
#   A7RM3A_GDB=1 ./run.sh          start halted, gdb stub on tcp::1234
#   A7RM3A_SUBMICRO_FILE=fw/submicro_frames_live.bin ./run.sh
#                               power-micro frames from the running camera
#   A7RM3A_HANDOFF_FILE=dump/live-mem-<time>/pa_20021000_handoff.bin ./run.sh
#                               experimental: captured bootloader hand-off page
#   A7RM3A_MACHINE_OPTS=evsel=on,evsel-sources=0 ./run.sh
#                               extra -M options (here: evsel timers, no frame events)
#   A7RM3A_ICOUNT=0 A7RM3A_MACHINE_OPTS=evsel=on ./run.sh
#   A7RM3A_ICOUNT=2 A7RM3A_MACHINE_OPTS=evsel=on ./run.sh       same, several times faster (v1.8)
#   A7RM3A_CH0_FILE=dump/live-mem-<time>/pa_0414db00_ch0_buffers.bin ./run.sh
#                               power-chip ch0 replies 05..08 captured from the camera
#   A7RM3A_FULL=1 ./run.sh         camera app to its own screen ("NO CARD"): icount 2, evsel,
#                               slot C, memory-card reader, buttons (M = MENU, arrows,
#                               Enter, P = playback, F = Fn, R = movie, H/Space = shutter,
#                               [ ] = wheel, 1-0 = mode dial AUTO P A S M MR1-3 movie S&Q,
#                               = - = EV dial, C = C1, A = AEL), VPH screen first
#   A7RM3A_SLOTC=1 ./run.sh        answer power-micro slot C (needs A7RM3A_CARD_SLOT=1 too)
#   A7RM3A_CARD_SLOT=1 ./run.sh    PCIe1 root port + O2 Micro card reader (no card inserted)
#   A7RM3A_GPIO_LIVE=1 ./run.sh    GPIO inputs at the switched-on camera's levels
#                               instruction-counted time: frame timing as on the camera
#   ./run.sh -d unimp           any extra args go to QEMU
#
# Screens: console 0 = "sony-fbview", the 640x480 OSD frames the camera UI
# hands to the GPU display transfer (works today, black until the UI draws);
# console 1 = VPH panel output (real scan-out, once av-cam programs it).
# In the GTK window: View menu or Ctrl+Alt+1 / Ctrl+Alt+2.
# Headless: tools/mon.py out/monitor.sock 'screendump "out/s.png" -f png'.
#
# Inputs come from tools/a7rm3a_extract.py (fw/, img/).  The eMMC image is used
# through a copy-on-write overlay (out/emmc.qcow2) so img/a7c_emmc.img -- your
# camera's flash -- is never modified.  A7RM3A_FRESH=1 discards the overlay.
#
# What the machine does in place of Sony's bootloader (hw/arm/sony_a7rm3a.c):
#   kernel  fw/VMLINUX.BIN -> 0x00108000, initrd fw/INITRD.IMG -> 0x00700000,
#   "kemco <cmdline>" -> 0x00103000, r1 = machine id 0xDA9
#   at every reset, from the eMMC itself: /setting/Backup.bin -> 0x02E80000
#   (its header), /system/av-cam.bin -> 0x035C6000 (its vector table)
set -euo pipefail
HERE="$(cd "$(dirname "$0")" && pwd)"
QEMU="${A7RM3A_QEMU:-$HERE/qemu/build/qemu-system-arm}"
QIMG="${A7RM3A_QEMU_IMG:-$(dirname "$QEMU")/qemu-img}"
FW_DIR="${A7RM3A_FW_DIR:-$HERE/fw}"
IMG_DIR="${A7RM3A_IMG_DIR:-$HERE/img}"
OUT="${A7RM3A_OUT:-$HERE/out}"; mkdir -p "$OUT"

EMMC_IMG="$IMG_DIR/a7rm3a_emmc.img"
[ -f "$EMMC_IMG" ] || EMMC_IMG="$IMG_DIR/a7c_emmc.img"
for f in "$FW_DIR/VMLINUX.BIN" "$FW_DIR/INITRD.IMG" "$FW_DIR/proc_cmdline" "$EMMC_IMG"; do
    [ -f "$f" ] || { echo "missing $f - run tools/a7rm3a_extract.py first" >&2; exit 1; }
done

if [ "${A7RM3A_FRESH:-0}" = "1" ] || [ ! -f "$OUT/emmc.qcow2" ]; then
    rm -f "$OUT/emmc.qcow2"
    "$QIMG" create -q -f qcow2 -F raw -b "$EMMC_IMG" "$OUT/emmc.qcow2"
fi

# Stock cmdline from the camera.  console=ttynull -> ttyAM0 so the kernel
# console goes to UART0 (A7RM3A_STOCK_CONSOLE=1 keeps the camera's setting).
CMDLINE="$(sed 's/^ *//' "$FW_DIR/proc_cmdline")"
if [ "${A7RM3A_STOCK_CONSOLE:-0}" != "1" ]; then
    CMDLINE="${CMDLINE/console=ttynull/console=ttyAM0,115200 amba2.console=1}"
fi
# A7RM3A_APPEND="..." adds kernel parameters (e.g. log_buf_len=4M for a longer dmesg)
[ -n "${A7RM3A_APPEND:-}" ] && CMDLINE="$CMDLINE $A7RM3A_APPEND"

EXTRA=()
[ "${A7RM3A_GDB:-0}" = "1" ] && EXTRA+=(-s -S)
MACHINE="sony-a7rm3a"
# power micro: the camera's own status frames (power switch, battery, clock)
# A7RM3A_FULL=1 (default, v1.10; A7RM3A_FULL=0 for minimal boot): everything that takes the
# camera app to its own screen (docs §7.14): icount shift 2, evsel, power-micro slot C,
# memory-card reader, USB controller (A7RM3A_DWC3, v1.16; A7RM3A_DWC3=0 turns it off).
if [ "${A7RM3A_FULL:-1}" = "1" ]; then
    A7RM3A_ICOUNT="${A7RM3A_ICOUNT:-2}"
    case ",${A7RM3A_MACHINE_OPTS:-}," in *,evsel=*) ;; *) A7RM3A_MACHINE_OPTS="${A7RM3A_MACHINE_OPTS:+$A7RM3A_MACHINE_OPTS,}evsel=on" ;; esac
    # the switched-on camera's own micro frames, when captured (fw/, private): with the
    # power-off snapshot frames the camera never reports a memory card (docs §7.18)
    if [ -z "${A7RM3A_SUBMICRO_FILE:-}" ] && [ -f "$FW_DIR/submicro_frames_live.bin" ]; then
        export A7RM3A_SUBMICRO_FILE="$FW_DIR/submicro_frames_live.bin"
    fi
    export A7RM3A_SLOTC="${A7RM3A_SLOTC:-1}" A7RM3A_CARD_SLOT="${A7RM3A_CARD_SLOT:-1}" \
           A7RM3A_REAR_CONTROLS="${A7RM3A_REAR_CONTROLS:-1}" A7RM3A_GPIO_LIVE="${A7RM3A_GPIO_LIVE:-1}" \
           A7RM3A_SCREEN="${A7RM3A_SCREEN:-vph}" A7RM3A_DWC3="${A7RM3A_DWC3:-1}" \
           A7RM3A_LIVEVIEW="${A7RM3A_LIVEVIEW:-1}" A7RM3A_LENS_REPLY="${A7RM3A_LENS_REPLY:-1}" \
           A7RM3A_CAKEY_POKE="${A7RM3A_CAKEY_POKE:-1}"
    A7RM3A_EVSEL_LATE_US="${A7RM3A_EVSEL_LATE_US:-500}"
fi

# A7RM3A_SUBMICRO_FILE=fw/submicro_frames_live.bin uses frames captured from the
# running camera (capture tool: Sony A7C Emulator\a7c-live-capture) instead.
SM_FILE="${A7RM3A_SUBMICRO_FILE:-$FW_DIR/submicro_frames.bin}"
[ -f "$SM_FILE" ] || SM_FILE="$HERE/$SM_FILE"
if [ -f "$SM_FILE" ] && [ "${A7RM3A_SUBMICRO:-1}" != "0" ]; then
    MACHINE="$MACHINE,submicro=$SM_FILE"
fi

# A7RM3A_HANDOFF_FILE=dump/live-mem-.../pa_20021000_handoff.bin: experimental,
# write that captured bootloader hand-off page to PA 0x20021000 at reset.
if [ -n "${A7RM3A_HANDOFF_FILE:-}" ]; then
    HO_FILE="$A7RM3A_HANDOFF_FILE"
    [ -f "$HO_FILE" ] || HO_FILE="$HERE/$HO_FILE"
    [ -f "$HO_FILE" ] || { echo "A7RM3A_HANDOFF_FILE: $A7RM3A_HANDOFF_FILE not found" >&2; exit 1; }
    MACHINE="$MACHINE,handoff=$HO_FILE"
fi
[ -n "${A7RM3A_LIVEVIEW_SOURCE:-}" ] && MACHINE="$MACHINE,liveview-source=$A7RM3A_LIVEVIEW_SOURCE"
[ "${A7RM3A_USB_VBUS:-0}" = "1" ] && MACHINE="$MACHINE,usb-vbus-test=on,usb-cid-high=on"
# A7RM3A_MACHINE_OPTS=evsel=on,evsel-sources=0: extra machine options, appended to -M
[ -n "${A7RM3A_MACHINE_OPTS:-}" ] && MACHINE="$MACHINE,$A7RM3A_MACHINE_OPTS"
# A7RM3A_ICOUNT=0: run with -icount shift=0 (emulated time = 1 ns per guest instruction),
# so the firmware's 1/8-frame timer deadlines are met as on the real camera (§7.7)
[ -n "${A7RM3A_ICOUNT:-}" ] && EXTRA+=(-icount "shift=$A7RM3A_ICOUNT")
# A7RM3A_EVSEL_LATE_US=N (with evsel=on): timing source 30 (HS root) fires N us after
# source 29 (frame start), as bionz-x-research qemu-a6400 EVSEL_LATE_US (E0557).
[ -n "${A7RM3A_EVSEL_LATE_US:-}" ] && EXTRA+=(-global cxd90014-evsel.late-src=30
                                         -global "cxd90014-evsel.late-us=$A7RM3A_EVSEL_LATE_US")
# A7RM3A_EVSEL_LATE2_US=N [A7RM3A_EVSEL_LATE2_SRC=23]: a second delayed timing source (bionz, opt-in)
[ -n "${A7RM3A_EVSEL_LATE2_US:-}" ] && EXTRA+=(-global "cxd90014-evsel.late-src2=${A7RM3A_EVSEL_LATE2_SRC:-23}"
                                          -global "cxd90014-evsel.late-us2=$A7RM3A_EVSEL_LATE2_US")
# v2.1 developer / safety options from bionz-x-research (all off by default):
#   A7RM3A_HOSTWIN=FILE   16 MiB shared file at PA 0x50000000 for fast file transfer (tools/hostwin_get)
#   A7RM3A_LOWMEM_ABORT=1 bus error for PA 0x000F8000-0x000F8FFF, as the a6400 camera (E0647)
#   A7RM3A_WATCHDOG=1     hardware watchdog at 0xF2402000 (expiry: QEMU -action watchdog=, default reset)
#   A7RM3A_I2C=1          I2C channel 0 handshake model at 0xF2401000
[ -n "${A7RM3A_HOSTWIN:-}" ] && MACHINE="$MACHINE,hostwin=$A7RM3A_HOSTWIN"
[ "${A7RM3A_LOWMEM_ABORT:-0}" = "1" ] && MACHINE="$MACHINE,lowmem-abort=on"
[ "${A7RM3A_WATCHDOG:-0}" = "1" ] && MACHINE="$MACHINE,watchdog=on"
[ "${A7RM3A_I2C:-0}" = "1" ] && MACHINE="$MACHINE,i2c=on"
#   A7RM3A_VPH_DEBUG=1    [VPH] lines: OSD/YUV channel programming and arm counts per second
#   A7RM3A_VPH_ARM_GATE=1 show a VPH layer only in frames the camera armed (hardware rule, E0639)
#   A7RM3A_VPH_STAGE=1    VPH +0x140 panel-stage mode bits sticky (a6400 E0652)
[ "${A7RM3A_VPH_DEBUG:-0}" = "1" ] && EXTRA+=(-global cxd90014-vph.debug=on)
[ "${A7RM3A_VPH_ARM_GATE:-0}" = "1" ] && EXTRA+=(-global cxd90014-vph.arm-gate=on)
[ "${A7RM3A_VPH_STAGE:-0}" = "1" ] && EXTRA+=(-global cxd90014-vph.stage-sticky=on)

# A7RM3A_SD_IMAGE=file (v1.13, experimental): a memory card in the PCIe card reader (needs
# A7RM3A_CARD_SLOT=1). Not seen by the camera yet: it powers the reader off at ~3.4 s and does
# not power it on again (docs §7.17).
if [ -n "${A7RM3A_SD_IMAGE:-}" ] && [ "$A7RM3A_SD_IMAGE" != none ]; then
    EXTRA+=(-drive if=sd,index=1,format=raw,file="$A7RM3A_SD_IMAGE")
fi

if [ -z "${A7RM3A_DISPLAY:-}" ]; then
    A7RM3A_DISPLAY=none
    if [ -n "${DISPLAY:-}${WAYLAND_DISPLAY:-}" ]; then
        "$QEMU" -display help 2>/dev/null | grep -qx gtk && A7RM3A_DISPLAY=gtk
        [ "$A7RM3A_DISPLAY" = none ] && "$QEMU" -display help 2>/dev/null | grep -qx sdl && A7RM3A_DISPLAY=sdl
    fi
fi

exec "$QEMU" -M "$MACHINE" -smp 4 \
    -kernel "$FW_DIR/VMLINUX.BIN" -initrd "$FW_DIR/INITRD.IMG" -append "$CMDLINE" \
    -drive if=sd,format=qcow2,file="$OUT/emmc.qcow2" \
    -serial "${A7RM3A_SERIAL:-mon:stdio}" -display "$A7RM3A_DISPLAY" \
    -monitor unix:"$OUT/monitor.sock",server,nowait \
    "${EXTRA[@]}" "$@"
