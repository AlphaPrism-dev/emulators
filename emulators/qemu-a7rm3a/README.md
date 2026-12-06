# Sony ILCE-7RM3A on QEMU (`sony-a7rm3a` machine)

This directory provides a standalone QEMU machine (`sony-a7rm3a`, derived from
the `sony-a7c` / `sony-a6400` CXD900X0 machine), build/run scripts, dump
extractor, and web control panel for the Sony ILCE-7RM3A (α7R IIIA). It keeps
generated firmware inputs, eMMC image, and writable overlays in ignored local
directories (`fw/`, `img/`, `out/`, `qemu/`), separate from `qemu-a7c`.

## Build, prepare, and run

In WSL2 (Ubuntu 22.04+), build the standalone `sony-a7rm3a` QEMU binary (or sync
changes into `~/a7rm3a-emulator` when running from a Windows path with spaces):

```sh
bash tools/rebuild_wsl.sh
```

Or directly inside a space-free Linux/WSL directory:

```sh
./setup-qemu.sh
```

Run the extractor against an authorized directory containing `nflashaN.bin`,
`nflashaB0.bin`, and `nflashaB1.bin`:

```sh
DUMP_DIR=/path/to/authorized/dump
python3 tools/a7rm3a_extract.py "$DUMP_DIR"
./run.sh
```

To launch the browser control panel (`ILCE-7RM3A Panel`, default port `8643`):

```sh
python3 tools/a7rm3a_panel.py
# then open http://localhost:8643
```

The extractor reads the dump without modifying it and writes private files to
`fw/` (`VMLINUX.BIN`, `INITRD.IMG`, `proc_cmdline`, `submicro_frames.bin`) and
`img/a7rm3a_emmc.img`. `run.sh` creates a copy-on-write overlay at
`out/emmc.qcow2` (configurable via `A7RM3A_OUT`). Set `A7RM3A_FRESH=1` to
recreate the overlay. Display, serial, and machine options are controlled via
`A7RM3A_*` environment variables (see `run.sh`).

## Verified boundary

See the [evidence note](../../docs/evidence/notes/ilce-7rm3a-qemu.md) for the
recorded baseline input identity, commands, observations, and limits.

On the local 2021 ILCE-7RM3A capture, the `sony-a7c` CXD900X0 baseline booted
the stock kernel and initrd, initialized the eMMC, enumerated the captured
partitions, mounted the raw filesystem fallbacks, and started AV-CAM. Supplying
the CRC-valid power-micro frame pair extracted from `nflasha5.bin` passed the
`liro-kliro_66` failure seen without those frames. The longer run logged camera
frame activity and `AIF-LV` live-view DMA transfers and was stopped by the host
timeout while QEMU was still running. The camera UI has not been visually
verified, and this is not yet a full A7R IIIA peripheral model.

The dump did not include Sony's original SDM partition table. `a7rm3a_extract.py`
reconstructs table entries from captured partition sizes with 64 KiB
alignment. The observed starts for partitions 7 and 15 match the related Sony
layout; the other reconstructed entries remain assumptions. Initial attempts
to mount compressed `/dev/dnflasha*` devices report errors before the firmware
uses raw `/dev/nflasha*` fallbacks. This evidence establishes Linux and camera
core startup, not a complete camera boot.

Firmware, backup files, warm-boot snapshots, frame bytes, full logs, and disk
images are intentionally excluded from this repository. Use only dumps you
are authorized to analyze.
