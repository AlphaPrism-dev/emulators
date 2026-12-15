#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r3/runs2/check.sh <tag>: one-line summary of <tag>/verify.txt plus a PNG of the last menu key surface (look/<tag>_menu.png).
cd ~/fx2-work; t=$1; v=$t/verify.txt
T="$FX2_REPO/emulators/qemu-fx2/tools/gpe_surface_png.py"
k=$(ls $t/k*.raw 2>/dev/null | sed 's/.*k\([0-9]*\).raw/\1/' | sort -n | tail -1); [ -n "$k" ] && python3 "$T" $t/k$k.raw r3/runs2/look/${t}_menu.png >/dev/null 2>&1
bin=$(grep -m1 '^binary' $v | sed 's#.*/\(sony-fx2-qemu[^/]*\)/.*#\1#'); vt=$(grep -o 'videoType="[^"]*" dur="[0-9]*"' $v); fps=$(grep -o 'captureFps="[^"]*"' $v)
pk=$(grep '^stream|index=[0-2]' $v | grep -o 'nb_read_packets=[0-9]*' | cut -d= -f2 | tr '\n' '/'); enc=$(grep -o 'encoder stop after [0-9]*' $v | grep -o '[0-9]*$')
md=$(grep -o 'md5 [0-9a-f]*' $v | head -1); hc=$(grep 'header check exit' $v); er="v$(grep 'video error lines' $v | grep -o '[0-9]*$') a$(grep 'audio error lines' $v | grep -o '[0-9]*$')"
th=$(grep '^thumbnail' $v | sed 's/thumbnail: //'); lv=$(grep -E '^  level ' $v | tr -s ' ')
echo "$t | $bin | $vt $fps | pk $pk enc $enc | $md | err $er | $hc | $lv | thm $th | $(grep SEGV $v)"
