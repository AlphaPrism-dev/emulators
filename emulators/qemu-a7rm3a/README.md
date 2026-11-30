# Sony ILCE-7RM3A on QEMU

This profile boots firmware from an owner's individual `D:\Dump` partition
files on the repository's related `sony-a7c` CXD900X0 QEMU machine. It keeps
this camera's generated firmware inputs and eMMC image in this profile's
ignored directories, separate from the A7C inputs. QEMU's writable overlay
defaults to `/tmp/qemu-a7rm3a-out`.

## Prepare and run

Build the QEMU machine as described in [qemu-a7c](../qemu-a7c/README.md). In
WSL, run the extractor against an authorized directory containing `nflashaN.bin`,
`nflashaB0.bin`, and `nflashaB1.bin`:

```sh
DUMP_DIR=/path/to/authorized/dump
python3 tools/a7rm3a_extract.py "$DUMP_DIR"
./run.sh
```

The extractor reads the dump without modifying it. It creates private files in
`fw/` and `img/`; the first run creates a copy-on-write overlay under
`/tmp/qemu-a7rm3a-out`. Set `A7C_FRESH=1` to recreate that overlay. Set
`A7C_OUT` to use a different writable overlay directory. QEMU's display
selection and log capture are controlled by the `qemu-a7c` runner.

## Verified boundary

See the [evidence note](../../docs/evidence/notes/ilce-7rm3a-qemu.md) for the
input identity, commands, observations, and limits.

On the local 2021 ILCE-7RM3A capture, the related machine booted the stock
kernel and initrd, initialized the eMMC, enumerated the captured partitions,
mounted the raw filesystem fallbacks, and started AV-CAM. Supplying the
CRC-valid power-micro frame pair extracted from `nflasha5.bin` passed the
`liro-kliro_66` failure seen without those frames. The longer run logged camera
frame activity and `AIF-LV` live-view DMA transfers and was stopped by the host
timeout while QEMU was still running. The camera UI has not been visually
verified, and this is not a full A7R IIIA peripheral model.

The dump did not include Sony's original SDM partition table. This profile
reconstructs table entries from captured partition sizes with 64 KiB
alignment. The observed starts for partitions 7 and 15 match the related Sony
layout; the other reconstructed entries remain assumptions. Initial attempts
to mount compressed `/dev/dnflasha*` devices report errors before the firmware
uses raw `/dev/nflasha*` fallbacks. This evidence establishes Linux and camera
core startup, not a complete camera boot.

Firmware, backup files, warm-boot snapshots, frame bytes, full logs, and disk
images are intentionally excluded from this repository. Use only dumps you
are authorized to analyze.
