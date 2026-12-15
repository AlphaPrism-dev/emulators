#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r2c/runc.sh = copy of r2b/runb.sh (Runs C) = m14/run.sh plus: NOCPW=1 leaves out ,cpwidget=; host 'uptime' every 10 s into <tag>/uptime.log (Runs B).
# m14/run.sh <tag> <snap> <keys> <opts file> <extra opts> <es file|-> [hevc]: one Milestone 14 regression run with
# snap_menu_m14.sh (env W2 W3 MAX SETTLE SD WAITPCIE FX2_QEMU_DIR ACCEL DBGOPT DT passed through), always with
# ,sinkpass=9281074e (unless the opts file has a sinkpass=) and ,cpwidget=<run>/cpw.raw added; then the CLIP CHECK (verify_clip.sh), encoder stop line,
# thumbnail decode, avcC/hvcC vs ES, first-frame stats, frames per host second, and the REC screenshots with the
# cpwidget plane laid over the GPE surface (rec<n>.png). Results in <tag>/verify.txt.
cd ~/fx2-work; t=$1; snap=$2; keys=$3; o=$4; ex=$5; es=$6; hv=${7:-}
TOOLS="$FX2_REPO/emulators/qemu-fx2/tools"
t0=$(date +%s)
sp=,sinkpass=9281074e; grep -q 'sinkpass=' $o && sp=   # not twice when the opts file has it (menu_extra14.txt)
cw=",cpwidget=$HOME/fx2-work/$t/cpw.raw"; [ "${NOCPW:-0}" = 1 ] && cw=
( while :; do echo "$(date +%H:%M:%S) $(uptime)" >> $t.uptime; sleep 10; done ) & up=$!
./snap_menu_m14.sh $snap $t "$keys" "$(sed "s|[$]HOME|$HOME|g" $o)$sp$cw$ex" > $t.out 2>&1
kill $up; mv $t.uptime $t/uptime.log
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
  if [ "$hv" = hevc ]; then python3 hvcc_check.py $c/C0001.MP4 $es; else python3 avcc_check.py $c/C0001.MP4 $es; fi; echo "header check exit $?"
fi
ffmpeg -nostdin -v error -y -i $c/C0001.MP4 -frames:v 1 $t/frame0.png
echo "frame0 (ffmpeg signalstats): $(ffmpeg -nostdin -v info -i $c/C0001.MP4 -frames:v 1 -vf signalstats,metadata=print:key=lavfi.signalstats.YAVG -f null - 2>&1 | grep -o 'YAVG=[0-9.]*')"
echo "decoded video frames: $(ffmpeg -nostdin -v error -i $c/C0001.MP4 -map 0:v -f framemd5 - 2>/dev/null | grep -vc '^#')"
echo "SEGV/assert lines: $(grep -ac 'SEGV\|ssert' $t/con.log)  PCIe:STALL lines: $(grep -ac 'PCIe:STALL' $t/con.log)"
echo "wall seconds: $(( $(date +%s) - t0 ))"
echo "host load average (1 min) during the run: min/avg/max $(awk '{print $(NF-2)}' $t/uptime.log | tr -d , | sort -n | awk '{a[NR]=$1;s+=$1}END{printf "%s/%.1f/%s", a[1], s/NR, a[NR]}')"
} > $t/verify.txt 2>&1
for r in $t/r*.raw; do i=${r##*/r}; i=${i%.raw}; [ -f $t/c$i.raw ] && python3 "$TOOLS/gpe_surface_png.py" $r $t/rec$i.png --cp $t/c$i.raw >/dev/null 2>&1; done
rm -f $t/dbg.log $t/ulog*.bin
echo done > $t/DONE
