#!/usr/bin/env bash
# Build one a6700 TCG plugin (tools/<name>.c) against a QEMU source tree, without rebuilding QEMU.
# usage: build_plugin.sh QEMU_TREE NAME OUT_DIR
# QEMU_TREE is the tree build_qemu.sh built (it holds include/plugins/qemu-plugin.h).
set -euo pipefail
[ $# -eq 3 ] || { echo "usage: build_plugin.sh QEMU_TREE NAME OUT_DIR" >&2; exit 2; }
SRC=$1; NAME=$2; OUT=$3
HERE="$(cd "$(dirname "$0")" && pwd)"
CSRC="$HERE/tools/$NAME.c"
[ -f "$CSRC" ] || { echo "build_plugin.sh: no plugin source $CSRC" >&2; exit 2; }
[ -f "$SRC/include/plugins/qemu-plugin.h" ] || {
  echo "build_plugin.sh: $SRC is not a QEMU tree (no include/plugins/qemu-plugin.h); build one with build_qemu.sh" >&2; exit 2; }
if [ "$(uname -s)" = Darwin ]; then PEXT=dylib; PLDFLAGS="-undefined dynamic_lookup"; else PEXT=so; PLDFLAGS=""; fi
mkdir -p "$OUT"
# shellcheck disable=SC2046,SC2086
cc -O2 -Wall -Wextra -Wno-unused-parameter -fPIC -shared $PLDFLAGS $(pkg-config --cflags glib-2.0) \
  -I"$SRC/include/plugins" -I"$SRC/include/qemu" "$CSRC" -o "$OUT/.lib$NAME.$PEXT.tmp"
mv -f "$OUT/.lib$NAME.$PEXT.tmp" "$OUT/lib$NAME.$PEXT"
echo "PLUGIN=$OUT/lib$NAME.$PEXT"
