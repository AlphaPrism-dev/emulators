#!/bin/sh
# Build inputs/emmc.img from the decoded 6.02 update (inputs/fw602/parts) plus empty FAT
# partitions for the ones the update does not carry. SETTING_DIR (optional) is copied into
# nflasha2 (/setting), e.g. a read-only copy of the camera's /setting.
set -e
HERE="$(cd "$(dirname "$0")/.." && pwd)"; P="$HERE/inputs/fw602/parts"; W="$HERE/inputs/emmc-parts"
rm -rf "$W"; mkdir -p "$W"
for n in 3 5 7 8 15; do ln -s "$P/nflasha$n" "$W/nflasha$n.bin"; done
# nflasha1 (boot/updater vfat): the update carries only boot/ and p1chksum. libupdaterufp.so
# udtr_ufp_init mounts it and reads the per-camera updater state words dat2/dat3 (4 bytes each);
# without them it unregisters queue 0x4b024e and AppFw's model::get_current_version() asserts.
# NFLASHA1_DAT is a directory holding dat2/dat3; it defaults to inputs/camera/nflasha1 (read from
# the camera's /dev/nflasha1: 81000301 / 00000000), else the a6700 values (AlphaPrism E0306).
cp "$P/nflasha1" "$W/nflasha1.bin"
D="${NFLASHA1_DAT:-}"
[ -z "$D" ] && [ -f "$HERE/inputs/camera/nflasha1/dat2" ] && D="$HERE/inputs/camera/nflasha1"
if [ -z "$D" ]; then
  D="$W/.dat"; mkdir -p "$D"
  printf '\201\000\003\001' > "$D/dat2"; printf '\000\000\000\000' > "$D/dat3"
fi
mcopy -o -i "$W/nflasha1.bin" "$D/dat2" "$D/dat3" ::/
# vfat partitions absent from the update: n:size (bytes) from mount.conf
MKFS_FAT="$(command -v mkfs.fat || command -v /opt/homebrew/sbin/mkfs.fat || command -v /usr/local/sbin/mkfs.fat || true)"
[ -n "$MKFS_FAT" ] || { echo "mkfs.fat not found (install dosfstools: brew install dosfstools / apt install dosfstools)" >&2; exit 2; }
for spec in 2:20971520:SETTING 6:26214400:JIRITSU 10:12582912:TMP 11:524288000:LOG 12:41943040:CERT 13:4194304:UPDWORK 18:20971520:LENS; do
  n=${spec%%:*}; rest=${spec#*:}; size=${rest%%:*}; label=${rest#*:}
  rm -f "$W/nflasha$n.bin"
  "$MKFS_FAT" -C -s 32 -n "$label" "$W/nflasha$n.bin" "$((size / 1024))" >/dev/null
done
# The updater writes the 6.02 update's 0800_appli tree onto the vfat partitions: tmp/ onto
# nflasha10 (mounted on /tmp, /etc and /var: passwd, pam.d, nsswitch.conf, ssh/sshd_config,
# images/ region fonts...) and lens/ onto nflasha18.  Without them AppFw aborts in libObj
# TextRM_loadFont (the Chinese UI font /tmp/images/MYingHeiC-GB18030-SJ_wIcon.ltt) and
# InfraSshManager cannot start sshd (no /etc/passwd).  tools/mk_appli.py extracts the tree.
A="${APPLI_DIR:-$HERE/inputs/fw602/appli}"
[ -d "$A/tmp" ] || python3 -I "$HERE/tools/mk_appli.py"
mcopy -s -o -i "$W/nflasha10.bin" "$A/tmp"/* ::/
mcopy -s -o -i "$W/nflasha18.bin" "$A/lens"/* ::/
# TMP_IMAGES_DIR (optional): the camera's own /tmp/images, copied over the update's fonts.
if [ -n "$TMP_IMAGES_DIR" ]; then
  mmd -D s -i "$W/nflasha10.bin" ::/images 2>/dev/null || true
  mcopy -o -i "$W/nflasha10.bin" "$TMP_IMAGES_DIR"/* ::/images/
fi
if [ -n "$SETTING_DIR" ]; then
  command -v mcopy >/dev/null || { echo "SETTING_DIR needs mtools (brew install mtools)" >&2; exit 2; }
  mcopy -s -i "$W/nflasha2.bin" "$SETTING_DIR"/* ::/
  # Optional diagnostic override: ULOGIO_FLTA=1 suppresses ulogio_filter_get_abort
  # globally. Default is 0 (preserve real camera ulogio.bin) now that BCM4339 SDIO
  # is modeled at 0xF10D8000 (SPI 178).
  if [ -f "$SETTING_DIR/ulogio.bin" ] && [ "${ULOGIO_FLTA:-0}" != 0 ]; then
    python3 -I - "$SETTING_DIR/ulogio.bin" "$W/.ulogio.bin" "${ULOGIO_FLTA}" <<'PY'
import struct, sys
d = bytearray(open(sys.argv[1], "rb").read()); o = 0
while o + 8 <= len(d):
    ln, tag = struct.unpack_from("<I4s", d, o)
    if tag == b"FLTA":
        struct.pack_into("<I", d, o + 8, int(sys.argv[3])); break
    if ln == 0: sys.exit("ulogio.bin: no FLTA record")
    o += ln
else:
    sys.exit("ulogio.bin: no FLTA record")
open(sys.argv[2], "wb").write(d)
PY
    mcopy -o -i "$W/nflasha2.bin" "$W/.ulogio.bin" ::/ulogio.bin
    echo "mk_emmc: /setting/ulogio.bin FLTA=${ULOGIO_FLTA} (override)"
  fi
fi
A6700_DIR="${A6700_DIR:-$HERE/../qemu-a6700}"
python3 "$A6700_DIR/build_emmc_image.py" "$P/partinf.conf" "$W" "$HERE/inputs/emmc.img" 4096
