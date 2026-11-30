#!/bin/sh
# Copy the sony-a6700 machine into a QEMU 10.0.0 source tree and register it (idempotent).
# usage: install_machine.sh /path/to/qemu-10.0.0
set -e
SRC="$1"; HERE="$(cd "$(dirname "$0")" && pwd)"
[ -f "$SRC/hw/arm/virt.c" ] || { echo "not a QEMU tree: $SRC" >&2; exit 2; }
cp "$HERE/hw/arm/sony-a6700.c" "$SRC/hw/arm/sony-a6700.c"
cp "$HERE/hw/arm/sony-a6700-cp.c" "$SRC/hw/arm/sony-a6700-cp.c"
# CXD90045 DWC3 device model (E9283 M0). Derived from the a6400 overlay; built only into
# the a6700 machine and created only with dwc3-gadget=on.
cp "$HERE/hw/usb/cxd90045_dwc3.c" "$SRC/hw/usb/cxd90045_dwc3.c"
python3 - "$SRC/hw/arm/Kconfig" <<'PY'
import re, sys
path = sys.argv[1]
text = open(path).read()
text = re.sub(r"\nconfig SONY_A6700\n(?:    .*\n)+", "\n", text)
text = text.rstrip("\n") + """

config SONY_A6700
    bool
    default y
    depends on TCG && AARCH64
    select ARM_GIC
    select PL011
    select PL330
    select SDHCI
    select SD
"""
open(path, "w").write(text)
PY
python3 - "$SRC/hw/arm/meson.build" <<'PY'
import sys
path = sys.argv[1]
text = open(path).read()
new = ["arm_ss.add(when: ['CONFIG_SONY_A6700', 'TARGET_AARCH64'], if_true: files('sony-a6700.c'))",
       "arm_ss.add(when: ['CONFIG_SONY_A6700', 'TARGET_AARCH64'], if_true: files('sony-a6700-cp.c'))",
       "arm_ss.add(when: ['CONFIG_SONY_A6700', 'TARGET_AARCH64'], if_true: files('../usb/cxd90045_dwc3.c'))"]
for line in new:
  if line not in text:
    lines = text.splitlines()
    anchor = "arm_ss.add(when: 'CONFIG_ARM_VIRT'"
    for i, existing in enumerate(lines):
        if anchor in existing:
            lines.insert(i + 1, line)
            break
    else:
        raise SystemExit("meson anchor not found")
    text = "\n".join(lines) + "\n"
open(path, "w").write(text)
PY
# Settable EXT_CSD revision in QEMU's eMMC model (see patch_sd_emmc.py).
python3 "$HERE/patch_sd_emmc.py" "$SRC"
python3 "$HERE/patch_pl330_log.py" "$SRC"
python3 "$HERE/patch_sdhci_adma_log.py" "$SRC"
# Opt-in producer-readiness gate for the crypt window (see patch_sdhci_crypt_wait.py).
python3 "$HERE/patch_sdhci_crypt_wait.py" "$SRC"
echo installed
