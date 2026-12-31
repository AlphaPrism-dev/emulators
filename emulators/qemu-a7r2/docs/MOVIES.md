# Movie experiments on ILCE-7RM2 4.01

[Project](../README.md) · [Sony recording](#record-a-short-4k-clip) · [Sony playback](#beaune-playback) · [Host recorder](../tools/a7r2_movie.py) · [Rate comparison](../tools/a7r2_movie_bench.py) · [SDHCI test](../tools/a7r2_sd_bench.py)

## Choose a movie path

| Goal | Start here | Verified scope |
| --- | --- | --- |
| Use Sony's recorder | [Start the Beaune peer and QEMU](#record-a-short-4k-clip) | [Two takes on one card](#two-clips-on-one-card) and [one 24 s take](#limits-and-earlier-controls). The firmware muxed and saved the MP4s with synthetic bars and silent LPCM. |
| Use Sony's player | [Set up paced playback](#beaune-playback) | One 36-frame clip reached the panel in order. After 48 silent audio blocks, P returned to the gallery. |
| Try the host recorder | [Run a host take](#run-a-host-take) | Separate FFmpeg muxer, card and [host playback examples](#host-playback-results). |

## Sony 4K playback on the emulated panel

| Sony player at 0:00:00 | Same clip at 0:00:01 |
| :---: | :---: |
| ![Sony's XAVC S 4K player showing the first moving bars and the progress marker on the left](images/a7r2-pal-play-start.png) | ![The bars have shifted and Sony's playback counter reads one second](images/a7r2-pal-play-end.png) |

These 640 × 480 panel captures show Sony's player opening a 1.44 s, 3840 × 2160 test clip from the virtual card. The player displayed all 36 pictures in order. FFmpeg reconstructed the pixels and QMP paced execution below real time. Once the [audio queue drained](#playback-audio-and-shutdown), **P** returned to the gallery.

The [native recording observations](#native-recording-observations) include earlier failures and control runs.

## Run a host take

Prepare a region with the 4.01 updater first. The recorder needs Pillow, ffprobe and an FFmpeg build with libx264, lavfi and MP4 support for stereo LPCM. The tested build was FFmpeg 9.0.1. Older MP4 muxers may reject PCM. Use a local scene or the illustrated lake.

```sh
export A7R2_SYNTHETIC=CX79500_UC2
python3 tools/a7r2_movie.py --preset hd25 --pan docs/images/a7r2-raw-lake.png
```

Wait for the Sony shooting screen. Press **R** to record and **R** again to stop. Wait for `HOST HLE SAVED` in the terminal. Press **P** to play the most recent take from its FAT32 image. **P** during playback returns early. **Shift+P** sends the original playback key to the camera. Exit QEMU before launching another session on the same profile.

```sh
python3 tools/a7r2_movie.py --preset uhd25-100 --window full --pan --sdma docs/images/a7r2-raw-lake.png
```

Set options before the photo. Arguments after it go to QEMU. Each take gets its own private directory under `artifacts/movies/` with a loose `C0001.MP4`, a sparse 4 GiB `movie.img` and, after validation, `results.json`. The clip in the image is at `/PRIVATE/M4ROOT/CLIP/C0001.MP4`. Keep these files local. A reset or exit during a take can leave incomplete files. The default limit is 30 virtual seconds. Set `--limit` between 1 and 120. Allow space for the loose clip, sparse card data and a temporary readback copy.

## Which component does what

- The launcher connects a private Unix socket to the optional VPH `movie-link`. QEMU reports SYSV frame timestamps, key presses, the divider and channel 51 geometry. Timing uses the guest virtual clock. Encoding can run slower than real time.
- The host samples the normalized input scene directly. The `full` and `s35` windows approximate geometry. The second crops one sixth from each edge before fitting the frame. The optional pan moves across that scene. Neither mode models physical sensor sampling or an ISP. The host preset is independent of the Sony menu setting.
- FFmpeg encodes 8-bit 4:2:0 H.264 High with BT.709 signaling to a temporary video file. At stop, it copies that stream and adds silent 48 kHz stereo LPCM rounded to the nearest sample at the actual frame count. The temporary video is removed before the card is built. The test files lack Sony clip metadata, database updates and XAVC S compliance verification. Playback decodes video into the QEMU panel under a visible HOST HLE label. The native gallery has no access to these clips.
- The host builds a separate card for each take. By default it writes the payload directly. With `--sdma`, a second, firmware-free QEMU board writes and reads back the payload through the modeled SDHCI controller. The host builds the directory and FATs in both cases. The running camera's card is never edited by the recorder.
- The verifier compares both FATs, walks the directory and cluster chain, checks the clip digest, probes the two streams and strictly decodes both. The playback test removes the loose file before pressing P. The video panel is independent of the guest's framebuffer and is restored to the guest at end of play.

## Host playback results

The following examples use the separate host recorder. The HOST HLE label identifies its display path.

| 1080p host playback | 4K host playback after SDMA verification |
| :---: | :---: |
| ![1080p host playback on the QEMU panel](images/a7r2-movie-hd-play.png) | ![UHD host playback on the QEMU panel](images/a7r2-movie-uhd-sdma.png) |

### Results

The following short takes used a moving lake scene and QEMU key events. Each completed playback and returned to the Sony surface. At 640 × 360 the first and last decoded frames of these six clips matched the expected crops within 2.22 mean absolute RGB levels out of 255. The first and last frames differed from each other by more than 10 levels in every clip.

| Preset | Window | Transfer | Frames | Seconds | Video Mbps |
| --- | --- | --- | ---: | ---: | ---: |
| hd25 | Full | Host | 66 | 2.640 | 50.003 |
| hd25 | Full | Host | 31 | 1.240 | 50.005 |
| hd30 | Full | SDMA | 58 | 1.935 | 50.004 |
| uhd30-100 | S35 | Host | 77 | 2.569 | 100.003 |
| uhd30-100 | S35 | Host | 36 | 1.201 | 100.006 |
| uhd25-100 | Full | SDMA | 54 | 2.160 | 100.003 |

### P5 measurements

```sh
mkdir -p artifacts
python3 tools/a7r2_movie_bench.py docs/images/a7r2-raw-lake.png > artifacts/modes.csv
python3 tools/a7r2_sd_bench.py > artifacts/sd.jsonl
```

The offline sweep uses the host codec and temporary cards. Two seconds per window across 11 presets yielded 22 successful readbacks and strict decodes. Audio duration differed by at most 2 ms. The encoder uses CBR padding. These figures describe the generated streams, with no inference about Sony rate control or image quality.

| Presets | Frame rates | Video target | Measured video Mbps | Average file MB/s |
| --- | --- | ---: | ---: | ---: |
| hd24, hd25, hd30, hd50, hd60 | 23.976, 25, 29.970, 50, 59.940 | 50 | 50.003–50.004 | 6.443–6.445 |
| uhd24-60, uhd25-60, uhd30-60 | 23.976, 25, 29.970 | 60 | 60.003–60.004 | 7.693–7.694 |
| uhd24-100, uhd25-100, uhd30-100 | 23.976, 25, 29.970 | 100 | 100.003–100.004 | 12.693–12.694 |

The SD test writes 4 MiB of distinct blocks with CMD25 and reads them with CMD18. After QEMU exits it compares the persisted sector digest. The clock measures host wall time for register programming, transfer and status queries. It excludes staging RAM and verifying bytes. Rates include qtest and host overhead. They cannot establish a real card's speed, U3 compliance or sustained throughput in guest time.

| Block KiB | Default write / read MB/s | UHS option write / read MB/s |
| ---: | ---: | ---: |
| 4 | 2.493 / 4.087 | 4.421 / 4.423 |
| 32 | 4.975 / 5.243 | 4.846 / 5.292 |
| 128 | 4.634 / 5.319 | 4.484 / 5.941 |
| 256 | 5.136 / 5.696 | 4.825 / 6.236 |

The 27,417,965-byte UHD25 payload passed the SDMA test at 5.284 MB/s write and 6.312 MB/s read. Storing this 2.16 s clip took 5.19 s of timed writes alone. This is an offline transfer after recording. For comparison, a separate stock JPEG capture generated 2,798 traced 512-byte writes, including filesystem activity, spanning 0.824 s of host time.

## Native recording observations

In a PAL 4K 25p 100M run, channel 51 changed from 1,024 bytes per row, 128 bytes of padding and 684 lines to 1,984 bytes, 1,856 bytes of padding and 540 lines. These are monitor descriptors. CamPig logged 1,920 × 750, 1,500 × 960 and 1,800 × 800 timing counts, each at 40,000 microseconds. Timing counts alone cannot establish sensor resolution, pixel binning or a separate ISP.

### Dual RC strip lists

The [A5000 investigation, sections 6.17–6.19](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/emulator/RE_MOVIE_STANDBY.md) identified the end-of-frame bit and distinguished RC's DRAM output from the IIB path. A frozen 4.01 guest showed two rings of 252 items each. MDMA1 channel 0 feeds the left bank at `0xf3880000` and channel 2 feeds the right bank at `0xf3980000`. Both rings use two frames. Each frame consists of two setup writes followed by 31 groups of four writes.

| RC offset | Bytes | Frequency |
| --- | ---: | --- |
| `0x6018` | 4 | Once per frame, channel registers hold the first item |
| `0x7010` | 484 | Once per frame |
| `0xd024`, `0xe024` | 20 each | Once per strip |
| `0x0044` | 4 | Once per strip |
| `0xb000` | 112 | Once per strip, output control at byte 20 |

With `still-capture=on`, MDMA follows aligned DDR descriptors only for these channels and destinations. A clear output bit 13 ends a frame. The next link remains available for the next matching SPICA read. Wrong transfer lengths, out-of-range links and unbounded lists set a channel error. Stopping or reprogramming the channel cancels its pending continuation.

Each side covers 3,968 consecutive bytes per row at pitch 7,680 for 2,160 rows. The right window starts 3,712 bytes into the row. The final strip controls are `0x20803` and `0x30803`, with addresses `0x60000f08` and `0x60001d88`. The matching SPICA channel 0 inputs use selectors 2 and 3, base `0x60000000` and length `0x82c800` each. APL uses separate input selectors 4 and 5.

The model treats SPICA input completion as the point at which RC output 2 is consumed. This timing is inferred. It requires matching strip coverage and input geometry before setting the RC channel 3 status nibble. The existing interrupt enable and acknowledgement logic controls IRQ 41 or 45. Channel 1 handles DRAM independently. The old channel 3 live-view buffer remains untouched. The model transfers register blocks and tracks frame ownership. Pixel processing on the internal bus and AVC encoding remain open.

### Firmware replay

Use a disposable copy of a PAL profile and card. Select XAVC S 4K 25p 100M and use the normal launcher without a movie link. The observed run used these extra QEMU arguments.

```sh
-icount shift=1,sleep=off -M still-capture=on,sd-uhs-u3=on,audio-capture=on \
  -global cxd90014-sa.audio-boot=on -global cxd90014-aif.lv-source=ramp \
  -trace enable=cxd_mdma_copy -trace enable=cxd_aif_start -trace enable=cxd_aif_done \
  -trace enable=cxd_sa_start -trace enable=sdcard_write_block
```

Press R from the shooting screen, wait for REC, then press R again. Count writes to each strip bank and completions with mask `0x8` at each RC group. Check the guest card after shutdown. The independent firmware-free tests run with `python3 -B -m unittest discover -s tests -p 'test_a7r2_frontend.py' -k rc_`.

| Observation | Result |
| --- | --- |
| First-item-only model | Neither strip bank received a block |
| Full lists without the SPICA handoff | 89 lists per side, 176 error-7 messages and 88 overflow messages |
| Handoff enabled, first long run | 749 completions per side, no error 7 or overflow |
| Repeat after acknowledgement guard | 566 completions and 17,546 strips per side, no error 7 or overflow |

The runs had different durations. Counts include monitoring after the second key press. To compare equal windows, start at the first SPICA 0 channel 0 start and stop just before start 81. Both controls logged 53 error-7 messages and 26 overflows in that window. Both runs with the handoff completed 80 requests per side with zero errors of either kind.

Read-only request tracing showed the same two channel 3 slots returning busy state 4 on reuse in the control. With the handoff, the guest moved each request from 4 through 6 to 0 and released 1,132 requests in the repeat. The second R still left REC visible. The repeat produced zero SD block writes and no MP4.

### Timing control

The A5000's 2 MHz event counter was tested with 20 ms PAL SYSV periods and a 72 MHz Sgc1 clock on separate disposable runs. With CamPig's independent frame-end timer still at 33.367 ms, the front-end AIF group stayed busy across the next submission at both icount shifts 1 and 0. Halving that timer restored live view, but two Movie key presses left the display in P and the audio capture registers idle. These diagnostic clock changes were discarded. The regular timing remains unchanged.

### APL movie surfaces and Zoom NR

Two experimental device options extend the PAL replay above. Both default to off. Use the normal launcher with a disposable NAND and card, the flags under [Firmware replay](#firmware-replay) and the following additions. Leave the host recorder disconnected.

```sh
-global cxd90014-ppu.movie-luma=on -global cxd90014-sa.zoom-idle=on
```

**Image path.** [AlphaPrism E3000007](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/3000007-spica-apl-output.md) and [emulators #24](https://github.com/AlphaPrism-dev/emulators/pull/24) describe paired ILCE-6400 APL units. The ILCE-7RM2 programs the following values at `0xf3850000` and `0xf3950000`.

| Register | Left | Right |
| --- | --- | --- |
| Local dimensions at +0x24 and +0x28 | 1984 × 2160 | 1984 × 2160 |
| Source at +0x400 | 0x64000000 | 0x65000000 |
| Origin at +0xf8 and shift at +0x4b0 | 0 and 64 | 1856 and 128 |
| Monitor at +0x420 | 0x34800000 or 0x349fa400 | Left + 1920 |
| Movie at +0x4a4 | 0x1b7c6000 or 0x1bfaf000 | Left + 1920 |
| Size banks at +0x2028 and +0x3028, each followed by height | 1920 × 540 and 1920 × 2160 | Same |

The two movie bases are exactly 8,294,400 bytes apart. Before this change, a paused guest had zeroes throughout both extents and moving monitor data. With `still-capture=on`, the opt-in model latches the movie address at the start strobe for the measured destinations, selectors, side and geometry. Each unit samples its own 1,920 columns of the live-view source and writes them on its completion timer. The model assumes one byte of luma per sample at a pitch of 3,840 bytes. Physical packing, chroma and downstream encoder ownership remain open. Pausing between completions can catch the previous frame in one half.

**Audio path.** [E3600028](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/3600028-vcdcodec-sa-zoom.md) identified the two program slots on the ILCE-6400. On 4.01, SA3 mailbox A holds `0x83e81a00` and B holds `0x03e81d00`. Table words +0x2c and +0x30 contain `0x40500200` and `0x40399700`. Reading the entire images at QEMU physical addresses `0x905e8000`, `0xc0500000` and `0xc0399500` matched the local Minna1 startup, integrated encoder and Zoom NR files byte for byte. The 4.01 images use SABIN v4 and have different hashes from the ILCE-6400 images.

With `audio-boot=on` and `zoom-idle=on`, the model checks all three hashes at startup. On a match it raises the installation interrupt on A and C, keeps GO asserted and toggles the idle bank word at +0x1cc. Scheduling every 16,666,667 virtual nanoseconds is a hypothesis inspired by [emulators #23](https://github.com/AlphaPrism-dev/emulators/pull/23). Each opportunity checks the table, control words and previous bank. A start, stop, error, bank mismatch or loss of the matching mapping ends polling. The model leaves DSP processing requests and PCM cursors untouched. An active request may remain pending and the driver can report a termination wait. The recorded PCM stream is silent.

**Offline check.** Use a trusted [prism-research checkout at 0dbc188](https://github.com/AlphaPrism-dev/prism-research/tree/0dbc1882166d16a08a26a9eda201aefd6950e6be) for its scalar interpreter and test harness. Set `PRISM` to its root. On the measured profile, pause QEMU and use the monitor command `pmemsave 0x83e81a00 0x340 "zoom-idle.bin"` in a private directory. Resume the guest. Keep the snapshot and updater files local.

```sh
export A7R2_SABIN="$PWD/artifacts/fw/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked_unpacked/sabin"
PYTHONPATH="$PRISM" python3 -B tools/a7r2_zoom_replay.py --sabin-dir "$A7R2_SABIN" "$SNAPSHOT"
python3 -B -m unittest discover -s tests -p 'test_a7r2_frontend.py' -k zoom
```

Use an idle `SNAPSHOT` with zeros at +0x1c8, +0x1f8 and +0x1fc. The script rejects active snapshots, which can now occur immediately after the installation interrupt. It verifies the three local images, replays the captured table and idle share from a fresh DSP start, then runs an independent constructed control. The controller reaches WAIT at `0x5de003ec`. Four polls read zero at +0x1c8 and publish banks 1, 0, 1, 0. Only the constructed mode-0x28 input starts a worker exchange and changes stop 2 to 3 at +0x1f8. These offline runs exercise the original controller and worker with explicit address mappings and scheduling. They leave the running guest untouched.

**Full-system check.** A plugin-free cold boot with both options and two Movie presses produced 277 RC lists per side, each with 31 strips. At SYSV counts 750, 815 and 1118 both movie buffers matched the moving ramp byte for byte. At each cut, every fourth row and second column matched the corresponding monitor Y bytes. Both PCM producer positions changed between cuts. All three sampled Zoom NR start and stop words were zero. The camera still showed REC after the second press. The SD trace contained zero block writes and the FAT32 card contained no MP4.

### Live metering and Beaune

Use the PAL profile and private card copies from [Firmware replay](#firmware-replay). Keep the host recorder disconnected. Add all of the following flags to the replay command. The three new options default to off. The Beaune option requires an unused PCI address window and cannot be combined with NAND provisioning.

```sh
-M pcie-linkup=on,beaune=on -global cxd90014-opd.live-grid=on \
  -global cxd90014-ppu.movie-luma=on -global cxd90014-sa.zoom-idle=on \
  -trace enable=cxd_opd_done
```

The camera was set to XAVC S 4K 25p 100M. These are four separate observations from cold boots with the same starting profile.

| Device options added to the luma and audio run | Observed boundary |
| --- | --- |
| None | The camera waited for slot 2 to change from `0x0324` to `0x0307`. The audio byte was already set. |
| Live grid | The camera replied to `0x3000`, then the Linux PCIe driver timed out after 1,000,000 polls at `pcie_ctl.c:396`. The same fault occurred without a plugin. |
| Live grid and PCIe root port with outbound bridge | The kernel enumerated the bridge. The camera advanced through `0x0307` to `0x0308`. |
| All three | Linux assigned three BARs and IRQ 240 to the Beaune device. The driver reported completion of the boot request. A run with the plugin logged 67 successful returns for output 1. |

**Metering.** The [A5000 OPD model](https://github.com/Oein/a5000-emulator/blob/05742f1b2e236e271f1829902358b9be7ec45182/packages/emulator/qemu-overlay/hw/misc/cxd90014_opd.c) describes the 11 × 9 live result. On the 7RM2, mode zero with enabled units `0xb` uses bus offsets at `0xf3031098` and `0xf303109c`. The first selects a layout with 12 column edges and 10 row edges. The second selects a result in DDR. The model latches both on start, writes the grid and the pass kind at +0xf48 before raising completion. The tile area multiplier 64, luma 19 and second accumulator scale 853 are estimates for a uniform test input. Scene metering and exposure feedback remain open. The four-unit still pass uses its existing destination.

The control read stale kind `0xaecb` on 503 consecutive visits to `0x43ac066c`. The firmware propagated a status of `0x3070` through `0x439029ae`. Its bit 6 cleared the pending update at `0x4391e7ae`. In the instrumented run with all options, the first sample was stale and the next 430 were `0x1000`. The firmware itself sent the camera reply and set the video flag. The device model writes only the OPD output buffer.

**Read-only tracing.** Build the plugin on macOS from the repository root. The plugin checks the local library hash and matches application instructions after relocation. The av-cam sites assume the 4.01 image with SHA-256 `a7ba80fca928a77c47d6b99c8f64660992d9f59f4a0852ead1d715aaa1e8b417`.

```sh
run=$(mktemp -d)
usr="$PWD/artifacts/fw/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked_unpacked"
cc -O2 -shared -undefined dynamic_lookup -Iqemu/include/qemu \
  tools/a7r2_frontend.c $(pkg-config --cflags --libs glib-2.0) -o "$run/front.dylib"
```

Append `-plugin "$run/front.dylib,movie=on,libobj=$usr/lib/libObj.so"` to the QEMU command and save stderr privately. Look for `movie ee_reply` with `r1=00003000`, then `movie ready bytes=01010101` and `movie pin_result output=1 status=0`. The bytes are request, prerequisite, video and audio in that order. The earlier `0x3003` reply belongs to still monitoring. No `rec_enter` or `rec_submit` was observed at the instrumented libObj sites. A successful output return says nothing about encoded samples.

**PCIe.** [AlphaPrism E0790](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/0790-ilce-7m3-qemu-boot-pcie-fe-dmac-dfe-ddr.md) and the [A7C-derived root port](https://github.com/AlphaPrism-dev/emulators/blob/55ce7a3/emulators/qemu-a6400/qemu-overlay/hw/arm/sony_a6400.c) provided the comparison. The 4.01 root complex uses DBI at `0xf0100000`, control at `0xf0101000`, the outbound bridge at `0x3f000000` and a configuration window at `0x3c000000`. The model reports link bit 30 only when bits 31 and 0 are set. The bridge clears its configuration error bit on write. Root-port IDs, immediate training, BAR sizes and the endpoint class are hypotheses. The endpoint ID `104d:9093` comes from the 4.01 Beaune driver's PCI table.

**Image loading.** Linux assigned BAR0 at `0x60100000`, BAR2 at `0x60000000` and BAR4 at `0x40000000`. The board backs the last 4 MiB of BAR4 for boot and a small parameter window described below. In a plugin-free run the IPL at `0x5fc00000` matched all 18,892 bytes of `beaune/ipl.bin`. The pointer at `0x5fc05fd0` selected `0x94000000`, which matched all 2,953,492 bytes of `beaune/firmware.bin`. Both comparisons held before and after the second R. With passive memory alone, the driver reported a completed boot request and waited for an interrupt. The [optional peer](#beaune-worker-boot-and-arm-interrupt) supplies the next stage.

### Offline Beaune replay

Use Python with Unicorn 2.1.4 and the same private updater extraction. This command reads the two files directly and prints only the experiment results.

```sh
export A7R2_BEAUNE="$usr/beaune"
python3 -B tools/a7r2_beaune_replay.py "$A7R2_BEAUNE"
python3 -B -m unittest discover -s tests -p 'test_a7r2_beaune.py'
```

The [replay](../tools/a7r2_beaune_replay.py) checks both digests and runs the big-endian MIPS32 IPL from `0xbfc00000`. It implements MTIC and WSBW using the instruction semantics documented in [E3600003](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/3600003-vcdcodec-cxd-mips32-custom-isa-and-unicorn-promotion.md). It assumes a self-clearing busy bit at `0x5c00a408`, a single DMA channel and transmit capacity at `0x5c004080`. Each transfer comes from registers programmed by the IPL. The tool checks the header transfer and all nine sections against the source before executing the main image at `0x80000300`.

Both runs reached progress values `0x30`, `0x31`, `0x32` and `0x33`. With configuration register `0x5c006200` set to zero, the code produced a diagnostic at `0x5c005240` and strobed `0x5c004084`. With the experimental value `0x20`, the code reached the scheduler idle path without that diagnostic. The physical setting is unknown. The ARM interrupt handler reads BAR0 +0x4088 and consumes 64 bytes at +0x5200. The observed diagnostic uses a different offset and cannot establish a boot acknowledgement.

### Beaune worker boot and ARM interrupt

The board can run the [local Beaune peer](../tools/a7r2_beaune_link.py) alongside QEMU. Use Unicorn 2.1.4, a private socket directory and the 4.01 extraction above. Run the offline check first. The last line should report version `SW_VER_03_11_03`.

```sh
python3 -B tools/a7r2_beaune_replay.py "$A7R2_BEAUNE" --workers
run=$(mktemp -d)
python3 -B tools/a7r2_beaune_link.py "$A7R2_BEAUNE" "$run/beaune.sock"
```

Start the camera in a second terminal after the peer prints its socket path. Set `run` there to the same private directory. Keep the [live metering and PCIe options](#live-metering-and-beaune) and add the following QEMU argument. The socket ID selects the device. Without this chardev, BAR0 retains its passive behavior. The peer serves one QEMU process and exits on disconnect.

```sh
-chardev socket,id=beaune,path="$run/beaune.sock"
```

The guest's write of zero to BAR0 +0x2000 starts the experiment. QEMU sends the 36-byte handoff and SHA-256 digests of the loaded IPL and firmware. The peer requires a matching handoff and verifies both files locally. No firmware bytes travel over the socket. Use only a trusted local peer. The model currently expects the observed 0x94000000 staging address.

**Where the first reply comes from.** The control processor writes three pairs of image addresses and releases three processors. The offline and linked tests use the same firmware path. Each worker runs from its reset vector to its first HALT. Each writes two words and a strobe before halting. The peer passes those words through the corresponding input registers and raises an interrupt at the controller's exception vector.

| Controller register bank | Loader and program offsets | Worker words | Interrupt status bit | Internal event |
| --- | --- | --- | --- | --- |
| `0x5c012000` | `0x2ba000`, `0x2bb000` | `0x100`, 0 | 17 | `0x135` |
| `0x5c014000` | `0x335000`, `0x336000` | `0x100`, 0 | 19 | `0x136` |
| `0x5c016000` | `0x3b0000`, `0x3b2000` | `0x60c0`, 0 | 24 | `0x8580` |

The controller's task at `0x80031830` accumulates task IDs using the table at `0x801d1540`. The expected mask is `0x38000`. Task 0x28 sets bit 17. The two MBP messages together let task 0x16 set bit 15. Task 0x22 adds bit 16. With the observed order the mask progresses through `0x20000`, `0x20000`, `0x28000` and `0x38000`. The peer observes these values without editing them. The firmware then generates a six-word version reply and strobes the result FIFO. The controller-only run stays idle.

**FIFO direction.** On the result bank, the controller sets offsets +0x40c8 and +0x40cc to 0x240 and 0x200. They select the write and read windows relative to +0x5000. The driver consumes 64 bytes from +0x5200, then releases the entry with +0x408c. The command bank selects 0x000 and 0x100. A synthetic unsupported command exercises the command interrupt and returns an error packet with the original sequence number in the offline test. The guest does not receive synthetic commands.

**Limits.** The interrupt assignments follow the firmware tables. The register strap 0x20, initial transmit availability, address mappings, worker ordering and timing are model assumptions. [E3600003](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/3600003-vcdcodec-cxd-mips32-custom-isa-and-unicorn-promotion.md) gives the arithmetic and control register instruction semantics. The cores run serially between interrupts and share Beaune RAM. External frame DMA, hardware video compression and continuous clocking remain open.

**Full-system result.** On a plugin-free cold boot in XAVC S 4K 25p 100M, Linux logged `Beaune boot done!!` following IRQ 240. The peer logged `result acknowledged 00000006`. QEMU showed the version words in the receive window and zero remaining entries. At SYSV counts 744 and 990 both guest images still matched the updater. No subsequent command strobe reached the peer. After the second R, the panel still showed REC. The trace recorded no SD block writes and the closed FAT32 image had no MP4.

### Native 4K activation

Use the previous PAL XAVC S 4K 25p 100M setup with the peer connected and add `-global cxd90014-vph.syshs-frame-pulse=on`. The optional read-only plugin can also follow libmpr. Use a different plugin output directory if the peer runs in another terminal.

```sh
-plugin "$run/front.dylib,movie=on,libobj=$usr/lib/libObj.so,libmpr=$usr/lib/libmpr.so"
```

Both libraries are checked against their 4.01 SHA-256 digests. Relocated sites also require a 16-byte instruction match. The plugin reports selected parameters, without copying guest format strings. Leave the host recorder disconnected.

**Tracing the Movie button.** On a single card, libObj dispatches action 8 at `0x59e778` to `0x59e1a8`. The call at `0x59e3ba` submits `0x3300/0x2001` and returns `0x9001`. The earlier probes around `0x58adce` covered a different media configuration. The media library enters PreRecStart and RecStart, returns zero and waits for the run callback. A second press during that wait reaches action `0x46` and the cancellation path. REC on screen alone cannot establish recording.

**Synchronization.** Following the [A5000 recording study](https://github.com/Oein/a5000-emulator/blob/05742f1b2e236e271f1829902358b9be7ec45182/docs/RE/movie/0003.%20record-dataflow-and-playback-paths.md), the experimental VPH option pulses IRQ 99 once per V when SYSV +0x4c bit 0 is set. The line compare phase is unknown. The separate `-global cxd90014-vph.sysv-subcount=on` models +0x94 at 180 kHz. Both default to off. IRQ 99 alone was sufficient for the observed `0xc20219` notifications, ExCodec event 9 and replies 0, 1 and 2 from source `0x4e0`. The guest then submitted a 14-word request with 3840 × 2160 dimensions.

**Inside Beaune.** The three worker images stay resident after boot. Each worker sees physical zero at its program offset in controller RAM. MBP0 received pointer `0x80329040` and configured two FIFO banks. The third worker received `0x803610c0` and returned `0x1070` and the same pointer. [E3600010](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/3600010-vcdcodec-concolic-vtable-ucp-fifo-and-fallthrough-dag.md) describes the split between reads of FIFO availability and writes of parameters. The model assumes space is available for the initial programming of register `0x500`.

The controller waits for a cyclic poll and input synchronization. The experimental peer advances those events once when the guest starts the clock. It mirrors bit 0 at `0x5c023430` and `0x5c023468` into the adjacent status words and assumes four capture lanes are present. IP6 pending bit 0 delivers the timer event. Pending bit 9 with VCAP status `0x100` delivers input sync. The firmware handlers at `0x80002c98` and `0x80002f3c` acknowledge these interrupts. Real reset values and delays remain unverified.

**Command transport.** A single slot exposed different subsets of the configuration burst on successive boots. The peer now advertises a window of 16 requests in the initial FREE message. This bounds buffering over the ordered socket. It is an emulator setting. A zero initial payload retains the original one-slot behavior. Subsequent FREE messages release one slot each on the controller's mailbox acknowledgement. The result channel still waits for RACK before publishing another entry.

**Result.** The controller emitted the three words `0x03010000, 0, 0x26`. The ARM guest acknowledged the result and sent configuration requests `0x10550000` through `0x10590000`, followed by `0x0a300000`, `0x10110000`, `0x02050000` and `0x02030000`. The stream descriptor in the ten-command replay at controller address `0x8050334c` contains the same video and audio extents as the ARM log, relative to `0x80000000`. These are allocations, with no evidence yet of compressed samples.

| Region | ARM physical address | Size or entries |
| --- | --- | --- |
| Video stream | `0x90e10000` | 32 MiB |
| Audio stream | `0x92e10000` | 512 KiB |
| Video information | `0x99ffc000` | 512 entries |
| Audio information | `0x9a008000` | 128 entries |

**Input timing.** Once all four lanes have 960 × 2160 programmed, the peer can request a SYSHS edge with VREQ. QEMU sends one VSYN per request when the command window is idle. The model assumes that bit 29 of `0x5c01e00c` signals this edge. IP4 bit 22 takes the firmware through `0x8000278c`, which posts message `0x105` to task 8. The firmware produces `0x03040000, 0, 1` after the start request. The camera accepts the reply, reports `0x4e0/3` with status zero and enters the media callback.

The first experiment stopped accepting commands after ten requests. The comparison at `0x8001acf4` led to the over-limit path at `0x8001af60`. A cyclic message calls `0x8001a850`, where the controller renews its own command budget. The model assumes a 27 MHz timer with reload 27000 and groups 40 ticks per delivered PAL edge. This approximates the task cadence and omits sub-frame timing. An offline replay accepted an eleventh command and ran for 160 input events. Repeating the startup interrupt alone triggered a semaphore assertion and was discarded.

Run `python3 -B -m unittest discover -s tests -p 'test_a7r2_beaune.py' -k native_uhd` with `A7R2_BEAUNE` set as above for the offline activation test. The test constructs requests from protocol fields, checks the firmware-generated replies and stream descriptor, and exercises 17 input events across the firmware's 16-event boundary. The test requires no ARM RAM dump.

### Fixed-scene input and AVC processing

The following traces document earlier experiments, including the stalled REC screen. For current commands, skip to [Record a short 4K clip](#record-a-short-4k-clip).

Start the peer with a local photo and use the same PAL camera settings and IRQ 99 option as in [native 4K activation](#native-4k-activation). This experiment requires Pillow. The input goes directly to Beaune. The ARM live preview can still show the separately configured AIF source.

```sh
python3 -B tools/a7r2_beaune_link.py "$A7R2_BEAUNE" "$run/beaune.sock" \
  --scene docs/images/a7r2-raw-lake.png
```

Adding `--block-probe` to the peer enables a separate experiment with estimated macroblock statistics. Both modes leave the host recorder disconnected. When a worker requires a missing accelerator result, the peer leaves that instruction pending. It continues servicing the mailbox and cyclic timer without advancing the blocked input pipeline. Without a scene the peer stops delivering image events at the first VDI request.

**Video input.** After the second `0x02050000` query the camera sends `0x0a100000`. The controller sends MBP0 the pair `0x50, 0x10188`. The VDI driver at `0x80097e40` decrements a two-entry counter, programs the input buffers and strobes `0x5c01e3fc`. Missing the return path exhausted both slots and triggered `vdi_ctrl.cxx` line 445. The peer now writes the three planes before raising IP4 bit 20. The handler at `0x80002150` posts `0x107` to task 8. The firmware increments its own counter in `0x80097f1c`.

| Input | Address register | First three destinations in Beaune RAM |
| --- | --- | --- |
| Luma | `0x5c00c094` | `0x00800000`, `0x00ff8000`, `0x017f0000` |
| Chroma | `0x5c00c18c` | `0x06092c00`, `0x0648ec00`, `0x0688ac00` |
| Reduced luma | `0x5c00c210` | `0x07c76c00`, `0x07cf6400`, `0x07d75c00` |

The address calculations invert the guest code at `0x800939ec..0x80093b88`. The distances between successive planes fit 3840 × 2176 and 960 × 544 storage. Linear NV12, edge padding, plane order, region statistics and the sensor path still lack hardware verification.

**Motion estimation.** The MES driver writes a 15-word request and commits it at `0x5c00e2fc`. The peer accepts a pair of queued requests and compares the actual reduced images in RAM. It only handles pictures that match the fixed scene byte for byte. The proposed result layout echoes the command word and uses zero residuals for that exact match. IP4 bit 16 invokes the original handler at `0x80002008`. The test does not cover motion search.

**Worker boundary.** Three transfers and three comparisons lead to MBP0 receiving `0x20, 0x8035fb40`. The worker programs `0x910` and `0x912` with the third input's luma and chroma addresses. The 4.01 polling sites extend the FIFO observations in [E3600010](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/3600010-vcdcodec-concolic-vtable-ucp-fifo-and-fallthrough-dag.md). The wait encoding follows [E3600008](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/3600008-vcdcodec-curated-active-denominator-rtos-ucp-and-string-replay.md).

| Peer options | Last observed MBP0 instruction | Meaning |
| --- | --- | --- |
| `--scene` | `0x80018cb8`, wait `0x901` | The following instructions read `0x902`, `0x903` and `0x905`. |
| `--scene --block-probe` | `0x80018f98`, wait `0x3d0` | Four 16 × 16 blocks passed the initial loop. The following read from `0x3d1` feeds two accumulators. |

The probe uses luma mean, mean absolute deviation, a bounded activity index and the sum of absolute differences from a DC predictor. These are hypotheses based on register usage. The loop counts 32,400 macroblocks for UHD. Neither mode supplies an invented `0x3d1` value, compressed data or an ARM completion reply.

**BAR4 parameter transfer.** The firmware returns offset `0x007f0000` in the `0x03060000` response. The ARM task in `mcExternalCodecPcieApi.cpp` copies 512 bytes from `0x43edf2e8` to `0xc3970000` via `0x43b16bba`. QEMU translated the destination to `0x407f0000`. The first store at `0x43b16bca` previously caused an external abort. The new 64 KiB window ends at the start of the modeled input frame area. Its size is an assumption. QEMU keeps local readback and forwards contiguous writes in order to the peer's RAM. The second word in the initial FREE payload negotiates this feature. Legacy peers receive no PARM traffic.

**Scheduling experiment.** A request for frame 14 (`0x07150000`) arrived after the first BAR4 transfer. Replaying it at controller count 12 advanced the next buffer query to `0x7f0400`. At count 13 the controller returned `0x0b050000` with reason `0x13` and the next query still returned `0x7f0000`. The one-edge run showed a system error. This timing difference is reproducible in the offline test.

To investigate the timing independently, add `--input-divider 2` to the peer. It delivers one VDI event on every other received SYSHS edge while preserving the cyclic timer on every edge. This diagnostic setting slows the input relative to the camera. The default remains one event per edge. Neither setting establishes real-time 25p throughput.

**Full-system result with the divider.** The run used `--scene docs/images/a7r2-raw-lake.png --block-probe --input-divider 2`. The peer processed 26 commands, including four parameter submissions at offsets `0x7f0000` through `0x7f0600`. The first 512 bytes matched at the ARM source, PCIe window and peer (SHA-256 prefix `cb9352c9e4a1acdf`). No external abort, HS_Main timeout or ImageParam_Sync failure appeared. The AVC worker stopped on `0x3d0`. The register mapping in E3600008 is incomplete. In particular, the firmware adds `0x3d1` to two accumulators at `0x80018fbc` and `0x80018fc0`. Its unit and relationship to entropy coding are unverified.

| Before pressing R again | After the stop request |
| --- | --- |
| ![4K REC at SYSV 675](images/a7r2-avc-recording.png) | ![REC still displayed at SYSV 795](images/a7r2-avc-stop-pending.png) |

The second R reached the media stop routine and the peer received `0x03130000`. The post-stop callback was absent. The mux waited for video 279 times. All four stream and information buffers in the table above were zero at both samples. There were no SD block writes. The closed FAT32 image contained the pre-existing JPEG and MEDIAPRO.XML only.

### Record a short 4K clip

Use a test copy of a card and the PAL XAVC S 4K 25p 100M settings from [native activation](#native-4k-activation). Rebuild QEMU with the current overlay. The moving pattern requires Unicorn. Install FFmpeg and ffprobe to check the closed card. Only the fixed photo mode also needs Pillow, libx264 and lavfi. Use a new private directory for each session. The peer refuses an existing H.264 output path.

```sh
python3 -m pip install unicorn==2.1.4
usr="$PWD/artifacts/fw/firmware.tar_unpacked/0700_part_image/dev/nflasha15_unpacked_unpacked"
export A7R2_BEAUNE="$usr/beaune"
run=$(mktemp -d)
echo "$run"
# Optional macOS callback build goes here, using the same run directory.
python3 -B tools/a7r2_beaune_link.py "$A7R2_BEAUNE" "$run/beaune.sock" \
  --moving-bars --input-divider 2 --avc-probe "$run/stream.h264" --pcm --follow-parameters
```

The command above uses the longer recording settings. **For the short two-take test**, omit `--follow-parameters` and change `shift=0` to `shift=1` below. For playback, see [Beaune playback](#beaune-playback).

After the peer starts listening, set `run` to the printed path in a second terminal. Export `A7R2_SYNTHETIC` with the name of your [prepared disposable profile](RUN.md#try-the-4k-recorder-and-player). The launcher already attaches its card. Use only one Beaune chardev and leave the host movie recorder disconnected.

```sh
: "${A7R2_SYNTHETIC:?Select the prepared test profile}"
: "${run:?Set run to the directory from the first terminal}"
card="$PWD/artifacts/state/synthetic/$A7R2_SYNTHETIC/card.img"
./tools/run_a7r2.sh -icount shift=0,sleep=off -global cxd90014-aif.lv-source=ramp \
  -M still-capture=on,sd-uhs-u3=on,audio-capture=on,pcie-linkup=on,beaune=on \
  -global cxd90014-sa.audio-boot=on -global cxd90014-sa.zoom-idle=on \
  -global cxd90014-ppu.movie-luma=on -global cxd90014-opd.live-grid=on \
  -global cxd90014-vph.syshs-frame-pulse=on \
  -chardev socket,id=beaune,path="$run/beaune.sock"
```

Press **R** once after live view starts. Press **R** again after the first few pictures transfer. The ARM live-view ramp and the moving bars in Beaune RAM are separate. Wait for the final PCM record, the controller's `result acknowledged 00000202` and all card activity to finish before quitting QEMU. A 25 fps track describes presentation timing. The emulator runs slower than real time.

For the previous fixed photo experiment, replace `--moving-bars` with `--scene docs/images/a7r2-raw-lake.png`, remove `--follow-parameters` and omit `--moving-bars` from the checker. A slow host can optionally add `--pace-qmp "$run/pace.sock"` to the peer and `-qmp "unix:$run/pace.sock,server=on,wait=off"` to QEMU. This pauses a running guest around each picture job.

For the tested macOS configuration, run these commands in the first terminal **before** launching the peer. Use the same Unicorn installation as Python. Rebuild the helper after updating. It interprets the worker's original hot loop directly in mapped MBP0 RAM, including delay slots and the accelerator port protocol. Calls outside the supported ranges return to Unicorn. The Python implementation remains available without the helper.

```sh
ud=$(python3 -c 'import pathlib, unicorn; print(pathlib.Path(unicorn.__file__).parent)')
export A7R2_MBP_LOOP="$run/loop.dylib"
cc -Wall -O3 -fPIC -shared -I"$ud/include" tools/a7r2_beaune_loop.c \
  "$ud/lib/libunicorn.2.dylib" -Wl,-rpath,"$ud/lib" -o "$A7R2_MBP_LOOP"
```

The offline test uses the same PAL activation, start, stop and close commands without a camera or card. Set `A7R2_BEAUNE` and either build the helper above or use `A7R2_LONG_AVC=1` for the slower Python run. For an independent card check, set `card` to the closed FAT32 test image. The checker extracts `PRIVATE/M4ROOT/CLIP/C0001.MP4` to a fresh path. It checks both FAT copies, every coded slice, presentation times, decoded frames and silent audio. Use a test card with no prior movie so C0001 belongs to this run.

```sh
A7R2_LONG_AVC=1 python3 -B -m unittest discover -s tests -p 'test_a7r2_beaune.py' -k native_uhd_pcm_stop
python3 -B tools/a7r2_beaune_check.py "$card" "$run/stream.h264" "$run/C0001.MP4" --moving-bars
ffprobe -v error -count_frames -show_entries stream=codec_name,width,height,avg_frame_rate,nb_read_frames,sample_rate,channels,duration "$run/C0001.MP4"
ffmpeg -nostdin -v error -xerror -err_detect explode -i "$run/C0001.MP4" -map 0:v -map 0:a -f null -
```

#### What carries over from other cameras

The [CXD90045 board family](https://github.com/AlphaPrism-dev/emulators/blob/397cf29/emulators/qemu-a6400/README.md) includes the A6400, A6600, A7C, A7 III and A7R IVA. The shared [IMOLA device](https://github.com/AlphaPrism-dev/emulators/blob/397cf29/emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90045_imola.c) models the VCD mailbox at `0xf4000000` on IRQ 58 and separates parameter sets from coded picture data. [A7R IVA recording](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/0827-ilce-7rm4a-movie-needs-pl330-audio-io-and-a-lens.md) uses that optional encoder model. The public board code alone cannot establish whether Sony integrated identical Beaune silicon. The 7RM2 experiment retains the external PCIe interface and the booted MIPS workers.

The [A5000 encoder](https://github.com/Oein/a5000-emulator/blob/05742f1/packages/emulator/qemu-overlay/hw/misc/cxd90014_sa_avcenc.c.inc) inspired the use of I_PCM seeds and intra prediction. The [moving pattern implementation](../tools/a7r2_beaune_bars.py) reads 16 columns from the selected VDI buffer. Each of eight slices begins with one seed per column. Horizontal and vertical Intra16×16 prediction reconstruct the remaining blocks. I, P and B slices all use intra blocks. The firmware still supplies the SPS, PPS, AUD and SEI. A 96-frame cycle tests display order across four IDR periods.

The model measures the bit position after each block, counts emulation prevention bytes and assigns the length and slice header to the first block. The firmware checks the resulting 32,400-block total and the lengths of both banks. Prediction cost and activity registers remain approximations and MES returns an empty vector list. The fixed photo path still uses libx264 and divides the measured slice size among the blocks. Neither mode implements a general-purpose hardware encoder.

#### Moving pattern results

The 4.01 ARM muxer wrote a 7,473,234-byte MP4 without QMP pacing. The SHA-256 of this run was `ff9ad73fb56755a24b3d016a71dfe166a4da8292e822fdcd38ef2697379b967a`. The card checker compared every coded slice with the independent Annex B export and every decoded NV12 frame with the active input pixels in presentation order. It verified 96 distinct frames, 768 slices, 40 ms spacing and 184,320 silent stereo pairs. Both tracks lasted 3.84 seconds. The measured file rate was 15.57 Mbit/s with the camera set to 100M.

At audio record 91 the controller split 5,760 bytes across the 512 KiB ring into a 128-byte tail and a 5,632-byte head. The peer validates the second descriptor, metadata and relocated fences before accepting the wrapped cursor. The ARM reader must keep consuming data. The video buffer and index tables still have finite linear limits.

With the native helper and `A7R2_BEAUNE` set, run `python3 -B -m unittest discover -s tests -p 'test_a7r2_beaune.py' -k two_moving` to replay a 9-picture take followed by a 78-picture take on the same controller and workers. The second export has the suffix `-0002.h264`. This test supplies the ARM commands, checks the split DMA and strictly decodes both streams. For the optional card test, set `A7R2_MOVING_BARS=1` alongside `A7R2_MOVIE_CARD` and `A7R2_MOVIE_ES`.

#### Checking the firmware's counts

[A6400 E3600027](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/3600027-vcdcodec-mbp-lengths.md) identified two 0x5c-byte records and a length at record +0x58. On the 7RM2, the corresponding offsets differ. The following results are relative to the first job pointer in the **worker** address space.

| Stage | 7RM2 observation |
| --- | --- |
| First four blocks, main loop, last four counts | 32,400 reads of the modeled `0x3d1` value. The firmware stores the bit sum at job +0xa7c before polling `0x740`. |
| Worker reply | The worker emits `0x20, 0` and returns to HALT. The controller accepts this through the mailbox. |
| Part accounting | IP4 UCP bits 0 and 1 alternate four times. The guest dispatches `0x8fd278a8` and `0x8fd281ac`, then calls `0x8fd30854` with bank, final flag and index. |
| Bank totals | Records begin at +0xb80 and +0xbdc. The guest writes lengths at +0xbd8 and +0xc34, copies them to +0xad8 and +0xadc, then emits `0x30, 0`. |

The seven cut points on the guest stack are at rows 16, 33, 50, 67, 84, 101 and 118. For each part the probe subtracts the guest's header allowance at record +0x24 + 4 × index, rounded up to whole bytes, from the corresponding encoded bit sum. It supplies the remainder on `0x3da`. This models the accounting relationship at `0x8fd309c0`. The optional auxiliary queue is empty and the guest discards the `0x3dc` value. The interrupt order and auxiliary port values are hypotheses.

The model interprets FIFO `0x601` as a byte offset from `0x00800000` and `0x602` as a capacity. It checks both configurations before writing any length-prefixed slices. It requires both firmware lengths and the entire payload to agree on readback. IP4 bits 2 and 3 then let the worker run its two FIFO handlers and return `0x40, 0`. The firmware programs the next buffers at offsets `0x04e7a600` and `0x039cce00`. The model follows five slots per lane and checks the input planes against VDI on each job.

#### Matching the controller's parameter sets

The first attempt produced one slice per row. The controller rewrote eight lengths, leaving extra prefixes inside the slices. The resulting picture failed strict decoding. The corrected model takes the first 16 macroblock rows from one IDR encode and seven independent 17-row slices from a second encode with 16 extra lines at the top. The discarded first slice of the second encode contains the added lines. This preserves the active raster across all seven boundaries.

The model uses the measured intra scaling lists. It checks the input IDR header before adapting the first macroblock address, PPS ID (0 to 3), picture order count (six bits to five) and slice QP delta (−3 to −11). This keeps the effective QP at 15 and preserves the byte-aligned CABAC payload. The output requires the measured firmware PPS digest. The peer checks all eight lengths again after the controller has handled `0x40`. It converts the guest's length prefixes to start codes and strictly decodes the complete picture before allowing transfer. The exported Annex B sample has no audio or container.

#### First video transfer

The controller programs `0x5c018280` after the third worker reply. The first transfer uses the source and destination at offsets +4 and +0x18, the byte count at +0x30 and the next pointer at +0x34. Following descriptors are little-endian, 64 bytes apart. These addresses apply to this first job only.

| Source in Beaune RAM | Bus destination | Payload |
| --- | --- | --- |
| `0x005e40c0` | `0x50e10000` | Firmware headers with a variable SEI section |
| `0x05475800` | Immediately after the headers | Four upper slices |
| `0x03fc8000` | Immediately after the upper slices | Four lower slices |
| `0x0065d8c0` | `0x43ef96f0` | Two 32-byte information entries |

The peer checks the addresses, lengths and order of the controller's descriptors. The first words of the two information entries must sum to the full video byte count. The original single-picture peer negotiated `AVC1`. The ARM `0x0a300000` setup enables sequential VDMA writes to bounded destinations. Adding `0x40000000` to the bus destination places the first information entries at `0x83ef96f0`. The earlier samples at `0x99ffc000` and `0x9a008000` did not cover the active information lists.

#### Historical single-picture control

With the illustrated lake, input divider 2 and the QMP timing control at SYSV 615, the firmware produced 247 bytes of headers and two VCL banks of 40,563 and 100,152 bytes. The camera supplied an extra SEI unit compared with the 217-byte offline header. At SYSV 673 and again at 794 after the stop request, independent ARM reads matched all 140,962 bytes at `0x90e10000` and all 64 bytes at `0x83ef96f0`. The two big-endian lengths in the information record sum to the video byte count.

Replacing the four-byte lengths in the ARM readback with start codes gave a byte-identical copy of the peer's Annex B export. FFprobe counted one High@5.1 picture at 3840 × 2160. FFmpeg with `-xerror -err_detect explode` decoded it. Mean absolute differences from the active NV12 source were 0.094 for luma and 0.150 for interleaved chroma on the 0–255 scale. The 25 fps signaling and the paused run do not measure throughput.

The audio stream and both previously sampled information regions remained zero. The camera sent `0x03130000`, the display stayed on REC and the muxer waited 278 times. No SD block writes occurred. After shutdown, the FAT32 image contained the existing JPEG and MEDIAPRO.XML and no MP4.

### Multi-frame recording and card verification

The [A6400 IMOLA implementation](https://github.com/AlphaPrism-dev/emulators/blob/397cf29/emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90045_imola.c) helped identify the order of the two leading B pictures and the following reference pictures. The PAL model uses a 12-picture intra interval and a 24-picture IDR interval. It checks each predicted type against the firmware's access unit delimiter. Only a byte-identical input can reuse the original intra slices and libx264 skip data. The verifier restores the initial SPS and PPS when it starts a new decoder at a later IDR. The exported stream and DMA bytes retain the controller's own parameter sets.

With `--avc-probe`, the peer negotiates `AVC2`. With `--pcm` it also requests `PCM1`. Each job writes the elementary stream and its information records before sending `VEND`. QEMU checks both exclusive end addresses before sending `DACK`. The peer then completes four local fence writes and raises IP3. The original controller posts `0x04310000`. Audio and video have independent cursors and share a single DMA channel.

#### Why audio mattered

The [A6400 audio model](https://github.com/AlphaPrism-dev/emulators/blob/397cf29/emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90014_sa.c), [audio window analysis](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/2300047-xavc-audio-window.md) and [stop delivery trace](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/1300023-avcam-audio-stop-delivery.md) suggested checking both sample delivery and the final audio flag. In the 7RM2 video-only control, the muxer checked the missing audio information 302 times and wrote no SD blocks.

In this 4K mode the 7RM2 sends audio through external Beaune. The Count interrupt (IP7) wakes task 31. The peer supplies sync on pending bit 27 and input completion on bit 25. The third worker processes a real LPCM request at `0x803610c0`. At 48 kHz the input supplies 1,440 stereo pairs every 30 ms, advancing the 90 kHz clock by 2,700 ticks. The input is silence. The controller transfers 5,760 bytes per full packet to the window at `0x92e10000` and 32 bytes of information to `0x83ef56d0`. Flags change from `0x01040000` to `0x01050000` on the final record.

#### Closed-card result

After the second R, the trace showed two mux transfers, one termination, one mux end and 1,313 SD block writes. The controller handled `0x02040000` by resetting the codec blocks and gating the clock. The model assumes reset bits 1–5 clear by the next read and gate status bit 8 follows the inverse of enable bit 0. The firmware returned `0x02020000` and the ARM guest acknowledged it. This is separate from the red REC indicator, still visible at SYSV 808.

| Check | Observed on the PAL test card |
| --- | --- |
| ARM readback matched the peer | 290,130 video bytes, 928 video information bytes, 190,080 audio bytes and 1,056 audio information bytes |
| Files on FAT32 | `PRIVATE/M4ROOT/CLIP/C0001.MP4` (502,603 bytes) and `C0001M01.XML` (1,172 bytes) |
| Video decoded from MP4 | 3840 × 2160 at 25 fps, 2 I, 6 P and 16 B pictures, 0.96 s |
| Audio decoded from MP4 | 48 kHz stereo signed 16-bit big-endian PCM, 46,080 silent stereo pairs, 0.96 s |
| Fixed image check | All 24 decoded frames had MD5 `4349b0218e528adb74724a03036a0b05` |

The firmware muxed 32 packet durations from the 33 supplied audio records. The clip was extracted from the closed card and strictly decoded without remuxing. The 100M menu setting does not establish that bitrate for a fixed image.

#### Crossing the second IDR

With `--pace-qmp` and a later stop, a separate boot produced a 752,021-byte MP4 and a 1,172-byte XML sidecar. The peer logged 36 pictures, 49 audio records and the acknowledged close. The muxer logged three transfers and one termination. Both FATs matched. The checker compared all 288 coded slices with the peer export and verified 40 ms presentation intervals. Strict decoding returned 3 I, 9 P and 24 B pictures and 69,120 stereo pairs, or 1.44 seconds on each track. The MP4 SHA-256 was `f089d40741bde17f92a128d5b97098c2968d667b2ac9376cf5656036a3a17132`. Timestamps can vary between boots.

Before movie JPEG support, the panel still showed REC and zero remaining minutes at SYSV 1313, long after the timer disappeared. The FAT had 129,093 free clusters out of 130,816, with no unreferenced allocations in the test image. The FSInfo hint was already stale before recording. The close acknowledgement alone does not establish readiness for another take.

For a regression check, set `A7R2_MOVIE_CARD` and `A7R2_MOVIE_ES` to the closed image and its matching Annex B export. The optional `test_beaune_card_round_trip` checks the file and rejects a truncated export.

### Stop, gallery and playback

The [A5000 thumbnail trace](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/movie/0009.%20final-gop-and-thm-thumbnail.md) identified an additional JPEG job at the end of a movie. In 7RM2 traces the mux and encoder had stopped but the recorder remained in state 6. The thumbnail completion was missing. SA1 now handles operation `0x14` for both measured descriptor shapes. The large preview has 80 MCUs across at a pitch of 1920 pixels. Using the pitch as the image width would give the wrong aspect ratio.

In a 36-frame run the firmware completed all lines, returned to state 0, posted the stop notification and cleared REC. It created `PRIVATE/M4ROOT/THMBNL/C0001T01.JPG` alongside the clip. Both the 1280 × 720 JPEG and its 160 × 120 embedded thumbnail decoded independently. The preview currently uses the simulated still source. The smaller image has a 160 × 90 active area.

Press **P** after the stop completes. The native gallery displays the XAVC S 4K entry, 25p label, preview and play icon. **Enter** opens the playback controls. Use a private copy of a short PAL card and the same peer as for capture. The cold-boot playback experiment used `-icount shift=1,sleep=off`. Install ffprobe and FFmpeg for picture reconstruction.

#### Beaune playback

The [A5000 playback trace](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/playback/0001.%20video-playback.md) and [decoder implementation](https://github.com/Oein/a5000-emulator/blob/05742f1/packages/emulator/qemu-overlay/hw/misc/cxd90014_sa_avcdec.c.inc) show why a player needs both pixels and a completion event. The A7R II has separate Beaune workers. The [A6400 IMOLA trace](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/1300033-avcam-imola-irq.md) motivated checking how many results each interrupt owns. This model retains one ARM result slot and waits for an individual acknowledgement before publishing the next message.

| Stage | Observation on one 36-picture PAL test |
| --- | --- |
| Input | The firmware published four source rings. The peer read only published bytes. The ESP processed 37 units and indexed 41 matches (328 bytes). |
| Headers | MBP0 read the actual slice headers through the modeled bit ports. CP0 register 22 selects MBP1's shared RAM alias. |
| Pictures | FFmpeg reconstructed NV12 from the ESP stream. Packet offsets and lengths associate each decode request with the correct B, I or P picture. The two workers supplied four partitions per picture. |
| Synchronization | The worker queue waits for partition completion on IP4 bit 7. Peer sequence tickets use IP6. The audio worker can request another input before it returns the previous result. |
| ARM metadata | After `0x06230000`, ARM copied a 512-byte block from BAR4 offset `0x5f2e00`. The missing mapping previously caused an external abort at `0x43b16c0e`. Transfer the snapshot before notifying ARM. |
| Display output | VDO selected six reusable slots through four plane registers. All 36 UHD NV12 pictures matched an independent FFmpeg decode in presentation order. ARM acknowledged `0x03220000`. |
| Panel | Each of the 36 complete 1024 × 576 UYVY surfaces selected by ch51 matched a reference conversion of the corresponding decoded picture. The 640 × 480 QEMU screen captures had 36 distinct image interiors. The native progress indicator advanced past one second. |

To reproduce the full-system test, use a private PAL test card containing the 36-frame moving-bars clip. Start the peer as for recording, replacing `--follow-parameters` with `--pace-qmp "$run/pace.sock"`. Use `-icount shift=1,sleep=off` and add `-qmp "unix:$run/pace.sock,server=on,wait=off"` to the QEMU options above. Press **P** after boot and **Enter** on the clip. The optional pacing pauses the virtual CPUs for worker execution on the final DMA chunk and for a display pulse. The CPUs run between chunks and during acknowledgement waits. The test runs slower than real time.

The peer sends one zlib-compressed NV12 picture (`VDO1` plus epoch-tagged `VDAT` packets) after VDO selects it. QEMU holds the next requested pulse until the VFX input claims the surface. The two AIFs at `0xf3800000` and `0xf3900000` latch the same frame. Their channel 3 descriptors write 1,920 bytes per half-row, skip 1,920 and repeat for 2,160 rows. DDR addresses come only from the guest. The model interprets this as horizontally subsampled UYVY. Actual chroma siting and filter coefficients are unknown.

The scalers at `0xf31a1000` and `0xf31b1000` read two overlapping 1,984-byte windows. The model discards 64 bytes at each inner edge before scaling to two 1,024-byte outputs per row. The normal VPH path reads the resulting 2,048-byte rows and combines the video with the guest OSD. In the control with no pixel transport, VDO and the time bar advanced while the picture stayed black. With no flow control the panel skipped pictures.

#### Playback audio and shutdown

Keep `--pcm` enabled during playback. The model consumes audio at the external output port without sending sound to the host speakers. The two scratch regions at `0x1fc20400` and `0x1fc23400` are each 12 KiB. The firmware alternates buffers at `0x1fc26400` and `0x1fc2f400`. The output task commits 45 × 128 bytes for 1,440 stereo pairs. Each output interrupt corresponds to a queued descriptor. Repeating the interrupt without a submission overflowed the task queue in a negative control.

The sync event uses bit 1 at `0x11000040`. The controller checks the output clock at `0x11000008` against 2,700 ticks per block. Leaving this latch at zero generated repeated `astc_checker` reports. The completion handler acknowledges bit 17 at `0x5c01c800`. The available-slot bits must survive that acknowledgement so the next packet can be submitted inside the handler.

In the isolated close test, 48 silent blocks accounted for 69,120 stereo pairs. The audio manager returned from state 3 to 1. Closing earlier in state 2 had triggered an assertion on event `0x8509` in `abb_mng.cxx`. The controller needs both the cyclic timer and the scheduler tick after `0x02040000`. Verify the firmware reply `0x02020000` separately from clip end `0x03220000`. An earlier timing experiment returned error `0x13` on a late `0x032b0000`.

In a full-system cold boot, the first blank ch51 buffer was followed by 36 different complete surfaces matching decoded positions 0 through 35. The ARM acknowledged clip end, then **P** returned to gallery entry 2/2 with its play icon. The peer reported 48 output blocks, zero queued descriptors and the ARM acknowledgement of `0x02020000`. There were no audio clock reports in this run. Returning to live view, seeking, audible playback and repeated playback still need separate tests.

#### Offline regression tests

Run `python3 -B -m unittest discover -s tests -p 'test_a7r2_beaune.py' -k player_pcm_drain` with the same fixture as the isolated video test below. This checks all 48 output blocks, the wrapped output clock, absence of audio timing reports and the actual close response.

The current model stores the accelerator planes separately. Adding the capture RAM base to every plane address overwrote the third picture's compressed input. The VDO plane registers select addresses in units of 64 MBP steps. Linear NV12 is a model of the output. Its physical tiling is unknown.

To reproduce the isolated test, set `A7R2_BEAUNE` to the private updater directory containing the Beaune images and `A7R2_PREROLL` to a directory with the seven initial 256-byte commands in `commands.bin`, both index rings in `indices.bin`, and the producer snapshots `video.bin` and `pcm.bin`. Run `python3 -B -m unittest discover -s tests -p 'test_a7r2_beaune.py' -k esp_preroll` with Unicorn and the optional native callback library configured. The test schedules the start and status commands without a subsequent ARM stop. It checks the assembled VDO pixels against independent display-order hashes and verifies the ESP bytes remain intact. The model accepts one contiguous input window up to 0xad0000 bytes and 64 pictures. Temporary decoded storage can reach 760 MiB. It does not stream long clips.

### Comparing a new failure with other cameras

Start with the same updater and check the reference revision before copying a model. Match the command, address space, buffer geometry and completion event against an unmodified 4.01 trace. Reproduce the failure on the smallest available input, then repeat the whole camera test. Keep the control and the first differing event with the result.

| Question | Reference and local check |
| --- | --- |
| Does the address belong to the same device? | [7RM2 4.01 cross-references](https://github.com/Gimmer268/lzpt-tools/blob/a8e4b71/research/tools/avcam_xrefs.py) locate 13 aligned SA3 base literals for `0xf35c0000`. Resolve PC-relative string references separately. |
| Can audio restart? | Compare [A5000 AudioIp](https://github.com/Oein/a5000-emulator/blob/05742f1/packages/emulator/qemu-overlay/hw/misc/cxd90014_regfile.c), its [two-clip test](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/movie/0010.%20clip-end-silence-second-clip-and-other-formats.md) and [A6400 AudioIp](https://github.com/AlphaPrism-dev/emulators/blob/397cf29/emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90045_audio.c). Sample both channel modes, positions and SA3 requests before and after stop. |
| Did the last sample reach the card? | [A6400 E1300023](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/1300023-avcam-audio-stop-delivery.md) separates STOP, final descriptors and inactivation. Check each 25p take for 1,920 stereo samples per picture, both FATs and every VCL unit. |
| Is playback displaying decoded frames? | [A5000 playback 0007](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/playback/0007.%20recorded-mp4-playback.md) checks sync samples and timing. Confirm progression on the actual panel and compare multiple positions with independently decoded frames. |

### Limits and earlier controls

The encoder splits writes at the MBP FIFO, 32 MiB video, 512 KiB PCM and 512-entry index boundaries. QEMU tracks space returned by the ARM's inclusive `0x04310000` cursors. The experimental `--follow-parameters` option follows contiguous groups of 12 pictures with a bounded catch-up loop. For the earlier short test, omit this option and use `shift=1`.

One 24.00 s take closed with `00000202` acknowledged and returned to standby. The 600 decoded pictures included 215 distinct images. All 4,800 slices matched and the audio track held 1,152,000 silent stereo pairs. The MP4 SHA-256 was `a79a95e97bacc564dbfd1b79242012a14a7a5f755688718ff2b1bb1a171f9ffa`. The camera timer showed 29 s. A 25.44 s file passed the card check but the controller failed during shutdown. Repeat tests have also encountered timing errors 0x17 and 0x14. Keep extra time for the firmware to drain its queues.

Use `--motion-trace "$run/motion.bin"` with OpenCV and NumPy to measure motion on the two 960 × 544 MES previews. The search excludes the four padded rows. Each record after the 16-byte MES1 header contains three little-endian 32-bit descriptor words followed by 240 × 135 signed 16-bit triples (dx, dy in preview pixels and luma SAD). The vectors are diagnostic. The encoder still uses synthetic block statistics.

Changing the instruction clock to `shift=0` also left 96 pictures on the card with 129 in the export. A separate timing trial switched from divider 2 to 1 at the first parameter command. The ARM target advanced from 14 to 266 as VDI advanced from 0 to 129 pictures. The guest reported `ImageParam_Sync.cpp:115`. This trial is excluded from the launcher. Compare the target in each `0x07150000` request with the controller count before assuming that a larger buffer would suffice.

#### Audio restart

The [A6400 readiness trace](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/2400027-movie-start-readiness.md) suggested tracing the earlier audio release. The failed 7RM2 run had the same readiness bytes `01 01 01 00`. Neither AudioIp channel left stopped mode `0x0c`. In this case the ADF Ioy011 sequencer reported state 1 on 526 consecutive polls. No second Beaune activation arrived.

On 4.01, SA3 source A alone produced the Zoom NR configuration acknowledgement (`0x14`). Signalling C for the verified dual image also delivered completion (`0x15`) and advanced the ADF state from 1 to 2. After the first stop the firmware turned SA3 off and started it again for the next take. This is a model of the installation event. The DSP stop write in E3600028 remains an offline result. Use the movie plugin events `zoom_callback`, `adf_zoom_state`, `adf_release` and `zoom_driver` to distinguish the stages.

With the same pinned AlphaPrism interpreter, add `--stop` to the offline Zoom command for a captured 4.01 share containing start 1, stop 2 and the two `0xbd2f0800` rings. On three snapshots (first recording, standby, second recording), the original DSP controller polled the worker and wrote 3 at `0x5de00c6a`. This test starts from a fresh DSP boot and checks all three stores into the share. It does not modify the live guest.

#### Two clips on one card

Record and stop with **R**, wait for standby and SA3 release, then repeat. The ARM firmware can reload Beaune between takes on the same socket. The peer retains the export number across that boot and creates an independent stream for the next movie. Use a fresh output directory. For the second movie on a card that started without clips, run the checker after QEMU exits.

```sh
python3 -B tools/a7r2_beaune_check.py "$card" "$run/stream-0002.h264" "$run/C0002.MP4" --clip-number 2 --moving-bars
```

One cold boot produced two 2,804,825-byte MP4 files. Each file had its own XML sidecar and JPEG preview. Both ADF releases passed through states 2, 3 and 0. Both controller closes were acknowledged. **P** opened entry 2/2 and **Left** selected 1/2. The test pattern restarts at frame zero on each take.

| Card file | Duration | Decoded NV12 matches | VCL matches | Silent stereo pairs | MP4 SHA-256 |
| --- | ---: | ---: | ---: | ---: | --- |
| C0001.MP4 | 1.44 s | 36/36 | 288/288 | 69,120 | `32888742ab2601914c1a432a1b5a3a1474dabe5c19d83e811c091ffa6333ddec` |
| C0002.MP4 | 1.44 s | 36/36 | 288/288 | 69,120 | `44b73cc1c9f3b9840570a277eac6b99bed1e52d88f12b396398ce7313896e026` |

#### Earlier controls

- Both AudioIp DMA positions advanced in the same `0x31800`-byte ring. At SA3 GO, the A and C masks were both `0x80`, B held a nonzero address and both C mailbox words were already zero. The [A5000 AAC setup](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/movie/0003.%20record-dataflow-and-playback-paths.md) requires a populated C mailbox. A direct transfer of that setup to this XAVC S mode lacks evidence.
- An early experiment raised C alongside A before the other recording components were working. It produced no clip. The later comparison tracked the separate Zoom NR completion and the next recording attempt.
- The default AVCHD 50i profile in a separate CN2 control stayed on the still screen after R. That run did not reach the 4K failure state. No native HD encode or playback claim follows from it.

[E2400027](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/2400027-movie-start-readiness.md) distinguishes submission from completion on the ILCE-6400. The lens control suggested by [E0827](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc1882166d16a08a26a9eda201aefd6950e6be/docs/evidence/0827-ilce-7rm4a-movie-needs-pl330-audio-io-and-a-lens.md) still showed the slot 2 mismatch before live metering was added.

For longer takes, record the ARM target and controller input count alongside the ring cursors. Verify the close acknowledgement and return to standby, then check the closed card and decode both tracks.
