# What works on the Sony α7R II

[Overview](README.md) · [Reproduce a capture](docs/RUN.md) · [Device notes](docs/reference/RE_FRONTEND.md)

**Target** · ILCE-7RM2, firmware 4.01, QEMU 10.1.0, ARM TCG. These are emulator observations from one body configuration. They do not measure camera image quality, stabilization accuracy or card speed.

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
| Movie mode | XAVC S 4K 25p 100M selection, REC overlay and changing monitor image | No validated video file, audio track, muxing, playback or measured bitrate |

## What the pixels show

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

Two monitor output buffers feed the display in the tested 4K mode. The red REC label comes from the guest UI. Stopping can stall, and a decodable 1080p or 4K file remains unverified. The optional PCM model supplies silence. The experimental kit lens can disconnect after retries. A recording claim needs a finalized file, decoded frames and a repeatable start and stop sequence.

## Testing boundaries

- `python3 -B tests/test_a7r2_frontend.py` runs 24 checks with no proprietary inputs. It exercises the hardware interfaces and the explicit opt-in requirement.
- Owner tests require matching firmware and NAND. They cover boot, controls, saved media, playback in a fresh process and external pixel checks. Runtime files stay local.
- Long sessions, other firmware revisions, EVF, full control coverage and hardware accuracy remain open. This is an experimental target for a dedicated QEMU checkout.
