# Build the ILCE-7RM2 machine

[Overview](../README.md) · [Run firmware 4.01](RUN.md) · [Validation](../STATUS.md)

Start in the directory containing `setup-qemu.sh`. Use a path without commas or spaces. The build and the default tests need **no camera files**. Fetching QEMU and its build dependencies uses the network.

## Host tools

Use Git, a C/C++ toolchain, Python 3.10 or newer with venv support, Ninja, pkg-config, GLib, Pixman, libffi and zlib development files. Install SDL2 development files for a desktop window on Linux. The macOS build can use Cocoa. The tested host was Apple Silicon with Python 3.12.

Typical Debian or Ubuntu dependencies

```sh
sudo apt-get install build-essential git python3-venv ninja-build pkg-config \
  libglib2.0-dev libpixman-1-dev libffi-dev zlib1g-dev libsdl2-dev libfdt-dev
```

## Build and test

```sh
./setup-qemu.sh
(cd qemu/build && ../configure --target-list=arm-softmmu --disable-docs --disable-werror --enable-plugins)
ninja -C qemu/build qemu-system-arm
qemu/build/qemu-system-arm -M sony-a7r2,help
python3 -B -m unittest discover -s tests
```

Setup accepts a fresh checkout of QEMU `v10.1.0` at `f8b2f64e2336a28bf0d50b6ef8a7d8c013e9bcf3` or clones that tag into `qemu/`. It applies the A5000 base patch, then the A7R II patch, and copies `qemu-overlay/` into the tree. Use a dedicated checkout. The patches change shared QEMU code including ARM, SD and the host UI. The A5000 board builds as a dependency of this patch layout. Only `sony-a7r2` is tested here.

On Apple Silicon, the incremental QEMU 10.1.0 build discovered 117 tests. The public run passed 101 and skipped 16 that require local inputs. The extended run passed all 117 with the private fixtures and rebuilt helper. Use `-v` to see why a test skipped. The exact count depends on the installed tools and fixtures.

- Install Pillow, ffprobe and FFmpeg with libx264, lavfi and MP4 LPCM support for the host movie checks.
- Install NumPy and OpenCV for the optional [motion cost experiment](MOVIES.md#motion-costs-and-firmware-accounting). Rebuild the native callback helper after updating. Its shared state layout has changed.
- For the optional [Beaune tests](MOVIES.md#record-a-short-4k-clip), use Unicorn 2.1.4, the local `A7R2_BEAUNE` and `A7R2_SABIN` directories from 4.01 and the `A7R2_MBP_LOOP` helper. The extended run also supplied a [closed card and matching stream](MOVIES.md#moving-pattern-results) and a [playback snapshot directory](MOVIES.md#beaune-playback). Keep all of these private.
- One negative case deliberately gives the JPEG decoder a short buffer. An intermediate `FAILED` decoder log is expected. The suite must finish with `OK`. Sparse 4 GiB images exercise SD tuning and SDMA. No live USB device or network connection is needed for the tests.

For a different build, set `A7R2_QEMU` to the absolute path of its `qemu-system-arm`. The test suite checks that the board refuses to start without `research-hle=on`.

## Change the model

Edit files in `qemu-overlay/`. Copy changed sources to the matching paths in `qemu/` before rebuilding. For example,

```sh
cp qemu-overlay/hw/arm/sony_a7r2.c qemu/hw/arm/
ninja -C qemu/build qemu-system-arm
python3 -B tests/test_a7r2_frontend.py
```

The setup script refuses a dirty tree. To test a revised patch series, save any local edits and use a fresh checkout. Do not commit the generated tree.

## Build the guest helper

Both [boot methods](RUN.md) need this program. Install the GNU Arm bare-metal toolchain (`gcc-arm-none-eabi` on Debian). Build from source in the same project directory.

```sh
arm-none-eabi-gcc -march=armv7-a -marm -O2 -nostdlib -static \
  -ffreestanding -o provision/a5kcopy provision/a5kcopy.c
```

This freestanding ARM executable runs inside the emulated machine. It is ignored by Git.
