# Emulators

Machines that boot captured Sony firmware on a PC. Firmware images and captures stay
local and are never committed.

| Folder | What it is |
| :--- | :--- |
| [`qemu-a6400/`](qemu-a6400/README.md) | QEMU `sony-a6400` machine family (`CXD90045`, 8 bodies): boot, browser rear panel, mod hot-reload ([status](qemu-a6400/STATUS.md)) |
| [`qemu-a6700/`](qemu-a6700/README.md) | First QEMU machine for the BIONZ XR `ILCE-6700` (research) |
| [`qemu-a7c/`](qemu-a7c/README.md) | `ILCE-7C` QEMU machine (`sony-a7c`), `hostwin` shared-RAM mod loader, and `FocusBracket.mod` verification |
| [`qemu-a7m4/`](qemu-a7m4/README.md) | QEMU `sony-a7m4` and `sony-a7m4-cp` machines for the BIONZ XR `ILCE-7M4` (`CXD90057`, AArch64). Boots stock firmware 6.02 to shooting and menu OSD with controls, touch, dual UHS-I SD, and CFexpress Type A. |
| [`qemu-a7rm3a/`](qemu-a7rm3a/README.md) | Standalone `ILCE-7RM3A` QEMU machine (`sony-a7rm3a`, derived from `sony-a7c` CXD900X0), browser panel, and local dump inputs |
| [`qemu-fx2/`](qemu-fx2/README.md) | QEMU `sony-fx2` machine for the BIONZ XR `ILME-FX2` (`CXD90057`, AArch64): boots the unmodified firmware 1.01 and records MP4 clips with a gray stand-in picture; needs your own FX2 ([status](qemu-fx2/STATUS.md)) |
| [`a6000/`](a6000/README.md) | `ILCE-6000` emulator run/provisioning scripts and web UI |

The fast Unicorn engine (kernel `L2` and user-space `L3` slices) is a Python package in
`src/a6400/execution/`, not here.
