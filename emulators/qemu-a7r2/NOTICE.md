# Authors and licensing

This port is distributed under [GNU GPL version 2](LICENSE). Individual notices and SPDX identifiers in the sources remain in force. Keep this file and the original source headers with redistributions. No rights to Sony firmware or camera data are granted here.

## Source lineage

- [QEMU](https://gitlab.com/qemu-project/qemu/-/tree/v10.1.0) provides the base system. This repository distributes changes to that source tree and separate device files. QEMU retains its own copyright and per-file licensing.
- [Oein and the A5000 contributors](https://github.com/Oein/a5000-emulator/tree/05742f1b2e236e271f1829902358b9be7ec45182/packages/emulator) developed the board, CXD90014 models, boot approach and a5kcopy helper on which this port builds. The original GPLv2 license is included. The A5000 patch and board are retained for the QEMU 10.1 build. The lens and audio work also draws on revision 05742f1.
- [Kagan (Kagander)](https://github.com/Kagander/a6k-emulator), [voxivoid](https://github.com/voxivoid/a6000-qemu) and [AlphaPrism contributors](https://github.com/AlphaPrism-dev/emulators/tree/397cf29fbb9f26719e746aa5bb384d2c47fe715c/emulators/a6000) developed the A6000 port and extensions. The JPEG, ZIMA, PPU, PRE and ZMA adaptations retain their GPL-2.0-or-later notices. The AIF, display and SA paths also draw on that work.
- [AlphaPrism research](https://github.com/AlphaPrism-dev/prism-research/tree/c9acb6dba70f9a00f52b0cf6ec4bd41a276883f4) provided the A6400 cRAW2 packing and SD references. The A7C and A7R IIIA informed the serial protocol comparison. See the [evidence index](docs/reference/RE_FRONTEND.md) for the A7R IVA, A6400 and other cross-camera results.
- [Gimmer268/lzpt-tools](https://github.com/Gimmer268/lzpt-tools/tree/main/research) provided ILCE-7RM2 firmware research. [ma1co/fwtool.py](https://github.com/ma1co/fwtool.py) is an external local dependency for preparing owner inputs. Neither tool is bundled.
- The updater-only path adapts [André Domingues' A6000 NAND builder](https://github.com/AlphaPrism-dev/emulators/blob/c73a6d0653abed745153dc603652f6c42a480364/emulators/a6000/tools/mknand_synth.py) and the [A6000 SD image writer](https://github.com/AlphaPrism-dev/emulators/blob/397cf29fbb9f26719e746aa5bb384d2c47fe715c/emulators/a6000/tools/mksd.py) from voxivoid and Oein. The 4.01 partition map, settings, log configuration and region checks are specific to the A7R II.
- The [recording and playback notes](docs/MOVIES.md#what-carries-over-from-other-cameras) credit Oein's A5000 work on intra prediction, thumbnails, decoder lookahead and [field timing](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/playback/0006.%20trick-play-field-bit.md). The [AlphaPrism comparisons](docs/MOVIE_COMPARISON.md) informed picture order, audio delivery, controller replay and restart tests. The offline Zoom NR replay uses the separately installed AlphaPrism interpreter. The Beaune peer uses Unicorn. FFmpeg reconstructs playback pictures and uses libx264 for fixed photos and image sequences.
- The ILCE-7RM2 integration, tests and validation are maintained by [frozencaviar](https://github.com/frozencaviar).

Historical comments referencing firmware 1.10 or 3.21 and documents such as HARDWARE.md or RE_WARM_RESUME.md refer to the upstream A5000 or A6000 work. They do not establish identical behavior on the ILCE-7RM2. For this port use [STATUS.md](STATUS.md).

Sony and its product names belong to their respective owners. The screenshots illustrate emulator behavior. This independent project is unaffiliated with Sony.

## AlphaPrism license notice for MIT-covered material

MIT License

Copyright (c) 2026 ivica00

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY,
FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO EVENT SHALL THE
AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES OR OTHER
LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE
SOFTWARE.
