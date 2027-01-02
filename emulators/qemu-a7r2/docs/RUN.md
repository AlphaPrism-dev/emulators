# Boot and photograph a test scene

[Build QEMU and the guest helper](BUILD.md) · [Status](../STATUS.md) · [Device notes](reference/RE_FRONTEND.md)

## Boot from the Sony update

The only camera input you need is **Sony's ILCE-7RM2 4.01 Windows update**. No camera, NAND dump, settings backup, existing SD image or Windows installation is required. Build [QEMU and the ARM guest helper](BUILD.md) first. Run all commands from the project directory on the host.

Place your copy of `Update_ILCE7RM2V401.exe` in `firmware/`. The tested Windows package is 274,158,784 bytes. The wrapper accepts this SHA-256 only.

```text
257690fc2a8e3cc81cc0bfb257de89de3c4cd30c846526fba20c8ebfe2210cb8
```

### Install the unpacking dependency

```sh
umask 077
python3 -m venv .venv
. .venv/bin/activate
python -m pip install pycryptodomex PyYAML Pillow
git clone https://github.com/ma1co/fwtool.py.git tools/fwtool.py
git -C tools/fwtool.py checkout --detach cdba742b73eed5981480c326aeb30033aabf0223
```

### Unpack and prepare

```sh
python tools/unpack_a7r2.py
python tools/prepare_a7r2.py --synthetic
```

The first command checks the full package, copies its embedded DAT file to a private temporary directory and calls [fwtool.py](https://github.com/ma1co/fwtool.py) on that file. It never executes the installer. Passing this EXE directly to the pinned fwtool version gives `Unknown exe file`. If you already have a complete `artifacts/fw/firmware.tar_unpacked/` tree from this package, skip the first command. Move any incomplete `artifacts/fw/` aside before unpacking.

The second command uses the default `CX79500_UC2` factory template, validates the microcontroller frames, builds the loader, provisions virtual NAND through the guest flash driver and creates a sparse 4 GiB FAT32 card. All four runtime files live in `artifacts/state/synthetic/CX79500_UC2/`. Preparation preserves existing files. For a fresh start, stop QEMU and move that profile directory aside. The emulator can write both images. Use one instance per profile and never attach a physical drive.

### Start with a disposable card

```sh
export A7R2_SYNTHETIC=CX79500_UC2
./tools/run_a7r2.sh -icount shift=1,sleep=off \
  -M still-capture=on,sd-uhs-u3=on \
  -global cxd90014-aif.lv-source=ramp
```

Keep the export in each new shell. The launcher attaches the profile card automatically. Adding another SD drive will conflict. It explicitly enables `research-hle=on,submicro=on`. Boot can take several minutes. At the image database prompt, press **Enter** to create it and confirm when finished. A moving gray ramp appears behind the controls. Stills use color bars.

For a custom scene, close QEMU and run this in the same shell. The helper converts a local image to grayscale for live view and color for stills.

```sh
python tools/a7r2_scene.py docs/images/a7r2-raw-lake.png -M sd-uhs-u3=on
```

## Photograph and replay

| Key | Action |
| --- | --- |
| M | Open or leave the menu |
| Arrows and Enter | Navigate and confirm |
| S | Hold for half-press |
| Space while holding S | Press fully, then release Space and S |
| P | Enter playback after writing finishes |
| Left and Right | Browse stored photos in playback |

The default profile starts in Fine JPEG. For a pair, open the first camera menu page and choose **Image Size → L: 42M**, **Aspect Ratio → 3:2**, **Quality → RAW & JPEG** and **RAW File Type → Compressed**. With no lens, check the camera setting for releasing the shutter without a lens. Quit cleanly after writes finish. Start a new QEMU process with the same card, `still-capture=on` and no original input photo. Press P and verify the image survives the restart.

## Check the files

After QEMU exits, copy one matching `.ARW` and `.JPG` pair out of the card into a private folder. Install ExifTool on the host and use the same Python environment.

```sh
python -m pip install numpy rawpy
python tools/verify_a7r2_still.py artifacts/DSC00001.ARW --png artifacts/preview.png
```

Replace the sample number with the actual filename. `--jpeg` selects a different path. `--sha256` compares the compressed strip to a separately captured front-end buffer digest. The checker decodes the pixels with LibRaw, validates dimensions and compares downsampled RGB images. It refuses to overwrite an existing preview. See [the reference results](../STATUS.md).

## Try the 4K recorder and player

Use a disposable profile with PAL selected and a blank test card. Create the database and select **XAVC S 4K → 25p 100M** in Sony's menus. Shut down before restarting with the peer. The default still-photo command alone does not run the external codec.

1. Follow [Record a short 4K clip](MOVIES.md#record-a-short-4k-clip) in two terminals. Use the short-take settings for the two-clip test.
2. Press **R** to start and **R** again to stop. Wait for REC to clear and card activity to finish. [Verify both files](MOVIES.md#two-clips-on-one-card) only after QEMU exits.
3. For [streaming playback](MOVIES.md#streaming-pal-playback), restart with a copy of the recorded card, the paced peer and the QMP socket. Keep `--pcm` enabled. Press **P**, select a clip and press **Enter**. The 7.68 s test delivered all 192 pictures and 256 stereo blocks. [Check the close reply separately](MOVIES.md#playback-audio-and-shutdown).
4. For [fast forward and rewind](MOVIES.md#first-speed-fast-forward-and-rewind), enable `-global cxd90014-vph.field-bit=on` and test each direction on a fresh boot. Press **Right** once early in playback or **Left** once around 4 seconds. After the controller closes, **P** returns to live view.

For a separate host-only movie, see [Run a host take](MOVIES.md#run-a-host-take). Its files live outside the Sony gallery.

## Other profiles and existing dumps

To use the tested Simplified Chinese profile, run `python tools/prepare_a7r2.py --synthetic --region CX79501_CN2` and set `export A7R2_SYNTHETIC=CX79501_CN2` before launching. Older builds omitted required fonts from the work partition. With QEMU closed, back up and move the old `artifacts/state/synthetic/CX79501_CN2` directory before preparing a fresh one. Preparation preserves existing profiles, including their cards. Keep the old directory until you have recovered any photos.

The [movie experiments](MOVIES.md) use separate settings for the Sony recorder and the host recorder.

For a dump-backed boot, use a matching 4.01 **logical** `/dev/nflasha` image (506,462,208 bytes) at `artifacts/dump/NAND.BIN`. Keep the updater tree and supply a writable copy of a FAT32 card image. This path has separate state under `artifacts/state/` and `artifacts/loader.cpio`.

```sh
unset A7R2_SYNTHETIC
python tools/prepare_a7r2.py
./tools/run_a7r2.sh -icount shift=1,sleep=off \
  -global cxd90014-aif.lv-source=ramp -M still-capture=on \
  -drive if=sd,format=raw,file=artifacts/card.img
```

Keep all updater files, runtime images, settings, captures and logs private. A dump may contain serial numbers and Wi-Fi credentials.

## Options

| Option | Effect |
| --- | --- |
| `-global cxd90014-aif.lv-source=ramp` | Inject moving luma for live view |
| `-M still-capture=on,still-source=file:/path/to/scene.ppm` | Supply an 8-bit P6 or P5 still source, read once |
| `-M sd-uhs-u3=on` | Experiment with the SDR50 slot and U3 card capability fields |
| `-M audio-capture=on` | Advance a silent PCM input buffer for experiments |
| `-display none` | Run without a window |

`A7R2_QEMU` overrides the executable. With a synthetic profile selected, the launcher ignores `A7R2_NAND`, `A7R2_FRAMES` and `A7R2_LOADER`. Those overrides apply only to the dump-backed path. `A7R2_NAND` refers to a **provisioned virtual NAND**, never the original dump. For headless runs use a unique private QMP socket per machine and keep QMP off the network.
