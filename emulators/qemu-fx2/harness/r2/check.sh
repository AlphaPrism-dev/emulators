#!/bin/bash
# r2/check.sh <run dir> <es file|-> [hevc]: the clip check block of m14/run.sh (verify_clip.sh, encoder stop line,
# thumbnail decode, avcC/hvcC vs ES, first-frame stats, decoded frames, SEGV/assert and PCIe:STALL counts) for runs
# that did not go through m14/run.sh (full boots, HOLD runs). Writes <run dir>/verify.txt.
cd ~/fx2-work; t=$1; es=$2; hv=${3:-}; c=$t/card
{
./verify_clip.sh $t
echo "$(grep -a "encoder stop" $t/cp.log | tail -1)"
echo "sinkpass: $(grep -a 'sinkpass dst' $t/cp.log | head -1)"
echo "thumbnail: $(ffprobe -v error -show_entries stream=codec_name,width,height,pix_fmt -of csv=p=0 $c/C0001T01.JPG) error lines $(ffmpeg -nostdin -v error -i $c/C0001T01.JPG -f null - 2>&1 | wc -l | tr -d ' ')"
if [ "$es" != - ]; then
  if [ "$hv" = hevc ]; then python3 hvcc_check.py $c/C0001.MP4 $es; else python3 avcc_check.py $c/C0001.MP4 $es; fi; echo "header check exit $?"
fi
ffmpeg -nostdin -v error -y -i $c/C0001.MP4 -frames:v 1 $t/frame0.png
echo "frame0 (ffmpeg signalstats): $(ffmpeg -nostdin -v info -i $c/C0001.MP4 -frames:v 1 -vf signalstats,metadata=print:key=lavfi.signalstats.YAVG -f null - 2>&1 | grep -o 'YAVG=[0-9.]*' | head -1)"
echo "decoded video frames: $(ffmpeg -nostdin -v error -i $c/C0001.MP4 -map 0:v -f framemd5 - 2>/dev/null | grep -vc '^#')"
echo "SEGV/assert lines: $(grep -ac 'SEGV\|ssert' $t/con.log)  PCIe:STALL lines: $(grep -ac 'PCIe:STALL' $t/con.log)  oom lines: $(grep -ac 'oom' $t/con.log)  scr0039 lines: $(grep -ac 'scr0039' $t/con.log)"
} > $t/verify.txt 2>&1
cat $t/verify.txt
