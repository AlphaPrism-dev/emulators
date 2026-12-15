#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# shots.sh <run dir> <k numbers...>: convert k<n>.raw surfaces to PNG in <run dir>/png/
d=$1; shift; T="$FX2_REPO/emulators/qemu-fx2/tools/gpe_surface_png.py"
mkdir -p "$d/png"; for k in "$@"; do python3 "$T" "$d/k$k.raw" "$d/png/k$k.png" >/dev/null 2>&1; done
# one contact sheet (2 per row) with ffmpeg
args=(); n=0; for k in "$@"; do args+=(-i "$d/png/k$k.png"); n=$((n+1)); done
ffmpeg -nostdin -v error -y "${args[@]}" -filter_complex "xstack=inputs=$n:layout=$(python3 -c "
n=$n;print('|'.join('%s_%s'%('+'.join(['w0']*(i%2)) or '0','+'.join(['h0']*(i//2)) or '0') for i in range(n)))"):fill=black,scale=iw/2:-1" "$d/png/sheet.png"
