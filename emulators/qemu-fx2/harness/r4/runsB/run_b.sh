#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r3/runs3/run_w.sh (Runs 3) = m14/run.sh calling r3/runs3/snap_menu_w.sh (WAITPAT).
# r4/runsB/run_b.sh = r3/runs3/run_w.sh calling r4/runsB/snap_rec2.sh (WAITPAT, REC2).
# m14/run.sh <tag> <snap> <keys> <opts file> <extra opts> <es file|-> [hevc]: one Milestone 14 regression run with
# snap_menu_m14.sh (env W2 W3 MAX SETTLE SD WAITPCIE FX2_QEMU_DIR ACCEL DBGOPT DT passed through), always with
# ,sinkpass=9281074e (unless the opts file has a sinkpass=) and ,cpwidget=<run>/cpw.raw added; then the CLIP CHECK (verify_clip.sh), encoder stop line,
# thumbnail decode, avcC/hvcC vs ES, first-frame stats, frames per host second, and the REC screenshots with the
# cpwidget plane laid over the GPE surface (rec<n>.png). Results in <tag>/verify.txt.
cd ~/fx2-work; t=$1; snap=$2; keys=$3; o=$4; ex=$5; es=$6; hv=${7:-}
TOOLS="$FX2_REPO/emulators/qemu-fx2/tools"
t0=$(date +%s)
sp=,sinkpass=9281074e; grep -q 'sinkpass=' $o && sp=   # not twice when the opts file has it (menu_extra14.txt)
./r4/runsB/snap_rec2.sh $snap $t "$keys" "$(sed "s|[$]HOME|$HOME|g" $o)$sp,cpwidget=$HOME/fx2-work/$t/cpw.raw$ex" > $t.out 2>&1
c=$t/card
{
./verify_clip.sh $t
echo "$(grep -a "encoder stop" $t/cp.log | tail -1)"
n=$(grep -a "encoder stop" $t/cp.log | tail -1 | grep -o 'after [0-9]*' | grep -o '[0-9]*')
echo "frames per host second (encoder frames / W2=${W2:-30}): $(echo "scale=2; ${n:-0} / ${W2:-30}" | bc)"
echo "sinkpass: $(grep -a 'sinkpass dst' $t/cp.log | head -1)"
echo "cpwidget: $(grep -a 'cpwidget tcub' $t/cp.log | head -1) | last: $(grep -a 'cpwidget drew' $t/cp.log | tail -1)"
echo "thumbnail: $(ffprobe -v error -show_entries stream=codec_name,width,height,pix_fmt -of csv=p=0 $c/C0001T01.JPG) error lines $(ffmpeg -nostdin -v error -i $c/C0001T01.JPG -f null - 2>&1 | wc -l | tr -d ' ')"
if [ "$es" != - ]; then
  # r4: log the ES the header check uses and fail it when that is not the plugin's mcsim= ES
  pe=$(head -1 $t/con.log | grep -o 'mcsim=[^,]*' | head -1 | cut -d= -f2-)
  echo "header check ES: $(realpath $es) (plugin mcsim=$pe)"
  if [ "$hv" = hevc ]; then python3 hvcc_check.py $c/C0001.MP4 $es; else python3 avcc_check.py $c/C0001.MP4 $es; fi; hx=$?
  [ "$(realpath $es)" = "$(realpath "$pe" 2>/dev/null)" ] || { echo "header check ES differs from the plugin mcsim= ES"; hx=1; }
  echo "header check exit $hx"
fi
ffmpeg -nostdin -v error -y -i $c/C0001.MP4 -frames:v 1 $t/frame0.png
echo "frame0 (ffmpeg signalstats): $(ffmpeg -nostdin -v info -i $c/C0001.MP4 -frames:v 1 -vf signalstats,metadata=print:key=lavfi.signalstats.YAVG -f null - 2>&1 | grep -o 'YAVG=[0-9.]*')"
echo "decoded video frames: $(ffmpeg -nostdin -v error -i $c/C0001.MP4 -map 0:v -f framemd5 - 2>/dev/null | grep -vc '^#')"
echo "SEGV/assert lines: $(grep -ac 'SEGV\|ssert' $t/con.log)  PCIe:STALL lines: $(grep -ac 'PCIe:STALL' $t/con.log)"
echo "wall seconds: $(( $(date +%s) - t0 ))"
} > $t/verify.txt 2>&1
for r in $t/r*.raw; do i=${r##*/r}; i=${i%.raw}; [ -f $t/c$i.raw ] && python3 "$TOOLS/gpe_surface_png.py" $r $t/rec$i.png --cp $t/c$i.raw >/dev/null 2>&1; done
rm -f $t/dbg.log $t/ulog*.bin
echo done > $t/DONE
