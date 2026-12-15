#!/bin/bash
# nav.sh <tag> <keys>: M(enu) E(nter) U D L R, C = C1 (GPIO bit 18) press+release; keymap via KM (default 70f8>1ab).
tag=$1; keys=$2; args=()
for ((i=0;i<${#keys};i++)); do case ${keys:$i:1} in
  M) args+=(adc0-port6:0x2d:0.6:7);; E) args+=(adc0-port0:0x2d:0.2:4);; U) args+=(adc0-port0:0xb6:0.2:2);;
  D) args+=(adc0-port0:0x207:0.2:2);; L) args+=(adc0-port0:0x164:0.2:2);; R) args+=(adc0-port0:0x2ae:0.2:2);;
  C) args+=(gpio17-in:0x204000:0.4:8);; H) args+=(gpio17-in:0x044000:0.4:15);; esac; done
PA=",keymap=${KM:-70f8>1ab}${PA:-}" SETTLE=${SETTLE:-40} "$(dirname "$0")/keyrun.sh" "$tag" "${args[@]}"
