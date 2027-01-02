#!/bin/sh
# Build qemu-system-aarch64 with sibling ../qemu-a6700 and the A7 IV machines
# (sony-a7m4 AP + sony-a7m4-cp CP).
# usage: build.sh            (uses third_party/qemu-11.1.4, builds in its build/)
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
A6700_DIR="${A6700_DIR:-$HERE/../qemu-a6700}"
SRC="${QEMU_SRC:-$HERE/third_party/qemu-11.1.4}"
[ -f "$A6700_DIR/install_machine.sh" ] || { echo "qemu-a6700 missing at $A6700_DIR (set A6700_DIR)" >&2; exit 2; }
[ -f "$SRC/hw/arm/virt.c" ] || { echo "QEMU 11.1.4 source missing at $SRC (see README)" >&2; exit 2; }
sh "$A6700_DIR/install_machine.sh" "$SRC"
cp "$HERE/hw/arm/sony-a7m4.c" "$SRC/hw/arm/sony-a7m4.c"
cp "$HERE/hw/arm/sony-a7m4-cp.c" "$SRC/hw/arm/sony-a7m4-cp.c"
cp "$HERE/hw/misc/a7m4-bcm4339.c" "$SRC/hw/misc/a7m4-bcm4339.c"
cp "$HERE/hw/misc/a7m4-bcm4339.h" "$SRC/hw/misc/a7m4-bcm4339.h"
python3 - "$SRC/hw/arm/meson.build" "$SRC/hw/arm/Kconfig" <<'PY'
import sys

# sony-a7m4.c and sony-a7m4-cp.c are included at the end of sony-a6700*.c via
# patches/a6700-a7m4-hooks.patch; strip any legacy standalone meson entry.
mb = sys.argv[1]
t = open(mb).read()
legacy = "specific_ss.add(when: ['CONFIG_SONY_A6700', 'TARGET_AARCH64'], if_true: files('sony-a7m4.c'))\n"
if legacy in t:
    t = t.replace(legacy, "")
bcm = "specific_ss.add(when: ['CONFIG_SONY_A6700', 'TARGET_AARCH64'], if_true: files('../misc/a7m4-bcm4339.c'))\n"
anchor_mb = "specific_ss.add(when: ['CONFIG_SONY_A6700', 'TARGET_AARCH64'], if_true: files('sony-a6700.c'))\n"
if bcm not in t and anchor_mb in t:
    t = t.replace(anchor_mb, anchor_mb + bcm, 1)
open(mb, "w").write(t)

# Enable DesignWare I2C and PL022 SPI for A7 IV i2c0/i2c1, spi0..spi4, and CP touch.
kc = sys.argv[2]
kt = open(kc).read()
anchor = "    select SD\n"
for sel in ("    select DESIGNWARE_I2C\n", "    select PL022\n"):
    if sel not in kt and anchor in kt:
        kt = kt.replace(anchor, anchor + sel, 1)
open(kc, "w").write(kt)
PY
STAMP_DIR="$SRC/.a7m4-patches"
mkdir -p "$STAMP_DIR"
for p in "$HERE"/patches/*.patch; do
  name="$(basename "$p")"
  case "$name" in
    a6700-*)
      # Files patched here are freshly overwritten by install_machine.sh every run.
      echo "Applying $name..."
      (cd "$SRC" && patch -p1 -N -f -s < "$p") || {
        echo "ERROR: failed to apply patch $p" >&2
        exit 1
      }
      ;;
    *)
      # Core QEMU patches persist across runs; track applied content hash so
      # stacked patches (e.g. sd-1 + sd-2) stay idempotent and failures abort.
      stamp="$STAMP_DIR/$name.sha256"
      want="$(shasum -a 256 "$p" | awk '{print $1}')"
      if [ -f "$stamp" ]; then
        have="$(cat "$stamp")"
        if [ "$have" = "$want" ]; then
          continue
        fi
        echo "ERROR: $name changed since it was applied to $SRC; re-extract QEMU tree" >&2
        exit 1
      fi
      echo "Applying $name..."
      (cd "$SRC" && patch -p1 -N -f -s < "$p") || {
        echo "ERROR: failed to apply patch $p" >&2
        exit 1
      }
      printf '%s\n' "$want" > "$stamp"
      ;;
  esac
done
mkdir -p "$SRC/build" && cd "$SRC/build"
[ -f build.ninja ] || ../configure --target-list=aarch64-softmmu --disable-docs --disable-user \
  --disable-tools --disable-guest-agent --disable-gtk --disable-sdl --disable-vnc --disable-opengl \
  --disable-curses --disable-werror --disable-pvg --enable-plugins
ninja -j"$(sysctl -n hw.ncpu 2>/dev/null || nproc)" qemu-system-aarch64
echo "QBIN=$SRC/build/qemu-system-aarch64"
