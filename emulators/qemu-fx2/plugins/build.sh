#!/bin/bash
# Build the opt-in TCG plugins against the QEMU checkout (FX2_QEMU_DIR, default as setup-qemu.sh).
# Output: plugins/build/lib<name>.dylib (macOS) or .so (Linux).
set -euo pipefail
E="$(cd "$(dirname "$0")" && pwd)"
Q="${FX2_QEMU_DIR:-$HOME/sony-fx2-qemu-11.1.3}"
mkdir -p "$E/build"
CFLAGS="$(pkg-config --cflags glib-2.0) -I$Q/include/plugins -O2 -Wall -std=gnu11 -fPIC"
LIBS="$(pkg-config --libs glib-2.0)"
if [ "$(uname)" = Darwin ]; then LD="-bundle -Wl,-undefined,dynamic_lookup"; EXT=dylib; else LD="-shared"; EXT=so; fi
for src in "$E"/*.c; do
  name="$(basename "$src" .c)"
  cc $CFLAGS -c "$src" -o "$E/build/$name.o"
  cc $LD "$E/build/$name.o" $LIBS -o "$E/build/lib$name.$EXT"
  echo "built $E/build/lib$name.$EXT"
done
