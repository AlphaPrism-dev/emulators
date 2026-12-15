#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r2c/save.sh <tag> <name> <menu k index> [rec png index]: copy a checked Runs C run to
# artifacts/qemu-fx2/clips/2026-12-02-r2-<name>/ (MP4, M01, MEDIAPRO, JPG, frame0.png, verify.txt,
# menu_setting.png = surface k<n> = the Movie Settings page before REC, one REC screenshot with the TC overlay), read-only.
cd ~/fx2-work; t=$1; name=$2; k=$3; i=${4:-}; c=$t/card
T="$FX2_REPO/emulators/qemu-fx2/tools/gpe_surface_png.py"
A="$FX2_REPO/artifacts/qemu-fx2/clips/2026-12-02-r2-$name"
[ -e "$A" ] && { echo "$A exists, not touched"; exit 1; }
[ -n "$i" ] || i=$(ls $t/rec*.png | sed 's/.*rec\([0-9]*\).png/\1/' | sort -n | awk '{a[NR]=$1} END{print a[int((NR+1)/2)]}')
tc=$(sed -n "s/^rec dump $i at +\([0-9]*\)s: cpwidget drew \"\([^\"]*\)\".*/plus\1s-tc-\2/p" $t.out | tr ':' '-')
mkdir -p "$A"; cp $c/C0001.MP4 $c/C0001M01.XML $c/MEDIAPRO.XML $c/C0001T01.JPG $t/frame0.png $t/verify.txt "$A/"
python3 "$T" $t/k$k.raw "$A/menu_setting.png" >/dev/null; cp $t/rec$i.png "$A/rec-${tc:-$i}.png"
[ "$(md5 -q $c/C0001.MP4)" = "$(md5 -q "$A/C0001.MP4")" ] && echo "md5 ok"; chmod a-w "$A"/*; ls "$A"
