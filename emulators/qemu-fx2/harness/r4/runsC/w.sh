#!/bin/zsh
# w.sh <lib> <hexoff>...: print off/word for ltrace= (word = the 32-bit instruction at that vaddr, as objdump prints it)
lib=$1; shift
for o in "$@"; do
  a=$((16#$o)); e=$((a+4))
  l=$(xcrun llvm-objdump -d --start-address=$a --stop-address=$e "$lib" | grep -E "^ *${o}:")
  w=$(echo "$l" | awk '{print $2}')
  echo "$o/$w   # $(echo "$l" | cut -f2- | tr '\t' ' ')"
done
