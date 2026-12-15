# Trying another camera with your AI assistant

The `sony-fx2` machine boots one camera on one firmware: the Sony ILME-FX2, body firmware 1.01. This page is for
a researcher with a **different Sony body** (or the FX2 on another firmware version) who wants an AI coding
assistant (Claude Code, Codex or similar) to adapt the work. It lists what is FX2-specific, how the repo found each
value, and gives a starter prompt.

Be clear about what this means: it is research, not a setting. Nothing here has been run on another body. The FX2
work in STATUS.md ran from 2026-11-29 to 2026-12-03 with the a6700 machine as a head start; a new body will likely
take longer [assumption]. Expect the AI to be wrong when it guesses. The rules below are there to stop guessing.

Placeholders: `<repo>` = your checkout, `<model>` = your body (for example `a7iv`), `<fw>` = its firmware version.

## First: which SoC is your camera?

The SoC decides where you start. Confirm it from your own firmware (the dtb `model` string and `CXD9005x`
strings), not from a list.

| SoC | Bodies with evidence in this repo | Start from |
| :--- | :--- | :--- |
| CXD90057 (BIONZ XR, AArch64, 4x Cortex-A35) | ILME-FX2 (this machine); ILCE-6700 (same SoC: the GPE, PBL timer, ADC and GPIO models here were ported from it); FX30 (same decrypt key, [`docs/map/bionz-xr.md`](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/map/bionz-xr.md) in prism-research) [inference for the FX30] | `sony-fx2` (this folder), and [`../qemu-a6700/`](../qemu-a6700/README.md) |
| CXD90045 (BIONZ X, ARM32) | a6400 family, a6100, ZV-E10, a7C and others | [`../qemu-a6400/`](../qemu-a6400/README.md) (8 bodies in one machine) or [`../qemu-a7c/`](../qemu-a7c/README.md), and [`docs/ADDING_A_BIONZX_CAMERA.md`](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/ADDING_A_BIONZX_CAMERA.md) |
| CXD90014 | a6000 | [`../a6000/`](../a6000/README.md) |

Other BIONZ XR bodies (A7 IV, A7S III, FX3, ZV-E1, A7C II and so on) have no SoC proof in this repo [not traced].

### Example: you own an A7 IV (or another body with no emulator here)

The FX2 steps in README.md will not run your camera, and the FX2 emulator cannot be tested without an FX2. What
you can do is tell your AI to redo the FX2-specific values below for your body. Concretely:

1. Get your body's update file and try to decrypt it offline. The CXD90057 scheme used here came from the `a7iv`
   branch of DavidBuchanan314/fwtool.py ([E9200](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/9200-a6700-bionz-xr-offline-firmware-decrypt.md)).
   That branch name hints the A7 IV uses the same scheme [inference: not tried on an A7 IV update].
2. Confirm the SoC from the decrypted dtb (rule 1 of the prompt below). Only if it is CXD90057 is this folder the
   right start.
3. Read your own `Backup.bin` (README.md, input 2: on the FX2 it was read with a read-only step of the FX2 open gate kit; for other XR bodies the same kind of step has to be written). Without it
   the UI will not come up, at least on the FX2.
4. Then ask the AI to go through each section below in order (machine, `run.sh`, eMMC builder, plugin, harness)
   and, for every value in the tables, show you where your firmware puts it, before it changes a file.

## What is FX2-specific, file by file

### `qemu-overlay/hw/arm/sony_fx2.c`: the machine (board model)

What it does: describes the SoC and board to QEMU (memory map, interrupt controller, timers, eMMC, SD, PCIe,
display engine, keys) and loads the kernel the way Sony's bootloader does.

| Item | FX2 value | How it was found |
| :--- | :--- | :--- |
| RAM base and size | `0x4_0000_0000`, 4 GiB (`mem=4G` in kemco.txt) | dtb + kemco.txt |
| GIC-400 | GICD `0xf13a1000`, GICC `0xf13a2000`, 256 SPIs | dtb ([DTB_DECODE.md](DTB_DECODE.md)) |
| UART PL011 | `0xf1000000`, SPI 218 | dtb |
| Generic timer | 2 MHz, PPIs 29/30/27/26 | dtb |
| CPUs | 4x cortex-a35 | dtb |
| PCIe (pcie_n, pcie_m0 for CFexpress) | DBI, config window, link word, SPI per root port | dtb + driver code |
| crypt-eMMC engine | `0xf10e0000` | `-d unimp` trace + `crypt-emmc.ko` |
| eMMC SDHCI | `0xf10d6000`, SPI 176, 128-bit ADMA2 descriptors | trace + `emmc.ko` |
| PL330 DMA, SCU (PLL lock, card detect), PBL timer, key ADC, GPIO port 17, GPE0/1, LDEC, eSRAM, SD slots | see the comments next to each block | trace + the kernel's static device table + driver code; several from the a6700 machine |
| Boot contract | DTB read at RAM + `0x2000` (x0 ignored), cmdline "kemco" block at RAM + `0x1000`, entry at EL1 | disassembly of `setup_machine_fdt()` and `setup_arch()` (STATUS.md Milestone 1) |
| Secondary-CPU mailbox | `FX2_SMP_MAILBOX` = Image + `0x60ee50`, checked by `QEMU_BUILD_BUG_ON` | disassembly of this kernel build; **moves with every kernel** |
| Opt-in models | properties `gpe-execute`, `sfifo-complete`, `gpe-draw`, `gpe-sprite`, `hwtimer-irq`, `adc-model`, `gpio17-model`, `pcie-n`, `pcie-m0`, `sd-slot` | added one at a time as boot blockers were found |

Note: the a6700 `Image` starts at **EL3** and needs a trampoline (`../qemu-a6700/README.md`, "Boot contract").
Check the first instructions of your `Image`.

Some comments cite `artifacts/analysis/fx2-qemu-driver-regmaps.md` and similar files. Those are not in the public
copy; the method (decode the kernel's static device table in `vmlinux`) has to be redone on your kernel.

### `patches/`: changes to QEMU itself

Generic SDHCI, PL330, SD, NVMe, WFE and timer fixes against QEMU v11.1.3. They carry no FX2 addresses (only
`sony_fx2.c` turns their properties on). They are likely reusable on other CXD90057 bodies [inference].

### `run.sh`: inputs and boot command

- Firmware paths: `firmware/extracted_FX2_BODYDATA/...`, `cxd90057.dtb`, the `nflasha3` kernel, initrd and
  `av-cam.bin`.
- Bootloader hand-over addresses: Backup at PA `0x404000000`, LIRO table (`av-cam.bin`) at PA `0x401000000`.
  Both come from `memrsv=` lines in `kemco.txt`; read your own `kemco.txt`.
- Backup byte offsets `0x7C703` (Bluetooth) and `0x955AC` (File Name Format).

### `tools/build_emmc_fixture.py`: the eMMC image

- `REAL = (3, 5, 7, 8, 15)`: which partitions the update carries. Check your `partinf.conf` and update.
- Partition table magic and version `8246` / `2.00`, read from `emmc.ko` (the a6400 uses another version).
- Opt-in library patches: `libBTUtils.so` `0x3728`/`0x3784`, `libupdaterufp.so` `0x5E3C`/`0x5E84`. The script
  checks the stock instruction first, so a wrong offset stops instead of corrupting.

### `plugins/cp_responder.c`: the companion-chip stand-in

What it does: the FX2 has a second chip (the companion CPU, reached over PCIe) that is not emulated. The plugin
answers its messages, fakes encoder output (`mcsim=`), thumbnails (`mcthm=`), the TC/UB widget (`cpwidget=`),
the RTC (`rtc=`), PCIe DMA done (`pcidone=`), and remaps keys (`keymap=`). It is the most build-specific file.

- `osal_uipc.ko` load address `0xffffff80005c9000` (override with `base=`) and the `OFF_*` offsets inside it.
- User-library hooks, each matched by library offset plus the exact instruction word: `AVBBC_RCV_OFF`,
  `AVBBC_SND_OFF` (libInfraAvbbc), `MPR_ENCOPEN_OFF`, `MPR_DATACOPY_OFF`, `MPR_THMWRITE_OFF` (libmpr).
- The `udate.ko` RTC hook (a 3-instruction pattern) and the InfraInput queue id.
- Queue ids and command codes everywhere (for example `0x9004015e`, `0x92b4086f`). They are firmware facts and
  may differ per body [inference].

### `harness/`: option files and scripts

- `args_pcidone.txt`, `menu_extra*.txt`, `*_opts.txt`: queue ids for `sink=`, `noreply=`, `mccomp=`, `inject=`;
  kernel addresses in `pcidone=`; the `cpdmm=` and `set=` windows; library offsets in `lpatch=`, `lset=`, `ltrace=`.
- Key values: `gpio17-in` words (`0x304000` C1, `0x144000` HOME, released `0x344000`) and the `keymap=` codes
  (`keymap=70f8>1ab:66>71c9=2:718c>1f0`).
- Screen names the scripts wait for: `rep_shooting -> scr0132_0001` (live view), `scr0008_0003` (movie ready),
  and the movie-ready trace `+35a40a8 ... x0=30`.
- More Backup offsets: `0x6686e` (Auto Power Off disable, set by hand; README.md) and `0x91e02` (read by
  `r3/queue2.sh`; it went 4 -> 0 when Power Save Start Time was set to Off, STATUS.md Runs A "shut2").
- `tools/mcsim_es.py`: the H.264 level per recording mode was measured from libmpr's avcC in the emulator.

## How the repo found each value (repeat this on your firmware)

1. **Get the firmware offline.** Decrypt and unpack the update (fwtool.py for CXD90057; see
   [README.md](README.md) and [E9200](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/evidence/9200-a6700-bionz-xr-offline-firmware-decrypt.md)).
   prism-research [`tools/research/decode_kernel_kallsyms.py`](https://github.com/AlphaPrism-dev/prism-research/blob/main/tools/research/decode_kernel_kallsyms.py) decodes kallsyms with 32-bit addresses from BIONZ X (ARM32)
   kernels; it was not used on the FX2 kernel and likely needs changes for AArch64 [inference].
2. **Decode the device tree** (`dtc -I dtb`, or the inline Python in [DTB_DECODE.md](DTB_DECODE.md)). This gives
   RAM, GIC, UART, timer, CPUs and PCIe. Read the kernel `Image` header too (text offset, flags).
3. **Boot on stubs and read the misses.** A catch-all unimplemented device plus `DEBUG=unimp,guest_errors`
   shows which registers a driver polls. Then read that driver to learn what it expects. This is how the
   crypt-eMMC engine, eMMC base, SCU PLL, GPE and LDEC were found.
4. **Decode the kernel's static device table** in `vmlinux` for register windows and interrupts.
5. **Static analysis** of the `.ko` modules and user libraries (objdump, Ghidra; Ghidra address = objdump +
   `0x100000`, STATUS.md). Helpers: `harness/analysis/*.py`, `harness/r3/static/*.py`,
   prism-research [`tools/research/signature_scanner.py`](https://github.com/AlphaPrism-dev/prism-research/blob/main/tools/research/signature_scanner.py) (written for CXD90045 bodies); workflows: [docs/REA_WORKFLOW.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/REA_WORKFLOW.md),
   [docs/TCG_TRACE_WORKFLOW.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/TCG_TRACE_WORKFLOW.md).
6. **Runtime observation:**
   - QEMU `TRACE=` patterns (for example `gic_set_irq`, `sdhci_adma*`);
   - the gdbstub with `APPEND=norandmaps`;
   - `/proc/modules` for module load addresses;
   - plugin diagnostics `ltrace=` (logs `base=<va - offset>`, which is how a library base is found), `ktrace=`,
     `uhook=`, `trace=`, `syncdump=`, `who=`, `lwalk=`;
   - a guest shell (`FX2_SHELL=1`, `harness/iprobe.py`): `echo table > /proc/udm/input; cat /proc/udm/input`
     prints the camera's own key table; `/usr/bin/bk.elf r <id>` reads a Backup setting.
7. **Backup offsets:** read or write the setting in the guest with `bk.elf`, dump the Backup RAM before and after
   (`pmemsave 0x404000000 ...` through `harness/qmpc.py`), diff, and map ids with `harness/r3/static/bkdiff.py` and
   `bkid.py`. Never reuse the FX2 offsets.
8. **The rule kept throughout:** every value comes from the dtb, a trace or the disassembly. Unproven claims are
   marked `[assumption]`, `[inference]` or `[not traced]`. Each fix is tested by a boot that shows the next line
   of progress, and recorded in STATUS.md with its evidence.

## Starter prompt for your AI

Copy this into your assistant at the root of your checkout and fill in the `<...>` parts.

```text
I want to adapt this repo's Sony FX2 QEMU emulator (emulators/qemu-fx2) to my camera.

My camera: Sony <model>, body firmware <fw>.
My firmware update file: <path to BODYDATA.DAT or update package> (stays in firmware/, never committed).
My settings backup, if I have one: <path>/Backup.bin (personal data, stays in firmware/, never committed).
My host: <macOS version / CPU>.

Before you change anything, read:
- emulators/qemu-fx2/README.md (how the FX2 version is run)
- emulators/qemu-fx2/PORTING_WITH_AI.md (what is FX2-specific and how each value was found)
- emulators/qemu-fx2/STATUS.md (the full record; start with Milestone 1 and "Final status (round 4)")
- https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/ADDING_A_BIONZX_CAMERA.md (the evidence rules; in the prism-research repo)
- emulators/qemu-a6700/README.md if my camera is BIONZ XR (CXD90057)

Rules:
1. First confirm my camera's SoC from my own firmware (dtb model string, CXD9005x strings). If it is not
   CXD90057, stop and tell me which existing emulator in this repo fits instead.
2. Make a new machine, hw/arm/sony_<model>.c, with its own setup script, run script and STATUS file in a new
   folder. Do not edit sony_fx2.c or the FX2 scripts; copy from them.
3. Never guess a peripheral address, interrupt number, offset, queue id or key value. Derive each one from my
   dtb, my kernel, my modules or a trace, and record where it came from. Mark anything not proven as
   [assumption], [inference] or [not traced]. FX2 and a6700 values are hints only.
4. Work in small steps. After each change, boot, show me the console lines that prove progress, and write the
   step and its evidence into the new STATUS file. If a step does not move the boot forward, say so and revert.
5. Use the milestone order in PORTING_WITH_AI.md: shell, drivers, UI, live view, card and movie mode, REC,
   clip check.
6. Never commit, print or upload firmware, Backup.bin, eMMC images, snapshots, memory dumps, serial numbers,
   MAC addresses, Wi-Fi names or passwords, or my name. Check git status before any commit.
7. Do not write to my camera. Any step that touches the real camera (service mode, reading partitions) needs my
   explicit OK first, with the risk explained.
8. Do not install software or use the network without asking me.

Start by listing the FX2-specific values from PORTING_WITH_AI.md and, for each one, how you will find my
camera's value.
```

## Milestones and how to check each one

| # | Milestone | How to verify |
| :--- | :--- | :--- |
| 1 | Kernel boots to a shell | `FX2_SHELL=1` style boot gives a BusyBox prompt; `uname -a` works. Proves RAM, GIC, UART, timer, DTB and cmdline hand-over. |
| 2 | Full init, all CPUs, drivers load | console shows all CPUs brought up; no `insmod ... error` for storage, DMA and `backup.ko` (needs your own Backup). |
| 3 | UI comes up | `open screen` lines in the console; the UI surface (`FX2_GPE_DUMP`) converts to a PNG with `tools/gpe_surface_png.py`. |
| 4 | Live view | the shooting screen opens (on the FX2: `rep_shooting -> scr0132_0001`); keys change screens. |
| 5 | Card mounted, movie mode | no `MOUNT_ERR`; the camera creates `PRIVATE/M4ROOT` on the card image; movie mode screen after the mode key. |
| 6 | REC writes a file | an MP4 plus XML files on the card image (`harness/readcard.sh`). |
| 7 | Clip check passes | `harness/verify_clip.sh`, `avcc_check.py` / `hvcc_check.py` against the stand-in stream, zero ffmpeg decode errors; repeat the run to show it is not luck. |

Record each one with its evidence: the run command, the console lines, and the binary used (con.log line 1).

## Existing docs to use instead of repeating them

- [docs/ADDING_A_BIONZX_CAMERA.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/ADDING_A_BIONZX_CAMERA.md): evidence rules and the no-camera-writes
  rule (written for CXD90045 bodies, the rules apply to all).
- [docs/PLATFORM_MODEL.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/PLATFORM_MODEL.md): the same SoC is not the same kernel; re-derive addresses.
- [docs/EMULATOR_ENHANCEMENT_GUIDE.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/EMULATOR_ENHANCEMENT_GUIDE.md): the capture-to-emulator loop and
  §4.2, the "Zero Guesswork" rule.
- [docs/porting/PORT_NOTES_TEMPLATE.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/porting/PORT_NOTES_TEMPLATE.md): a per-site table (source
  address, target address, stock bytes, how found). Use it for re-found plugin and library offsets.
- [docs/map/bionz-xr.md](https://github.com/AlphaPrism-dev/prism-research/blob/main/docs/map/bionz-xr.md) and evidence E9200-E9213: BIONZ XR decrypt, partitions and
  the a6700 boot work.
- [../qemu-a6400/](../qemu-a6400/README.md): one machine with a per-body profile table, the pattern to copy if
  several XR bodies end up sharing one machine.
