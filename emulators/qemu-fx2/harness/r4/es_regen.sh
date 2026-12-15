#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r4/es_regen.sh: try to regenerate the ES files that have no reference in r3/mcsim_cmp.log (guessed args)
cd ~/fx2-work; T="$FX2_REPO/emulators/qemu-fx2/tools/mcsim_es.py"; mkdir -p r4/esgen
echo "# regeneration try for the ES files with no reference (guessed args; only 'identical' counts)"
while read f a; do python3 -I "$T" r4/esgen/x.bin $a >/dev/null 2>&1; x=$?
  if cmp -s r4/esgen/x.bin $f; then r=identical; else r="not identical (exit $x)"; fi; echo "$f args [$a] -> $r"; rm -f r4/esgen/x.bin; done <<'L'
es_match/fhd422_l42.bin 1920 1080 --422 --level 42
es_match/h422_l52.bin --422 --level 52
es_modes/fhd420_l42.bin 1920 1080 --level 42
es_modes/fhd422_l41.bin 1920 1080 --422 --level 41
es_modes/h420_l52.bin --level 52
es_modes/h422_l150.bin --hevc --422 --level 150
r2c/si_hd_l41.bin 1920 1080 --si --level 41
r3/runs2/fhd420_l40.bin 1920 1080 --level 40
r3/runs2/h420_l150.bin --hevc --level 150
L
rmdir r4/esgen
