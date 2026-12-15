#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# save.sh <run tag> <clip folder name> <es file|-> [hevc]: extra checks (thumbnail decode, avcC/hvcC vs ES,
# frame0.png) and copy MP4, M01, MEDIAPRO, JPG, frame0.png, verify.txt to artifacts/qemu-fx2/clips/2026-12-02-<name>/
cd ~/fx2-work; t=$1; name=$2; es=$3; c=$t/card
A="$FX2_REPO/artifacts/qemu-fx2/clips/2026-12-02-$name"
{
echo "thumbnail: $(ffprobe -v error -show_entries stream=codec_name,width,height,pix_fmt -of csv=p=0 $c/C0001T01.JPG) error lines $(ffmpeg -nostdin -v error -i $c/C0001T01.JPG -f null - 2>&1 | wc -l | tr -d ' ')"
if [ "$es" != - ]; then
  if [ "${4:-}" = hevc ]; then python3 hvcc_check.py $c/C0001.MP4 $es; else python3 avcc_check.py $c/C0001.MP4 $es; fi; echo "header check exit $?"
fi
ffmpeg -nostdin -v error -y -i $c/C0001.MP4 -frames:v 1 $t/frame0.png
echo "frame0 (ffmpeg signalstats): $(ffmpeg -nostdin -v info -i $c/C0001.MP4 -frames:v 1 -vf signalstats,metadata=print:key=lavfi.signalstats.YAVG -f null - 2>&1 | grep -o 'YAVG=[0-9.]*')"
echo "decoded video frames: $(ffmpeg -nostdin -v error -i $c/C0001.MP4 -map 0:v -f framemd5 - 2>/dev/null | grep -vc '^#')"
} >> $t/verify.txt 2>&1
mkdir -p "$A"; cp $c/C0001.MP4 $c/C0001M01.XML $c/MEDIAPRO.XML $t/frame0.png $t/verify.txt "$A/"; cp $c/C0001T01.JPG "$A/" 2>/dev/null
chmod a-w "$A"/*; ls "$A"
