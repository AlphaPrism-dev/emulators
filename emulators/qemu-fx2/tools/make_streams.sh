#!/bin/bash
# make_streams.sh: write every stand-in elementary stream (mcsim= file) that a harness script or option
# file names, with tools/mcsim_es.py, into the work folder under the names the harness expects.
# usage: tools/make_streams.sh                 # writes into ${FX2_WORK:-$HOME/fx2-work}
#        CHECK=<dir> tools/make_streams.sh     # also cmp each output against <dir>/<same name>
# mcsim_es.py is deterministic (no randomness, no clock), so a regenerated file is byte-identical to
# one made earlier with the same script version and arguments.
set -eu
here="$(cd "$(dirname "$0")" && pwd)"
T="$here/mcsim_es.py"
W="${FX2_WORK:-$HOME/fx2-work}"
fail=0
while read -r f a; do
  [ -z "$f" ] && continue
  mkdir -p "$W/$(dirname "$f")"
  # $a is split on purpose: it holds the mcsim_es.py arguments
  python3 -I "$T" "$W/$f" $a >/dev/null
  r=""
  if [ -n "${CHECK:-}" ]; then
    if [ ! -e "$CHECK/$f" ]; then r=" (no reference)"
    elif cmp -s "$W/$f" "$CHECK/$f"; then r=" identical"
    else r=" DIFFERENT"; fail=1; fi
  fi
  echo "$f [$a]$r"
done <<'L'
mcsim_es.bin
esi/mcsim_es_intra.bin      --intra
esi422/mcsim_es_si.bin      --si
eshevc/h420.bin             --hevc
eshevc/h422.bin             --hevc --422
esfhd/mcsim_fhd.bin         1920 1080
es_match/h422_l51.bin       --422 --level 51
es_match/h422_l52.bin       --422 --level 52
es_match/fhd422_l42.bin     1920 1080 --422 --level 42
es_match/fhd_l41.bin        1920 1080 --level 41
es_modes/fhd420_l42.bin     1920 1080 --level 42
es_modes/fhd422_l41.bin     1920 1080 --422 --level 41
es_modes/h420_l52.bin       --level 52
es_modes/h422_l150.bin      --hevc --422 --level 150
r2c/si_dci_l51.bin          4096 2160 --si --level 51
r2c/si_dci_l52.bin          4096 2160 --si --level 52
r2c/si_hd_l41.bin           1920 1080 --si --level 41
r2c/si_hd_l42.bin           1920 1080 --si --level 42
r2c/si_hd_l50.bin           1920 1080 --si --level 50
r3/runs2/fhd420_l40.bin     1920 1080 --level 40
r3/runs2/h420_l150.bin      --hevc --level 150
L
exit $fail
