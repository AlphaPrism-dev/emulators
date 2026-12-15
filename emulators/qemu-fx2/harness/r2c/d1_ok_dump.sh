#!/bin/bash
# r2c/d1_ok_dump.sh: boot with the DCI 24.00p Backup RAM (snap_cfa_ok.sh save d1x), press OK on dlg_set132_001,
# then keep the Backup RAM every 10 s for 60 s as bkok<n>.bin (the camera's state after the reboot request), quit.
cd ~/fx2-work
BACKUP_SRC=$HOME/fx2-work/r2c/bk_dci24_psoff.bin PA2=",lset=35f04/b9005281/x1=640" MAX=900 ./snap_cfa_ok.sh save d1x > r2c/d1x_save.log 2>&1 &
t=0; until grep -q "OK pressed" r2c/d1x_save.log || [ $t -gt 400 ]; do sleep 5; t=$((t+5)); done
cd snaps/d1x; for i in 1 2 3 4 5 6; do sleep 10; python3 ../../qmpc.py qmp.sock "pmemsave 0x404000000 0x200000 bkok$i.bin"; done
python3 ../../qmpc.py qmp.sock quit; wait; echo done
