#!/bin/sh
# A7R2 stage-1 loader: rebuild the MUMIN hand-off, load the settings backup,
# set the cold boot mode, stage av-cam + the load table, then enter stage 2.
export PATH=/bin
mount -t proc proc /proc
mount -t sysfs sys /sys
echo "a7r2-loader: loading NAND stack"
insmod /kmod/devno.ko
insmod /kmod/dmac.ko pri_mode_ch_0_3=1 pri_mode_ch_4_7=1
insmod /kmod/ldec.ko
insmod /kmod/lld.ko
insmod /kmod/nand.ko boot_mode=1
mknod /dev/nflasha1 b 252 1
mknod /dev/nflasha2 b 252 2
mknod /dev/dnflasha3 b 252 131
mkdir -p /mnt/setting /mnt/system
fail() { echo "a7r2-loader: FAILED: $1"; cat /proc/partitions; exec /bin/sh; }
NBASE=$(sed -n 's/^nand .* Live \(0x[0-9a-f]*\).*/\1/p' /proc/modules)
GOFF=$(cat /kmod/nand.g_dev)
echo "a7r2-loader: nand base $NBASE + g_dev $GOFF"
[ -n "$NBASE" ] && [ -n "$GOFF" ] || fail "nand g_dev"
a5kcopy -mumin $NBASE $GOFF || fail mumin
mount -t vfat -o ro /dev/nflasha2 /mnt/setting || fail setting
a5kcopy -backup /mnt/setting/Backup.bin || fail backup
a5kcopy -bkset 0x0051000f 01 || fail "boot mode"
echo "a7r2-loader: settings loaded, cold boot mode set"
mount -t vfat -o ro /dev/dnflasha3 /mnt/system || fail "system mount"
a5kcopy -f2p /mnt/system/av-cam.bin 0x83541000 || fail av-cam
a5kcopy -loadtable /mnt/system || fail "load table"
echo "a7r2-loader: av-cam + load table staged"
a5kcopy -stage2 /mnt/system/vmlinux.bin /mnt/system/initrd.img || fail stage2
echo "a7r2-loader: entering stage 2"
reboot -f
