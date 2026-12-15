#!/bin/bash
# xref.sh dis pattern : call sites + containing function
grep -n "$2" "$1" | grep -vE "^[0-9]+:[0-9a-f]+ <" | while IFS=: read ln rest; do
 a=$(echo "$rest" | awk '{print $1}')
 fn=$(head -n $ln "$1" | grep -E "^[0-9a-f]+ <" | tail -1 | sed -E 's/^([0-9a-f]+) <(.*)>:/\1 \2/')
 echo "$a in $(echo $fn | awk '{print $1}') $(echo $fn | cut -d' ' -f2- | c++filt | cut -c1-90)"
done
