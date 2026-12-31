# Movie emulator comparison

[Overview](../README.md) · [Results](../STATUS.md) · [Reproduce the movie tests](MOVIES.md#record-a-short-4k-clip)

Evidence checked on 2026-12-31. The A7R II results below come from local runs with firmware 4.01. The other rows use the cited authors' tests. A capability outside a test's scope remains unconfirmed. The projects use different scenes, clocks and codec models, so these results do not measure relative speed or hardware accuracy.

| Model | Recording evidence | Playback evidence | What to compare next |
| --- | --- | --- | --- |
| [A7R II](MOVIES.md#replaying-a-dma-refill) | The Sony writer saved a 600-picture UHD25 PAL movie with silent audio. Separate runs covered five consecutive 24-picture takes and a 192-picture clip with stereo tones. | A cold boot played all 192 pictures and drained 256 PCM blocks. [Forward and reverse at speed 1](MOVIES.md#first-speed-fast-forward-and-rewind) matched the selected pictures on two more boots. Both closed cleanly. | Test speeds 2–4, resume and stepping on longer clips. Repeat recordings with sound under other menu presets. |
| A5000 | [Two recordings and multiple formats](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/movie/0010.%20clip-end-silence-second-clip-and-other-formats.md) include MP4/AAC and AVCHD 60i FX/FH. AVCHD 24p produced a zero-byte clip. | [Recorded MP4](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/playback/0007.%20recorded-mp4-playback.md) reached 195/195 pictures. A [separate 60 s test](https://github.com/Oein/a5000-emulator/blob/05742f1/docs/RE/playback/0006.%20trick-play-field-bit.md) with a repeated 6 s clip covered all four MP4 speeds in both directions, slow play, stepping and resume. The later format test also reports AVCHD forward speeds 1–4. | Compare the displayed picture and the return to normal speed after each change. |
| A6400 | [E2300049](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/2300049-imola-24p.md) covers 36 synthetic pictures at each 4K 24p preset, 60M and 100M. [E6400014](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/6400014-imola-result-cuts.md) checks five HD60 and five UHD30 recordings, 1,320 pictures in total, and the final result ring for each. | These reports validate files, clocks and encoder results. Continuous 4K playback in the guest remains unconfirmed in these reports. | Check track origins, final samples and per-take result acknowledgements in addition to file counts. |
| A7R IVA | [E0827](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/0827-ilce-7rm4a-movie-needs-pl330-audio-io-and-a-lens.md) reports a 1080p59.94 file with 59 decodable pictures and stereo LPCM. | The cited clip check used a host decoder. | Compare audio DMA setup and lens-dependent recording readiness. |
| [A6000](https://github.com/Kagander/a6k-emulator/blob/7082b40/README.md) | This project lists movie recording and sound as unsupported. | The still gallery supports index, histogram and zoom. | Compare still playback and the desktop controls. |
| [FX2](https://github.com/AlphaPrism-dev/emulators/blob/397cf29/emulators/qemu-fx2/README.md#L414-L427) | The stock UI writes 4K 25p 140M 4:2:2 on SD with a supplied stream. The report lists a second REC in the same session as unsupported. | The reported check validates the exported clip. | Compare mode selection, SD admission and file checks separately from encoding. |

### Other useful baselines

- [Gimmer268](https://github.com/Gimmer268/lzpt-tools/blob/a8e4b71/research/README.md) studies the same ILCE-7RM2 4.01 firmware. Use it to identify functions and registers before porting behavior from a different chip. Its function-level experiments have a different scope from the full-system movie tests.
- [A7R IIIA](https://github.com/AlphaPrism-dev/emulators/blob/397cf29/emulators/qemu-a7rm3a/README.md#L52-L60) reached AV-CAM and live-view DMA. The cited boot report leaves visible UI and recording unverified.
- [A7C E0889](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/0889-ilce-7c-203-fn-shutter-and-capture-admission.md) verified both shutter contacts in the stock UI. The two bounded trials produced no still file. This is useful for input checks.
- [RafalB82](https://github.com/RafalB82/sony-a6000-re/blob/fe1f6ae/README.md#L115-L116) also describes A6000 video playback on a separate firmware project. Keep that observation separate from the features of Kagander's emulator.

## Scope of the local results

The 4.01 guest owns movie control, card access and MP4 writing. The moving-bar encoder uses a dedicated CABAC model. General image sequences use host libx264. Playback uses FFmpeg to reconstruct pixels and QMP to pace virtual time. PCM checks refer to the external port. None of these tests measure real-time throughput on a physical camera.

The [host recorder](MOVIES.md) supports additional HD and UHD modes. Only the PAL UHD25 path above has passed the local Beaune recording and native playback checks. The 24 s recording, the shorter stereo clip and the five-take test are separate runs. One longer 25.44 s recording left a readable file but failed controller shutdown. It does not count as a clean stop.

For still images, the A7R II produces full-resolution JPEG and LibRaw-readable ARW files. [E0822](https://github.com/AlphaPrism-dev/prism-research/blob/0dbc188/docs/evidence/0822-ilce-7rm4a-ilce-6400-arw-strip-is-fe-aif-craw2-buffer.md) documents the A6400 and A7R IVA comparison against a known raw test pattern.
