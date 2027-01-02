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

## What's Working

The `sony-a7r2` machine models the CXD90014 (BIONZ X) platform. Sony's 4.01 firmware runs the camera UI and writes photos to a virtual SD card. The emulator supplies the scene and models the hardware responses.

| Feature | Verified behavior and limits |
| --- | --- |
| **Boot and menus** | Boot from the official updater, navigate Sony's menus and change settings. The US and Simplified Chinese profiles both work. |
| **Live view** | View a moving grayscale ramp or a local image in grayscale beneath the camera UI. |
| **Shutter (SIO3)** | Half-press and full-press trigger the firmware's exposure and readout sequence with simulated sensor data. |
| **In-body image stabilization (IBIS, SIO4)** | The emulator replies to startup and mode commands. It does not run the IBIS controller firmware or simulate sensor movement. |
| **SD storage** | The firmware creates a media database on a 4 GiB FAT32 card. Optional UHS-I mode negotiates SDR50. The card advertises U3. Actual write speed is unverified. |
| **JPEG and compressed RAW** | Capture a 7952 × 5304 JPEG and an ARW with an 8000 × 5320 mosaic verified in LibRaw. Both encoders use the same simulated scene. |
| **Photo playback** | Restart QEMU with the same card and browse photos in Sony's gallery using the embedded previews. |
| **[4K recording](docs/MOVIES.md#record-a-short-4k-clip)** | Sony’s recorder wrote five consecutive UHD25 clips with the optional Beaune peer. Separate tests covered a 24 s silent take and two clips with stereo test tones. |
| **[4K playback](docs/MOVIES.md#replaying-a-dma-refill)** | The stock player displayed all 192 frames of a 7.68 s clip and drained 256 stereo blocks. First-speed fast forward and rewind both closed cleanly. FFmpeg reconstructs the pixels and QMP controls timing. |
| **[Optional host recorder](docs/MOVIES.md)** | FFmpeg records 1080p and 4K H.264 clips with silent audio on a separate virtual card. Clips play on the QEMU panel, outside Sony's gallery. |

[Test results and limits](STATUS.md) · [Compare movie support across camera models](docs/MOVIE_COMPARISON.md)

## Quick start

| Goal | What you need | Guide |
| --- | --- | --- |
| Build and run the suite | 117 tests discovered, 16 require local inputs in the tested setup | [Build without firmware](docs/BUILD.md) |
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

**Sony recorder and player.** Follow the [PAL setup](docs/RUN.md#try-the-4k-recorder-and-player) to test the guest's own MP4 writer, gallery and player. The emulator runs slower than real time. The 100M menu setting does not measure the test pattern's bitrate.

![The Sony player advances at speed one, rewinds at speed one and returns to live view after each test](docs/images/a7r2-trick-play.png)

Press **Right** or **Left** once during playback to test [fast forward or rewind](docs/MOVIES.md#first-speed-fast-forward-and-rewind). Both runs used the same clip on separate boots. The right column shows live view after exit. Higher speeds and stepping still need testing.

The [shared scene](docs/MOVIES.md#shared-scene-p-skip-and-stereo-audio) option feeds the monitor, recorder and both thumbnail sizes. Use a local WAV for stereo input or try an [image sequence](docs/MOVIES.md#motion-compensated-image-sequences) with host libx264. Playback can save PCM to WAV. The host speakers stay silent.

**Optional host recorder.** For a separate FFmpeg experiment, prepare a profile and install Pillow and FFmpeg with libx264 and MP4 LPCM support. This command uses its own card and player.

```sh
python tools/a7r2_movie.py --preset uhd25-100 --pan --sdma docs/images/a7r2-raw-lake.png
```

Press **R** to start and stop. Wait for the save to finish, then press **P** to play. **Shift+P** opens native photo playback. [See the measured rates, SD transfer tests and limitations](docs/MOVIES.md).

## Contributing

The [overlay](qemu-overlay) contains the board and devices. The [patches](patches) change existing QEMU files. Start with a small [qtest](tests/test_a7r2_frontend.py) and describe which behavior you observed, which you inferred and which requires an opt-in. Reproducible reports about playback, lens negotiation or movie stop behavior are especially useful.

**Keep camera data private.** Never upload firmware, NAND, backups, memory dumps, decompiled output, unredacted logs or original camera files. This repository contains source, documentation and selected metadata-free screenshots.

## Credits and license

Built on work by Oein, Kagander, voxivoid and the AlphaPrism community, with ILCE-7RM2 research from Gimmer268. See [credits and source history](NOTICE.md) and the [GPL v2 license](LICENSE). This independent project is unaffiliated with Sony.
