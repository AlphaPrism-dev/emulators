#!/bin/bash
# make_card.sh [out.img]: create a 32 GiB sparse exFAT card image on macOS
# (default ./card-mbr.img) for Sony A7 IV SD (Slot 1/2) or CFexpress Type A emulation.
# Ported from AlphaPrism-dev/emulators PR #8 (emulators/qemu-fx2/tools/make_card.sh).
#
# Layout: MBR with one exFAT partition (type 7) at LBA 0x800, 32 KiB clusters, label A7M4CARD.
# Needs: mkfile, hdiutil, newfs_exfat, python3 (all stock macOS).
# Env: SERIAL=0x... (default fixed 0x41374d34 for reproducible runs), LABEL=... (default A7M4CARD).
set -euo pipefail
out=${1:-card-mbr.img}
serial=${SERIAL:-0x41374d34}
label=${LABEL:-A7M4CARD}
[ -e "$out" ] && { echo "make_card: $out exists, not overwriting" >&2; exit 1; }

mkfile -n 32g "$out"
out=$(cd "$(dirname "$out")" && pwd)/$(basename "$out")

# MBR: one entry, not bootable, CHS fe ff ff (LBA only), type 7, start 0x800, rest of disk.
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
# Safety: verify $dev is the disk hdiutil attached for this exact image before formatting.
python3 -I - "$out" "$dev" <<'EOF'
import plistlib, subprocess, sys
img, dev = sys.argv[1], sys.argv[2]
info = plistlib.loads(subprocess.run(['hdiutil', 'info', '-plist'], check=True, capture_output=True).stdout)
ok = any(i.get('image-path') == img and any(e.get('dev-entry') == dev for e in i.get('system-entities', []))
         for i in info.get('images', []))
sys.exit(0 if ok else f'make_card: {dev} is not the image {img}; stopping')
EOF
[ -e "${dev}s1" ] || { echo "make_card: ${dev}s1 missing" >&2; exit 1; }
newfs_exfat -R -c 64 -I "$serial" -v "$label" "${dev}s1"
echo "made $out (detached on exit)"
