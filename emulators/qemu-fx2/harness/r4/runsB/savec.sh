#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r4/runsB/savec.sh <run dir> <name> <pass file> [menu k index]: copy clip C000$CLIP (default 1) of a passing run to a NEW
# folder artifacts/qemu-fx2/clips/2026-12-02-r4-<name>/ (refuses an existing folder): MP4, M01, MEDIAPRO, JPG, verify.txt,
# pass.txt, run.txt, keys.txt, menu_setting.png (surface k<n>, default the last key), REC screenshots. Deletes the card MP4
# copy only when the saved copy's md5 matches.
cd ~/fx2-work; t=$1; name=$2; pf=$3; k=${CLIP:-1}; C=C000$k
o="$FX2_REPO/artifacts/qemu-fx2/clips/2026-12-02-r4-$name"
T="$FX2_REPO/emulators/qemu-fx2/tools/gpe_surface_png.py"
[ -e "$o" ] && { echo "exists: $o"; exit 1; }
grep -qx PASS $pf || { echo "not a PASS file: $pf"; exit 1; }
mkdir "$o" && cp $t/card/$C.MP4 $t/card/${C}M01.XML $t/card/MEDIAPRO.XML $t/card/${C}T01.JPG $t/verify.txt "$o/" || exit 1
cp $pf "$o/pass.txt"; grep '^key\|REC' $t.out > "$o/keys.txt"
m=${4:-$(ls $t/k*.raw 2>/dev/null | sed 's/.*k\([0-9]*\).raw/\1/' | sort -n | tail -1)}; [ -n "$m" ] && python3 "$T" $t/k$m.raw "$o/menu_setting.png" >/dev/null 2>&1
for f in $t/rec*.png; do [ -f "$f" ] && cp "$f" "$o/"; done
{ echo "run folder: $HOME/fx2-work/$t"; echo "clip: $C"
  echo "binary: $(head -1 $t/con.log | grep -o '[^ ]*/qemu-system-aarch64')"
  echo "command: $(cat $t.cmd 2>/dev/null)"
  echo "con.log line 1:"; head -1 $t/con.log; } > "$o/run.txt"
a=$(md5 -q $t/card/$C.MP4); b=$(md5 -q "$o/$C.MP4")
if [ "$a" = "$b" ]; then echo "saved $o (md5 match $a)"; rm -f $t/card/$C.MP4; else echo "md5 MISMATCH: $o $a $b"; fi
chmod a-w "$o"/*
