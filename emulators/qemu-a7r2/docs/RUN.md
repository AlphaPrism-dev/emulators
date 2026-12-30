# Boot and photograph a test scene

[Build QEMU and the guest helper](BUILD.md) · [Status](../STATUS.md) · [Device notes](reference/RE_FRONTEND.md)

## Prepare private inputs

Use your own ILCE-7RM2 running 4.01. Place a **logical** `/dev/nflasha` image from that body at `artifacts/dump/NAND.BIN` (506,462,208 bytes). The update alone lacks the individual settings, load table and calibration in this boot path. A raw flash image with spare bytes is a different layout.

Keep the updater, NAND, camera settings, extracted files, logs, photos and all runtime state private. A dump can contain serial numbers and Wi-Fi settings. Never give the emulator a physical drive. Use trusted local files and disposable copies. The procedure runs guest software on your computer and requires no connected camera.

If the firmware is already unpacked in the layout below, skip the unpack command. To prepare it from your copy of the Sony update, place `Update_ILCE7RM2V401.exe` in `firmware/`. Use [ma1co/fwtool.py](https://github.com/ma1co/fwtool.py) as a separate local dependency. The preparation step imports its WBI reader.

```sh
umask 077
python3 -m venv .venv
. .venv/bin/activate
python -m pip install pycryptodomex PyYAML Pillow
git clone https://github.com/ma1co/fwtool.py.git tools/fwtool.py
git -C tools/fwtool.py checkout --detach cdba742b73eed5981480c326aeb30033aabf0223
mkdir -p artifacts/fw
python tools/fwtool.py/fwtool.py unpack -f firmware/Update_ILCE7RM2V401.exe -o artifacts/fw
python tools/prepare_a7r2.py
```

Under `artifacts/fw/firmware.tar_unpacked/` the tools expect `0800_appli/setting/kemco.txt` and the `0700_part_image/dev/` tree. They use `nflasha5`, the expanded kernel and initrd under `nflasha3_unpacked_unpacked/`, and the expanded `nflasha7` and `nflasha15` trees.

Preparation validates both microcontroller frames, clears the power-off bit in the local copy, builds the loader and provisions a new virtual NAND through the guest's flash driver. It leaves existing state in place. When changing inputs, move the old `artifacts/state/` and `artifacts/loader.cpio` aside first.

## Start with a disposable card

Use a writable copy of a 4 GiB FAT32 SDHC image at `artifacts/card.img`. Keep an untouched copy. Allow the camera to create its media database if prompted. The camera can modify both the card and the virtual NAND. Close one instance before using its files again.

```sh
./tools/run_a7r2.sh -icount shift=1,sleep=off \
  -global cxd90014-aif.lv-source=ramp \
  -M still-capture=on \
  -drive if=sd,format=raw,file=artifacts/card.img
```

This recipe uses a moving gray ramp for live view and color bars for stills. For the UI alone omit the card and `-M still-capture=on`. Boot can take several minutes. A black image behind the UI is expected when no live source is selected. The wrapper enables `research-hle=on,submicro=on` and announces this on stderr. See [model limits](../STATUS.md).

To use a photo or illustration, the scene helper scales it and creates temporary P5 and P6 images. The camera sees a grayscale viewfinder and a color still source. For a reproducible example, reuse the included lake preview.

```sh
python tools/a7r2_scene.py docs/images/a7r2-raw-lake.png \
  -drive if=sd,format=raw,file=artifacts/card.img
```

| Key | Action |
| --- | --- |
| M | Open or leave the menu |
| Arrows and Enter | Navigate and confirm |
| S | Hold for half-press |
| Space while holding S | Press fully, then release Space and S |
| P | Enter playback after writing finishes |
| Left and Right | Browse stored photos in playback |

For 42M verification, select 3:2, large, compressed RAW + JPEG. With no lens, check the camera setting for releasing the shutter without a lens. Quit cleanly after writes finish. Start a new QEMU process with the same card, `still-capture=on` and no original input photo. Press P and verify the image survives the restart.

## Check the files

After QEMU exits, copy one matching `.ARW` and `.JPG` pair out of the card into a private folder. Install ExifTool on the host and use the same Python environment.

```sh
python -m pip install numpy rawpy
python tools/verify_a7r2_still.py artifacts/DSC00001.ARW --png artifacts/preview.png
```

Replace the sample number with the actual filename. `--jpeg` selects a different path. `--sha256` compares the compressed strip to a separately captured front-end buffer digest. The checker decodes the pixels with LibRaw, validates dimensions and compares downsampled RGB images. It refuses to overwrite an existing preview. See [the reference results](../STATUS.md).

## Options

| Option | Effect |
| --- | --- |
| `-global cxd90014-aif.lv-source=ramp` | Inject moving luma for live view |
| `-M still-capture=on,still-source=file:/path/to/scene.ppm` | Supply an 8-bit P6 or P5 still source, read once |
| `-M sd-uhs-u3=on` | Experiment with the SDR50 slot and U3 card capability fields |
| `-M audio-capture=on` | Advance a silent PCM input buffer for experiments |
| `-display none` | Run without a window |

`A7R2_QEMU`, `A7R2_NAND`, `A7R2_FRAMES` and `A7R2_LOADER` override paths. `A7R2_NAND` refers to a **provisioned virtual NAND**, never the original dump. For headless runs use a unique private QMP socket per machine and keep QMP off the network.
