#!/bin/sh
# A7R2 (ILCE-7RM2): boot the stock 4.01 firmware from local virtual NAND and
# show the camera UI in the QEMU window (VPH panel console, 640x480).
#
#   ./tools/run_a7r2.sh                 # window, UI
#   ./tools/run_a7r2.sh -display none   # headless (use HMP screendump)
#
# Use the guest's ch53 buffer by default. For diagnosing early boot,
# A7R2_OSD=0xbd1c0000:1280:640:480 restores the fixed overlay.
set -eu
umask 077
E=$(cd "$(dirname "$0")/.." && pwd)
QEMU="${A7R2_QEMU:-$E/qemu/build/qemu-system-arm}"
FW="$E/artifacts/fw/firmware.tar_unpacked/0700_part_image/dev/nflasha3_unpacked_unpacked"
K="$FW/vmlinux.bin"
STATE="$E/artifacts/state"
if [ -n "${A7R2_SYNTHETIC:-}" ]; then
    case "$A7R2_SYNTHETIC" in
        *[!A-Z0-9_]*|'' ) echo "Invalid synthetic profile" >&2; exit 1 ;;
        CX7950[01]_?*) ;;
        *) echo "Expected a 4.01 region name" >&2; exit 1 ;;
    esac
    STATE="$STATE/synthetic/$A7R2_SYNTHETIC"
    A7R2_NAND="$STATE/a7r2.nand"
    A7R2_FRAMES="$STATE/submicro_frames.bin"
    A7R2_LOADER="$STATE/loader.cpio"
    if [ ! -f "$STATE/card.img" ] || [ ! -f "$A7R2_NAND" ] ||
       [ ! -f "$A7R2_FRAMES" ] || [ ! -f "$A7R2_LOADER" ]; then
        echo "Run python3 tools/prepare_a7r2.py --synthetic --region $A7R2_SYNTHETIC" >&2
        exit 1
    fi
    set -- -drive "if=sd,format=raw,file=$STATE/card.img" "$@"
fi
NAND="${A7R2_NAND:-$STATE/a7r2.nand}"
FRAMES="${A7R2_FRAMES:-$STATE/submicro_frames.bin}"
LOADER="${A7R2_LOADER:-$E/artifacts/loader.cpio}"
OSD="${A7R2_OSD:-0:0:0:0}"

[ -x "$QEMU" ] || { echo "Build QEMU first. See docs/BUILD.md." >&2; exit 1; }
for file in "$K" "$NAND" "$FRAMES" "$LOADER"; do
    [ -f "$file" ] || { echo "Missing $file. Run python3 tools/prepare_a7r2.py" >&2; exit 1; }
done

echo "Using research-hle=on and local submicro frames. See STATUS.md for limits." >&2
exec "$QEMU" \
  -M "sony-a7r2,research-hle=on,submicro=on,submicro-frames=$FRAMES,nand=$NAND,loader=$LOADER,osd=$OSD" \
  -m 1024M -kernel "$K" -serial null -serial null -serial null "$@"
