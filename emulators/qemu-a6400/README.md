# Sony a6400 QEMU Machine (`sony-a6400`)

Out-of-tree QEMU v11.1.3 overlay and patch for the Sony ILCE-6400 (`CXD90045` / `ARM-CXD900X0`), modeled after the clean `qemu-overlay/` + `patches/` pattern used by `Oein/a5000-emulator`. The previous 10.1.0 build and evidence remain preserved. See [verified tool versions, regression results and rollback](../../docs/TOOLCHAIN.md).

An explicit [adapted ZV-E10 menu experiment](../../docs/ZVE10_ADAPTED_MENU.md)
uses this board with a separate boot policy and checked private inputs.

## Prerequisites (WSL2 Ubuntu or macOS)

Install the QEMU build dependencies in WSL2 Ubuntu:

```bash
sudo apt update
sudo apt install -y build-essential git meson ninja-build pkg-config \
  libglib2.0-dev libpixman-1-dev libfdt-dev zlib1g-dev python3-venv \
  python3-tomli libsdl2-dev
```

Or on macOS (Apple Silicon / Intel via Homebrew):

```bash
brew install meson ninja pkg-config glib pixman sdl2 dtc
bash emulators/qemu-a6400/setup-qemu.sh
cd "$HOME/sony-a6400-qemu-11.1.3/build"
../configure --target-list=arm-softmmu --enable-sdl --disable-werror --disable-docs
ninja -j"$(sysctl -n hw.ncpu)" qemu-system-arm qemu-img qemu-io
```

## Setup & Build

From the repository root inside WSL2, using the installed research environment:

```bash
bash emulators/qemu-a6400/setup-qemu.sh
export PATH="$HOME/a6400-rea-tools/build-tools-3.15.2/bin:$PATH"
cd "$HOME/sony-a6400-qemu-11.1.3/build"
../configure --python="$HOME/a6400-rea-tools/build-tools-3.15.2/bin/python" --target-list=arm-softmmu --enable-sdl --disable-werror --disable-docs
ninja -j2 qemu-system-arm qemu-img qemu-io
```

The patch also honors eMMC CMD1 sector-addressing requests below 2 GiB. Without
that negotiation, the original driver requests sector `0x52002` but QEMU reads
byte address `0x52002` instead of `0x0A400400`, so a valid captured ext2 rootfs
cannot mount. This is a device-protocol correction, not a firmware patch or a
reason to inflate the disk to 4 GiB. Optional native regressions use constructed
disks and paused CPUs, requiring neither firmware nor camera:

```powershell
wsl.exe --exec python3 -m unittest tests.test_qemu_emmc -v
```

Run this command from the repository root. The ordinary Windows suite skips
these eight native tests when the Linux QEMU build is unavailable. The additional
constructed-board check exercises debounce holds, immediate wheel and lever
input, and both synchronous display callbacks. Its PPM files are not
original-firmware frame evidence.

## Milestone 1: Initial Bring-Up

Verify all 8 modeled `CXD90045` camera machines register cleanly:

```bash
"$HOME/sony-a6400-qemu-11.1.3/build/qemu-system-arm" -M help | grep sony-
```

Registered machine types match `DEFAULT_REGISTRY` in `src/a6400/targets/catalog.py`:
`sony-a6400` (`ilce_6400`), `sony-a6400a` (`ilce_6400a`), `sony-zve10` (`zv_e10`, EVF-less `P0.2` idle-high + 6-axis IMU), `sony-a6100` (`ilce_6100`), `sony-a6600` (`ilce_6600`, IBIS IMU), `sony-a7c` (`ilce_7c`, FF IBIS), `sony-a7m3` (`ilce_7m3`, FF IBIS + Dual-SD `mmc2`), and `sony-a7rm4a` (`ilce_7rm4a`, FF IBIS + Dual-SD `mmc2`). Pass `MACHINE_NAME=sony-zve10` (or `CAMERA_MODEL=zv_e10`) and `PERIPHERALS=1` (or individual `TOUCHSCREEN=1`, `BCM4339=1`, `HDMI_CEC=1`, `AUDIO_IO=1`, `EMOUNT_LENS=selp1650|sigma1850|sel2470gm|fe50f18`) to `emulators/qemu-a6400/run.sh`; see [E0700](../../docs/evidence/0700-qemu-touchscreen-peripherals-and-multimodel.md).

## Interactive rear panel

On this Windows workstation, double-click `a6400_QEMU.bat` on the
Desktop. It starts the emulator and opens the panel in the default
browser at `http://127.0.0.1:8641/`. With prepared camera inputs and a
layout-aware loader build present it starts in mod-development mode, and
the page toolbar loads, watches and hot-reloads mods and pauses, resumes
or restarts the emulator (see [MOD_DEVELOPMENT.md](MOD_DEVELOPMENT.md)). Running it while the panel is
runs it while the panel is already open reuses that instance. The LCD starts displaying when firmware publishes its first frame.

## Instant-Resume Snapshots & Targeted TCG Tracing

Core board/media devices implement QEMU `VMState` serialization (`savevm`/`loadvm`), including `cxd90045_i2c.c` (ch0 on default `-M sony-a6400`, ch1 under `PERIPHERALS=1`), `cxd90045_tpu.c` (default `-M sony-a6400`), and the `PERIPHERALS=1` models `cxd90045_touch.c`, `cxd90045_lens.c` (`cxd90045-emount-lens`), and `cxd90045_bcm4339.c` (SDIO Wi-Fi), so a full-peripheral snapshot can be saved and restored (E0791; adding `dc->vmsd` to `i2c0` and `tpu` updates the default snapshot stream format, so pre-E0791 snapshots must be recreated). The BCM4339 Bluetooth side is a `chardev`, not a qdev device, and is not part of VM state. Instead of cold-booting per probe, capture a snapshot once and attach parameterized QEMU v7 TCG observers (`tools/tcg_trace.c`):
- `tools.research.qemu_snapshot` (`create`, `resume`, `save-live`, `load-live`), `tools/warm.py` (`save`, `load`, `--from-snapshot`), `rear_panel.html` (`Save` / `Restore`), and `run.sh` (`SNAPSHOT_OVERLAY`, `LOADVM`).
- `tools.research.qemu_tcg_trace` (`build`, `run --from-snapshot ...`, `symbolize`) auto-resolving PCs and `lr` via `tools.research.symbol_index`. See [../docs/TCG_TRACE_WORKFLOW.md](../../docs/TCG_TRACE_WORKFLOW.md).

Rebuild QEMU with the current board overlay. From the repository root in WSL,
start a new run with a fresh log path:

```bash
EVSEL_LATE_US=500 python3 emulators/qemu-a6400/tools/rear_panel.py --log a6400-panel.log
```

Open [the local rear panel](http://127.0.0.1:8640/). The image is QEMU's
VPH output (`GET /hdmi.png` also serves VPH HDMI Console 1 when `--hdmi-cec` or `--peripherals` is enabled). Clicking or dragging on the LCD forwards normalized pointer coordinates (`POST /touch` -> QMP `input-send-event` on `vph` head 0) into the virtual FocalTech `0x20` I2C0 touch IC and `P0.12` interrupt (`liro-133`), allowing touch mods such as `MenuTouchFull` to be clicked and swiped directly in the browser (`--no-touchscreen` disables). The side buttons drive the emulated ADC ladders, GPIO lines or
sub-micro link. Hover over the control wheel and scroll to rotate it, or
use `[` and `]`. Wheel turns and AF/MF–AEL selector toggles are immediate
edges; MENU, directional presses and the AF/MF–AEL button still use a hold
for firmware debounce. Press Ctrl+C in the launch terminal to stop the local run.

A powered menu replay needs a sub-micro RX source on SIO channel 3:
- **Captured / WBI extract ([E0527](../../docs/evidence/0527-qemu-a6400-real-submicro-frames-power-on-holds.md)):**
  Use `SUBMICRO_PAGE=/path/to/camera-page-0x03443000.bin` or
  `SUBMICRO_FRAMES=/path/to/submicro-frames.bin` for the verified 384-byte A/C/B
  extract. The launcher checks the original fixture digest before staging the
  overlay.
- **Seed-free synthetic sub-micro (`SUBMICRO_SYNTHETIC=1` / `-M submicro-synthetic=on`, or `--submicro-synthetic` in `rear_panel.py`):**
  Synthesizes clean-room CRC-16/CCITT-FALSE-valid 384-byte idle RX frames (Slot A `0x20` with `CAkey1` POWER ON and live `mmc0` SD presence, Slot C `0x60`, and Slot B `0x30` with powered TLV `0x03 = 00 00 00 03`, version `01 02 01 38`, nominal battery `0x0b`, and `0x0a`/`0x10`/`0x14`) without requiring an external capture file. Cannot be combined with `SUBMICRO_PAGE` or `SUBMICRO_FRAMES`.
- **Serial-only diagnostics:** An explicit empty `SUBMICRO_PAGE=` leaves SIO ch3 silent (the default `-M sony-a6400` baseline) and does not boot the powered menu.
- **HDMI hotplug (`HDMI_PLUGGED=0|1` / QMP `/machine` `hdmi-plugged`):** When `HDMI_CEC=1` or `PERIPHERALS=1` is enabled, `hdmi-plugged` defaults to `true` and can be toggled at startup or runtime via QMP (`qom-set` on `/machine` `hdmi-plugged`) to drive `0xF2A40000` HPD/RSEN (`reg 0x3004`/`0x3005`), DDC EDID, CEC ACK/NACK, and VPH Console 1 TMDS; sub-micro frames do not synthesize an unverified HDMI TLV bit.

For the captured boot, `SUBMICRO_LENS_POWER=1` opts in to the slot-B
rail-status reply, while `EMOUNT_LENS=selp1650` (or `sigma1850`, `sel2470gm`,
`fe50f18`, or `PERIPHERALS=1`) additionally attaches an emulated E-mount `BL`
serial/DMA lens with focus, iris, zoom, and OSS motor kinematics ([E0700](../../docs/evidence/0700-qemu-touchscreen-peripherals-and-multimodel.md)). The [matched replay](../../docs/evidence/0591-qemu-a6400-first-live-view-frame.md#captured-step-26-sub-micro-lens-rail-acknowledgement)
uses the explicitly qualified powered WBI fixture and `LIVEVIEW_SOURCE=bars`
to release the original step-26 lens-state wait. The default frozen-reply
behavior is unchanged when neither option is enabled.

The panel uses stock firmware display selection by default ([E0651](../../docs/evidence/0651-qemu-a6400-stock-finder-monitor-rear-lcd.md)):
with `REAR_CONTROLS=1` holding GPIO `P0.2` (`KEY_OTHER_EYE_CONTACT`) idle high, stock `FINDER/MONITOR`
(`Auto` and `Monitor(Manual)`) renders the rear-LCD layout without patching
`viewUnified2.so` (`e` toggles the emulated eye sensor; `--diagnostic-lcd`
retains the older [E0572](../../docs/evidence/0572-qemu-a6400-rear-lcd-layout-on-panel.md)
overlay edit). `A6400_QEMU_DIR` can point at an alternate QEMU build.

One wheel turn advances the virtual TPU by four phase counts, moving the
stock menu highlight in either direction. The AF/MF--AEL selector and
button select separate stock actions: the tested AF/MF assignment
opens Drive Mode, and AEL shows exposure lock while held. See the
[control replays](../../docs/evidence/0573-qemu-a6400-rear-panel-controls.md#follow-up-stock-wheel-detents-2026-11-19).

With `REAR_CONTROLS=1`, the panel also exposes **Half-press shutter** (`s`)
and **Full press shutter** (Space, QMP `spc`). Half-press drives body S1
(`P0.1`); full press holds S1 and drives S2 (`P1.5`). These are hardware
inputs, not wake or capture commands. Half-press wakes the stock OSD after
Auto Power Save. `SHUTTER_EDGE_IRQ=1` opts in to latching just S1/S2
in the virtual GIC. This avoids missed short pulses without making the
pulses longer or changing the other controls. It is an emulated boot
policy, not a measurement of the physical camera's GPIO circuitry.
The `ilce_7c` recipe enables shutter IRQ latching at cold boot. Use
`SHUTTER_EDGE_IRQ=0` to replay the unlatched control.
On the A7C the panel's **Full press shutter** sends an ordered `s`, `spc`
chord. QEMU spaces the two contacts by 600 ms of virtual time and releases
S2 before S1. For an immediate JPEG, select **Single Shooting** and wait for
the remaining-shot count before pressing. See the [closed-card replay](../../docs/evidence/0892-ilce-7c-203-self-timer-and-media-output.md#immediate-single-shooting).
The A7C panel can save and restore a shooting session with the card attached.
With the updated QEMU, cold boot once and save a new eMMC/SD snapshot pair.
Reopen the pair in a new process and leave the same virtual SD attached for shooting. See the [snapshot capture checks](../../docs/evidence/0892-ilce-7c-203-self-timer-and-media-output.md#single-shooting-after-snapshot-restore).
The latched **Power** lever changes the native sub-micro
input, but automatic settings commit is not proven. See the [explicit
native save and restart](../../docs/evidence/0652-qemu-a6400-late-black-screen-scanout-capture.md#follow-up-settings-survive-an-explicit-native-commit-2026-11-19)
for the verified settings-persistence path.

For the captured boot only, set `IDT_CAM` to the unmodified
`sabin/idt_cam.bin` from the matching `nflasha3` boot set. The launcher
checks the original kernel, ORIL and image hashes, then preloads the
auxiliary image at physical `0x20152000`. In the rail-enabled bars
profile this releases the native final step-42 predicate; it does not
provide autofocus, stock JPEG playback, or still recording. See the
[native comparison and replay limits](../../docs/evidence/0650-qemu-virtual-media-gates.md#the-original-idt-sidecar-releases-the-captured-step-42-predicate).
With that profile, `DDRB_CONTROL=1` opts in to the narrow DDR-B
idle-to-active transition used by the stock power manager. It restores
the native EE reply and lets the mounted playback browser initialize.
It does not emulate DDR timing or self-refresh and does not by itself
prove that a JPEG was displayed or recorded.

`DFS_CONTROL=1` independently enables the clock-switch status handshake
used by the stock UPM driver. In the captured profile with DDR-B enabled,
the original codec-idle request returns and Folder View (Still) lists the
seeded SD entry. This models completion, not clock rates. Opening the
entry reaches the original playback worker but still does not display
the photo. See the [playback evidence](../../docs/evidence/0650-qemu-virtual-media-gates.md#the-dfs-clock-switch-releases-the-separate-upm-rule-0-wait).

`ZMA1_STARTUP=1` enables the captured startup-program interrupt on
that accelerator. With it, `ZMA1_JPEG_FILL=1` also models the stock
firmware's DGI fill (the neutral playback buffer here, the black frame of
the ILCE-7RM4A movie thumbnail in
[E0825](../../docs/evidence/0825-ilce-7rm4a-movie-live-view-and-thumbnail-fill.md))
in the colour its descriptor gives, and its accelerator result.
The native fill now returns, but the stock LCD still says **Unable
to display**. Neither operation decodes the JPEG.

For the guarded ARM mod workflow (camera-captured inputs, Mod Loader v2 install and mod hot reload
with `--inputs`, `--loader` and `--mod`), see [Developing camera mods in QEMU](MOD_DEVELOPMENT.md).
Prepared inputs read from `/mnt/c` slow every guest disk access. The panel's `--inputs` copies them
to the Linux filesystem once (boot to the menu 63 s → 35 s, E0577).

### Booting captured `ILCE-6400A` 1.01 firmware

**Preparing the inputs from a raw dump.** A dump made of the raw `nflasha1.bin`..`nflasha18.bin`,
`nflashaB0.bin` and `nflashaB1.bin` files, without `manifest.json` or `nflasha-head-1m.bin`, needs
the SDM partition table that sits in front of the first partition.
`tools/research/qemu_boot_inputs_17part.py` takes it as a file. The ILCE-6400A 1.01 package and the
public ILCE-6400 2.00 updater ship the same `0300_partconf/partinf.conf` (SHA-256 `fc23dc2e…`,
E0665, E0674), so the header can be built from the public updater
([E2765](../../docs/evidence/2765-ilce-6400a-emulator-from-a-raw-dump-and-mlv2-build-prerequisite.md)):

```bash
python3 - <<'PY'
from pathlib import Path
from tools.research.qemu_packaged_inputs import encode_sdm_header, parse_partinf
rows = parse_partinf(Path('firmware.tar_unpacked/0300_partconf/partinf.conf').read_text(encoding='latin-1'))
Path('sdm-header.bin').write_bytes(encode_sdm_header(rows).ljust(0x10000, b'\0'))  # nflasha1 starts at 0x10000
PY
python3 -m tools.research.qemu_boot_inputs_17part --dump DUMP_DIR --sdm-header sdm-header.bin \
  --report-dir "$HOME/a6400-inputs/a6400a-v101-from-dump"
```

Keep the dump and the prepared directory out of the repository. Then start the panel as below with
that `--inputs` directory, `--camera-model ilce_6400a`, and `IDT_CAM` set to the dump's own
`sabin/idt_cam.bin` (`nflasha3`). Mod Loader v2 for this body is built with `--target ilce_6400a`
([mods/ilce_6400a/README.md](../../mods/ilce_6400a/README.md), toolchain note there).

With the verified `ILCE-6400A` 1.01 prepared inputs staged on Linux ext4 and the 384-byte powered
sub-micro RX frames extracted from the camera's own WBI1 (`nflasha5.bin`, SHA-256 `5effe8d4…`,
[E0678](../../docs/evidence/0678-qemu-ilce-6400a-captured-firmware-boot.md)), pass `ULOGIO=` so the
camera's own `/setting/ulogio.bin` is preserved:

```bash
ULOGIO= \
EVSEL_LATE_US=500 \
SUBMICRO_FRAMES="$HOME/a6400-inputs/submicro-a6400a/wbi-powered-384.bin" \
SUBMICRO_FRAMES_SHA=5effe8d44b670f71fd7b537e44276718b57f072e48a10be45e621cb73c207695 \
python3 -u emulators/qemu-a6400/tools/rear_panel.py \
  --port 8641 \
  --inputs "$HOME/a6400-inputs/a6400a-v101-captured" \
  --log artifacts/qemu-a6400a/panel.log
```

## Offline SD and USB scenarios

These are separate gates. The SD regression runs on `sony-a6400`. The USB
regression uses an isolated virtual OHCI host and QEMU's Mass Storage device,
not the Sony gadget. Neither accesses a physical card or USB port.

```bash
# From the repository root in WSL, with the current QEMU overlay built:
python3 -m unittest tests.test_qemu_media.QemuRemovableSdTests \
  tests.test_qemu_media.QemuUsbMassStorageTests tests.test_qemu_emmc -v
```

### SD insertion, playback and persistence

Use a **writable raw image made for this experiment**, with a separately approved
SHA-256. For playback, put a known JPEG under `DCIM/100MSDCF/DSC00001.JPG` on
the image before boot. `tools.research.qemu_media.create_sdhc_fat32_image(path,
size_gib=4, files={...})` builds such a card. Before E2762 it gave each folder one
cluster, so a folder kept only its first 1,022 files (32 KiB clusters) and the rest
were silently unreachable; rebuild any older card that has more files in one folder. Do not select a physical device, a captured partition,
or the emulator's eMMC. Do not write to the image from the host while QEMU owns
it. In WSL, with prepared inputs configured as below:

```bash
export SD_IMAGE="$HOME/a6400-media/playback.img"
export SD_SHA256='<approved raw-image SHA-256>'
scratch=$(mktemp -d)
export RUN_DIR="$scratch/guest"
export QMP="$scratch/qmp.sock"
REAR_CONTROLS=1 \
QEMU_EXTRA="-icount shift=0,sleep=on -net none -qmp unix:$QMP,server=on,wait=off" \
  bash emulators/qemu-a6400/run.sh
```

1. **Empty versus inserted:** The slot starts empty. With the guest ready, run
   `python3 -m tools.research.qemu_media sd-event insert --qmp "$QMP"` in
   a second terminal (set `QMP` to the same socket there). The slot drives
   live card presence in the sub-micro reply and active-low SD0 detect at
   `0xF2915010` bit 24; bit 16 reports no Memory Stick. Check guest
   discovery of `mmca10`/`mmca10p1` on `/proc/partitions`; pre-existing
   `/dev/mmca*` nodes or QMP success do not prove a mount. For the distinct
   card-present-at-boot control, use `SD_IMAGE` and `SD_SHA256` with
   `python3 -m tools.research.qemu_boot_probe --sd-at-boot --inputs "$A6400_QEMU_DATA_DIR" --report-dir artifacts/qemu-a6400/NEW-SD-BOOT --guest-command "cat /proc/partitions"`.
   By default, QEMU's `sd-card` reports Class 0 in `ACMD13` `SD_STATUS`. Opting in to `SD_UHS_U3=1` (`-M sd-uhs-u3=on`, or `--sd-uhs-u3` in `rear_panel.py`, setting `sd-card.x-sony-uhs-u3=on` on `mmc0`/`mmc2`) advertises `SPEED_CLASS = 0x04` (Class 10), `AU_SIZE = 0x9` (4 MiB), `UHS_SPEED_GRADE = 3` (`U3`, 30 MB/s) with `UHS_AU_SIZE = 9` (`0x39`), `VIDEO_SPEED_CLASS = 30` (`V30`), and SDHC/SDXC `SD_SECURITY` + `SD_SPEC4` in `SCR` for XAVC S 4K card-admission experiments without altering default `-M sony-a6400` SD behavior.
   **Snapshots with a card:** a writable raw card node blocks `savevm`/`loadvm`. Start with
   `SD_SLOT=empty` (slot without a node), save or load the snapshot, then attach the checked card:
   `python3 -m tools.research.qemu_media sd-attach --qmp "$QMP" --image "$SD_IMAGE" --sha256 "$SD_SHA256" --inputs "$A6400_QEMU_DATA_DIR" --run-dir "$RUN_DIR"`.
   On `sony-a7m3` 4.04 the stock firmware mounts it and shows it as SLOT 1
   ([E0805](../../docs/evidence/0805-ilce-7m3-virtual-sd-slot1-mount-and-sd-staged-diagnostic.md)).
2. **Playback:** Compare Play with the slot empty and with the fixture inserted.
   Send QMP `send-key` with qcode `p` and `hold-time` 250, or use the rear
   panel's Play button. Capture the original display on both heads with QMP
   `screendump` (`device: "vph"`). Require the image to match the known
   fixture; a changed or nonblack OSD is not proof of playback. For a
   high-contrast fixture, `python -m tools.research.qemu_media verify-playback
   --fixture DSC00001.JPG --empty empty.ppm --inserted playback.ppm` checks the
   comparison in the repository Python environment. If the photo is drawn
   within a smaller rectangle, declare `--image-box LEFT TOP RIGHT BOTTOM`
   before the replay. The maximum mean error of any RGB channel at 64x48
   must be at most 12 for the inserted case and greater than 12 for the empty
   control. This is a fixture check, not a general image-quality metric.
3. **Persistence:** Use `sd-event eject` only after guest I/O is quiescent.
   The native test checks the card-present and remove bits, an SD ADMA2 write
   and readback after a new QEMU process, plus an unchanged internal eMMC
   digest. A firmware-level persistence test must separately prove that the
   same guest-created file survives reinsertion with a fresh eMMC overlay.
   Review the new card digest before reopening an intentionally modified image.

For **capture**, do not count a preloaded JPEG or a rendered OSD. First verify
fresh changing live frames from the firmware's image path. Use a separate card
image and export its before/after `DCIM` trees from the virtual image after
clean shutdown. Trigger the camera through an original input, not a host write
or a guest shell file copy. For a photo, independently decode it in the
repository Python environment (Pillow required):

```bash
python -m tools.research.qemu_media verify-photo \
  --before path/to/before-export --after path/to/after-export \
  --reopened path/to/reopened-export
```

Pass `--reopened` with a separate export from the restart replay. The
tool requires the same new DCIM path and digest in that export; the
replay receipts must separately prove it was the same card reopened
in a fresh QEMU process. Current firmware playback and capture
limits are in [E0650](../../docs/evidence/0650-qemu-virtual-media-gates.md).

### ILCE-6400 SA1 Zoom NR release

On the second or a later movie attempt the application can open an
encoder channel and still lack the audio completion from the preceding
preview transition. [E2400027](https://github.com/AlphaPrism-dev/prism-research/blob/b59771158150116934e1b895745ded71491a0cf9/docs/evidence/2400027-movie-start-readiness.md)
traces that branch. [E3600028](https://github.com/AlphaPrism-dev/prism-research/blob/8c37c5f7c0e5cc1fefea1ef463aad2d8546cf0ca/docs/evidence/3600028-vcdcodec-sa-zoom.md)
measures the shared-memory writes in both original scalar programs.

With `MOVIE_CODEC_HLE=1`, append the following to the existing QEMU
arguments to enable the experimental terminal iteration. It is off by
default. Preserve any clock, monitor and media options in the launch.

```bash
export QEMU_EXTRA="${QEMU_EXTRA:-} -global cxd90014-sa.zoom-nr-release=on"
```

Only SA1 (index 3, `0xf35c0000`) can arm the timer. The observed RUN,
GO, DRAM mode, entry, mailbox table, A/C masks and all three file
identities must agree. The table selects `sa_integenc.bin` first and
`sa_zoom_nr.bin` second, with `sa_zima_startup_minna1.bin` at
`0x23fea000`. The model checks the three complete images at arm time
and again before the terminal publication. It also checks the 16 KiB
preset, mode 9, the two ring descriptors, both cursor bounds, the
request and the previous bank. The controller retains its own bank
across a re-arm. A new boot starts with bank 0.

A virtual poll every 16,666,666 ns is a scheduling hypothesis. For the
observed pending start and termination value 2 the model writes exactly
three little-endian words in order. It publishes the alternate index
at +0x1cc, consumes the start at +0x1c8 and publishes 3 at +0x1f8.
The guest then runs its own close command and callback. No new IRQ,
PCM, producer pointer or application event is supplied. Ordinary
sample processing, command 1, the alternate parameter writeback mode
and error reporting are outside this model. An unsupported terminal
request cancels the poll without publishing a result.

The optional `cxd90014-sa/zoom-nr-release` VMState subsection saves
the share address, retained bank and absolute timer deadline. Use the
same property on both ends of a migration. The subsection is absent
while idle.

#### Interior start positions

The existing release policy requires all four start positions at the
ring base. For the separate recorded interior case, add
`-global cxd90014-sa.zoom-nr-interior-start=on` to the options
above. It defaults off and requires both `movie-codec-hle` and
`zoom-nr-release`. Keep all three properties unchanged on restore.

[The original ARM queries and DSP replay](https://github.com/AlphaPrism-dev/prism-research/pull/1667)
separate both ring bounds from the four initial positions. The
additional path accepts only the observed share at `0x3e978400`,
ring at `0x3e842400`, bank 0 and four equal, word-aligned positions
strictly inside the ring. The unused producer must still point
3,200 bytes beyond that position with a single wrap. All mode,
start, request, program, preset and both producer checks still apply.
The timer and terminal store sequence are unchanged.

The [earlier control](https://github.com/AlphaPrism-dev/prism-research/blob/5723ddd22695eb641e9a11a3c34576a333231f11/docs/evidence/6400011-static-luma-series.md)
retains a failed release on movie three of lu2-30. Two independent
qtests load the corresponding 512-byte cuts and compare the entire
result with the original DSP. The base-only policy leaves both
requests pending. With the new property the digests match the
original controller and worker. This tests the measured states.
The order that produced those entries in that run remains unknown.

Set `A6400_ZOOM_NR_TERMINAL` to the original private
`lu2-30/zoom-nr` folder for the two byte comparisons. The other
checks use locally constructed shares and the inputs below.

#### Inputs and setup

Run from the emulator repository root with `A6400_QEMU_DIR` set to
the QEMU 11.1.3 tree built above. The default tests exercise refusal
with no private inputs. The other tests use the three original files
from `0700_part_image/dev/nflasha15_unpacked/sabin` and the preset
from an offline ILCE-6400 2.00 HD session. For an existing QMP
connection to that emulator, pause during recording, use
`pmemsave` at PA `0x3e974400` for exactly 16,384 bytes and resume.
The expected preset SHA-256 is
`7c0863a9acb35523c9574763096e140d8f1ecea3180cf9ce02ba81c3c79de913`.
Keep these files private.

```bash
python3 -m unittest emulators/qemu-a6400/tests/test_qemu_sa_zoom_nr.py -v
A6400_SABIN_DIR="$dev/nflasha15_unpacked/sabin" \
A6400_ZOOM_NR_PRESET="$work/preset.bin" \
python3 -m unittest emulators/qemu-a6400/tests/test_qemu_sa_zoom_nr.py -v
```

The qtests check every byte of the share, re-arm, pointer bounds,
image replacement, option defaults, reset and the one-nanosecond
boundary around a restored deadline. The snapshot test uses one
dummy CPU because four dummy threads can hang in `pause_all_vcpus`
on macOS. Full firmware sessions keep the four original CPU cores.

### Movie codec limits: a measurement layer, not a gate

`MOVIE_CODEC_HLE=1` replaces the IMOLA/ZIMA video encoder with a high-level model. By default it
writes the same tiny 1920×1080 L4.2 stream for any request, so the clip size says nothing about
the bit rate. `CODEC_LIMITS=1` (device property `cxd90045-imola.codec-limits=on`, default off)
makes the model follow what av-cam asks for in `ENC_START`:

- access units padded to a nominal `target bit rate / frame rate` (H.264 filler-data NAL
  units; rounded, capped at a quarter of the ES ring; an IDR can be larger than a small
  target), so the clip size follows the requested bit rate;
- an SPS with the requested size, profile, level and frame rate, and an IDR every `N` pictures;
- one user-data SEI per IDR that records the parameters the model received.

`CODEC_REPORT=PATH` appends one JSON object per event (`create_ch`, `enc_start`, `enc_stop`). Each
`enc_start` lists the load and its headroom against reference values, each with a class:
**A** proven in the firmware or on the camera, **B** an external standard (a subset of H.264
Annex A Table A-1, no Level 1b; SD speed classes), **C** an estimate. B and C references are
report-only: they never refuse, stop or alter a recording. `CODEC_REF_CARD_BPS` (default
30 MB/s, the UHS Speed Class 3 / V30 minimum) and `CODEC_REF_ENCODER_MBPS` (default 983,040
macroblocks/s, the Level 5.1 MaxMBPS) change two of them; a changed value is reported as
class `operator`. An AU that does not fit the ES ring is not published and is counted as
`au_dropped`. The clip check reads only the `stsz` sample-size table.

```bash
python -m tools.research.qemu_wbi_media_flows movie --codec-limits --out-dir OUT ...
python -m tools.research.qemu_codec_report OUT/codec-report.jsonl --clip OUT/export_movie/PRIVATE/M4ROOT/CLIP/C0001.MP4
```

Known limits: the model encodes no picture (zero-residual I slices, all-skip P slices, no
B pictures); without the XDMAC descriptor-chain fix (E0804) the P samples of a muxed clip
are mostly zero-filled (also with the layer off). The HD encoder is fed
about 29.97 pictures per virtual second. The stock 4K 30p path supplies
about half that number. The SD card has no throughput model.

### ILCE-6400 XAVC S movie clocks

The F01 front end supplies about 30 pictures per virtual second. The
stock 60p movie stores 60,000/1,001 pictures per **media** second.
Recording 48,000 stereo PCM frames every **virtual** second can therefore
give the MP4 nearly twice as much audio as video. An MP4 and a thumbnail
alone do not establish timeline agreement.

On the existing ILCE-6400 2.00 WBI movie recipe, opt in with
`MOVIE_60P_CLOCK=1`. The corresponding machine property is
`-M sony-a6400,movie-60p-clock=on`. It requires `movie-codec-hle=on`
and either `audio-io=on` or `peripherals=on`. The launcher already
sets the codec and audio options in the F01 movie flow. The clock
experiment defaults to off and rejects other machine and body profiles.

From the prism-research checkout, with a matching emulator build and a
new private output directory, run the usual media flow once per policy.

```sh
export ALPHAPRISM_EMULATORS=/path/to/emulators
export A6400_QEMU_DIR=/path/to/built-qemu
export PYTHONPATH="$PWD"
for clock in 0 1; do
    out="$(mktemp -d "$work/movie-$clock.XXXXXXXX")" || exit 1
    MOVIE_60P_CLOCK="$clock" python -m tools.research.qemu_wbi_media_flows movie \
        --data-dir "$data" --ulogio "$ulogio" --out-dir "$out" || exit 1
done
```

`work` is an existing private directory, `data` is the output of
`tools.research.qemu_packaged_inputs` for the ILCE-6400 updater, and
`ulogio` is its matching WBI logging input. Use absolute paths without
spaces. Each run creates a fresh virtual SD image. Compare the three
tracks of `export_movie/PRIVATE/M4ROOT/CLIP/C0001.MP4` separately. For
90 coded pictures the expected video and metadata duration is 90,090
ticks at 60 kHz, corresponding to 72,072 stereo frames at 48 kHz. A
host decoder honoring the one-picture edit can display 89 pictures.

The policy links AudioIp and SA3 to the existing IMOLA media clock.
At the stock rate the supply is 24,000 stereo frames per virtual second.
It preserves the 48 kHz file format. Periodic SYSV and encoder callbacks
use their previous deadlines when the next event is still in the future
and the 200 µs SYSV pulse can finish. A missed period rebases from the
current clock. A fresh encoder START owns a full first interval.
The encoder synchronizes the matching capture DMA ring before reading
it. For active DMA the model holds back one complete audio unit until
more input arrives or the guest supplies an exclusive end. This is a
modeling assumption. At 570 SYSV intervals a full packet could otherwise
commit 24 frames beyond the requested end. The model also reads the
IMOLA timing words when codec reporting is disabled. A qtest switches
the supply back to 48,000 at HD 30p.

For the stock 1920×1080 HD 60p start block (M/N/Nd = 3/30/60),
`GOP_FIDELITY=1` with `CODEC_LIMITS=1` also models B pictures. The
first coded picture originally arrived at PTS 94,504. The I/P model
starts at 90,000. With B pictures the guest omitted the first 2,402
stereo frames even with the correct STOP position. With the opt-in
clock, subtract the same 4,504 ticks from both timestamp fields. This
preserves composition offsets. In a 60-picture paired test, video
payload bytes stayed identical and the MP4 retained all 48,048 PCM
frames from the encoder ring. The simpler I/P model can still lose its
first displayed picture to the edit list.

The independent `MOVIE_4K30_CLOCK=1` launcher option includes the
shared clock and also enables
`-global cxd90045-imola.movie-4k30-clock=on`. It requires
`CODEC_LIMITS=1`. Its additional selection is limited to the observed
3840×2160 30p 100M start with timing words 4,004 and 240,000,
M/N/Nd of 3/15/30, eight slices, target 97,000,000 bits/s, High
Level 5.1 and the stock chroma/depth words 1/0. The selector persists
through STOP for the audio drain. Neither HD 30p nor 4K 24p selects it.

The guest processes two stripes per 4K picture. The F01 model takes
about two virtual seconds for one media second in this profile as
well. Use the same 24,000 stereo frames per virtual second. With GOP
fidelity, subtract the 9,009-tick lead from both presentation and
decode timestamps. In a paired 45-picture test, the uncorrected GOP
start omitted 4,804 of 72,072 stereo frames. The aligned file retained
all 72,072. In a 120-picture test, the three tracks agreed at 4.004 s
and all 192,192 PCM frames matched the encoded ring. For input checks,
native menu steps and timeline verification, see
[prism-research #1660](https://github.com/AlphaPrism-dev/prism-research/pull/1660).
The 4K MP4 and XML can exist even when a separate JPEG operation
fails and the thumbnail is missing.

#### Experimental 24p field and audio timing

The timecode worker sees a different bit from the one controlling the
engine frame phase. With SYSV +0x28 bit 1 always clear it can keep 30
as the applied rate while 24 remains pending. With an even current
counter the guest then selected picture zero in four earlier runs.
Odd counters also admitted a nonzero target without accepting 24 Hz.
See [the two guest paths](https://github.com/AlphaPrism-dev/prism-research/pull/1662).

For the ILCE-6400 F01 profile use `MOVIE_60P_CLOCK=1`,
`MOVIE_CODEC_HLE=1`, `AUDIO_IO=1` and `CODEC_LIMITS=1`. Append the
following arguments to the existing QEMU options, keeping the original
icount, IIF1 and storage setup.

```text
-global cxd90014-vph.sysv-field-phase=1
-global cxd90045-imola.movie-4k24-clock=on
```

The phase selector changes only bit 1. Value 1 sets it on even engine
frames, 2 sets it on odd frames and 0 retains the register value.
The first two settings both allowed the guest's pending 24 Hz change.
Neither establishes the physical waveform.

The separate audio option requires 3840×2160, timing 5,005/240,000,
GOP 3/12/24, eight slices, target 57 or 97 Mbit/s and the same High
Level 5.1 and pixel format checks as 4K30. At 15,000/1,001 inputs
per virtual second and 24,000/1,001 pictures per media second it
supplies 30,000 stereo frames per virtual second. For reordered
pictures it removes the initial 11,261 ticks from both timestamps.
In matched 36-picture menu experiments the original timing omitted
6,005 stereo frames from the front. The aligned files retained all
72,072 frames at each bitrate. This is a separate measurement from
the field transition.

#### Closing and reopening IMOLA

The additional `-global cxd90045-imola.movie-restart=on` switch uses
the same shared clock and codec prerequisites. By default the first
boot releases VCD reset and the guest still reads zero at
`0xf4000080` on its next open. The original Thumb code returns
`0x10002000` and issues no new INIT in the observed interval.

The option tracks a written final picture, any following 0x23 buffer
releases on that channel, channel close 0x10 and common END 0x11.
Only the following zero word at +0x1004 with no queued or unacknowledged
result, pending timer or IRQ holds VCD in reset. Another command
cancels a partial match. No queue is flushed. The next boot still
requires the guest's reset release. The channel sequence wraps after
the three data mailbox slots at a completed shutdown. The old allocator
reached channel 4 on the fourth open. Reusing 1 immediately also failed
on some repeat attempts. Keep the same properties across migration.

The shutdown behavior is an explicit model assumption. A successful
restart requires two complete channel lifecycles, two closed-card files
and independent checks of both streams. Some repeat attempts still
reached channel creation without a new encoder start.
The [optional VFX reduction](https://github.com/AlphaPrism-dev/emulators/pull/22)
addresses an independent thumbnail failure before the preview returns.

#### Cold encoder allocation

The separate `-global cxd90045-imola.cold-channel=on` switch models
one encoder with a free group-zero slot at boot. It defaults off
and requires `movie-restart=on`, `gop-fidelity=on` and their clock
and codec prerequisites. Leave this option unchanged across VM saves.
Omitting it keeps the rotating allocation above.

The [ARM and MIPS study](https://github.com/AlphaPrism-dev/prism-research/blob/54deac575bc59f8bb075d2e502583705d01d4f50/docs/evidence/3600031-vcdcodec-activation.md)
finds that the cold selector at `0x800dcbf0` returns index 0. The
writer at `0x800dc78c` sets bit 31 separately from the index. The
ARM poll at `0x639d380e` retries a raw zero. The CREATE consumer
returns the eight-bit index from a nonzero response with a clear
error field. The model applies this framing only to a validated
CREATE on a fresh INIT. It leaves the existing HLE for INIT, the
other command responses and the result delivery schedule in place.

The supported ILCE-6400 request uses the control pair at
`0x81d80100` and `0x81d80140`, a 3840 × 2160 allocation limit,
the measured workspaces and a 100 MiB ES ring at `0xb3800000`.
The guest's first free pool starts at `0x81e8ea00`. The two
startup arguments and the independent picture and output pointers
must use that pool. A second allocation, a malformed request,
an unexpected command or a picture outside this lifecycle fails
closed. Pending INIT results cannot be discarded to start CREATE.
Normal release, close and END still require the final drain.

In the [independent ARM replay](https://github.com/AlphaPrism-dev/prism-research/pull/1670),
the guest reads `0x80000000` at `0xf4004020`, chooses lock
`0x6805e7` and uses group zero for control, start, pictures and
releases. The [closed-card collector](https://github.com/AlphaPrism-dev/prism-research/pull/1660)
checks repeat starts separately. These runs exercise an allocation
hypothesis in the HLE. Physical channel ownership and the intervening
device-side INIT handshake remain open.

Run the local controls from this checkout with the research repository
on the Python path and `A6400_QEMU_DIR` pointing to the build tree.

```sh
python -m unittest discover -s emulators/qemu-a6400/tests -p test_qemu_imola_cold_channel.py -v
```

#### ILCE-6400 boot and result mailboxes

Two independent IMOLA properties exercise
[the original result writer and interrupt-side consumer](https://github.com/AlphaPrism-dev/prism-research/blob/409e67a6fe7b42ea69a79fb848c19f01fc1d5407/docs/evidence/3600034-vcdcodec-result-ring.md).
Both default off and require the ILCE-6400 movie clock. Select the same
properties across VM saves. The optional mailbox subsection records the
configuration, the next unread position and the outstanding endpoint.

- `-global cxd90045-imola.boot-mailbox=on` routes BOOTED through
  `0xf4004104` with word `0x81221310` and mask `0x100`. The ARM
  handler selects group 255 and clears the word with a zero store.
  The original model uses group 0, mask `0x10` and `0xf4004030`.
- `-global cxd90045-imola.result-batching=on` publishes the existing
  HLE result bytes into the measured four-group table at `0x81d80000`.
  Each ring has 256 slots of 64 bytes. Publication can continue while
  an earlier notification is outstanding. The handler clears the
  selected word at +0x4030 through +0x403c, reads the indicated slots
  and acknowledges the last one at +0x4010 through +0x401c.
  A matching acknowledgement exposes the latest pending index.
  The model reserves one empty slot and defers queued work when the
  next write would overtake the reader.

The result policy requires the measured table dimensions, per-group
addresses, running VCD and a complete request. The current model
accepts the exact observed return format, bit 31 OR the announced
index. Wrong or premature returns do not release an outstanding
notification. Neither property changes the encoder or assigns
a channel. The 500 µs boot delay and result timers remain modeling
choices. The native CPU experiment followed *error* results with INIT
pending. Applying the same delivery mechanism to the existing modeled
video results is a hypothesis. No successful native INIT, native output
serial or physical IRQ timing is implied.

Run the boot-port, grouped results, wrap, finite-queue, shutdown and
fresh-process VM restore controls with the same environment as above.

```sh
python -m unittest discover -s emulators/qemu-a6400/tests -p test_qemu_imola_result_mailbox.py -v
```

#### Experimental 24p display cadence

For repeated ILCE-6400 4K 24p movies, add
`-global cxd90014-vph.movie-24p-cadence=on` to the field, audio,
restart and thumbnail options above. The default is off. The switch
requires the ILCE-6400 movie clock. Keep it unchanged across migration.

On the first return from 24p the guest requests display mode 4 while
mode 6 is active. Its VPH handler checks bits 2:0 for 7 and bits 11:8
for 9 at `0xf344011c`. With both fields still zero, the display
transition stays pending and the next rate request cannot take the
VDF semaphore. The encoder can open a channel in this state.

The option advances two counters on the existing output vsync. They
run only for the measured control and format words at offsets
`0x100`, `0x108`, `0x15c`, `0x19c`, `0x1e4` and `0x1ec`.
The guest programs 9 in all three format banks. The proposed periods
of ten and eight ticks and their alignment are model assumptions.
Reads neither advance the counters nor change other bits. Leaving the
configuration resets the phase. An optional VMState subsection saves
a nonzero phase.

In the [F01 study](https://github.com/AlphaPrism-dev/prism-research/pull/1660)
the original guest completed five recordings at each 24p preset.
The guest still makes the mode change, releases the semaphore and
starts each movie. There is no physical waveform measurement or
guarantee that every recording will complete.

#### Audio stop and state

For type 6 LPCM the 64-bit STOP position is exclusive. A positive
remainder within one ring drains through the normal queues, including
a partial final access unit. An exact endpoint adds no descriptor.
Completion waits for the descriptor read pointer to catch up. Ring
changes during encoding or drain are rejected. An
already passed or out-of-range target is reported without padding or
an invented completion. Only the opt-in policy removes the ten-poll
drain timeout. Preserve the same machine options across migration.

Two corrections apply independently of the policy. Reading the START
position as one little-endian 64-bit field preserves the high word when
bit 31 is set. Restoring a running cold SYSV derives the running flag
from its saved timer. The migration stream keeps its existing layout.

The firmware still chooses the stop position and writes the file.
The encoder and microphone are models. Agreement of track durations
does not establish real sensor imagery, physical A/V synchronization,
general frame-rate support or throughput. Use the PCM and IMOLA qtests
for the model in isolation. Run these commands in the emulator checkout
with the research checkout on `PYTHONPATH` as above.

```sh
python -m unittest emulators/qemu-a6400/tests/test_qemu_audio_pcm_wp.py \
    emulators/qemu-a6400/tests/test_qemu_imola_codec_limits.py
```

### USB baseline before streaming

The virtual USB test resets the root port, reads descriptors on EP0, assigns
an address, sets the MSC configuration, and checks Bulk-Only Transport
readiness, capacity and a known sector. It also checks cable removal and the
unchanged read-only fixture image. For a USB-dependent Sony mod, repeat this
gate on the **original Sony gadget** (MSC, or PTP `GetDeviceInfo` and a
session/object read) before attempting UVC or PTP liveview. The QEMU USB
fixture is not evidence that the Sony DWC3 device/OTG path enumerates.

For the stock PC Remote gate on the packaged ILCE-6400 2.00 inputs, use
`tools.research.qemu_pc_remote_ptp` ([E0818](../../docs/evidence/0818-qemu-stock-pc-remote-ptp-session-on-packaged-inputs.md)).
It needs the body's own `idt_cam.bin` in the data directory (without
`IDT_CAM` VBUS starts no gadget), sets `NFC_RFDET_IDLE=1`, selects PC Remote
through the stock menu with rear keys only (Network → Ctrl w/ Smartphone →
Off, then Setup4 → USB Connection → PC Remote), plugs VBUS and runs a Sony
PTP session on the strict DWC3 socket:

```bash
python3 -m tools.research.qemu_pc_remote_ptp --qemu-dir "$Q" --data-dir "$DATA" \
    --ulogio "$ULOGIO" --report-dir artifacts/qemu-a6400/pc-remote-1
```

It passes only on guest bytes: `054C:0CAA` enumeration, GetDeviceInfo for an
ILCE-6400, OpenSession, SDIOConnect 1/2/3, `0x9202`, `0x9209`, a white-balance
SetControlDeviceA read back, and a live-view JPEG. Live view is the bars
fixture, so the JPEG content is not a picture.

The earlier captured-profile gate, `tools.research.qemu_usb_host_probe`
with `--stock-attach before-first-view --stock-ptp-info` and the inputs in
[E0655](../../docs/evidence/0655-qemu-first-view-ptp-and-native-dwc3-reset.md),
runs without `IDT_CAM` and still stops before gadget start (USB input
suppressed with reason `0x11`). Do not count diagnostic HID enumeration or
native bulk OUT fixtures as a Sony PTP transfer.

## Milestone 2: Main firmware boot (E0521)

### Rebuild inputs from a local camera capture

The preferred input set uses the captured SDM partition table, every nonempty
partition image, and the kernel, initrd, av-cam and settings extracted from those
same images. It does not substitute update-package libraries or default settings.
Original capture files are opened read-only; generated files remain git-ignored.
Capture/output overlap is refused before creating any directories or receipts.
The native QEMU eMMC backing layout is `nflashaB0` (4 MiB), `nflashaB1`
(4 MiB), then the user area. The captured SDM header therefore belongs at
backing-file offset 8 MiB, and each user partition at `8 MiB + SDM.start`.
Manifest schema 2 records this translation; placing the SDM header at file
offset zero makes the guest reject the partition table.

Create the ignored `emulators/qemu-a6400/inputs.local.json` once for this workstation:

```json
{
  "schema_version": 1,
  "dump_dir": "C:\\private\\a6400-nflasha-readonly",
  "manifest_sha256": "<verified SHA-256 of manifest.json>",
  "checksums_sha256": "<verified SHA-256 of SHA256SUMS.txt>"
}
```

Check these initial identities against the acquisition receipts. Do not refresh
hashes to silence a mismatch. The tool uses the capture's complete per-device
`manifest.json` and the existing checksum list; it does not rewrite either.

From PowerShell in the repository root:

```powershell
$bootInputs = 'artifacts\qemu-a6400\inputs-' + (Get-Date -Format 'yyyyMMdd-HHmmss')
.\venv\Scripts\python.exe -m tools.research.qemu_boot_inputs prepare --report-dir $bootInputs --allow-unacquired-zero-fill
.\venv\Scripts\python.exe -m tools.research.qemu_boot_inputs verify --report-dir $bootInputs --sources
$linuxInputs = (wsl.exe --exec wslpath -a -u (Resolve-Path $bootInputs).Path).Trim()
wsl.exe --exec env "A6400_QEMU_DATA_DIR=$linuxInputs" TIMEOUT=110 bash emulators/qemu-a6400/run.sh
```

`--allow-unacquired-zero-fill` explicitly permits zero-filled unacquired disk
ranges, including the tail required by QEMU's power-of-two card-size restriction.
The manifest distinguishes captured capacity, emulated capacity and every such
range. This is a reconstructed emulator disk, **not** a complete physical-disk
dump. Writable source filesystems were also not acquired atomically.

Each preparation requires a new output directory and produces a deterministic
`boot-manifest.json`, disk image and preload files. Repeating preparation with the
same sources, tool bytes and policy produces identical output hashes. Before
booting, `run.sh` checks all prepared hashes, uses the recorded serial command
line and creates a new run directory. `RUN_DIR` may select another new directory.
The raw base image is never attached writable: the guest uses a fresh qcow2 overlay.
An exit caused by `TIMEOUT` is a bounded stop, not proof of successful boot.

### Bounded task and interrupt observations

The standard-library observer runs inside WSL, captures real serial command exit
statuses, stops all emulated CPUs for snapshots and verifies QMP shutdown:

```powershell
wsl.exe --exec python3 -u -m tools.research.qemu_boot_probe --inputs $linuxInputs --report-dir artifacts/qemu-a6400/NEW-PROBE --seconds 120 --wait-for "Created HeapAllocator:" --guest-command "cat /proc/interrupts" --liro-task 1 --liro-task 43 --liro-task 65 --liro-irq 101 --liro-irq 102
```

Serial input is paced and acknowledged one command at a time; commands are not
retried automatically. Active console I/O stays on Linux storage and is
hash-verified when archived, avoiding concurrent cloud-backed DrvFS reads.

The optional LIRO decoder is deliberately restricted to the captured E0524
kernel/usr hashes. It binds the original ELF offsets to this run's module
section addresses, archives each bounded RAM read and does not unwind runnable
tasks. Other builds must establish their own layout; do not replace hashes to
make them pass.

IRQ observations use native GIC enable/disable/input traces, not debugger reads
of GIC MMIO. A debug read reset the emulator connection; the native SMP GIC path
requires a current CPU and is not safe in that QMP context. No IRQ, event flag
or semaphore is signalled by the observer.
See [E0524](../../docs/evidence/0524-reproducible-captured-qemu-boot-and-liro-waits.md)
for the verified wait and the remaining producer boundary.

### Inputs from the public updaters (E0665)

No capture and no historical disk are needed. From the unpacked a6400 updater, plus
`ulogio.bin` from the unpacked ZV-E10 updater:

```bash
python3 -m tools.research.qemu_packaged_inputs <a6400>/firmware.tar_unpacked emulators/qemu-a6400/data
cd qemu-a6400
ULOGIO=<zve10>/firmware.tar_unpacked/0800_appli/setting/ulogio.bin \
SUBMICRO_FRAMES=data/submicro-frames-powered.bin \
SUBMICRO_FRAMES_SHA=$(sha256sum data/submicro-frames-powered.bin | cut -d' ' -f1) \
EVSEL_LATE_US=500 CAMPIG_ENABLE_READBACK=1 SGC1_EVENT_A=1 AVCAM=data/av-cam.bin bash run.sh
```

For the ILCE-7M3 4.04 package pass `--body ilce_7m3`: its sub-micro frames sit at PA
`0x034323A4`, 0x11000 below the a6400's
([E0792](../../docs/evidence/0792-ilce-7m3-submicro-frames-and-off-by-key-power-off.md)), and
the `sony-a7m3` boot needs them powered, or it logs `OFF_BY_KEY` and suspends after DMP.
With them it stops at the stock first-boot Language screen; `REAR_CONTROLS=1` drives it
with the a6400 key model, whose arrow and Fn/C2 levels match the a7 III `/proc/udm/input`
([E0793](../../docs/evidence/0793-ilce-7m3-first-boot-language-menu-and-rear-keys.md)).
HMP `sendkey` (150 ms holds; 1 s auto-repeats) completes the wizard to the P shooting screen,
and MENU (`m`) and PLAY (`p`) work; settings do not persist (E0797), so every cold boot shows the wizard again
([E0794](../../docs/evidence/0794-ilce-7m3-first-boot-wizard-to-shooting-screen.md)).
For live-view work add `DFE_DDR_LP=1` (Denali `+0x060` low-power state), `IMAGER_THERMISTOR=1`
(ADC unit 0 channel 1 = 25 °C for `GetImagerTemperature`) and `IDT_CAM=data/idt_cam.bin` (the
package's file is identical to the a6400's). `DFE_DRAM_MR8=0x1F` passes the DFE DRAM id check with an
assumed id (the firmware's compiled default, not a camera reading); the YUV layer still does not start
([E0795](../../docs/evidence/0795-ilce-7m3-live-view-prerequisites-dfe-lp-idt-thermistor.md)).
With the a6400 F01 options, the av-cam task `liro-kliro_80` faults at `0x637C6B6E` when the
shooting screen opens: it reads back the RCRAW/IDT word `0xF30317C4`, which the a6400-derived page
rule answers with 0. `IDT_REG_READBACK=1` (assumed read/write register file) fixes this, and the
firmware then programs VPH channel 51 and shows the `LIVEVIEW_SOURCE=bars` chart under the stock
shooting OSD; `DFE_DRAM_MR8` is not needed for this
([E0796](../../docs/evidence/0796-ilce-7m3-live-view-idt-register-readback.md)).
The wizard's settings do not survive a reboot yet: backup.ko writes them only from its kernel
suspend/shutdown hooks, and the guest's suspend does not reach them. Unplugged (`HDMI_PLUGGED=0`),
hdmi.ko's HPD executor gives up after 21 retries of `0xF292C160` (`oLWAITSTAT`) and its TX worker
deadlocks, so a `warm` suspend stalls in the HDMI UDIF driver. `HDMI_LWAITSTAT=1` (with
`PERIPHERALS=1` or `HDMI_CEC=1`; assumed: the bit reads 1 with no sink) lets it pass HDMI; it then
stops in av-cam's suspend entry (`[LIRO]: entry_suspend:635c6068`)
([E0798](../../docs/evidence/0798-ilce-7m3-warm-suspend-hdmi-tx-worker-self-deadlock-and-lwaitstat.md)). On the power-lever path the
power-off CaptureManager capture needs DFE path-end factors: `STILL_CAPTURE=1` now runs next to
`FE_DMAC_POLL=1` (the latter then covers DMAC channel 5 only) and lets it finish, while
`DFE_PATH_END=1` (with `DFE_SENSOR=1`; latched path-end status words, assumed 5 ms) covers only
part of it. CamMain then waits for the sub-micro's `0x0D20` state: `MOVIE_CODEC_HLE=1` lets
`SUBMICRO_LENS_POWER=1` mirror the CPU's TLV `0x0a` into slot-B TLV `0x03`, and `SUBMICRO_MEM=1`
answers the CPU's sub-micro memory requests (frame `0x41` → `0x40`, zero-filled regions, the
`sony-a6000`/`qemu-a7c` contract), but av-cam's RAM-access read still does not complete
([E0801](../../docs/evidence/0801-ilce-7m3-power-off-capture-dfe-path-end-and-submicro-ram-access.md)). To skip the
wizard, take an HMP `savevm` on the shooting screen and resume with `SNAPSHOT_OVERLAY` and
`LOADVM`. With a reused `PERSIST_EMMC_OVERLAY`, `BACKUP_PICK_NEWER=1` preloads `Backup.bin` or
`Backup.bak` using backup.ko's own load rule
([E0797](../../docs/evidence/0797-ilce-7m3-settings-persistence-backup-bin-bak-and-snapshot-state.md)).

**ILCE-7RM4A in one switch.** `RECIPE=ilce_7rm4a`, with `A6400_PACKAGED_DATA_DIR` pointing at inputs
built with `--body ilce_7rm4a`, sets every option this section lists for boot, the card slots, stills,
movie and playback. A variable you set yourself, even to an empty value, is kept. `PCIE_SD0` and
`PCIE_SD1` put a card image in slot 1 or 2 at start (qcow2 by extension, raw otherwise); without them
both slots start empty for QMP `blockdev-change-medium`. The recipe already adds both `pcie-sd` drives,
so don't also pass `-drive if=none,id=pcie-sd0` in `QEMU_EXTRA`: QEMU would refuse the duplicate id, and a
`QEMU_EXTRA` you set also replaces the default `-icount`:

```sh
RECIPE=ilce_7rm4a A6400_PACKAGED_DATA_DIR=<inputs> RUN_DIR=<new> PCIE_SD0=<card.qcow2> bash run.sh
```

With only this switch, two runs each took a JPEG, recorded a clip and browsed both in playback in
one session ([E0828](../../docs/evidence/0828-ilce-7rm4a-one-switch-recipe-and-mod-loader-v2.md)).
Mod Loader v2 (`build_wsl.sh --target ilce_7rm4a`) runs on this machine. Stage the guard,
request, `core.bin` and mods with `SETTING_FILES`, copy them to a tmpfs from the serial console, and
run `mlv2_guard install` on the shooting screen; the menu then has a Mods tab (E0828, sec. 3).
The SD boot companion of that build (`companion/`, `card/MLV2.TAR`) installs it on every cold boot
instead, once it is in `/setting` and `/etc/ld.so.preload` of an overlay kept with
`PERSIST_EMMC_OVERLAY` (E0828, sec. 4).

For the ILCE-7RM4A 1.13 package pass `--body ilce_7rm4a`. A CRC scan of the body's own
`nflasha5` puts its sub-micro frames at PA `0x034433A4`. That is the a6400 address, found by
the scan on this image, not copied. The `sony-a7rm4a` boot needs four options, each confirmed
in this body's own kernel and av-cam:

```sh
MACHINE_NAME=sony-a7rm4a A6400_PACKAGED_DATA_DIR=<inputs> RUN_DIR=<new> SUBMICRO_PAGE= ULOGIO= \
CRCDC_MODEL=1 PCIE_LINKUP=1 DFE_DDR_READY=1 DFE_DDR_LP=1 bash run.sh
```

With these options it reaches `DMP_2D_Initialize` at about 0.8 s of guest time with no BUG
(3/3). It does not need `FE_DMAC_POLL`, because this body reads Denali INT_STATUS directly.
With the powered frames, also add `PCIE_ROOTPORT=1`: the firmware then draws its
software-version notice for `ILCE-7RM4A`. Without it the boot BUG()s on the missing PCIe
slot 2 ([E0812](../../docs/evidence/0812-ilce-7rm4a-qemu-first-boot-dmp-and-submicro-ui.md)).

`REAR_CONTROLS=1` drives the stock UI. Use short holds, for example QMP `send-key` with
`hold-time` 200: a 1 s host hold auto-repeats in the guest. `down`, `enter` on the version
notice open the shooting screen, and `m` opens and closes the menu. The default
`PCIE_CARD_READER=1` endpoint (1217:8520) is not this body's contract. Its `mmc_drv` maps only
1217:8750 / 8751 to its two PCI-bus slots, so add `PCIE_CARD_READER_DEVICE=0x8750+0x8751`
(one two-function device behind RC1). A card goes in the optional drive `pcie-sd0`
(slot 1; `pcie-sd1` is slot 2). Start it empty with
`QEMU_EXTRA="… -drive if=none,id=pcie-sd0"`, then insert the card at run time with QMP
`blockdev-change-medium` (`device` `pcie-sd0`). The firmware powers the reader up, reads the
card and shows the SLOT 1 icon
([E0813](../../docs/evidence/0813-ilce-7rm4a-rear-keys-menu-and-two-function-pcie-card-reader.md)).
For the card to be used, add `IDT_CAM=<inputs>/idt_cam.bin` (this body's own file, which the
gate pins for its av-cam/kernel pair), `LIVEVIEW_SOURCE=bars` and `EVSEL_LATE_US=500`. The firmware
waits for the capture pipeline before it changes media, and these three are exactly the ones
it needs. Then both slots work: hot-inserted cards in `pcie-sd0` and `pcie-sd1` get the stock
`PRIVATE/M4ROOT`, `PRIVATE/AVCHD` and `AVF_INFO` tree. The shooting screen shows the bars chart
and SLOT 1 with the remaining shots (177 for 4 GiB at `3:2 60M FINE`). A shutter press does not
yet record
([E0816](../../docs/evidence/0816-ilce-7rm4a-sd-slot-1-and-2-admitted-with-live-view-prerequisites.md)).
A full shutter press then writes `DCIM/100MSDCF/DSC00001.JPG` (9504x6336 MPO with a 1616x1080
preview and EXIF thumbnail; the pixels are the model's bars) with `STILL_CAPTURE=1
FE_DMAC_POLL=1 ZMA1_STARTUP=1 ZMA1_JPEG_FILL=1 ZMA1_JPEG_DECODE=1 CLKRST_MODEL=1
CAIF_CAPTURE_SYNC=1` and `QEMU_EXTRA_ADD="-global cxd90045-campig.iif1-model=on"`, about 6 min
(wall) after the press, 12/12 runs. Check the card only after QEMU has exited
([E0819](../../docs/evidence/0819-ilce-7rm4a-still-capture-chain-completes-write-not-issued.md),
[E0820](../../docs/evidence/0820-ilce-7rm4a-shutter-press-writes-jpeg-to-card.md)).
With the same recipe:
- a second press writes `DSC00002.JPG`;
- a card attached to `pcie-sd0` at QEMU start works like a hot-inserted one;
- with `NFC_RFDET_IDLE=1` added, playback browses the shots. Without it, `nfc.ko` hits its
  `nfc_event.c:319` BUG in playback.

A MOVIE press and release writes `PRIVATE/M4ROOT/CLIP/C0001.MP4` (XAVC S HD 1080/59.94p; the
pixels come from the codec model) when the recipe also has:
- `MOVIE_CODEC_HLE=1 CODEC_LIMITS=1`;
- `PL330_DMA=1 AUDIO_IO=1` and a lens, `EMOUNT_LENS=fe50f18` (`PERIPHERALS=1` includes the
  last two);
- `-global sd-card.speed-class=10`.

Without the PL330 the clip stays at 0 B; without audio I/O or a lens no clip is written. In
those cases the screen stays without OSD after stop
([E0827](../../docs/evidence/0827-ilce-7rm4a-movie-needs-pl330-audio-io-and-a-lens.md)).
E0823's larger F01 set also works. Playback still needs `NFC_RFDET_IDLE=1`.

With `LIVEVIEW_SOURCE` set the panel shows the test image while recording, and after stop
the camera writes the thumbnail `PRIVATE/M4ROOT/THMBNL/C0001T01.JPG` (wrong colours) and
returns to the shooting screen
([E0825](../../docs/evidence/0825-ilce-7rm4a-movie-live-view-and-thumbnail-fill.md)).

Without the speed class the firmware asks for an SDXC Class10 card. In 1 of 15 double-press
runs a guest Oops from IRQ 36 hit during the second capture
([E0823](../../docs/evidence/0823-ilce-7rm4a-second-press-cold-card-playback-and-movie.md)).
It fits a race in av-cam: the IRQ 36 dispatcher calls a delegate after its object was torn down
on the other vCPU. `-icount` round-robin scheduling can widen that window
([E0824](../../docs/evidence/0824-ilce-7rm4a-irq36-delegate-called-after-teardown.md), not
reproduced; `tools/avcam_irq36_delegate_watch.c` traces it).

On both bodies the model sends the `(3,0)` and `(3,12)` capture frames as 24 B by default
(`caif-frame-pad`). With the earlier 20 B and 14 B, av-cam's CAIF receive overran an
`osal_uipc` pool block. That corrupted the free list and led to capture stalls or guest kernel
Oopses in `osal_uipc`: E0820 on the ILCE-7RM4A, and E0789's open Oopses on the ILCE-6400 F01.
`CAIF_FRAME_PAD=0` reproduces the overrun. The F01 environment (`build_wbi_env`) also sets
`NFC_RFDET_IDLE=1`. Without it the `nfc_rsrc_event_` BUG (E9278) stops the guest at about 33 s
of guest time ([E0821](../../docs/evidence/0821-ilce-6400-f01-osal-uipc-oops-from-caif-frame-lengths.md)).
The passive TCG plugin
[`tools/osal_uipc_fbwatch.c`](tools/osal_uipc_fbwatch.c) (`body=a6400` or `body=a7rm4a`)
reports the overrun, writes into free pool blocks and failed allocations.

In a RAW+JPEG still capture (`still-capture=on`) the ARW strip is the FE AIF cRAW2 buffer, at
1 byte per pixel with a row pitch equal to the RAW width: 6048 x 4024 at `0x96000000` on the
ILCE-6400, 9600 x 6376 at `0x8EC00000` on the ILCE-7RM4A. The FE AIF model records that frame
at each frame event and fills every still channel that starts inside it, by address, from one
cRAW2 image of eight colour bars (RGGB, black 512, bar level 12116 through the tone curve the
firmware writes in tag `0x7010`). The ARW then decodes (LibRaw) to the same bars as the JPG.
Before this, the model wrote 16-bit Bayer values there and the ARW decoded to noise. RCRAW CompressRaw is not used by either body's capture
([E0822](../../docs/evidence/0822-ilce-7rm4a-ilce-6400-arw-strip-is-fe-aif-craw2-buffer.md)).

The builder needs `mkfs.fat` and `mcopy`. It records in `data/manifest.json` which bytes are
packaged and which are constructed. Partitions the updater does not carry are zero-filled.
Without `ulogio.bin`, `osal_ulogio` fails and the rear LCD stays black. To get a serial-only
boot, set `SUBMICRO_PAGE=` instead of the two `SUBMICRO_*` variables. The step-32 wait can be
read with QMP: `xp /1hx 0x04353570` (module 3 report) and `xp /1hx 0x04350f06` (its request).

### Historical input layout

Without `A6400_QEMU_DATA_DIR`, the legacy launcher expects the locally prepared
`emulators/qemu-a6400/data/` layout and its original `AVCAM` override behavior:

```bash
bash emulators/qemu-a6400/run.sh  # TIMEOUT=80 bash emulators/qemu-a6400/run.sh for a bounded run
```

`run.sh` reproduces the Sony bootloader's hand-off: kernel at `0x00108000`, initrd at `0x00700000`,
`"kemco"+cmdline` at `0x00103000` (machine code), the main-boot `/setting/kemco.txt` cmdline (console
swapped to `ttyAM0`), `Backup.bin` preloaded at its header word-0 address (`0x02E80000`) and
`av-cam.bin` at `0x035C6000`. The eMMC image is attached through a fresh qcow2 overlay.

The default build path is versioned and selected from
[`tools/toolchain.json`](../../tools/toolchain.json); `A6400_QEMU_DIR` remains an
explicit override. Setup refuses a different source commit or a conflicting patch.
The 11.1.3 port preserves the old eMMC backend geometry through an explicit
Sony-only compatibility property; it does not resize the preserved disk image.
Prepared captured inputs or the legacy `data/` layout are still required;
neither is supplied by the toolchain upgrade.

State at E0521: kernel → init → all eMMC partitions mounted → 40 kernel modules → av-cam
`entry_main` → `stella`/`DMP_2D` → BusyBox shell on `ttyAM0`. See
[docs/evidence/0521-qemu-a6400-main-firmware-boots-to-avcam.md](../../docs/evidence/0521-qemu-a6400-main-firmware-boots-to-avcam.md).

## Milestone 3: SMP (E0522)

The machine models 4 Cortex-A5 cores (`-smp 1` still works). A CPU0 stub presets GIC SPI targets
and enters the kernel. CPU1–3 wait on the kernel's SRAM mailbox (`0xFE005010`). Timers use the CXD4115
model (adapted from Oein/a5000-emulator), with per-CPU ticks on IRQ 153/155/156/157. `run.sh`
defaults to `-icount shift=0,sleep=on`. See
[docs/evidence/0522-qemu-a6400-smp-four-cores-and-cxd4115-timers.md](../../docs/evidence/0522-qemu-a6400-smp-four-cores-and-cxd4115-timers.md).

Findings, known gaps and the ordered next steps: [STATUS.md](STATUS.md).

Next, at the time of E0522: av-cam's hardware dependencies (no `liro-*` IRQ fires yet): sub-micro link, ADC, front end;
then the Sugilite display pipeline.

Earlier no-peripheral captured-profile startup investigation:
[E0527](../../docs/evidence/0527-qemu-task43-initialization-flag-wait.md) finds
Task 43 in the first display-initialization wait on flag 10, mask 3, with
pattern zero. Enabled IRQs 101/102 never assert; Task 65 is dormant.
Those runs stop at the display/VPH producer boundary, without an injected flag
or assumed sub-micro completion. These addresses do not apply to the historical
packaged input set above. Later device-model and rear-panel progress below is
not negated by that earlier bounded observation.
Before each new blocker, check whether `Oein/a5000-emulator` already solved the CXD90014 equivalent.

## Milestone 4: Captured inputs and qualified waits (E0524)

The sections above this heading describe how to rebuild hash-checked inputs and
how the LIRO observer qualifies Task 43, IRQs 101/102, and Task 65. Keep that
workflow. The device work below uses the same boot.

## Milestone 5: Device models through the viewfinder console (E0525–E0541)

`run.sh` can add `/setting/ulogio.bin` to the per-run overlay (E0525) and can
replay the captured sub-micro page or its verified A/C/B extract (E0527).
Set `ULOGIO=` to skip the overlay addition. The default `ULOGIO` path is a
local ZV-E10 stand-in, not an a6400 capture.

The overlay staging supports `RUN_DIR` paths with spaces. For panel captures,
target VPH head 0 with `screendump /path/panel.ppm vph 0`. VPH head 1 is the
separate HDMI output.

`CAMPIG_ENABLE_READBACK=1` enables the experimental CamPig IRQ enable word
at `0xF3000050` (`-M sony-a6400,campig-enable-readback=on`). It latches the
last value written and resets to zero. The firmware uses a read-modify-write
to enable paths 3 and 2. This option covers the enable word; frame completion
and statistics are still separate research boundaries.

`SGC1_EVENT_A=1` enables the experimental input synchronizer event A
(`-M sony-a6400,sgc1-event-a=on`). It schedules the programmed line compare
on the virtual clock, using a 36 MHz source inferred in E0568. Event A
latches status bit 0 and, when enabled, raises IRQ 35. The experiment
covers the input event and leaves CamPig IRQ 36 and Ydet data unmodelled.

### ILCE-6400 movie stripes

On ILCE-6400 v2.00, a 4K movie programs both CCNR units. Each local
working width is 1984, with a second output base 1920 bytes above the
first. The default local test-image fills overlap. The original guest
observations and a byte comparison are in
[E1300028](https://github.com/AlphaPrism-dev/prism-research/pull/1670).

Add `-M ccnr-movie-stripes=on` to an existing `sony-a6400` invocation
with the ILCE-6400 profile, `movie-codec-hle=on` and an explicit
live-view source. For each matching rising edge, that CCNR unit writes
just its 1920 columns with a row distance of 3840. Both units sample
the same 3840×2160 scene. There is no wait for the other unit and no
change to the interrupt or completion timer. The option defaults off.
It is a startup setting. Use the same setting and source when restoring
a saved VM.

The match requires both active width banks, local geometry, the side,
origin, size and shift controls, and the six observed plane addresses
starting at `0x27000000`. Other layouts retain the existing model.
With no source there is no image write. The row spacing is an
experimental interpretation of these measurements. Physical pixel
packing, chroma and overlap filtering remain unverified. This change
does not make the IMOLA HLE encode these pixels.

#### Inputs and setup

Build the ARM system emulator using the instructions above. Include
`qemu-io` for full-system tests that use the F01 settings overlay.
The qtests require only the built emulator and generated test data.

```sh
export A6400_QEMU_DIR=/path/to/the/built/qemu
python -m unittest discover -s emulators/qemu-a6400/tests -p test_qemu_ccnr_stripes.py -v
```

### Experimental live-view input

Set `LIVEVIEW_SOURCE=bars` to enable Sgc1 raster completion, CamPig/Ydet, and
RC0 DMA. `ramp` selects a different built-in test image; `pgm:/absolute/path`
uses a binary P5 grayscale image with an 8-bit maxval. `none` supplies a
black scene with the models enabled. Leave `LIVEVIEW_SOURCE` unset to keep
the default machine. The two diagnostic switches above are not required
when the live-view model is enabled.

The same test image's luma also goes to the movie frames: when av-cam
kicks the CCNR engine (`0xF3850000`) with a DRAM output plane, the model
writes it there, so the panel shows the image while a movie records
([E0825](../../docs/evidence/0825-ilce-7rm4a-movie-live-view-and-thumbnail-fill.md)).
The CCNR model writes luma only.

#### Experimental 8:1 UYVY thumbnail reduction

On the ILCE-6400 2.00 WBI movie flow, append
`-global cxd90045-aif.vfx-box8=on` to the QEMU arguments to try an
area filter in the final VFX reduction. Preserve the existing
`-icount`, IIF1 and storage settings. The default still samples the
top left pair. No clock option is required.

The option applies only to the observed two-channel transfer on
VFX0 or VFX1 (`0xf30a1000` or `0xf30b1000`). Both controls are 1.
The source has 720 rows of 2,560 active bytes with 1,280 bytes of
padding. The destination has 90 rows of 320 bytes with no padding.
The firmware places it between two 15-row bands in a 160×120 image.
Only active rows are written. The model averages each group of 8×8
luma samples and each group of 8×8 chroma samples independently,
rounding ties up. It checks both RAM spans before copying. The existing
timer supplies the completion only after a successful transfer.

The guest programs steps `0x8000` and offsets `0x3800` on both axes,
consistent with an eight-pixel interval centered at 3.5. The filter
is a model assumption. Selection uses the AIF geometry, not a decoded
VFX coefficient bank. No values are inferred for the physical filter.

In the repeated 4K 30p test, the original point samples produced a
10,253-byte JPEG scan including EOI for a buffer with 10,159 bytes
left. A separate 1280×720 JPEG already fit. With the area model the
small scan occupied 5,928 bytes. The guest wrote the outer and embedded
JPEGs and reacquired the preview resource. The JPEG encoder, tables,
buffer limits, callback path and guest instructions were unchanged.
This tests the thumbnail path. It does not qualify the video clock
or establish that another recording can start.

The CamPig/AIF overlay retains the a5000 model attribution and is licensed
under GPL-2.0-or-later; see [COPYING](COPYING).

From the repository root in WSL, with the rebuilt QEMU and verified
captured boot inputs, use the powered 384-byte sub-micro fixture documented in
[E0651](../../docs/evidence/0651-qemu-a6400-stock-finder-monitor-rear-lcd.md):

```bash
qemu=/path/to/pinned/qemu-checkout
inputs=/path/to/verified/prepared-inputs
micro=/path/to/wbi-powered-submicro-384.bin
work=$(mktemp -d /tmp/a6400-liveview.XXXXXX)
cp -- "$micro" "$work/submicro.bin"
printf '3385ec340e931aa7b7dbb954da99e5b6239174ba90441eb2c905f01bcf5bbda9  %s\n' \
    "$work/submicro.bin" | sha256sum --check &&
A6400_QEMU_DIR="$qemu" A6400_QEMU_DATA_DIR="$inputs" RUN_DIR="$work/run" \
    SUBMICRO_PAGE= SUBMICRO_FRAMES= ULOGIO= \
    EVSEL_LATE_US=500 REAR_CONTROLS=1 REAR_LCD_DIAGNOSTIC=0 LIVEVIEW_SOURCE=bars \
    QEMU_EXTRA="-icount shift=0,sleep=on -M submicro-frames=$work/submicro.bin -qmp unix:$work/qmp,server=on,wait=off" \
    bash emulators/qemu-a6400/run.sh
```

`REAR_CONTROLS=1` idles the active-low EVF eye contact input high so the
firmware can select the rear LCD without the diagnostic overlay. If the
NTSC notice covers the image, dismiss it with the normal rear-center
control (QMP `send-key` with qcode `ret`, 180 ms hold). Verify VPH head 0
and its ch51 luma plane, not just the ch53 overlay.
[E0591](../../docs/evidence/0591-qemu-a6400-first-live-view-frame.md) records
the matched control and chart, fixture provenance and model assumptions.
The RC0 test scaler writes through the guest-programmed DMA descriptor
only after both reader and writer are armed. A visible test image does not
qualify the physical sensor, RAW/color ISP, or mode-sequencer completion.

`tools/a6400_probe.py` boots, waits until a checkpoint appears in
`/proc/snsc_boot_time`, runs shell commands, and stops QEMU.

The overlay adds SIO, GPIO, ADC, the timing-event block, VPH/SYSV, a Sugilite
GPU, SA DSP ID responses, and a P2S writer. Five guest seconds after
`SetContentTarget`, graphic console 0 shows the viewfinder readout (E0536).
In that replay the YUV layer was off. Forcing `isOutputEvf` to return 0 did
not select the rear-LCD skin (E0541). See [STATUS.md](STATUS.md).

### Encode the ILCE-6400 static luma plane

The optional machine property `imola-static-luma=on` samples the
picture selected by the firmware for each H.264 command. It defaults
off. This experiment targets the four observed AVC starts on the
ILCE-6400 profile, HD 60p 50M, 4K 30p 100M and 4K 24p 60M or 100M.
It requires the original row pitch to match the visible width.

[The ARM comparison](https://github.com/AlphaPrism-dev/prism-research/pull/1670)
and [the MIPS receiver study](https://github.com/AlphaPrism-dev/prism-research/pull/1648)
place the descriptor pointer at picture command +0x10. The next
indirection yields a plane from the observed movie ring. The model
checks the channel pool, descriptor, picture ordinal and frame extent.
Only the measured luma path is consumed. Chroma is neutral (128).
The last visible HD line extends through the coded padding.

With the optional [cold allocator](https://github.com/AlphaPrism-dev/emulators/pull/21)
enabled, group zero has its own measured OPA pool at `0x81e8ea00`.
The first picture descriptor is at `0x81e8fa00` after the four
start reservations. The same channel, pointer alignment, plane,
ordinal and scene checks apply. With the ordinary allocator, a
group-zero picture fails even if the command and descriptor agree.

An intra slice uses an exact vertical or horizontal prediction where
possible and literal I_PCM blocks elsewhere. Deblocking is disabled
in this mode. If an intra picture exceeds the nominal byte target,
later pictures use correspondingly less filler. The ordinary P and
B slices use skipped blocks. The model checks the entire input
against the first successfully written plane before each later
picture. The reference digest survives VM save and restore.

Invalid descriptors, a changed scene or more than 1,024 literal
blocks in one picture stop publication. With `codec-report` enabled,
the reason appears in a `luma_rejected` event. Use a fresh recording
after a rejection. Motion, chroma input, noise reduction, hardware
quantization and physical transfer timing remain outside this model.

#### Inputs and setup

Build the ARM emulator and both image tools as above. With the
existing ILCE-6400 recording inputs, add these arguments at startup.
The [CCNR change](https://github.com/AlphaPrism-dev/emulators/pull/24)
is required for the full-width 4K bars experiment. An isolated qtest
can also provide its own test plane without CCNR.

```sh
"$A6400_QEMU_DIR/build/qemu-system-arm" "${boot_args[@]}" \
    -M sony-a6400,movie-codec-hle=on,liveview-source=bars,imola-static-luma=on \
    -global cxd90045-imola.codec-limits=on \
    -global cxd90045-imola.gop-fidelity=on
```

For the combined 4K run also pass `-M ccnr-movie-stripes=on`.
Keep the same options on snapshot restore. The [collector and timeline
checks](https://github.com/AlphaPrism-dev/prism-research/pull/1660)
cover the menu and closed MP4. Run the tests from this repository
with the research checkout on the Python path. FFmpeg enables the
two independent decoder tests. The test data are constructed locally.

```sh
export A6400_QEMU_DIR=/path/to/the/built/qemu
PYTHONPATH=/path/to/prism-research python -m unittest discover \
    -s emulators/qemu-a6400/tests -p test_qemu_imola_static_luma.py -v
```

## USB and sensor diagnostics

These diagnostics run offline against the ILCE-6400 main firmware. Prepare
captured inputs using the workflow above. The E0579 boot set already contains
`ulogio.bin`, so its runs use `ULOGIO=` to skip the launcher's optional copy.

- Rebuild the board overlay and set `P2S_TRACE=1` before running `run.sh`.
  The console records up to 64 accepted starts and their modeled completion
  or reset. Each start includes the raw transfer config, mode, and low bytes
  of the 112 staging words at `0xF3C00340–0xF3C004FC`. The staging words can
  retain bytes from previous transfers. Use the trace to compare guest
  programming with the IMX284 tables in [E0578](../../docs/evidence/0578-a6400-open-gate-3-2-recording-feasibility.md).
- `tools/handover_guard.c` (E0638) checks the ARMv7 cache/MMU teardown before a
  kexec-style jump. Build it like the DWC3 observer below, using
  `-I "$A6400_QEMU_DIR/include/plugins"`, then add
  `-plugin /abs/handover_guard.so,entry=0xADDR,exit=1 -d plugin -D guard.log`.
  `tests/test_qemu_handover_guard.py` builds it with `tools/handover_payload.S`.
  Add `,dma=/abs/qemu-a6400/tools/handover_dma_contracts.txt` for the DMA
  quiescence check (E0639).
- Build the DWC3 observer against the QEMU 10.1 plugin API and append
  `-plugin /absolute/path/dwc3_trace.so` to your `QEMU_EXTRA` options.
  It records guest PC, physical register, access direction, width and
  value for matched accesses from the ILCE-6400 kernel. The footer reports
  counts and truncation per core. Preserve the default `-icount` option
  when comparing to the E0579 replay.

```bash
# Run from the project root with A6400_QEMU_DIR set to the QEMU checkout.
gcc -std=c11 -Wall -Wextra -Werror -Wno-unused-parameter -fPIC -shared \
    $(pkg-config --cflags glib-2.0) -I "$A6400_QEMU_DIR/include/qemu" \
    emulators/qemu-a6400/tools/dwc3_trace.c -o /tmp/dwc3_trace.so
```

Current boot observations and the next USB and sensor boundaries are recorded
in [E0579](../../docs/evidence/0579-qemu-usb-and-sensor-observation.md).

### Virtual USB cable

Launch with `USB_VBUS_TEST=1` and a local `-qmp` socket in `QEMU_EXTRA`.
After the guest has started, send `qmp_capabilities` and set the cable
state. Use `false` to disconnect.

```json
{"execute":"qom-set","arguments":{"path":"/machine","property":"usb-vbus","value":true}}
```

The guest's FUSB handler reads the new status on IRQ 230. The experiment
starts disconnected and resets to disconnected. DWC3 gadget transactions
remain the next boundary. See [E0580](../../docs/evidence/0580-qemu-usb-vbus-interrupt.md).
