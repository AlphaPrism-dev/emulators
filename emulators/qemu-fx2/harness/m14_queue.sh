#!/bin/bash
# m14/queue.sh: the Milestone 14 regression matrix, one emulator run at a time (after any running qemu exits)
cd ~/fx2-work
w() { while pgrep -q qemu-system-aarch64; do sleep 5; done; }
R=./m14/run.sh; F="MLLUUUUURRE."
w; SD=1 FX2_QEMU_DIR=$HOME/sony-fx2-qemu-11.1.3 W2=60 W3=120 MAX=600 $R x_sd25 c1 "" es_match/opts_h422_l51.txt "" es_match/h422_l51.bin
w; SETTLE=55 W2=90 W3=150 MAX=800 $R x_cf50 f2 "${F}E.DE.E.UE." es_match/opts_h422_l52.txt ",mcfps=50" es_match/h422_l52.bin
w; WAITPCIE=1 W2=30 W3=120 MAX=600 $R x_si25 f2 ".${F}DD.E." modes/o_si51c4.txt "" esi422/mcsim_es_si.bin
w; WAITPCIE=1 W2=40 W3=120 MAX=600 $R x_hs422 f2 "${F}U.E.E.DE.E.E." modes/o_hs422.txt ",mcfps=50" eshevc/h422.bin hevc
w; WAITPCIE=1 W2=40 W3=120 MAX=600 $R x_hs420 f2 "${F}U.E.E.DE.DE.DE." modes/o_hs420.txt ",mcfps=50" eshevc/h420.bin hevc
w; WAITPCIE=1 W2=90 W3=150 MAX=800 $R x_fh100 f2 "${F}DE.DE.E.E." modes/o_fhd420_l51.txt ",mcfps=100" esfhd/mcsim_fhd.bin
w; WAITPCIE=1 W2=90 W3=150 MAX=800 $R x_fh50 f2 "${F}DE.DE.E.UUE.DE.DE." modes/o_fhd420_l42.txt ",mcfps=50" es_modes/fhd420_l42.bin
w; WAITPCIE=1 W2=90 W3=150 MAX=800 $R x_fh50m f2 "${F}DE.DE.E.UUE." es_match/opts_fhd422_l42.txt ",mcfps=50" es_match/fhd422_l42.bin
w; WAITPCIE=1 W2=90 W3=150 MAX=800 $R x_fh25 f2 "${F}DE.DE.E.UE." es_match/opts_fhd_l41.txt ",mcfps=25" es_match/fhd_l41.bin
w; SETTLE=3 W2=90 W3=150 MAX=800 $R x_n4k60 n1 "${F}E.DE.E.UE." es_match/opts_h422_l52.txt ",mcfps=60000/1001" es_match/h422_l52.bin
w; SETTLE=3 W2=90 W3=150 MAX=800 $R x_nfh120 n1 "${F}DE.DE.E.E." modes/o_fhd420_l51.txt ",mcfps=120000/1001" esfhd/mcsim_fhd.bin
w; SETTLE=3 W2=90 W3=150 MAX=800 $R x_nfh60 n1 "${F}DE.DE.E.UUUE.DE.DE." modes/o_fhd420_l42.txt ",mcfps=60000/1001" es_modes/fhd420_l42.bin
echo queue done > m14/QUEUE_DONE
