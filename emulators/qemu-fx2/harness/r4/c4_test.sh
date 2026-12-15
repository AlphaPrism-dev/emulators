#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r4/c4_test.sh: run the header-check block of m14/run.sh against saved r3 clips (the card MP4s are deleted)
cd ~/fx2-work; CL="$FX2_REPO/artifacts/qemu-fx2/clips"
BLK=$(sed -n '/^if \[ "\$es" != - \]; then/,/^fi$/p' m14/run.sh | sed 's#\$c/C0001.MP4#"$c/C0001.MP4"#g')
while read t clip es hv; do
  echo "== run $t, clip $clip, es $es $hv"
  c="$CL/$clip"; eval "$BLK" 2>&1 | grep -E '^header check|matches|^hvcC.*:|exit'
done <<'L'
r3u_tc0 2026-12-02-r3-tc-type0-duration-ntsc-4k-2997p-140m-422 es_match/h422_l51.bin -
r3u_tc0 2026-12-02-r3-tc-type0-duration-ntsc-4k-2997p-140m-422 es_match/h422_l52.bin -
r3s_nhs60_100 2026-12-02-r3-ntsc-hs-4k-5994p-100m-422 eshevc/h422.bin hevc
L
