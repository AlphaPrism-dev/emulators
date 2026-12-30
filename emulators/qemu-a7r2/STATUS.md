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
| Native movie mode | XAVC S 4K 25p 100M selection, REC overlay and changing monitor image | Stop stalls and no finalized movie has been recovered |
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

Two monitor output buffers feed the display in the tested 4K mode. The red REC label comes from the guest UI. Stopping can stall. The optional PCM model supplies silence and the experimental kit lens can disconnect after retries.

The separate [host experiment](docs/MOVIES.md) completed six takes, including 1080p and UHD transfers through an isolated SDHCI controller. Its HOST HLE label appears only on the emulator surface. The native gallery cannot see those clips.

## Testing boundaries

- `python3 -B -m unittest discover -s tests` runs 24 device and front-end checks, ten preparation tests and eight movie and storage cases without proprietary inputs. These include the explicit opt-in requirement, FAT layout, profile isolation, display restoration and a card-only replay.
- End-to-end tests require a local 4.01 update. A logical NAND is optional. Runtime files stay local.
- Long sessions, other firmware revisions, EVF, full control coverage and hardware accuracy remain open. This is an experimental target for a dedicated QEMU checkout.
