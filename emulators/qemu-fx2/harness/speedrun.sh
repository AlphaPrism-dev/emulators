#!/bin/bash
# speedrun.sh <tag>: the 50p CFexpress recipe (STATUS Milestone 13) through snap_menu_speed.sh; env passes through
cd "$(dirname "$0")"
SETTLE=55 W2=90 W3=150 MAX=800 ./snap_menu_speed.sh f2 "$1" "MLLUUUUURRE.E.DE.E.UE." "$(sed "s|[$]HOME|$HOME|g" menu_extra04.txt),mcahead=40,mcfps=50,mcthm=$HOME/fx2-work/thm/main.jpg@$HOME/fx2-work/thm/small.jpg${PX:-}"
