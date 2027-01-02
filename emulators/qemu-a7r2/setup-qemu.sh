#!/bin/sh
# Start with a new checkout. Never reset or overwrite an existing experiment.
set -eu
root=$(CDPATH='' cd -- "$(dirname "$0")" && pwd)
q="$root/qemu"
base=f8b2f64e2336a28bf0d50b6ef8a7d8c013e9bcf3
if [ ! -e "$q" ]; then
    git clone --depth 1 --branch v10.1.0 https://gitlab.com/qemu-project/qemu.git "$q"
fi
if [ ! -d "$q/.git" ] || [ "$(git -C "$q" rev-parse HEAD)" != "$base" ] ||
   [ -n "$(git -C "$q" status --porcelain --untracked-files=normal)" ]; then
    echo "Expected a clean QEMU v10.1.0 checkout in $q. Save your changes first." >&2
    exit 1
fi
for board in a5000 a7r2; do
    patch="$root/patches/qemu-v10.1.0-sony-$board.patch"
    git -C "$q" apply --check "$patch"
    git -C "$q" apply "$patch"
done
(cd "$root/qemu-overlay" && tar -cf - hw include) | (cd "$q" && tar -xf -)
mkdir -p "$q/build"
echo 'Source tree ready. See docs/BUILD.md for configuration and tests.'
