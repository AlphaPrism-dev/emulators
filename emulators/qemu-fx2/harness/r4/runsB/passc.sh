#!/bin/bash
# r4/runsB/passc.sh <run dir> <es> <expected tree substring> <mcfps> [hevc]: r4/pass.sh for clip C000$CLIP (default 1),
# with hvcc_check.py for hevc and captureFps computed from mcfps (any rate). The encoder stop N is the CLIP-th
# "encoder stop" line in cp.log (all of them are printed). MEDIAPRO dur is the one of the Material for this clip.
cd ~/fx2-work; t=$1; es=$2; tree=$3; fps=$4; hv=${5:-}; k=${CLIP:-1}; C=C000$k; c=$t/card/$C.MP4; ok=1; f() { echo "FAIL: $*"; ok=0; }
[ -f $c ] || { echo "FAIL: no $C.MP4"; echo NOT PASS; exit 1; }
b=$(head -1 $t/con.log | grep -o '[^ ]*/qemu-system-aarch64'); echo "binary $b"; [[ $b == *$tree* ]] || f binary
d=$(grep "CLIP/$C.MP4" $t/card/MEDIAPRO.XML | grep -o 'dur="[0-9]*"' | grep -o '[0-9]*')
v=$(ffprobe -v error -count_packets -select_streams v:0 -show_entries stream=nb_read_packets -of csv=p=0 $c)
grep -a "encoder stop" $t/cp.log | sed 's/^/  cp.log: /'
n=$(grep -a "encoder stop" $t/cp.log | sed -n "${k}p" | grep -o 'after [0-9]*' | grep -o '[0-9]*')
echo "$C dur $d video $v encoder $n"; [ -n "$d" ] && [ "$d" = "$v" ] && [ "$v" = "$n" ] || f frames
ev=$(ffmpeg -nostdin -v error -i $c -map 0:v -f null - 2>&1 | wc -l | tr -d ' '); ea=$(ffmpeg -nostdin -v error -i $c -map 0:a -f null - 2>&1 | wc -l | tr -d ' ')
ej=$(ffmpeg -nostdin -v error -i $t/card/${C}T01.JPG -f null - 2>&1 | wc -l | tr -d ' '); echo "decode v $ev a $ea jpg $ej"; [ "$ev$ea$ej" = 000 ] || f decode
pe=$(head -1 $t/con.log | grep -o 'mcsim=[^,]*' | head -1 | cut -d= -f2-)
if [ "$hv" = hevc ]; then python3 hvcc_check.py $c $es > /dev/null; else python3 avcc_check.py $c $es > /dev/null; fi; hx=$?
echo "header check ($([ "$hv" = hevc ] && echo hvcc || echo avcc)) ES $(realpath $es), plugin mcsim=$pe, exit $hx"; [ $hx = 0 ] && [ "$(realpath $es)" = "$(realpath $pe)" ] || f header
y=$(ffmpeg -nostdin -v info -i $c -frames:v 1 -vf signalstats,metadata=print:key=lavfi.signalstats.YAVG -f null - 2>&1 | grep -o 'YAVG=[0-9.]*' | head -1); echo "$y"; [[ $y == YAVG=512* || $y == YAVG=128* ]] || f YAVG
s=$(grep -ac 'SEGV\|ssert' $t/con.log); echo "SEGV/assert $s"; [ $s = 0 ] || f SEGV
cf=$(grep -o 'captureFps="[^"]*"' $t/card/${C}M01.XML); w=$(echo "$fps" | awk -F/ '{printf "%.2fp", $1 / ($2 ? $2 : 1)}'); echo "$cf (mcfps $fps -> $w)"
[ "$cf" = "captureFps=\"$w\"" ] || f captureFps
echo "videoType $(grep "CLIP/$C.MP4" $t/card/MEDIAPRO.XML | grep -o 'videoType="[^"]*"')"
echo "md5 $(md5 -q $c)"; [ $ok = 1 ] && echo PASS || echo NOT PASS
