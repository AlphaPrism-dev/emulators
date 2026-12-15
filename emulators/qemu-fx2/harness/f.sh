S=$HOME/fx2-work
s=$(grep -n "^ *$1:" $S/helpers.dis | cut -d: -f1); e=$(grep -n "^ *$2:" $S/helpers.dis | cut -d: -f1)
sed -n "${s},${e}p" $S/helpers.dis | grep -E "ldr|cmp|cbz|cbnz|tbn?z|b\.|mov.w2, #|str|tst|ubfx|csel|memcpy|ret|39496fc|lsl|and" | sed 's/^ *//' | tr -s ' \t' ' ' | cut -c1-50 | awk '/mov w2/{if($NF==last)next; last=$NF} {print}'
