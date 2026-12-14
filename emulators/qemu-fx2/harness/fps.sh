#!/bin/bash
# fps.sh <run dir>: frame progress from fps.log; steady = frames from frame 25 to the last numbered frame / seconds
awk 'NF>1{f=$4; sub(":","",f); if(f!=last){print $1,f; last=f}}' "$1/fps.log" | awk '
 NR==1{t0=$1} $2=="start"{ts=$1} $2==25{t25=$1} $2+0>0{tl=$1; fl=$2} {printf "%s+%d ", $2, $1-t0}
 END{printf "\nfirst25 %ds, steady %.2f fps (25..%d in %ds)\n", t25-ts, (fl-25)/(tl-t25), fl, tl-t25}'
grep -a "encoder stop" "$1/cp.log"
