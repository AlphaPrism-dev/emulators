#!/bin/bash
# r4/c6_test.sh: old vs new r3/runs3/check.sh on every r3 run folder named in r3review/results.jsonl
cd ~/fx2-work
for t in $(python3 -c "import json;[print(json.loads(l)['runs'][0]) for l in open('r3review/results.jsonl')]"); do
  o=$(bash r4/backups/r3_runs3_check.sh.before_r4 $t | awk '{print $NF}'); n=$(bash r3/runs3/check.sh $t); echo "old=$o new: $n"
done
