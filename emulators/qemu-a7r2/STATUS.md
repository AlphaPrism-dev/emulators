# What works on the Sony α7R II

[Overview](README.md) · [Reproduce a capture](docs/RUN.md) · [Device notes](docs/reference/RE_FRONTEND.md)

**Target** · ILCE-7RM2, firmware 4.01, QEMU 10.1.0, ARM TCG. Tests cover the default updater profile and an optional dump-backed setup. They do not measure camera image quality, stabilization accuracy or card speed.

| Path | Observed result | Boundary |
| --- | --- | --- |
| Boot and UI | Two-stage boot to the Sony shooting screen, menu navigation and playback | Custom stage one loads the stock kernel, initrd and camera software from local inputs |
| Live view | Moving luma ramp or a local grayscale scene under the camera UI | Optional input at the front end, no sensor noise, exposure model or autofocus loop |
| Controls | Half-press and full-press reach exposure and readout | SIO3 message exchange, simulated sensor metadata |
| IBIS | Startup and mode commands receive replies | SIO4 protocol model only, no physical stabilization or controller firmware execution |
| Storage | 4 GiB FAT32 card, media database creation and persistent stills | Optional UHS-I path negotiates SDR50. U3 is an advertised capability |
| JPEG | 7952 × 5304 file, valid preview, two consecutive captures | High-level codec generates a scan from a test scene. Strip timing and lengths are approximations |
| Compressed RAW | LibRaw decodes an 8000 × 5320 mosaic with a 7952 × 5304 active area | Synthetic cRAW2, no uncompressed RAW or physical sensor readout |
| Playback | A fresh process opens both photos and pages between them | Full-screen playback uses the embedded 1616 × 1080 preview. Zoom and index behavior need more testing |
| Sony 4K recorder | Five consecutive clips, a separate 600-frame take and two clips with stereo tones | PAL 25p with the optional Beaune peer. The bar encoder models a subset of AVC. Image sequences use libx264. Longer runs can fail during shutdown |
| Sony 4K player | 192/192 UHD pictures matched in order. First-speed forward and reverse both closed cleanly and **P** restored live view | FFmpeg reconstructs pixels. QMP paces playback. Higher speeds, repeated playback and host speaker output remain open |
| [Optional host movies](docs/MOVIES.md) | Repeated HD and UHD recording, FAT32 readback and playback in the QEMU panel | Host FFmpeg, silent LPCM and a separate test image. Sony XAVC S compatibility remains unverified |

## Updater-only validation

A clean working directory contained the build, tools and a local copy of the [Windows update](docs/RUN.md#boot-from-the-sony-update). There was no `artifacts/dump` directory or existing card. The `CX79500_UC2` factory template reached the Sony UI, initialized the card and saved a RAW + JPEG pair. Repeating preparation left the same state files in place. The panel below shows the saved photo reopened after quitting QEMU and starting a new process with grayscale live input.

![Native playback of the first updater-only exposure after a restart](docs/images/a7r2-updater-playback.png)

| File on the generated card | Size | External check |
| --- | ---: | --- |
| `DSC00001.JPG` | 1,277,952 bytes | 7952 × 5304 RGB decode |
| `DSC00001.ARW` | 42,795,008 bytes | LibRaw 0.21.4, 8000 × 5320 mosaic, active samples 512–15380 |

Two independent preparations produced the same color-bar strip digest, `2d9582961163a8b6bb78ba235ce9b6d93174c6b5290e51751c8f29f1567b2b9b`. The downsampled RGB mean absolute difference was 1.362/255. The factory template does not reproduce a particular body’s calibration.

### Simplified Chinese profile

The generator now places both Chinese fonts and the icon font from the updater into the work partition. A fresh `CX79501_CN2` boot reached the Chinese interface and saved the color bars. After restarting with the illustrated lake, the camera wrote a 2,359,296-byte JPEG and a 42,926,080-byte ARW. The mosaic ranged from 562 to 15,124. LibRaw and JPEG renders differed by 1.580/255 at 960 × 640.

| Chinese menu | Guest playback after the second shot |
| :---: | :---: |
| ![Chinese menu](docs/images/a7r2-menu-cn.png) | ![Lake on the second page](docs/images/a7r2-still-playback-cn.png) |

## Two-scene test with a logical dump

| First exposure | Second exposure |
| :---: | :---: |
| ![Color bars with the playback counter at 1 of 2](docs/images/a7r2-playback-bars.png) | ![Lake with the playback counter at 2 of 2](docs/images/a7r2-playback-lake.png) |

The two images above are panel captures from the camera's own playback screen after restarting QEMU. The on-screen clock belongs to the guest. The illustration below is a separate render of the lake's compressed RAW pixels using LibRaw. The file embedded in the camera preview was not used for the RAW check.

![Downsampled LibRaw render of the illustrated lake](docs/images/a7r2-raw-lake.png)

| Test scene | Compressed strip offset | Strip length | Mean absolute RGB difference from JPEG |
| --- | ---: | ---: | ---: |
| Color bars | 233,472 | 42,560,000 bytes | 1.362 / 255 |
| Lake | 371,712 | 42,560,000 bytes | 1.586 / 255 |

For each exposure the compressed strip matched the corresponding FE1 channel 0 buffer by SHA-256. The [checker](tools/verify_a7r2_still.py) reads the offset from each ARW, decodes the mosaic with LibRaw 0.21.4 and compares 960 × 640 RGB images. The two encoders share a scene. JPEG generation does not develop the RAW mosaic. The numbers test scene consistency only.

## Movie experiments

<img src="docs/images/a7r2-4k-lake.png" width="480" alt="Grayscale simulated movie monitor with the red REC overlay">

The monitor above shows a simulated scene under the guest's REC overlay. In the [Beaune experiment](docs/MOVIES.md#record-a-short-4k-clip), Sony's firmware writes the MP4, XML and JPEG preview. Use `--shared-scene` to feed the same source to the monitor, recording and both thumbnail sizes. The tests below used separate runs.

| Test | What was checked |
| --- | --- |
| [Record twice in one boot](docs/MOVIES.md#two-clips-on-one-card) | Each 1.44 s MP4 contained 36 matching UHD pictures, 288 coded slices and 69,120 silent stereo pairs. Both stops returned to standby. |
| [Longer recording](docs/MOVIES.md#limits-and-earlier-controls) | The 24.00 s file passed all 600 picture and 4,800 slice checks. Its guest timer showed 29 s. A 25.44 s file passed validation but the controller failed during shutdown. |
| [Five consecutive recordings](docs/MOVIES.md#motion-costs-and-firmware-accounting) | Five 0.96 s clips closed in one session. All 120 decoded pictures and 960 coded slices matched. |
| [Shared scene and stereo](docs/MOVIES.md#shared-scene-p-skip-and-stereo-audio) | Two recordings lasted 7.68 s and 1.44 s. All 228 pictures, 1,824 slices and timed metadata positions matched. The test pattern measured 12.34 Mbit/s with the 100M preset. |
| [Photo sequence](docs/MOVIES.md#motion-compensated-image-sequences) | A 24-picture pan passed the card check with 192 matching slices. All six P pictures contained nonzero motion vectors. |
| [Panel verification](docs/MOVIES.md#beaune-playback) | Channel 51 delivered all 36 matching 1024 × 576 surfaces and the panel showed 36 distinct picture interiors. After [48 silent audio blocks](docs/MOVIES.md#playback-audio-and-shutdown), **P** returned to gallery entry 2/2. |
| [Streaming playback](docs/MOVIES.md#replaying-a-dma-refill) | On a cold boot, all 192 VDO pictures matched the source. The guest acknowledged 203 results, including clip end and close. All 256 PCM blocks drained. Audio matched outside the 10.67 ms fades at each end. |
| [Playback controls](docs/MOVIES.md#first-speed-fast-forward-and-rewind) | Speed 1 selected frames 26 → 98 → 170 forward and 26 → 2 in reverse. Two independent boots acknowledged 45/45 and 161/161 results respectively. Both returned to live view after exit. |

The [startup mailbox regression](docs/MOVIES.md#replaying-a-dma-refill) reproduced a missed command during a burst of requests. The firmware now releases the pending slot after nine timer ticks in that trace. A separate 192-picture journal replay matched all outputs. The player streams 24-picture groups with bounded lookahead. Timing remains experimental. Stereo tests cover WAV input and the external PCM output port. Physical microphone and speaker support remain open.

See the [cross-model comparison](docs/MOVIE_COMPARISON.md) for A5000 playback controls, A6400 recording formats and the limits of each test.

The separate [host experiment](docs/MOVIES.md) completed six takes, including 1080p and UHD transfers through an isolated SDHCI controller. Its HOST HLE label appears only on the emulator surface. The native gallery cannot see those clips.

## Testing boundaries

- [Test discovery](docs/BUILD.md#build-and-test) found 117 cases. With the public setup, 101 passed and 16 skipped. All 117 passed with local firmware, replay fixtures and the rebuilt helper. The manual full-system runs above are separate.
- End-to-end tests require a local 4.01 update. A logical NAND is optional. Runtime files stay local.
- Long sessions, other firmware revisions, EVF, full control coverage and hardware accuracy remain open. This is an experimental target for a dedicated QEMU checkout.
