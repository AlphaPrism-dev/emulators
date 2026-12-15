#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r3/runs2/save.sh <tag> <name> [menu k index] [rec png index]: copy a checked Runs 2 run to
# artifacts/qemu-fx2/clips/2026-12-02-r3-<name>/ (MP4, M01, MEDIAPRO, JPG, frame0.png, verify.txt,
# menu_setting.png = surface k<n> (default: the last key = the Movie Settings page before REC), one REC screenshot), read-only.
# Deletes <tag>/card/C0001.MP4 only when the saved copy's md5 matches.
cd ~/fx2-work; t=$1; name=$2; c=$t/card
k=${3:-$(ls $t/k*.raw | sed 's/.*k\([0-9]*\).raw/\1/' | sort -n | tail -1)}; i=${4:-}
T="$FX2_REPO/emulators/qemu-fx2/tools/gpe_surface_png.py"
A="$FX2_REPO/artifacts/qemu-fx2/clips/2026-12-02-r3-$name"
[ -e "$A" ] && { echo "$A exists, not touched"; exit 1; }
[ -n "$i" ] || i=$(ls $t/rec*.png | sed 's/.*rec\([0-9]*\).png/\1/' | sort -n | awk '{a[NR]=$1} END{print a[int((NR+1)/2)]}')
tc=$(sed -n "s/^rec dump $i at +\([0-9]*\)s: cpwidget drew \"\([^\"]*\)\".*/plus\1s-tc-\2/p" $t.out | tr ':' '-')
mkdir -p "$A"; cp $c/C0001.MP4 $c/C0001M01.XML $c/MEDIAPRO.XML $c/C0001T01.JPG $t/frame0.png $t/verify.txt "$A/"
python3 "$T" $t/k$k.raw "$A/menu_setting.png" >/dev/null; cp $t/rec$i.png "$A/rec-${tc:-$i}.png"
grep '^key' $t.out > "$A/keys.txt"
a=$(md5 -q $c/C0001.MP4); b=$(md5 -q "$A/C0001.MP4")
# r4: run.txt ties the folder back to its run (run folder, binary, ES, queue line with options file and keys, md5)
{ echo "run folder: $HOME/fx2-work/$t"
  echo "binary: $(head -1 $t/con.log | grep -o '[^ ]*/qemu-system-aarch64')"
  echo "plugin mcsim= ES: $(head -1 $t/con.log | grep -o 'mcsim=[^,]*' | head -1 | cut -d= -f2-)"
  grep -m1 '^header check ES' $t/verify.txt || echo "header check ES: not logged (run before r4)"
  echo "queue line (tag snap keys opts-file extra es [hevc]): $(grep -h "^run $t " r3/runs2/queue*.sh r3/runs3/queue*.sh | head -1)"
  echo "keys sent: $(grep -c '^key' $t.out) (keys.txt)"
  echo "C0001.MP4 md5: $a (saved copy $b)"
  echo "con.log line 1:"; head -1 $t/con.log; } > "$A/run.txt"
if [ "$a" = "$b" ]; then echo "md5 ok $a"; rm -f $c/C0001.MP4; else echo "md5 MISMATCH $a $b"; fi
chmod a-w "$A"/*; ls "$A"
