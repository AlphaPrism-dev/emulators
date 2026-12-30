#!/bin/sh
# A7R2 (ILCE-7RM2): boot the stock 4.01 firmware from the real NAND dump and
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
