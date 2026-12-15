#!/bin/bash
# r3/runs3/check.sh <tag>: one line per run from <tag>/verify.txt: binary, dur = video packets = rtmd packets = encoder N,
# ffmpeg video/audio error lines, thumbnail errors, header check exit, PCIe:STALL, SEGV, YAVG, captureFps; PASS only when all hard rules hold.
cd ~/fx2-work; v=$1/verify.txt
b=$(grep -m1 '^binary' $v | sed 's#.*/\(sony-fx2-qemu[^/]*\)/.*#\1#')
d=$(grep -o 'dur="[0-9]*"' $v | grep -o '[0-9]*'); vp=$(grep 'index=0' $v | grep -o 'nb_read_packets=[0-9]*' | cut -d= -f2)
rp=$(grep 'index=2' $v | grep -o 'nb_read_packets=[0-9]*' | cut -d= -f2); n=$(grep -o 'encoder stop after [0-9]*' $v | grep -o '[0-9]*$')
ve=$(grep -o 'video error lines: [0-9]*' $v | grep -o '[0-9]*$'); ae=$(grep -o 'audio error lines: [0-9]*' $v | grep -o '[0-9]*$')
te=$(grep '^thumbnail' $v | grep -o 'error lines [0-9]*' | grep -o '[0-9]*$'); hx=$(grep -o 'header check exit [0-9]*' $v | grep -o '[0-9]*$')
st=$(grep -o 'PCIe:STALL lines: [0-9]*' $v | grep -o '[0-9]*$'); md=$(grep -o 'md5 [0-9a-f]*' $v | cut -d' ' -f2)
# r4: also SEGV/assert = 0, YAVG 512 (10-bit) or 128 (8-bit) and captureFps = the plugin mcfps= rate (when one is set)
sg=$(grep -o 'SEGV/assert lines: [0-9]*' $v | grep -o '[0-9]*$'); ya=$(grep -m1 -o 'YAVG=[0-9.]*' $v | cut -d= -f2)
cf=$(grep -o 'captureFps="[^"]*"' $v | cut -d'"' -f2); mf=$(head -1 $1/con.log | grep -o 'mcfps=[0-9/]*' | head -1 | cut -d= -f2)
if [ -n "$mf" ]; then xf=$(echo "$mf" | awk -F/ '{printf "%.2fp", $1 / ($2 ? $2 : 1)}'); else xf=$cf; fi   # no mcfps=: rate not checked
r=FAIL; [ -n "$d" ] && [ "$d" = "$vp" ] && [ "$d" = "$rp" ] && [ "$d" = "$n" ] && [ "$ve$ae$te$hx" = 0000 ] && [ "$sg" = 0 ] \
  && { [ "$ya" = 512 ] || [ "$ya" = 128 ]; } && [ -n "$cf" ] && [ "$cf" = "$xf" ] && r=PASS
echo "$1 bin=$b dur=$d vpk=$vp rtmd=$rp enc=$n verr=$ve aerr=$ae thumb=$te hdr=$hx stall=$st segv=$sg yavg=$ya fps=$cf(mcfps ${mf:-none}) md5=$md $r"
