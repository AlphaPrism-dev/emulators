#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r3/save.sh (copy of r2/save.sh with the r3 prefix) <run dir> <name>: copy a passing clip and its check output to a NEW folder
# artifacts/qemu-fx2/clips/2026-12-02-r3-<name>/ (refuses an existing folder), then compare md5s.
cd ~/fx2-work; t=$1; o="$FX2_REPO/artifacts/qemu-fx2/clips/2026-12-02-r3-$2"
[ -e "$o" ] && { echo "exists: $o"; exit 1; }
mkdir "$o" && cp $t/card/C0001.MP4 $t/card/C0001M01.XML $t/card/MEDIAPRO.XML $t/card/C0001T01.JPG $t/verify.txt "$o/" && cp $t/frame0.png "$o/" 2>/dev/null
for f in $t/rec*.png $t/x*.png $t/menu_setting.png; do [ -f "$f" ] && cp "$f" "$o/"; done
[ -f $t.pa ] && cp $t.pa "$o/extra_pa.txt"; [ -f $t/pool.log ] && cp $t/pool.log "$o/"
echo "binary: $(head -1 $t/con.log | grep -o '[^ ]*/qemu-system-aarch64')" > "$o/run.txt"; head -1 $t/con.log >> "$o/run.txt"
[ "$(md5 -q $t/card/C0001.MP4)" = "$(md5 -q "$o/C0001.MP4")" ] && echo "saved $o (md5 match)" || echo "md5 MISMATCH: $o"
