#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# sdkey.sh <run dir> <keys>: send menu keys (same letters and ADC values as snap_menu.sh) to a running HOLD=1 run,
# keep the surface as x<n>.raw / x<n>.png and the Backup RAM as xbk<n>.bin after each key. Shutdown track helper.
R="$FX2_REPO"; SP=$HOME/fx2-work
cd "$1" || exit 1; keys=$2
key() { python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" qmp.sock "$@" || echo "qmp failed"; }
n=$(ls x*.raw 2>/dev/null | wc -l | tr -d ' ')
for ((i=0;i<${#keys};i++)); do c=${keys:$i:1}; n=$((n+1)); before=$(grep -ac "open screen" con.log)
  case $c in
    M) key adc0-port6 0x2d 0.3; w=7;; E) key adc0-port0 0x2d 0.2; w=4;; U) key adc0-port0 0xb6 0.2; w=2;;
    D) key adc0-port0 0x207 0.2; w=2;; L) key adc0-port0 0x164 0.2; w=2;; R) key adc0-port0 0x2ae 0.2; w=2;;
    .) w=5;; *) continue;; esac
  sleep $w; cp surf.raw x$n.raw 2>/dev/null
  python3 "$R/emulators/qemu-fx2/tools/gpe_surface_png.py" x$n.raw x$n.png >/dev/null 2>&1
  python3 "$SP/qmpc.py" qmp.sock "pmemsave 0x404000000 0x200000 xbk$n.bin" >/dev/null 2>&1
  echo "x$n $c -> $(grep -a 'open screen' con.log | tail -n +$((before+1)) | sed 's/.*open screen: //' | tr '\n' ';')"
done
