#!/bin/bash
# rtcrun.sh <tag> [extra PA]: card in slot 1 + rtc= clock, C1 (movie mode) then HOME (REC), then read the card.
SP="$(cd "$(dirname "$0")" && pwd)"; tag=$1; extra=$2
cp -c "$SP/card-mbr.img" "$SP/clones/card-$tag.img"
BACKUP_BT=off SETTLE=10 MAX=${MAX:-500} MX=",sd-slot=on" QX="-drive if=sd,index=2,format=raw,file=$SP/clones/card-$tag.img ${QX2:-}" \
PA=",inject=902808ad:90280964>8028017c@02000004000002${INJ2:-},keymap=70f8>1ab:66>71c9${SWV:-=2}:718c>1f0${RECV:-},noreplyw=9004015e@1@1003:1005,rtc=20261201120000$extra" \
"$SP/keyrun_ev.sh" "$tag" gpio17-in:0x304000:0.4:${W1:-30} gpio17-in:0x144000:0.4:${W2:-40} gpio17-in:0x144000:0.4:${W3:-60}
