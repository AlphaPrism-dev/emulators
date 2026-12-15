#!/bin/zsh
# usage: dis.sh lib start end
xcrun llvm-objdump -d --no-show-raw-insn --start-address=$2 --stop-address=$3 "$1" | tail -n +7
