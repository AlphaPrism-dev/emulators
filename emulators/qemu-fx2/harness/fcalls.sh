#!/bin/bash
# usage: fcalls.sh dis start end  -> calls (demangled) with addresses
awk -v s="$2:" -v e="$3:" '$1==s{p=1} $1==e{p=0} p' "$1" | grep -E "\sbl\s|\sb\s.*<_Z|blr" | sed -E 's/^ *([0-9a-f]+):.*<([^>+]*)(\+0x[0-9a-f]+)?>.*/\1 \2/' | while read a n; do echo "$a $(echo $n | c++filt | cut -c1-110)"; done
