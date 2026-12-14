# Run the FX2 emulator with your own camera

`sony-fx2` is a QEMU machine that boots the **unmodified** Sony ILME-FX2 firmware on a Mac. It reaches the
camera's own UI and live view, and it records MP4 files onto an emulated SD or CFexpress card.

## Read this first

- **You need your own Sony ILME-FX2.** The emulator only runs FX2 firmware, and it needs a settings file read
  from a real FX2 body. The steps on this page work only with that camera. Another camera (an A7 IV, an FX3, an
  a6700 ...) will not boot as it is, and no setting switches it. You can still try: give your AI assistant the
  starter prompt in [PORTING_WITH_AI.md](PORTING_WITH_AI.md), which lists the exact FX2-specific values it must
  find again for your body. That is research, not a recipe.
- **This repo ships no Sony firmware and no camera data.** You supply both. Never publish them, never commit
  them, and never share images, snapshots or memory dumps made from them (see [Legal and privacy](#legal-and-privacy)).
- **Tested with FX2 body firmware 1.01 only.** Every firmware address in the scripts and plugin options was
  found on 1.01. Another version will very likely need new values [inference: not tried].
- **Tested on macOS (Apple Silicon) only.** The scripts use `sed -i ''`, `cp -c`, `hdiutil` and `diskutil`.
  Linux is not tested.
- **The picture is not real.** There is no sensor, ISP or hardware encoder model. Every recorded frame is a
  flat gray stand-in stream (see [What works](#what-works-and-what-does-not)).

Placeholders below: `<repo>` = your checkout of this repository, `~/fx2-work` = the work folder the harness
scripts expect, `<Q>` = the QEMU tree (`$FX2_QEMU_DIR`, default `~/sony-fx2-qemu-11.1.3`).

**Order to follow.** The two inputs below are described first, but do the work in this order: Step 0 (tools, it
installs the `git`, `mtools` and Python the inputs need), then input 1 (firmware), then Steps 1-3, then input 2
(`Backup.bin`), then Steps 4-6. Steps 1-3 do not need `Backup.bin`, so you can check your setup before you deal
with it.

## What you need

| Input | Where it comes from | Where it must go | Can you share it? |
| :--- | :--- | :--- | :--- |
| FX2 firmware update (`BODYDATA.DAT`) | Sony's public FX2 System Software download | unpacked to `<repo>/firmware/extracted_FX2_BODYDATA/` | No (Sony's) |
| Settings backup `Backup.bin` | read from **your own** camera's `/setting` | `<repo>/firmware/Backup.bin` | No (personal) |
| eMMC image | built by `tools/build_emmc_fixture.py` from the two above | `<repo>/artifacts/qemu-fx2/emmc-fixture.img` | No (contains both) |
| QEMU 11.1.3 + patches | built by `setup-qemu.sh` | `<Q>` | Patches and source: yes |
| Plugin `libcp_responder` | built by `plugins/build.sh` | `~/fx2-work/libcp_responder_cur.dylib` | Yes |
| SD card image, stand-in stream, thumbnails, `msg_2040.bin` | made locally (commands below) | `~/fx2-work/` | Yes (synthetic) |

### 1. The firmware update

- **What:** Sony's official ILME-FX2 System Software update, version **1.01**. The repo was built against
  this exact file:

  | File | Size (bytes) | SHA-256 |
  | :--- | ---: | :--- |
  | `BODYDATA.DAT` (Ver. 1.01) | 891,221,472 | `7c12d1e46abcb89b111fb87271a937107344b862cf74ca593581c1817a3f9c9a` |

  Check yours before you unpack it: `stat -f %z BODYDATA.DAT` and `shasum -a 256 BODYDATA.DAT` must print the
  same values. Its unpacked `config.yaml` also shows `crypterName: CXD90057_k8`, `model: 0x50040002` and fdat
  `version: '1.01'`.
- **Where:** Sony's support site, page "ILME-FX2 System Software Update Ver. 1.01" in the ILME-FX2
  downloads list (for example
  [sony.ca](https://www.sony.ca/en/electronics/support/interchangeable-lens-camcorders-ilme-series/ilme-fx2/software/00368377)
  or [sony.co.in](https://www.sony.co.in/electronics/support/interchangeable-lens-camcorders-ilme-series/ilme-fx2/software/00368376);
  the page number differs by region, and the FX2B has its own page with the same file). Sony lists it as
  Version 1.01, size 891 221 472 bytes, released 2025-11-05 [one region writes 11-05-2025, so the day/month
order is not confirmed]. It is the memory-card update: the download
  is the single `BODYDATA.DAT` file itself, not an installer or archive (the listed size is exactly the size
  above). Sony's Creators' App can also update the camera, but it gives you no file, so use the web download.
  [Checked 2026-12-12 through search results; Sony's pages refused a direct fetch, so the page text was not
  read in full.]
- **If Sony offers a newer version:** on 2026-12-12 Ver. 1.01 was the newest one listed. Sony's camera pages
  normally list only the current version, so once a newer one appears, 1.01 will most likely no longer be offered
  [inference: not observed yet]. The steps on this page will then not work with the newer file: the hash
  check above fails, and every firmware address in `run.sh`, the harness and the plugin options is for 1.01,
  so the boot will stop or go wrong somewhere. Finding the new addresses is a porting job (see
  PORTING_WITH_AI.md, which applies to a new firmware version as much as to a new body). Where to get an
  old version, and whether to downgrade a camera, are out of scope for this guide. You do not need to
  change your camera's firmware for the emulator, because it boots the file, not the camera. Whether a
  `Backup.bin` read from a camera on a newer version still works with 1.01 is [not traced].
- **Unpack** with upstream [ma1co/fwtool.py](https://github.com/ma1co/fwtool.py). The repo used commit
  `3955d78` (2026-10-09), whose `fwtool/sony/fdat.py` has the `CXD90057_k8` crypter, so no fork is needed.
  `/fwtool.py/` and `/firmware` are git-ignored.

  ```sh
  cd <repo>
  git clone https://github.com/ma1co/fwtool.py.git fwtool.py
  python3 -m venv .venv && . .venv/bin/activate               # .venv is git-ignored; Homebrew Python refuses global pip installs
  python3 -m pip install -r fwtool.py/requirements.txt        # pycryptodomex, pyyaml (and pyinstaller)
  mkdir -p firmware && cp /path/to/BODYDATA.DAT firmware/FX2_BODYDATA.DAT
  python3 fwtool.py/fwtool.py unpack -f firmware/FX2_BODYDATA.DAT -o firmware/extracted_FX2_BODYDATA
  ```

  The output folder name matters: `run.sh` and `build_emmc_fixture.py` hard-code
  `firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked/`. There is no environment variable for it.
  (In a checkout of [AlphaPrism-dev/prism-research](https://github.com/AlphaPrism-dev/prism-research),
  `python3 -m tools.research.unpack_firmware <file>` wraps the same fwtool call and names the folder
  `firmware/extracted_<file name without extension>`, so it gives the same folder if the file is named
  `FX2_BODYDATA.DAT`. Run it with `-m` from that checkout's root, then move the folder into `<repo>/firmware/`.)
- **Check** that these files exist after unpacking (`run.sh` reads the kernel, initrd, dtb, kemco.txt and
  av-cam.bin; `build_emmc_fixture.py` reads partinf.conf, the five partition images and `nflasha15_unpacked/lib`):

  ```sh
  F=firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked
  ls $F/0700_part_image/dev/nflasha3_unpacked/{vmlinux.bin,initrd.img,av-cam.bin} \
     $F/0800_appli/setting/{cxd90057.dtb,kemco.txt} $F/0300_partconf/partinf.conf \
     $F/0700_part_image/dev/nflasha{3,5,7,8,15} $F/0700_part_image/dev/nflasha15_unpacked/lib/libBTUtils.so
  ```

  That fwtool also writes the `nflashaN_unpacked/` folders is inferred from its code and the folder layout;
  if they are missing, unpack the FAT image `nflasha3` yourself (for example with `mcopy -s -i`).

### 2. The settings backup `Backup.bin` (from your own camera)

- **What:** the camera's settings store (`/setting/Backup.bin`, a "BK4" record; bytes `0xC..0xE` are `BK4`).
- **Why it is required:** the firmware's `backup.ko` does not read the file. It maps the RAM copy that the
  bootloader leaves at PA `0x404000000`. If that RAM is empty, `backup_init` fails, nine drivers that use it fail
  after it, `im.elf` crashes and the UI never comes up (STATUS.md, "Next blockers" and Milestone 6). The update ships no
  template, and the repo found no way to make one: "Needs the camera's real /setting/Backup.bin (not fabricated)".
  `run.sh` loads it into RAM; `build_emmc_fixture.py` also copies it into the image's `/setting`.
- **Size:** the repo's copy is exactly 2 MiB (the record cut at 0x200000). A later read of the camera's
  `/setting` had a 2,509,712-byte `Backup.bin`: same BK4 record and header, but 1577 settings bytes differ in the
  first 2 MiB. Loading the full file did not change the results (STATUS.md, "Real eMMC partitions from the camera").
- **How the repo's own copy was read off an FX2 (firmware 1.01):** with the FX2 open gate test kit
  ([ArcaneLantern/fx2-open-gate-test](https://github.com/ArcaneLantern/fx2-open-gate-test)), which talks to the
  camera over USB in Sony's service mode. The kit has a read-only "batch" mechanism: it uploads one small helper
  library (pinned by SHA-256) to the camera's RAM, the helper writes a result file in RAM, the kit reads the result
  back and deletes the helper. Nothing is written to the camera's flash. The read-only step for this is `backup_dump` (kit pull request
  [ArcaneLantern/fx2-open-gate-test#35](https://github.com/ArcaneLantern/fx2-open-gate-test/pull/35); until it is
  merged, use that pull request's branch of the kit):
  - camera on STILL, USB Connection Mode Mass Storage, then `macos/backup_dump.command` (Windows:
    `windows\backup_dump.cmd`). It sends one small read-only helper library, reads `/setting/Backup.bin` whole
    (the file is about 2.5 MB; the step reads up to 4 MB) and deletes the helper again;
  - the kit saves `Backup.bin` in the newest `windows/camera_private/CT6_<time>_fx2_backup/` folder, with its size
    and SHA-256 in the report. Copy it to `<repo>/firmware/Backup.bin`.
  - It ran on one FX2 1.01 (PAL) on 2026-12-14 and gave the whole 2,509,712-byte file in one connection.
  Read the kit's README and safety notes first: service mode on a real camera is your own risk.
- **Other routes in prism-research (other bodies, never run on an FX2):** STATUS.md ("Real eMMC partitions from the
  camera") also uses a later read-only dump of the camera's `/dev/cnflashaN` partitions made with the same kit.
  - [`tools/research/a6700_jiritsu_dump.py`](https://github.com/AlphaPrism-dev/prism-research/blob/main/tools/research/a6700_jiritsu_dump.py) (prism-research): reads whole partitions, including `nflasha2` (`/setting`), from a
    running **ILCE-6700** through service mode ([E9201](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/9201-a6700-camera-partition-capture-via-jiritsu.md)).
    If you get an `nflasha2` image this way, copy the file out of it with
    `mcopy -i nflasha2.img ::/Backup.bin <repo>/firmware/Backup.bin` [not run on an FX2].
  - [`tools/research/backup_camera.py`](https://github.com/AlphaPrism-dev/prism-research/blob/main/tools/research/backup_camera.py) (prism-research): an **a6400** tool (Sony-PMCA-RE service mode,
    `getBackupPresetData`). Whether it works on the FX2 is not known.

  Both enter Sony service mode on a real camera. Read the evidence record and the tool first, and only go ahead
  if you accept the risk. If you find a safe read-only FX2 route, please document it.
- Keep the camera's own file unchanged. The scripts edit a temporary copy (next section).

#### The Backup bytes the scripts change

These are file offsets inside **this** firmware's BK4 record. The scripts check the old byte first and stop
with an error if it is not what they expect. That is on purpose: a different firmware may place the setting
elsewhere.

| Offset | Setting (Backup id) | Edit | Who does it |
| :--- | :--- | :--- | :--- |
| `0x7C703` | Bluetooth (`0x019e0012`) | 1 -> 0. With no Bluetooth chip, "on" causes a random "System Error" in ~40% of boots | `BACKUP_BT=off` in `run.sh`; always in `snap.sh save` and `rtcrun_ev.sh` |
| `0x955AC` | File Name Format (`0x02cf02a1`) | -> 0 (Standard). With "Camera ID + Reel", REC is blocked | `BACKUP_XAVCS_NAMING=standard`; `fb.sh`, `fb4.sh`, `snap.sh save` |
| `0x6686e` | Auto Power Off disable (`0x920000`) | 0 -> 1, by hand on a copy | optional, for long idle runs |

If your camera already has Bluetooth off, `BACKUP_BT=off` stops with "unexpected byte in this backup image".
Then use `r4/fb4.sh` with `BTOFF=0` (below), or switch Bluetooth on in the camera before you read the file.

## Step by step

### Step 0: install the tools (once)

```sh
xcode-select --install                       # C compiler for QEMU and the plugin
brew install qemu ninja pkgconf mtools ffmpeg git
```

- `qemu` brings glib, pixman and `qemu-img`; `mtools` is needed by `build_emmc_fixture.py`; `ffmpeg`/`ffprobe`
  by the thumbnail and clip checks.
- Python 3.11 or newer. The emulator tools and the harness steps on this page use only the standard library
  (two analysis scripts, `harness/analysis/dz.py` and `setters.py`, also need `capstone`; no step here runs them).
- `run.sh` calls `timeout`. It is in `/usr/bin` on recent macOS. If yours lacks it, `brew install coreutils`
  and put its `gnubin` folder on `PATH` [assumption].
- Free disk: about 2 GB for the eMMC image, about 2 GB per snapshot, a few GB for QEMU. A host with 10 GB free
  stalled batch runs (STATUS.md). Run one emulator at a time.

### Step 1: build QEMU (once; needs network once)

```sh
<repo>/emulators/qemu-fx2/setup-qemu.sh
```

It clones QEMU v11.1.3 into `${FX2_QEMU_DIR:-$HOME/sony-fx2-qemu-11.1.3}`, applies every `patches/*.patch`
(it stops on a conflict), copies `qemu-overlay/hw/arm/sony_fx2.c` in, adds the Kconfig and meson entries and
builds `<Q>/build/qemu-system-aarch64`. Build time was not measured.

STATUS.md also uses a second tree, `~/sony-fx2-qemu-cfx` (a copy with the NVMe patch, for CFexpress).
`setup-qemu.sh` now applies that patch too, so one tree should do [inference: not run from a fresh tree]. `run.sh`,
`snap.sh` and `r2/fb.sh` take your tree (`FX2_QEMU_DIR` or the script argument). But most other `snap_*.sh` scripts
(`snap_cfa.sh`, `snap_cfx.sh`, `snap_menu.sh` and others) set `FX2_QEMU_DIR=$HOME/sony-fx2-qemu-cfx` themselves and
ignore yours; only `snap_menu_m14.sh` keeps a value you pass. For those, edit that line or make
`~/sony-fx2-qemu-cfx` a symlink to your tree [assumption: not tried].

### Step 2: build the plugin

```sh
<repo>/emulators/qemu-fx2/plugins/build.sh   # writes plugins/build/libcp_responder.dylib
```

The plugin stands in for the FX2's companion chip, which is not emulated. It builds against `<Q>/include/plugins`,
so build QEMU first. `plugins/build/` is git-ignored and empty in a fresh checkout.

The dylib behind the last recorded runs was built by hand from the same source (harness/README.md, Milestone
14b), not by `build.sh`. That a `build.sh` build behaves the same is [inference: same `cp_responder.c`, not
compared byte for byte].

### Step 3: first check, boot to a shell

```sh
cd <repo>/emulators/qemu-fx2
FX2_SHELL=1 TIMEOUT=0 ./run.sh
```

This only needs the unpacked firmware. The saved capture (`boot-shell.log`, 1 CPU) reached the prompt at guest
time 29.5 s; wall time was not recorded. You should get a BusyBox prompt and `uname -a` should print
`Linux (none) 4.9.337-scel ... aarch64`. Quit QEMU with `Ctrl-A` then `X`. If this fails, the firmware files
are wrong or missing; fix that before going on.

With no eMMC image yet, `run.sh` creates a blank sparse 8 GB `artifacts/qemu-fx2/emmc.img` (git-ignored). It
uses almost no disk; delete it whenever you like.

### Step 4: build the eMMC image (once, and again whenever Backup.bin changes)

```sh
cd <repo>
python3 emulators/qemu-fx2/tools/build_emmc_fixture.py --no-bluetooth
```

- Put `firmware/Backup.bin` in place first. The script copies it into `/setting` only if it exists, and says
  nothing if it is missing (check the manifest: partition `nflasha2` gets an `extra` entry).
- Writes `artifacts/qemu-fx2/emmc-fixture.img` (two 4 MiB boot partitions + 4 GiB sparse user area, about 1.6 GB
  on disk) and a `.json` manifest. The manifest holds absolute paths on your machine. Both are git-ignored.
- `--no-bluetooth` makes the Bluetooth logger NULL-safe in the image's copy of `libBTUtils.so`. The image the
  recorded runs used was built with it (its manifest), and the runs also set `BACKUP_BT=off`; use both.
  `--no-companion-ufp` exists but was not used.

### Step 5: make the work folder `~/fx2-work`

The harness scripts **hard-code `~/fx2-work`** (`cd ~/fx2-work`). They have no `FX2_WORK` variable (only
`tools/make_streams.sh` reads one, so keep it unset or pointing at `~/fx2-work`). When the
scripts run as copies there, set `FX2_REPO=<repo>` so they find `run.sh` and the eMMC image.

```sh
mkdir -p ~/fx2-work && cd ~/fx2-work
cp -R <repo>/emulators/qemu-fx2/harness/. .
mkdir -p clones snaps es_match

# plugin: delete first, then copy. Overwriting in place makes macOS kill QEMU ("Code Signature Invalid").
rm -f libcp_responder_cur.dylib
cp <repo>/emulators/qemu-fx2/plugins/build/libcp_responder.dylib libcp_responder_cur.dylib

# synthetic notify 0x2040 message used by lpatch= (harness/notes/payload_2040.md). *.bin is git-ignored,
# so it is not in the checkout; this makes the same 1784 bytes.
python3 -c "d=bytearray(0x6f8);d[0:4]=b'\x06\x00\x40\x20';d[0x42c]=1;d[0x678]=0x3c;d[0x67c]=1;open('msg_2040.bin','wb').write(d)"

# stand-in video streams (mcsim= files) for every recording mode the harness names, about 1 min
<repo>/emulators/qemu-fx2/tools/make_streams.sh

# stand-in thumbnails (ffmpeg): thm/main.jpg and thm/small.jpg
./make_thm.sh
```

`make_streams.sh` writes 21 stand-in streams with `tools/mcsim_es.py`, under the names the harness scripts and
option files use: `es_match/h422_l51.bin` for the default mode (XAVC S 4K 25p 140M 4:2:2, level 5.1), plus
`mcsim_es.bin`, `esi/`, `esi422/`, `eshevc/` (for example `eshevc/h420.bin`, which `hs_opts.txt` names),
`esfhd/`, the rest of `es_match/`, `es_modes/`, `r2c/si_*.bin` and `r3/runs2/`. The script lists each file with
its `mcsim_es.py` arguments. It writes into `$FX2_WORK` if set, otherwise `~/fx2-work`. `mcsim_es.py` is
deterministic, and all 21 outputs were checked byte-identical to the files in the author's work folder
(`CHECK=<dir>` compares against another folder). No ffmpeg, x264 or x265 is needed. The per-mode tables are in
STATUS.md, "Recording-mode table" and "Milestone 14". Two kinds of files are not streams and are still not
made by any step: the per-mode option files that `m14_queue.sh` passes (`es_match/opts_*.txt`,
`modes/o_*.txt`), and the Annex B copies (`*.264`, `*.265`, `*.hevc`) in the author's folders, which no
harness script reads. Some harness scripts are also named differently in the original work folder
(`m14_run.sh` was `m14/run.sh`, `modes_run.sh` was `modes/run.sh`; see harness/README.md); scripts that call
the old names, such as `r2/queue2.sh`, need those paths fixed first.

**SD card image `card-mbr.img`.** The camera wants a 32 GiB card with an MBR and one exFAT partition (an empty
image, or exFAT with no partition table, gives `MOUNT_ERR`). `tools/make_card.sh` makes one on macOS:

```sh
cd ~/fx2-work
<repo>/emulators/qemu-fx2/tools/make_card.sh card-mbr.img
./readcard.sh card-mbr.img                  # should list an empty volume
```

The script makes a sparse 32 GiB file, writes the MBR itself (one entry: type 7, start LBA 0x800, to the end of
the file), attaches the file with `hdiutil -nomount`, checks with `hdiutil info` that the device it got back is
this file, formats partition 1 with `newfs_exfat -c 64 -v FX2MBR` and detaches. It never runs `diskutil` or
`fdisk` on a disk. Result: 512-byte sectors, 32 KiB clusters, FAT at 2048 sectors (8192 long), cluster heap at
10240, 1,048,384 clusters, one FAT, label `FX2MBR`. This is the same layout as the card image used in the
author's runs, byte for byte, except the volume serial (fixed in the script; `SERIAL=0x...` changes it), the boot-region checksums that
depend on it, and a
`.fseventsd` folder that macOS added to the author's image when it was mounted once. `fsck_exfat -n` finds it
clean. `hdiutil attach` prints a deprecation warning on recent macOS; it still works. The camera creates
`PRIVATE/M4ROOT` and its database on the first boot.

Your folder now holds:

```
~/fx2-work/
  libcp_responder_cur.dylib  card-mbr.img  msg_2040.bin
  es_match/  es_modes/  esi/  esi422/  eshevc/  esfhd/  mcsim_es.bin   (stand-in streams)
  thm/main.jpg  thm/small.jpg
  clones/  snaps/
  rtcrun_ev.sh  keyrun_ev.sh  snap.sh  readcard.sh  verify_clip.sh  qmpc.py  avcc_check.py  hvcc_check.py
  args_pcidone.txt  menu_extra14.txt  ...  r2/  r4/  ...   (the rest of harness/)
```

### Step 6: boot, live view, REC, read the card, check (one command, about 5.5-7.5 min)

This is the full-boot recipe listed as DONE in STATUS.md ("Final status (round 4)"):

```sh
cd ~/fx2-work
export FX2_REPO=<repo>
NOSINK=1 MCCMD=0:1:3:4 W3=200 r2/fb.sh t1 $HOME/sony-fx2-qemu-11.1.3
cat t1/verify.txt
r4/pass.sh t1 es_match/h422_l51.bin sony-fx2-qemu-11.1.3
```

`$HOME/sony-fx2-qemu-11.1.3` is the default QEMU tree. If you built QEMU elsewhere, put your `FX2_QEMU_DIR`
there, and give `r4/pass.sh` a part of that path as its last argument. The same applies to Step 7.

What `r2/fb.sh <tag> <QEMU tree>` does (through `rtcrun_ev.sh` and `keyrun_ev.sh`):

1. **Boot.** Copies the eMMC image and the card to `clones/`, and starts `run.sh` with 4 CPUs, 4 GiB guest RAM,
   `-accel tcg,thread=single`, the opt-in device models
   (`-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on,gpe-sprite=on,adc-model=on,gpio17-model=on,sd-slot=on`),
   a QMP socket and the plugin with `args_pcidone.txt` plus the REC options. It applies `BACKUP_BT=off` and
   `BACKUP_XAVCS_NAMING=standard` to a temporary copy of `Backup.bin`.
2. **Live view.** Waits for the console line `rep_shooting -> scr0132_0001` (70-110 s after start in the six
   passing `fb.sh` runs; the script gives up waiting after 200 s).
3. **Movie mode.** Presses C1 (`gpio17-in 0x304000`; the plugin's `keymap=` turns it into the movie-mode switch),
   waits `W1` (20 s) and for the "movie ready" signs (`+35a40a8 ... x0=30` twice in `cp.log` and `scr0008_0003`).
4. **REC.** Presses HOME (`0x144000`; `keymap=` turns it into REC), waits `W2` (20 s), presses it again to stop,
   waits `W3`. **Always pass `W3`**: the default in `fb.sh` is 120.
5. **Card.** Attaches the card copy read-only, copies the MP4, XML and JPG files to `t1/card/`, deletes the copies.
6. **Check.** `r2/check.sh` writes `t1/verify.txt`. `r4/pass.sh` prints one PASS / NOT PASS. PASS needs:
   MEDIAPRO duration = video packets = the plugin's encoder-stop count, zero ffmpeg error lines for the video,
   the audio and the thumbnail JPG, the avcC header equal to the stand-in stream (which must be the `mcsim=` file
   in `con.log`), frame 0 mid-gray (YAVG 512 or 128), no SEGV/assert, and `captureFps` 25.00p (pass a 4th
   argument such as `30000/1001` for NTSC). The third argument is a substring of the QEMU path that must appear
   in `con.log` line 1.

Outputs in `~/fx2-work/t1/`: `con.log` (serial console), `cp.log` (plugin), `card/C0001.MP4` and its XML files,
`verify.txt`, screen surfaces `step*.raw` (convert with
`python3 <repo>/emulators/qemu-fx2/tools/gpe_surface_png.py t1/step1.raw step1.png`). A clip is about 67 MB.
The folder also holds guest RAM dumps `klog*.bin` and `tmon*.bin`: do not share them.

Expect to retry: every full-boot recipe was run once or a few times, and full boots are fragile (`r2/fb.sh` on
the cfx tree passed 3 of 6 boots over rounds 3 and 4). This exact command passed once on each tree. Timings from
the six passing `fb.sh` runs: 331-435 s wall in total (`wall seconds` in `t1.out`).

**Bluetooth already off in your Backup:** use `r4/fb4.sh`, which has `NOSINK=1` and `MCCMD=0:1:3:4` built in:

```sh
BTOFF=0 W3=200 r4/fb4.sh t1 $HOME/sony-fx2-qemu-11.1.3     # BK=<image> picks another Backup file
```

### Step 7 (optional): snapshots for fast repeats

```sh
cd ~/fx2-work && export FX2_REPO=<repo>
FX2_QEMU_DIR=$HOME/sony-fx2-qemu-11.1.3 ./snap.sh save s1          # boot, C1, savevm "prerec" (about 210 s)
FX2_QEMU_DIR=$HOME/sony-fx2-qemu-11.1.3 ./snap.sh load s1 t2 \
  ",mcsim=$HOME/fx2-work/es_match/h422_l51.bin,mcahead=40,mcthm=$HOME/fx2-work/thm/main.jpg@$HOME/fx2-work/thm/small.jpg"
```

- `save` uses `<repo>/firmware/Backup.bin` and always makes both byte edits. The snapshot lives in `snaps/s1/`
  (qcow2 overlays plus the edited `backup.bin`).
- **Bluetooth already off in your Backup:** `snap.sh save` stops with an `AssertionError` (it expects the byte
  at `0x7C703` to be 1). No snapshot script has a `BTOFF=0` switch: **not scripted yet.** A workaround
  [not run]: make a copy with that byte set to 1 and pass it as `BACKUP_SRC=<absolute path>` to
  `snap_shut.sh save` (same as `snap.sh save`, plus `BACKUP_SRC`). The script sets the byte back to 0, so the
  guest still sees Bluetooth off.
- `load` resumes it, presses REC, waits `W2` (30), stops, waits `W3` (20) and copies the card files to
  `t2/card/` (about 1 min). Check it with `r2/check.sh t2 es_match/h422_l51.bin`.
- `snap.sh` adds no `mcsim=` by itself, so pass the stream options as the third argument as above, or the
  contents of `menu_extra14.txt` with `$HOME` filled in (`"$(sed "s|[$]HOME|$HOME|g" menu_extra14.txt)"`, as
  the harness scripts do; snapshot loads only). The exact command lines behind the DONE snapshot clips
  are the `m14_run.sh` / `snap_menu_m14.sh` variants in `harness/README.md`; the line above is a reduced form
  [not run in exactly this form].
- A snapshot is tied to the exact QEMU build, plugin, eMMC image and Backup. Rebuild one and the old snapshots
  may no longer load. Snapshots hold decrypted firmware and your settings in guest RAM: never share them.
- CFexpress instead of SD: `snap_cfa.sh` (needs the NVMe patch; see harness/README.md).

## Environment variables

`run.sh`:

| Variable | Default | Meaning |
| :--- | :--- | :--- |
| `FX2_QEMU_DIR` | `~/sony-fx2-qemu-11.1.3` | QEMU tree |
| `MEM` / `SMP` | `4G` / `4` | guest RAM / CPUs (the rc scripts pin threads to CPU 3) |
| `TIMEOUT` | `60` | seconds, `0` = none |
| `QEMU_EXTRA` | `-accel tcg,thread=single` when SMP>1 | extra QEMU options |
| `EMMC`, `EMMC_FMT` | the fixture, `raw` | eMMC image and format (`qcow2` for snapshot overlays) |
| `BACKUP` | `<repo>/firmware/Backup.bin` | Backup image; `none` skips it. A missing file you named is an error; if the default file is missing, it boots with no Backup |
| `BACKUP_BT=off`, `BACKUP_XAVCS_NAMING=standard` | off | byte edits on a temporary copy (table above) |
| `AVCAM` | `nflasha3_unpacked/av-cam.bin` | LIRO table loaded at PA `0x401000000`; `none` skips it |
| `FX2_SHELL=1` | off | `init=/bin/sh` |
| `APPEND`, `DEBUG`, `TRACE` | empty | extra kernel cmdline, `qemu -d`, `qemu -trace` |
| `FX2_GPE_DUMP` | unset | file that receives the 640x480 UI surface |

Harness: `FX2_REPO` (set it for copies in `~/fx2-work`), `W1`/`W2`/`W3` (waits after the keys), `MAX` (run time
limit), `NOSINK`, `MCCMD` (fb.sh), `BK`, `BTOFF`, `ES`, `MCFPS`, `CFA` (fb4.sh), `BACKUP_SRC` (absolute path, in
the `snap_cfa*` / `snap_shut*` scripts). Keys are sent with `tools/fx2_key.py <qmp.sock> gpio17-in <value> [hold]`;
released is `0x344000` (`0x244000` with a CFexpress card in).

## What works and what does not

From STATUS.md, "Final status (round 4)". Details and evidence for each line are there.

**Works**

- Boot of the stock firmware to the UI, live view, movie mode, REC and an MP4 that passes the clip check.
- Clips from snapshot loads on CFexpress and SD, PAL and NTSC, XAVC S, S-I and HS (S-I on CFexpress only).
- Full boot with REC, no snapshot (SD, PAL 25p, 4K 140M 4:2:2), with the command in Step 6. Fragile, see below.
- Auto Power Off understood and avoided. TC/UB display types 0, 1 and 2.
- Opt-in real-time speed for snapshot loads (`-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on`).
  Full boots under `thread=multi` are not safe.

**Does not work yet**

- No real image: every frame is the gray `mcsim=` stand-in. SPS fields and bitrates are not the camera's.
- The TC/UB overlay and the thumbnail are plugin stand-ins (`cpwidget=`, `mcthm=`); the companion chip is not emulated.
- XAVC S-I on SD is refused (the emulated SD card reports 240 Mbps; S-I needs about 600).
- No second REC in one session; S-I DCI 4K does not record; FHD 119.88p stops after about 16 s.
- Full boots run out of osal messages at guest 219-335 s, and REC timing in a full boot is fragile.
- Nothing is checked against a real camera's output.

## Troubleshooting

| Symptom | Cause and fix |
| :--- | :--- |
| `Build QEMU first` | `FX2_QEMU_DIR` points at a tree with no `build/qemu-system-aarch64`. Run `setup-qemu.sh` or fix the path. |
| `missing input: .../vmlinux.bin` (or dtb, kemco.txt) | Firmware not unpacked to `firmware/extracted_FX2_BODYDATA/`. See [The firmware update](#1-the-firmware-update). |
| `patch conflicts: ...` in setup-qemu.sh | The tree is not a clean v11.1.3. Use a new `FX2_QEMU_DIR`. A tree patched by an older `setup-qemu.sh` has no `<Q>/.sony-fx2-patches`: list the patch file names in it, one per line, and run again. |
| `BACKUP_BT/BACKUP_XAVCS_NAMING: unexpected byte in this backup image` (or a Python `AssertionError` in `snap.sh save`) | Your Backup differs at those offsets: Bluetooth already off (use `BTOFF=0`, above), a different firmware version, or not a BK4 file. Do not remove the checks; find the offsets again (PORTING_WITH_AI.md). |
| `backup_init() error` in `con.log`, UI never appears | No Backup in RAM. `run.sh` boots without one if `<repo>/firmware/Backup.bin` is missing (no message). Check that file exists, or set `BACKUP=` to a real file. |
| QEMU killed at start, "Code Signature Invalid" | The plugin dylib was overwritten in place. `rm` it, then `cp` it again. |
| Random "System Error" (`scr0087_0005 -> scr0039_0002`) | Bluetooth on with no Bluetooth chip: use `BACKUP_BT=off` (the scripts do). It also gets worse with host load: run one emulator at a time. |
| Camera shows `MOUNT_ERR...` | Card image is empty or has no MBR, or `sd-slot=on` is missing. Remake `card-mbr.img` with `tools/make_card.sh`. |
| REC does nothing | File Name Format is "Camera ID + Reel": use `BACKUP_XAVCS_NAMING=standard` (fb.sh does). Or REC came too soon after C1 (14-24 s hangs): keep the default waits and retry. |
| Camera shuts down by itself (`scr0039_shutdown`) after a few minutes idle | The camera's own Auto Power Off. Set Power Save Start Time to Off in the camera before reading the Backup, or make a copy with byte `0x6686e` = 1 and pass it as `BK=` / `BACKUP=`. |
| `oom` in `con.log` around guest 219-335 s of a full boot | Known open issue (osal message pool). Record before then, or use snapshots. Do not use `sinkpass=` or `menu_extra14.txt` in a full boot: of the full boots with it from power-on, two that got past the menu failed and one passed (STATUS.md Runs A and round 4 closeout). |
| Boots stall early in batches | Low disk space or too many emulators at once. Free disk, run one at a time. |
| `r4/pass.sh` fails on `binary` | Its third argument must be a substring of your QEMU path. |

## Where the detail lives

- [STATUS.md](STATUS.md): the full lab notebook, milestone by milestone, with every run and its evidence. The
  final lists are in "Final status (round 4)".
- [harness/README.md](harness/README.md): every script and option file, and what each one changes.
- [notes/](notes/) and [harness/notes/](harness/notes/): static analysis notes (Backup ids, 0x2040 payload,
  clip provenance).
- [DTB_DECODE.md](DTB_DECODE.md): the device tree, decoded.
- [PORTING_WITH_AI.md](PORTING_WITH_AI.md): what is FX2-specific and how to adapt it to another body or firmware.

## Legal and privacy

- **The firmware is Sony's.** This repo has no Sony code or keys; fwtool and its keys are a separate upstream
  project. Unpack the update only for your own research and do not redistribute it or anything made from it.
- **Your `Backup.bin` is personal.** It is your camera's settings store and may hold identifying data such as
  the serial number, network MAC addresses, Wi-Fi network names and passwords and the owner/copyright name, if
  set [assumption: the file was not decoded field by field]. Treat it like a password file.
- **Do not publish anything made from them:** the unpacked firmware, the eMMC image and its `.json` manifest
  (firmware, Backup copy and your local paths), edited Backup copies, snapshots, and guest RAM, klog or ulog
  dumps. The scripts and patches, the plugin source and the synthetic files (stand-in streams, thumbnails,
  `msg_2040.bin`, an empty card image) are fine to share.
- **What git ignores:** `<repo>/.gitignore` has `/firmware/`, `/artifacts/`, `/fwtool.py/` and `.venv/`;
  `emulators/qemu-fx2/.gitignore` has `plugins/build/`, `qemu-dbg.log` and the patterns `*.dat`, `*.fdat`, `*.tar`,
  `*.bin`, `*.img`, `*.raw`, `*.qcow2`, `*.ko`, `*.so`, `*.elf`, `*.dylib` inside this folder. Keep the firmware and the Backup inside `<repo>/firmware/`, and keep `~/fx2-work`
  outside the repo. Before any commit, run `git status` and check nothing from those folders is staged.
