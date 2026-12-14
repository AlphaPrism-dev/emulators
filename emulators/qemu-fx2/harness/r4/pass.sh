#!/bin/bash
# r4/pass.sh <run dir> <es> <expected tree substring> [mcfps]: the round-4 clip pass rules, from the run folder.
# PASS needs: con.log line 1 binary = expected tree; MEDIAPRO dur = video packets = encoder stop N; fresh video and
# audio decode 0 lines each; JPG 0 error lines; avcc_check.py exit 0 against <es>, which must equal the con.log mcsim=;
# YAVG 512 or 128; 0 SEGV/assert; captureFps matches mcfps (25.00p when not given).
cd ~/fx2-work; t=$1; es=$2; tree=$3; fps=${4:-25/1}; c=$t/card/C0001.MP4; ok=1; f() { echo "FAIL: $*"; ok=0; }
[ -f $c ] || { echo "FAIL: no MP4"; exit 1; }
b=$(head -1 $t/con.log | grep -o '[^ ]*/qemu-system-aarch64'); echo "binary $b"; [[ $b == *$tree* ]] || f binary
d=$(grep -o 'dur="[0-9]*"' $t/card/MEDIAPRO.XML | grep -o '[0-9]*'); v=$(ffprobe -v error -count_packets -select_streams v:0 -show_entries stream=nb_read_packets -of csv=p=0 $c)
n=$(grep -a "encoder stop" $t/cp.log | tail -1 | grep -o 'after [0-9]*' | grep -o '[0-9]*'); echo "dur $d video $v encoder $n"; [ -n "$d" ] && [ "$d" = "$v" ] && [ "$v" = "$n" ] || f frames
ev=$(ffmpeg -nostdin -v error -i $c -map 0:v -f null - 2>&1 | wc -l | tr -d ' '); ea=$(ffmpeg -nostdin -v error -i $c -map 0:a -f null - 2>&1 | wc -l | tr -d ' ')
ej=$(ffmpeg -nostdin -v error -i $t/card/C0001T01.JPG -f null - 2>&1 | wc -l | tr -d ' '); echo "decode v $ev a $ea jpg $ej"; [ "$ev$ea$ej" = 000 ] || f decode
pe=$(head -1 $t/con.log | grep -o 'mcsim=[^,]*' | head -1 | cut -d= -f2-); python3 avcc_check.py $c $es > /dev/null; hx=$?
echo "header check ES $(realpath $es), plugin mcsim=$pe, exit $hx"; [ $hx = 0 ] && [ "$(realpath $es)" = "$(realpath $pe)" ] || f header
y=$(ffmpeg -nostdin -v info -i $c -frames:v 1 -vf signalstats,metadata=print:key=lavfi.signalstats.YAVG -f null - 2>&1 | grep -o 'YAVG=[0-9.]*' | head -1); echo "$y"; [[ $y == YAVG=512* || $y == YAVG=128* ]] || f YAVG
s=$(grep -ac 'SEGV\|ssert' $t/con.log); echo "SEGV/assert $s"; [ $s = 0 ] || f SEGV
cf=$(grep -o 'captureFps="[^"]*"' $t/card/C0001M01.XML); echo "$cf (mcfps $fps)"
case $fps in 25/1) w=25.00p;; 30000/1001) w=29.97p;; 60000/1001) w=59.94p;; 50/1) w=50.00p;; *) w=?;; esac; [ "$cf" = "captureFps=\"$w\"" ] || f captureFps
echo "md5 $(md5 -q $c)"; [ $ok = 1 ] && echo PASS || echo NOT PASS
