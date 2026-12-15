#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# m14/save.sh <tag> <name> [rec png index]: copy a checked Milestone 14 run to artifacts/qemu-fx2/clips/2026-12-02-m14-<name>/
# (MP4, M01, MEDIAPRO, JPG, frame0.png, verify.txt and one REC screenshot with the cpwidget overlay), read-only.
cd ~/fx2-work; t=$1; name=$2; i=${3:-}; c=$t/card
A="$FX2_REPO/artifacts/qemu-fx2/clips/2026-12-02-m14-$name"
[ -n "$i" ] || i=$(ls $t/rec*.png | sed 's/.*rec\([0-9]*\).png/\1/' | sort -n | awk '{a[NR]=$1} END{print a[int((NR+1)/2)]}')
tc=$(sed -n "s/^rec dump $i at +\([0-9]*\)s: cpwidget drew \"\([^\"]*\)\".*/plus\1s-tc-\2/p" $t.out | tr ':' '-')
mkdir -p "$A"; cp $c/C0001.MP4 $c/C0001M01.XML $c/MEDIAPRO.XML $c/C0001T01.JPG $t/frame0.png $t/verify.txt "$A/"
cp $t/rec$i.png "$A/rec-$tc.png"; chmod a-w "$A"/*; ls "$A"
