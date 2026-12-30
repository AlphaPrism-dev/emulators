# Front-end notes for ILCE-7RM2 4.01

[Results](../../STATUS.md) · [Board](../../qemu-overlay/hw/arm/sony_a7r2.c) · [qtest cases](../../tests/test_a7r2_frontend.py)

## Where emulation begins

The board models a quad Cortex-A5 system with 1 GiB DDR. A short boot stub, inherited interrupt routing and NAND geometry supply initial board state. The guest helper sets cold boot in the in-memory settings copy. The stage-two kernel, camera application and menu code come from the owner's files. Register-file fallbacks preserve writes for partially modeled ranges. Use `-d unimp` for diagnostics and keep logs private.

`research-hle=on` explicitly accepts these assumptions. Without it the machine exits before boot. The launcher also selects `submicro=on` and supplies two locally extracted status frames. Still processing, image injection, UHS-I, audio capture and the experimental lens have separate controls.

## From shutter to card

1. **Body communication.** SIO4 models the `0x39` family for stabilization startup and mode changes. SIO3 carries status slots and the single-shot CAIF exchange. The shutter state advances through exposure and readout. The CAIF model supplies placeholder metadata.
2. **Input and timing.** The DFE model accepts synchronization requests. The second input at `0xF3121000` tracks its own generator run bits. Position values stand in for active and idle states. This register behavior alone does not establish a second physical ISP.
3. **RAW data.** Five observed FE1 channel 0 transfers address the same compressed frame. The [AIF model](../../qemu-overlay/hw/dma/cxd90014_aif.c) validates the geometry and copies the requested regions. The [ZIMA model](../../qemu-overlay/hw/misc/cxd90014_zima.c) packs a synthetic mosaic from the selected input. The firmware writes the ARW container.
4. **JPEG data.** The guest supplies headers and descriptors. The model reports intermediate strip lengths and generates the full scan at merge time. The preview end position must include the initial offset and the end marker. `test_jpeg_preview` checks both a truncated length and a valid preview.
5. **Display.** VPH follows the guest's display buffers for the image and overlay. Packed playback has a color path, while live view uses luma. Changing source or restarting without the original scene distinguishes a saved preview from live input.

## Storage and movie monitoring

The Sony slot opts into the empty CMD42 response only on an unlocked, password-free virtual card. `sd-uhs-u3=on` additionally enables the slot's vendor timers, CMD11 voltage transition and CMD19 tuning. The SDHCI patch consumes the tuning data internally. The test card is a sparse host file. Never aim the drive option at physical media.

The movie experiment matches the two specific APL jobs with input size 1984 × 2160 and output size 1984 × 540. Their `+0x420` destinations correspond to the monitor buffers observed on channel 51. These buffers say nothing about the encoder output. Audio capture advances a silent 48 kHz stereo buffer. The separate `-global cxd90014-sa.audio-boot=on` experiment is off by default. Neither switch establishes a working soundtrack.

## Cross-camera references

| Evidence | Relevance to this port |
| --- | --- |
| [A6000 machine](https://github.com/AlphaPrism-dev/emulators/tree/397cf29fbb9f26719e746aa5bb384d2c47fe715c/emulators/a6000) | JPEG, playback, input and device models |
| [E0715](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/0715-qemu-f01-playback-capture-uhs-mmio-and-kexec-prereqs.md) | SD tuning and storage prerequisites |
| [E0817](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/0817-qemu-iif1-sgc-run-bit-unblocks-4k-movie-start.md) | Second input run bits |
| [E0822](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/0822-ilce-7rm4a-ilce-6400-arw-strip-is-fe-aif-craw2-buffer.md) | Comparing a file strip with the front-end buffer |
| [E0825](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/0825-ilce-7rm4a-movie-live-view-and-thumbnail-fill.md) and [E0827](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/0827-ilce-7rm4a-movie-needs-pl330-audio-io-and-a-lens.md) | Distinguishing monitor output from recording, lens and audio dependencies |
| [A5000 movie research](https://github.com/Oein/a5000-emulator/tree/main/docs/RE/movie) | Same-generation lens and audio experiments |

For original authors, historical source comments and license terms, see [NOTICE.md](../../NOTICE.md).
