#!/bin/bash
# Stage a pinned upstream QEMU plus the sony-fx2 overlay and build
# qemu-system-aarch64. Mirrors ../qemu-a6400/setup-qemu.sh but targets
# aarch64-softmmu (the FX2 main SoC is AArch64) and the CXD90057 machine.
set -euo pipefail
# Build deps (macOS/Homebrew): qemu (pulls glib+pixman), ninja, pkgconf.
#   brew install qemu ninja pkgconf
E="$(cd "$(dirname "$0")" && pwd)"
VERSION=11.1.3
TAG=v11.1.3
REPO=https://gitlab.com/qemu-project/qemu.git
Q="${FX2_QEMU_DIR:-$HOME/sony-fx2-qemu-$VERSION}"

[ -d "$Q" ] || git clone --branch "$TAG" --depth 1 "$REPO" "$Q"

# Upstream QEMU patches, applied in name order. Applied names are recorded in $STAMP so a re-run skips
# them: two patches are later edited by others (pl330-mfifo-per-channel, sd-ssr-speed), so neither the
# forward nor the reverse check passes for them on a fully patched tree.
STAMP="$Q/.sony-fx2-patches"
for P in "$E"/patches/*.patch; do
    N="$(basename "$P")"
    if grep -qxF "$N" "$STAMP" 2>/dev/null; then echo "already applied: $N"
    elif git -C "$Q" apply --check "$P" 2>/dev/null; then git -C "$Q" apply "$P" && echo "$N" >> "$STAMP"
    elif git -C "$Q" apply --reverse --check "$P" 2>/dev/null; then echo "already applied: $N"; echo "$N" >> "$STAMP"
    else echo "patch conflicts: $P (a tree patched before $STAMP existed: list the applied patch names in it)" >&2; exit 1; fi
done

cp "$E/qemu-overlay/hw/arm/sony_fx2.c" "$Q/hw/arm/sony_fx2.c"

if ! grep -q "config SONY_FX2" "$Q/hw/arm/Kconfig"; then
cat >> "$Q/hw/arm/Kconfig" <<'K'

config SONY_FX2
    bool
    default y
    depends on TCG && AARCH64
    select ARM_GIC
    select PL011
    select UNIMP
    select SDHCI
    select SD
    select PL330
K
fi
# sed to a temp file, not sed -i: the in-place flag differs between BSD (macOS) and GNU sed.
grep -q "sony_fx2.c" "$Q/hw/arm/meson.build" || {
  sed "/CONFIG_SABRELITE/a\\
arm_common_ss.add(when: 'CONFIG_SONY_FX2', if_true: files('sony_fx2.c'))
" "$Q/hw/arm/meson.build" > "$Q/hw/arm/meson.build.fx2tmp" && mv "$Q/hw/arm/meson.build.fx2tmp" "$Q/hw/arm/meson.build"; }

mkdir -p "$Q/build"
[ -f "$Q/build/build.ninja" ] || \
  (cd "$Q/build" && ../configure --target-list=aarch64-softmmu \
      --disable-werror --disable-docs --disable-gtk --disable-sdl --disable-vnc \
      --disable-cocoa -Dpvg=disabled)
      # -Dpvg=disabled: apple-gfx.m fails to build against the macOS 27 SDK
      # (PGTask_t obsoleted); not needed for a headless boot.
(cd "$Q/build" && ninja qemu-system-aarch64)
echo "QEMU ready: $Q/build/qemu-system-aarch64"
