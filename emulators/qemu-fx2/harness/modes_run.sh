#!/bin/bash
# run.sh <script> <snap> <tag> <keys> <opts file> <extra>: one modes-track run, then verify + screenshots
cd ~/fx2-work; s=$1; snap=$2; tag=$3; keys=$4; o=$5; ex=$6
./$s $snap $tag "$keys" "$(sed "s|[$]HOME|$HOME|g" $o)$ex" > $tag.out 2>&1
./verify_clip.sh $tag > $tag/verify.txt 2>&1
grep -a "encoder stop" $tag/cp.log | tail -1 >> $tag/verify.txt
n=$(ls $tag/k*.raw 2>/dev/null | sed 's/.*k\([0-9]*\).raw/\1/' | sort -n | tail -1)
echo done > $tag/DONE
