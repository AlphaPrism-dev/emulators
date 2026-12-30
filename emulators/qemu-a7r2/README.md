<div align="center">

# Sony α7R II Emulator

**Run the ILCE-7RM2 camera interface in QEMU, take a simulated 42 MP photo and play it back in the camera.**

[![QEMU 10.1.0](https://img.shields.io/badge/QEMU-10.1.0-263746?style=flat-square)](docs/BUILD.md)
[![Firmware 4.01](https://img.shields.io/badge/ILCE--7RM2-4.01-c65318?style=flat-square)](docs/RUN.md)
[![License GPL v2](https://img.shields.io/badge/license-GPL_v2-265d54?style=flat-square)](LICENSE)

[Build](docs/BUILD.md) · [Run](docs/RUN.md) · [Results](STATUS.md) · [Hardware notes](docs/reference/RE_FRONTEND.md)

<img src="docs/images/a7r2-playback-lake.png" width="640" alt="Sony camera playback showing the second 42 MP RAW and JPEG capture, a sailboat on a lake">

*Sony's playback screen after restarting QEMU. The lake is an illustrated test scene.*

</div>

## What you can try

The `sony-a7r2` machine models the CXD90014 (BIONZ X) platform. An emulated boot environment starts Sony's stock 4.01 kernel and camera software. The firmware draws the menus, handles the shutter, manages a FAT32 card and writes the photo files.

- **Navigate the camera.** Open the menu, change settings and return to a grayscale live view.
- **Shoot a local scene.** Supply an image or use color bars. Capture a 7952 × 5304 JPEG and a compressed ARW that LibRaw can decode.
- **Check playback.** Reopen the same virtual card in a fresh process and browse photos with the camera's own controls.

> [!IMPORTANT]
> This is an experimental machine. The image source and parts of the hardware are simulated. The JPEG and RAW paths share an input scene. The 4K monitor can show REC, but recording a playable movie remains unverified.

## Start here

| Goal | What you need | Guide |
| --- | --- | --- |
| Build and run the 24 device tests | A development machine and QEMU sources | [Build without firmware](docs/BUILD.md) |
| Boot the camera | Your own 4.01 update and matching logical NAND dump | [Prepare private inputs](docs/RUN.md) |
| Test RAW, JPEG and playback | A disposable FAT32 card image | [Capture and verify](docs/RUN.md#start-with-a-disposable-card) |
| Review the hardware models | Source, test cases and evidence | [Model boundaries](STATUS.md) · [Front end](docs/reference/RE_FRONTEND.md) |

After installing the [host dependencies](docs/BUILD.md#host-tools), run these commands from the directory containing this README.

```sh
./setup-qemu.sh
(cd qemu/build && ../configure --target-list=arm-softmmu --disable-docs --disable-werror --enable-plugins)
ninja -C qemu/build qemu-system-arm
python3 -B tests/test_a7r2_frontend.py
```

Once you have [prepared the camera files](docs/RUN.md), try the included scene with a writable copy of your test card.

```sh
python3 tools/a7r2_scene.py docs/images/a7r2-raw-lake.png \
  -drive if=sd,format=raw,file=artifacts/card.img
```

Hold **S**, press **Space**, then release Space and S. Wait for the card write to finish and press **P**. Use **←** and **→** to browse.

## Contributing

The [overlay](qemu-overlay) contains the board and devices. The [patches](patches) change existing QEMU files. Start with a small [qtest](tests/test_a7r2_frontend.py) and describe which behavior you observed, which you inferred and which requires an opt-in. Reproducible reports about playback, lens negotiation or movie stop behavior are especially useful.

**Keep camera data private.** Never upload firmware, NAND, backups, memory dumps, decompiled output, unredacted logs or original camera files. This repository contains source, documentation and selected metadata-free screenshots.

## Credits and license

Built on work by Oein, Kagander, voxivoid and the AlphaPrism community, with ILCE-7RM2 research from Gimmer268. See [credits and source history](NOTICE.md) and the [GPL v2 license](LICENSE). This independent project is unaffiliated with Sony.
