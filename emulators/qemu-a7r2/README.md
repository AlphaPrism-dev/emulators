<div align="center">

# Sony α7R II Emulator

**Boot Sony’s original 4.01 camera interface in QEMU from the official Windows update alone. No camera or NAND dump required.**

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
- **Record a test clip.** The [optional host recorder](docs/MOVIES.md) plays back 1080p and 4K H.264 samples from a separate virtual card on the QEMU panel.

> [!IMPORTANT]
> This is an experimental machine. The JPEG and RAW paths share a simulated scene. Sony's movie monitor can show REC, but the firmware still stalls on stop. The host recorder uses FFmpeg and silent audio. Native XAVC S recording remains open.

## Quick start

| Goal | What you need | Guide |
| --- | --- | --- |
| Build and run the 42 tests | A development machine and QEMU sources | [Build without firmware](docs/BUILD.md) |
| Boot the camera | Your copy of the 4.01 Windows update | [Prepare a virtual camera](docs/RUN.md) |
| Test RAW, JPEG and playback | The included card builder | [Capture and verify](docs/RUN.md#start-with-a-disposable-card) |
| Review the hardware models | Source, test cases and evidence | [Model boundaries](STATUS.md) · [Front end](docs/reference/RE_FRONTEND.md) |

After installing the [host dependencies](docs/BUILD.md#host-tools), run these commands from the directory containing this README.

```sh
./setup-qemu.sh
(cd qemu/build && ../configure --target-list=arm-softmmu --disable-docs --disable-werror --enable-plugins)
ninja -C qemu/build qemu-system-arm
python3 -B -m unittest discover -s tests
```

### Boot without a camera

[Build the guest helper](docs/BUILD.md#build-the-guest-helper) and [install fwtool.py](docs/RUN.md#install-the-unpacking-dependency). Place your copy of `Update_ILCE7RM2V401.exe` in `firmware/`. With the virtual environment active, run the following commands once.

```sh
python tools/unpack_a7r2.py
python tools/prepare_a7r2.py --synthetic
```

The tools read the updater's factory settings and build a private virtual NAND and a blank 4 GiB FAT32 card. Start the camera with the default profile.

```sh
export A7R2_SYNTHETIC=CX79500_UC2
./tools/run_a7r2.sh -icount shift=1,sleep=off \
  -M still-capture=on,sd-uhs-u3=on \
  -global cxd90014-aif.lv-source=ramp
```

Press **Enter** to create the media database. Open **M → Quality → RAW & JPEG** on the first camera menu page. Return to live view, hold **S**, press **Space**, then release Space and S. Wait for the card write to finish and press **P**. [Try a local scene or check the files](docs/RUN.md#start-with-a-disposable-card).

| First boot with a blank card | Live view after setup |
| :---: | :---: |
| ![Sony database creation prompt](docs/images/a7r2-updater-first-boot.png) | ![Sony live view with simulated luminance ramp](docs/images/a7r2-updater-live.png) |

## Movie experiments

After preparing a profile, install Pillow and FFmpeg with libx264 and MP4 LPCM support. Try the following command with the same environment.

```sh
python tools/a7r2_movie.py --preset uhd25-100 --pan --sdma docs/images/a7r2-raw-lake.png
```

Press **R** to start and stop. Wait for the save to finish, then press **P** to play. **Shift+P** opens native photo playback. [See the measured rates, SD transfer tests and limitations](docs/MOVIES.md).

## Contributing

The [overlay](qemu-overlay) contains the board and devices. The [patches](patches) change existing QEMU files. Start with a small [qtest](tests/test_a7r2_frontend.py) and describe which behavior you observed, which you inferred and which requires an opt-in. Reproducible reports about playback, lens negotiation or movie stop behavior are especially useful.

**Keep camera data private.** Never upload firmware, NAND, backups, memory dumps, decompiled output, unredacted logs or original camera files. This repository contains source, documentation and selected metadata-free screenshots.

## Credits and license

Built on work by Oein, Kagander, voxivoid and the AlphaPrism community, with ILCE-7RM2 research from Gimmer268. See [credits and source history](NOTICE.md) and the [GPL v2 license](LICENSE). This independent project is unaffiliated with Sony.
