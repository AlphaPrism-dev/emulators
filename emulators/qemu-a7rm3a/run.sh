#!/usr/bin/env bash
# Boot ILCE-7RM3A inputs on the related sony-a7c CXD900X0 machine.
set -euo pipefail
HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
export A7C_FW_DIR="$HERE/fw"
export A7C_IMG_DIR="$HERE/img"
export A7C_OUT="${A7C_OUT:-/tmp/qemu-a7rm3a-out}"
export A7C_FULL="${A7C_FULL:-1}"
export A7C_SUBMICRO_FILE="${A7C_SUBMICRO_FILE:-$HERE/fw/submicro_frames.bin}"
exec "$HERE/../qemu-a7c/run.sh" "$@"
