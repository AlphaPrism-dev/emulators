#!/bin/bash
# r3/runs2/pass.sh <tag> <name> <note>: save a checked run (save.sh) and fill its row in r3/runs2_table.md.
cd ~/fx2-work; t=$1; n=$2; note=$3; v=$t/verify.txt
fr=$(grep -o 'encoder stop after [0-9]*' $v | grep -o '[0-9]*$'); md=$(grep -o 'md5 [0-9a-f]*' $v | head -1 | cut -d' ' -f2)
bin=$(grep -m1 '^binary' $v | sed 's#.*/\(sony-fx2-qemu[^/]*\)/.*#\1#')
r3/runs2/save.sh $t $n | grep md5
sed -i '' "s/^| $t | \(.*\) | | | | queued[^|]*|\$/| $t | \1 | $bin | $fr | $md | PASS, saved r3-$n ($note) |/" r3/runs2_table.md; grep "^| $t " r3/runs2_table.md
