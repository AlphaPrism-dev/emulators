#!/bin/bash
# speed120.sh <tag>: FHD 119.88p NTSC recipe (STATUS nfh120) through snap_menu_speed.sh with the FHD ES; env passes through
cd "$(dirname "$0")"
X="$(sed "s|mcsim=[^,]*|mcsim=$HOME/fx2-work/esfhd/mcsim_fhd.bin|" menu_extra04.txt)"
SETTLE=3 W2=${W2:-90} W3=150 MAX=800 ./snap_menu_speed.sh n1 "$1" "MLLUUUUURRE.DE.DE.E.E." "$X,mcahead=40,mcfps=120000/1001,mcthm=$HOME/fx2-work/thm/main.jpg@$HOME/fx2-work/thm/small.jpg${PX:-}"
