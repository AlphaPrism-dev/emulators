#!/bin/bash
# r2c/queue5.sh: Runs C stage 5, more offered-but-not-recorded rows, one emulator at a time.
cd ~/fx2-work; w() { until [ -f r2c/Q4_DONE ]; do sleep 10; done; while pgrep -q qemu-system; do sleep 5; done; }
R=./r2c/runc.sh; F="MLLUUUUURRE."; del() { rm -f $1/card/*.qcow2; }
w; echo "$(date +%T) c_nsihd60"; SETTLE=3 W2=30 W3=120 MAX=600 $R c_nsihd60 n1 "${F}DDD.E.DE.E.UUUE." r2c/o_si_hd_l42.txt ",mcfps=60000/1001" r2c/si_hd_l42.bin
w; echo "$(date +%T) c_nhs150"; SETTLE=3 W2=40 W3=120 MAX=600 $R c_nhs150 n1 "${F}U.E.E.DE.DE.DE." modes/o_hs420.txt ",mcfps=60000/1001" eshevc/h420.bin hevc
w; echo "$(date +%T) c_pfh25m"; WAITPCIE=1 W2=60 W3=150 MAX=700 $R c_pfh25m f2 "${F}DE.DE.E.UE.DE.UE." modes/o_fhd422_l41.txt ",mcfps=25" es_modes/fhd422_l41.bin
w; echo "$(date +%T) c_pfh100b"; WAITPCIE=1 W2=60 W3=150 MAX=700 $R c_pfh100b f2 "${F}DE.DE.E.E.DE.DE." modes/o_fhd420_l51.txt ",mcfps=100" esfhd/mcsim_fhd.bin
w; echo "$(date +%T) c_n4k30b"; SETTLE=3 W2=60 W3=150 MAX=700 $R c_n4k30b n1 "${F}E.DE.DE.DE." modes/o_h420_l51.txt ",mcfps=30000/1001" mcsim_es.bin
w; echo "$(date +%T) c_pfh50c"; WAITPCIE=1 W2=60 W3=150 MAX=700 $R c_pfh50c f2 "${F}DE.DE.E.UUE.DE.DDE." modes/o_fhd420_l42.txt ",mcfps=50" es_modes/fhd420_l42.bin
w; echo "$(date +%T) c_nfh60m"; SETTLE=3 W2=60 W3=150 MAX=700 $R c_nfh60m n1 "${F}DE.DE.E.UUUE." es_match/opts_fhd422_l42.txt ",mcfps=60000/1001" es_match/fhd422_l42.bin
echo "$(date +%T) done"; echo done > r2c/Q5_DONE
