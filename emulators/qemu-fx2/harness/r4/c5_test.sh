#!/bin/bash
cd ~/fx2-work; t=r3s_nhs60_100; A=r4/t_c5; a=testa; b=testa
eval "$(sed -n '/^# r4: run.txt/,/> "\$A\/run.txt"$/p' r3/runs2/save.sh)"
cat $A/run.txt | cut -c1-220
