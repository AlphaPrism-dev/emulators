#!/bin/bash
# make_card.sh [out.img]: make the emulator's SD card image on macOS (default ./card-mbr.img).
# 32 GiB sparse file, MBR with one exFAT partition (type 7) at LBA 0x800, exFAT with 32 KiB clusters,
# label FX2MBR. Writes the MBR itself (no fdisk/diskutil partitionDisk). The only device it touches is the
# one hdiutil creates for this file, and it checks that before formatting. Needs: mkfile, hdiutil,
# newfs_exfat, python3 (all stock macOS except python3). SERIAL=0x... sets the exFAT serial (default fixed,
# so two runs give the same bytes; checked on one Mac: the first 16 MiB, which hold all written data, matched).
set -euo pipefail
out=${1:-card-mbr.img}
serial=${SERIAL:-0x46583243}
[ -e "$out" ] && { echo "make_card: $out exists, not overwriting" >&2; exit 1; }

mkfile -n 32g "$out"
out=$(cd "$(dirname "$out")" && pwd)/$(basename "$out")

# MBR: one entry, not bootable, CHS fields fe ff ff (LBA only), type 7, start 0x800, rest of the disk.
python3 -I - "$out" <<'EOF'
import os, struct, sys
p = sys.argv[1]; total = os.path.getsize(p) // 512; start = 0x800
entry = struct.pack('<B3sB3sII', 0, b'\xfe\xff\xff', 7, b'\xfe\xff\xff', start, total - start)
with open(p, 'r+b') as f:
    f.seek(446); f.write(entry); f.seek(510); f.write(b'\x55\xaa')
EOF

dev=
trap '[ -n "$dev" ] && hdiutil detach "$dev" >/dev/null' EXIT
dev=$(hdiutil attach -nomount -imagekey diskimage-class=CRawDiskImage "$out" | awk 'NR==1{print $1}')
# Safety: $dev must be the disk hdiutil reports for this exact file, before anything is written to it.
python3 -I - "$out" "$dev" <<'EOF'
import plistlib, subprocess, sys
img, dev = sys.argv[1], sys.argv[2]
info = plistlib.loads(subprocess.run(['hdiutil', 'info', '-plist'], check=True, capture_output=True).stdout)
ok = any(i.get('image-path') == img and any(e.get('dev-entry') == dev for e in i.get('system-entities', []))
         for i in info.get('images', []))
sys.exit(0 if ok else f'make_card: {dev} is not the image {img}; stopping')
EOF
[ -e "${dev}s1" ] || { echo "make_card: ${dev}s1 missing" >&2; exit 1; }
newfs_exfat -R -c 64 -I "$serial" -v FX2MBR "${dev}s1"
echo "made $out (check: harness/readcard.sh $out; the image is detached on exit)"
