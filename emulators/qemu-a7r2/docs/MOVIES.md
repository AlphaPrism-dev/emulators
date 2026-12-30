# Movie experiments on ILCE-7RM2 4.01

[Project](../README.md) · [Recorder](../tools/a7r2_movie.py) · [Rate comparison](../tools/a7r2_movie_bench.py) · [SDHCI test](../tools/a7r2_sd_bench.py)

The normal launcher sends the Movie key to Sony's software. The firmware can enter 4K monitoring and show REC. Stop and file finalization are still unresolved. The optional host recorder below makes repeatable video samples while that work continues.

| 1080p playback | 4K playback after SDMA verification |
| :---: | :---: |
| ![1080p host playback on the QEMU panel](images/a7r2-movie-hd-play.png) | ![UHD host playback on the QEMU panel](images/a7r2-movie-uhd-sdma.png) |

## Run a take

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
- FFmpeg encodes 8-bit 4:2:0 H.264 High with BT.709 signaling and a silent 48 kHz stereo LPCM track. The test files lack Sony clip metadata, database updates and XAVC S compliance verification. Playback decodes video into the QEMU panel under a visible HOST HLE label. The native gallery has no access to these clips.
- The host builds a separate card for each take. By default it writes the payload directly. With `--sdma`, a second, firmware-free QEMU board writes and reads back the payload through the modeled SDHCI controller. The host builds the directory and FATs in both cases. The running camera's card is never edited by the recorder.
- The verifier compares both FATs, walks the directory and cluster chain, checks the clip digest, probes the two streams and strictly decodes both. The playback test removes the loose file before pressing P. The video panel is independent of the guest's framebuffer and is restored to the guest at end of play.

## Results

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

- Both RC instances enabled the channel 1 and 3 interrupt nibbles. The two output paths ran while the driver repeatedly logged `rcct_DistCorrectionV` error 7 and `RCV overflow`. No finalized MP4 appeared after the second R. The optional kit lens reported detach retries.
- SA3 armed C with mask 0x80 while both C mailbox words remained zero. An isolated experiment raised C alongside A. The firmware acknowledged it, sent no follow-up SA3 command and produced no clip. That change was discarded.
- The default AVCHD 50i profile in a separate CN2 control stayed on the still screen after R. That run did not reach the 4K failure state. No native HD encode or playback claim follows from it.

The next useful comparison is to correlate RC request allocation and release with each paired completion and the first encoder submission. The [A5000 investigation](https://github.com/Oein/a5000-emulator/blob/main/docs/RE/emulator/RE_MOVIE_STANDBY.md) separates the DRAM interrupt from the IIB path. [AlphaPrism E0827](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/0827-ilce-7rm4a-movie-needs-pl330-audio-io-and-a-lens.md) motivates independent lens, audio and DMA controls on this body.
