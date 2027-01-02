#!/bin/sh
# A7R2 factory-style NAND programming: format a blank NAND with Sony's MUMIN
# FTL (nand.ko boot_mode=1) and write the logical /dev/nflasha image that the
# board exposes at PA 0x40000000 (provision= property, A5KP header + image).
export PATH=/bin
mount -t proc proc /proc
mount -t sysfs sys /sys
echo "a7r2-provision: loading NAND stack"
insmod /kmod/devno.ko
insmod /kmod/dmac.ko pri_mode_ch_0_3=1 pri_mode_ch_4_7=1
insmod /kmod/ldec.ko
insmod /kmod/lld.ko
insmod /kmod/nand.ko boot_mode=1
echo "a7r2-provision: partitions:"
cat /proc/partitions
mknod /dev/nflasha b 252 0
echo "a7r2-provision: copying provision image"
a5kcopy 0x40000000 auto /dev/nflasha || { echo "a7r2-provision: FAIL copy"; exec /bin/sh; }
sync
echo "a7r2-provision: OK"
exec /bin/sh
