# ILCE-6700 (BIONZ XR, CXD90057) QEMU machine - first boot

Status: **the stock 2.00 Linux 4.9.337 kernel boots on a new `sony-a6700` QEMU machine with the
camera's own boot parameters, mounts its initrd as root, runs the real `/sbin/init`, loads
`devno`, `dma330`, `crypt-emmc` and `emmc.ko`, reads the encrypted nflasha7 partition through the
DMA330 path (the ext2 superblock and directory blocks arrive in the cmmc window), mounts nflasha7
as `/rootfs`, pivots into init2, loads the PCIe and OSAL modules against read-zero PCIe scaffold
windows, and starts `im.elf` in user space. With the local live settings image it also mounts all
other fstab partitions; `Backup.bin` at PA `0x404000000` supplies the fixed-area state the MWF
monitor needs, and `av-cam.bin` at PA `0x401000000` lets LIRO run `entry_pre`/`entry_main`. The
PBL timer and the SCU PLL lock carry the boot to `CGL-VERSION` and the full 73-packet GPE init;
the opt-in `gpe-execute` model executes the C-FIFO register writes and completes the PE-unit sync.
The GPE0 handler is already registered (INTNO 54 -> `0x12eb988`, CPU 1) but stays masked: the
kernel's `IRQ_NOAUTOEN` path skips `irq_startup`, and the firmware-owned `ena_int` runs only from
`liro init gpe0`, downstream of task 3. Task 1 currently blocks in the PBL ADC wait: it sends a
1-tick `utimer` sleep each iteration and aborts after a 999-tick timestamp delta, and the
wakeup needs a hwtimer compare IRQ that the `0xF1042000` model does not emit (E9210). The default machine keeps the previous not-executed FIFO behaviour.**
This status paragraph is the first-boot state (E9202-E9210); the boot has since gone much further
(UI reach E9873, first co-sim frame E6700001). Current state: prism-research
`docs/a6700-cp/NEXT_SESSION.md`. A per-run web panel exists ("Per-run web UI and live keys" below);
no USB or TCP debugger exists. Inputs are camera-derived and stay under the
git-ignored `artifacts/`; this page lists identities and facts only. Evidence: E9202, E9208,
E9209, E9210.

The ILCE-6700 is an AArch64 SoC (`CXD90057`, four Cortex-A35), so it needs a new machine
rather than a `TargetProfile` entry of the BIONZ X (`CXD90045`, ARM32) emulators.

## Inputs

| Input | Source | SHA-256 |
| --- | --- | --- |
| `vmlinux.bin` (AArch64 `Image`, 6,610,952 bytes measured, text offset `0x80000`) | `nflasha3` of the 2.00 update | `bf878384f09ac2fc7ca5cd673e7ededb803a214f3fb410e19102ce575d6b16da` |
| `initrd.img` (raw ext2, 5,218,304 bytes) | `nflasha3` of the 2.00 update | `76e56da1585c60b3addede9e6180f8695a8aca7ab4077d3253300472df9a5a19` |
| `cxd90057.dtb` (16,875 bytes) | `/setting` (`nflasha2`) read from the camera, E9201 | `c5735ad9c6da8c48fb24eeee0bb743d07c486a47d5db19bef13b5eaea24ad280` |
| `kemco.txt` (kernel parameters) | `/setting` read from the camera | not recorded here |

The device tree exists only on the camera (not in the update).

## The machine (`hw/arm/sony-a6700.c`, QEMU 11.1.4 by default; 10.0.0 trees are frozen)

Most of it comes from the camera's device tree: DRAM at `0x4_0000_0000`, GIC-400 (GICv2,
DT: 480 interrupts) at `0xF13A1000`, five `arm,pl011` UARTs from `0xF1000000` (SPI `0xDA`..),
generic timer at 2 MHz. The live camera differs in several of these values (GIC TYPER 288
INTIDs, 4 GiB live DRAM with carve-outs, 15 GPIO ports); see
[Live reference data](#live-reference-data-camera-2026-12-13). The SoC windows `0xF0000000-0xF1FFFFFF` and `0xFE000000-0xFEFFFFFF`
are unimplemented devices that read as zero and log every access (`-d unimp`). The first
stateful models are the PBL timer at `0xF1042000` (16 channels, control/compare/counter), the
SCU PLL lock bit at `0xF1388100`, and the GPE0/GPE1 C-FIFO/S-FIFO/IRQ blocks at
`0xF3090000`/`0xF3190000` (E9206-E9208).

The GPE S-FIFO sync acknowledgement is opt-in: `-machine sony-a6700,sfifo-complete=on`
(default off). It parses the `0xb000`/count/data/`0xdecaface`/`0xd000` stream, sets the
GPE0 core-0 status bit 28 (`0x10000000`) after the drain that pops the sync, and raises
the line only when the guest enabled that bit. SP register payloads are not executed.
With the option off the drain logs the previous `a6700-gpe0: sfifo word ... (not
executed)` lines and sets no bit. Observer-free receipt `run-sfifo-1` (models binary
`1312f050...`): 37 queued S-FIFO words, 8 `core 0 SP-sync complete` lines, 9
`irq core0=1` lines, first register 0x1 and then 0x3/0x4/0x5/0x6/0x7/0x7, and the guest
pushes later commands instead of stalling. The static analysis and the default-machine
control are in `artifacts/a6700-boot/analysis/sfifo-implementation.md` and
`run-hwt-clean-1` (5 queued words, no sync completion).

The SYSV timing sub-block at `0xF3402000` is a separate model, `sysv-clock` (default on
since E9605; `sysv-tick-ns=<u64>` sets the tick). It provides the INTID 69 (SPI 37)
status/enable pair, the 64-bit counter at `+0x108/+0x10c`, the 16-bit phase at `+0x94`, and the
field parity at `+0x28`. Its `16666667` ns default tick is **[A] a placeholder, not a verified
a6700 frame period and not a 60 Hz camera claim**; the period register `+0x3c` is stored and
logged but its unit is unknown. Live CP frame counters run at 59.94 Hz from a 54 MHz source
[O, 2026-12-13]; that is a different counter and does not identify this register, so the
placeholder stays. The source enable at `+0x008` resets to `0x100` (bit 8): the
first interrupt is one-shot and acknowledged by the guest, so no storm occurs. That reset
value is a run-derived contract, not a hardware measurement. A 200 us per-tick pulse
variant was tested and reverted: it lost the one-shot bootstrap (`liro-69` stayed 0 at
guest 22.99 s), so the held level is the only verified delivery variant. The held level
could storm if a later GIC re-enable is not followed by the handler's `dis_int(0x45)`;
no storm was observed through guest uptime 27.90 s (`liro-69` stable at 1), but a re-enable
beyond that window remains unmeasured. `sysv-clock=off` is the flag-off control; it leaves
the `a6700-f2` catch-all reading zero.

### ADC result model (`adc-complete`, default on; `adc-released`)

`adc-complete` (default on since E9605) also latches a released conversion value into
the twelve result registers at `+0x14 + 4*port` of each unit on START, for the ports
enabled by `+0x00`; the result registers are read-only and read that latch.
`adc-released` sets the value (uint16, default 1023 = `0x3FF`). The a6700 BK4 key
table (Backup.bin backup id `0x01120000`, property 0 at file offset `0x74284`:
0x2C-byte header, 64-byte records from `0x742B0`) has its first five records
`0/0x5B -> 0x1AC`, `0x5C/0x111 -> 0x003`, `0x112/0x1B7 -> 0x015`,
`0x1B8/0x257 -> 0x030`, `0x258/0x304 -> 0x1AF` (refs `0x11/0x12`). That matches
the a7c `/proc/udm/input` port-F ladder and proves a 10-bit scale with top band
`0x304`; released is above it, so `0x3FF` is the derived 10-bit full-scale value,
not a value copied from the a6400. Only those five records are decoded (the
record has no port field), not the full a6700 key table; GPIO polarity and port
mapping remain open. av-cam's `0xFFFF` cache init is a software sentinel before
the first scan, not the device result. Override with
`-machine sony-a6700,adc-complete=on,adc-released=<value>` if the remaining table
changes this. The region keeps av-cam's 16-bit access contract (`ldrh`), so a
4-byte access is rejected rather than split; each result is the low half of its
own 4-byte-strided slot, so one 32-bit word never carries two ports. With
`adc-complete=off` (the flag-off control) the machine has no ADC device.

### GPIO block (`gpio-model`, default on)

`gpio-model` (a `[model]`, default on since the E9605 owner decision; `gpio-model=off` is the
flag-off control) maps `a6700-gpio` over the 0xF0000000 catch-all
at `0xF101D000 + 0x1000*port` for 19 ports (0..18). The camera has 15 ports (0-8, 10-13, 17, 18); ports 9, 14, 15 and 16 are
absent there and raise a bus error on access, while this model maps them as normal latch
ports (a silent fake, not yet changed; see the live reference). The layout is the Sony GPL
`platform.h`/`regs-gpio.h` one: DIR `+0x00/+0x04/+0x08`, RDATA `+0x10`, INEN
`+0x20/+0x24/+0x28`, FUNC `+0x30/+0x34/+0x38`, WDATA `+0x40/+0x44/+0x48`. RDATA reads
the WDATA latch on DIR=1 (output) pins and the external qdev level on DIR=0 (input)
pins. Port 17 (GPIO_INT) drives level IRQs: bits 0..23 to GIC inputs 56..79 (INTID
88..111), bit 24 to input 187 (INTID 219), bit 25 to input 186 (INTID 218). All 19x32
pins are qdev GPIO inputs. External lines reset low, and
`gpio-reset-high=17.11:17.12:17.15` (comma, colon or semicolon separated) drives
the listed lines high at reset. Without `gpio-reset-high`, `gpio-key-idle-high` (default
on, E9619) drives line 17.18 high; an explicit `gpio-reset-high` (even `""`) replaces it.
**Hazard:** with `gpio-key-idle-high=off` and no reset-high list, every active-low input
reads as pressed (active-low keys, and likely the eye sensor). `reset-high`/`gpio-reset-high`
is an operator input derived from a decoded key table, not a decoded key table itself: the
a6700 key table is not decoded (17.18 is the one decoded line), and this model invents no
key values or polarity. Do not treat `gpio-model=on` alone as a "no key" state.
`gpio-model=off` creates no GPIO device.

`xreset-req` (default on, E6700002) watches GPIO port 0 pin 9 in this block's write path
(output, GPIO function, driven low: XRESET_REQ, GPL `pm_core.c` `cxd90057_reset`) and requests
a guest reset. It needs `gpio-model`: with `gpio-model=off` a defaulted `xreset-req` is dropped
with one `default-on options inert` line, and an explicit `xreset-req=on` refuses at machine
init (E6700005). With `models=none` both are off.
The opt-in SPI0 link (E6700003, below) uses this block too: `spi0-req` is read from the named
`drive` output (the WDATA/DIR latch), `spi0-ack` enters as an external input level, the same
input lines that a GPIO key of `ap-keys`/`ap-keys-live` drives, so do not put a key on the
`spi0-ack` pin (last writer wins).

### E6700002 SoC models from the A7IV port (default on by owner decision)

These `[model]` options came from the ILCE-7M4-RE port (E6700002; controls added in E6700005).
Parts of them rest only on upstream A7IV sources ([W]) or on an assumption ([A]), with no a6700
observation. They stay default-on by the owner's explicit decision of 2026-12-13, the documented
exception to the rule that a value needs a local a6700 observation before it enters a default-on
model (prism-research `docs/RELATED_REPOSITORIES.md`, emulator `AGENTS.md` section 10). Each
has an `=off` control that restores the pre-E6700002 behaviour:

| Option | Machine | What it does | Backing |
|---|---|---|---|
| `scu-decode` | AP | SET/CLR alias only for CLKEN/CLKSEL/RESET banks and `0x400..0x7FF`, PLL words plain; BOOTMODE `+0xF10` write-ignored, `+0xF1C/+0xF20` plain latches (wired to nothing unless the opt-in `spi0-link`, E6700003, forwards them to the CP) | bank layout [O] GPL `regs-scu.h`/`platform.h`; `+0xF10/+0xF1C/+0xF20` [W] upstream `scu.h` only |
| `scu-cmd` | AP | Clock change command `+0xF40..+0xF63`: `+0xF50` write-1-to-clear status, set by the go write to `+0xF58`, which also puts the mode written to `+0xF5C` into the status `+0xF60` [I]; without it `upm.ko` polls for ever and the CP never gets "fixed DFS mode" | [O] `upm.ko` `0xB018`; [A] completes at once |
| `tca` | AP | Type-C block `0xF10D0000`, ACK latch | [O] GPL `cxd-phy.c`; reached only with `dwc3-gadget=on` (the GPL probe checks GSNPSID first) |
| `xreset-req` | AP | GPIO P0.9 XRESET_REQ requests a guest reset | [O] GPL `pm_core.c`; needs `gpio-model` (see above) |
| `timer-count-reset` | AP | PBL timer `+0x4` bit 4 resets the counter also with `hwtimer-irq=off` | [W] upstream; [O] the kernel writes `0x11`, meaning [I] |
| `usbphy-sram-bypass` | AP | `0xF1080020` resets with SRAM_BYPASS (bit 16) | [W] upstream `usb_phy.h` |
| `cp-uart` | CP | PL011 channels 1..3 at `0xF1001000/2000/3000` | ch1 [O] cpapp; ch2/ch3 [W] + [I] only |
| `cp-scu-straps` | CP | `0xF1388F10..F2F` plain words, `+0xF10` read-only = `cp-bootmode` | [O] A7IV Cetus ROM, [W] upstream `scu.h`; a non-zero `cp-bootmode` needs it |

The AP ROM page relabel (`0xFFFFB000`, formerly "Fuse/OTP") and the DWC3 `VER_NUMBER` read (0,
as before) change no guest-visible value and have no control. A rung pinned on a binary from
before these options loads only through a rebind (`A6700_REBIND_QEMU`, AGENTS.md section 10).

The same `0xF102E000` page is registered twice by the GPL platform: as `gpio_p17`
(`platform.c:104-127`) and as the FUSB CH0 channel named `usbgpio`
(`platform.c:341-352`); the kernel's embedded UDIF table has both descriptors for PA
`0xF102E000`. The observed FUSB VBUS path uses the kernel GPIO API
(`gpio_get_data_bit(17, 11/12)`), i.e. GPIO RDATA `+0x10`, not a separate FUSB
register bank. The FUSB `gpioint` base logged at boot is `0xF1030000`, one page past
this 19-page model. Only the documented GPIO offsets are decoded; all other offsets
read zero and ignore writes. If the FUSB/OTG probe regresses with `gpio-model=on`,
fall back to `gpio-model=off` and add a port-17 pass-through or exclusion
only then.

Boot contract observed from the image (offline and by running it):

- The `Image` starts at **EL3** (its first branch programs `VBAR_EL3`, `SCR_EL3`, `CPTR_EL3`,
  `ACTLR_EL3`, `CNTFRQ_EL0`, `HCR_EL2`, then `ERET`s to EL1). QEMU's `arm_load_kernel()`
  refuses AArch64 at EL3, so the machine loads the files itself and starts the CPU at the
  reset vector with a tiny trampoline that jumps to the Image.
- The image's own EL3 code passes the kernel the device tree at **`RAM_BASE + 0x2000`**
  (`0x4_0000_2000`); a DTB anywhere else is rejected ("invalid device tree blob").
- The kernel looks for a command-line override at `RAM_BASE + 0x1000` ("invalid cmdline
  override @ 0x400001000. Using default cmdline." when absent).
- An early `mrs/msr S3_1_C15_C2_1` touches Cortex-A35 `CPUECTLR_EL1`.

Licensing: `sony-a6700.c` is written against the QEMU 10.0.0 API (11.1.x through
`hw/arm/a6700-qemu-compat.h`, E9430) and is released under
GPL-2.0-or-later like QEMU itself (SPDX header in the file); it is not part of the MIT-licensed
Python tooling. No QEMU source is copied into this repository.

## Sony GPL kernel source (hardware map)

Sony publishes the GPL source for this body: `linux-kernel.tar.gz` for ILCE-6700 Ver.2.00 at
<https://oss.sony.net/Products/Linux/DI/ILCE-6700_Ver200.html> (109,976,756 bytes, SHA-256
`fb39a21e67d6728e716adce36505f2b38ef8b37a76e3560025059371f373ec90`, downloaded under Sony's
notice, kept under `artifacts/sony-gpl/`, not in this repository). Its UDIF platform layer
(`drivers/udif/mach-cxd900xx`) gives the SoC map used by the machine: DDRC at `0xF105A000 +
0x1000*n` (INTSTAT is `+0x44C`), SCU at `0xF1388000` (16-byte DATA/SET/CLR groups), eSRAM at
`0xFE000000` (16 MiB), DMA330 interrupt bases, and the `memrsv=...:uc` non-cached windows.

## Live reference data (camera, 2026-12-13)

Read-only observations from the ILCE-6700 captured on 2026-12-13. They are post-boot snapshots of
a running camera, not power-on reset values. Labels: [O] observed, [I] inference, [U] unknown.
The AP live hardware map is filed as E6700012 in `prism-research` `docs/evidence/`; CP records
from the same captures (lane 67) are not yet filed, so the CP figures below cite no ID. The raw
dumps, and the working notes that summarise them, stay out of this repository.

AP (`sony-a6700`):

- PCIe: `pcie_i` DBI `+0x900..` reads all-ones, so the DesignWare driver selects the unrolled iATU
  at `0xF7300000` [O]. Its live slots are an outbound MEM window `0xDFFE0000..0xDFFEFFFF` and an
  outbound CFG0 window `0xDFFC0000..0xDFFCFFFF` (0x200 bytes per slot) [O].
- PCIe link: x4, 2.5 GT/s, DLL active (LnkSta `0xF041`); LnkCap advertises 8 GT/s x4 [O].
- GIC: GICD_TYPER `0x0000FC68`, so 288 INTIDs and four CPUs [O]. Enabled SPIs target CPU0, with
  a small set routed to CPU1, CPU2 or CPU3 [O].
- SCU (`0xF1388000`): an 8 KiB window; 92 non-zero words, all below `+0x1000` (for example
  BOOTMODE `+0xF10 = 0x171`, media detect `+0xF44 = 0x0C010000`) [O].
- GPIO: 15 ports (0-8, 10-13, 17, 18). Reads of ports 9, 14, 15 and 16 raise a bus error [O].
- PL330 (DMA330 #0 and #1): events on INTIDs 112-119 and 145-152; abort lines on INTIDs 144 and
  177 [O].
- DRAM: System RAM `0x4_0000_0000..0x4_FFFF_FFFF` (4 GiB, `mem=4G`), with 13 `memrsv` carve-outs
  leaving about 297 MiB to the allocator [O]. This model's default is 512 MiB with no carve-outs.

CP (`sony-a6700-cp`):

- Timebase: CNTPCT runs at 2 MHz, matching `cntfrq = 2000000` [O]. Frame counters run at 59.94 Hz
  from 54 MHz, and camera V also counts 54 MHz (59.94 Hz, one live view picture per two V) [I].
- DRAM: at least 1 GiB observed live [O]; 2 GiB is inferred [I]. The default CP DRAM is 256 MiB.
- Live MMU windows [O]: `0x10000000..0x1B7FFFFF` Normal WB (not mapped by default);
  `0x40000000..0x7FFFFFFF` Normal WB; `0xC0000000..0xC7FFFFFF` Normal WB; `0xC8000000..0xCFFFFFFF`
  Device; `0xD0000000..0xD3FFFFFF` Device, read-only; `0xD4000000..0xF5FFFFFF` Device, XN,
  privileged RW (this model maps `0xD4000000` as RAM); `0xF6000000` and `0xF8000000` Normal NC;
  `0xFC000000..0xFDFFFFFF` Device; `0xFE000000..0xFFFFFFFF` Normal NC.

Known gaps, from the 2026-12-13 emulator backlog (24 items in `prism-research`; P0: none). The
top 10 by priority:

| # | ID | Gap | Priority |
| --- | --- | --- | --- |
| 1 | AP-01 | Unrolled iATU at `0xF7300000`; DBI `+0x900..` reads all-ones | P1 |
| 2 | AP-02 | SCU size 0x2000 and seeded PLL and clock words (BOOTMODE kept at its property) | P1 |
| 3 | AP-03 | GPIO ports 9, 14, 15 and 16 bus-error instead of reading as latch ports | P1 |
| 4 | AP-04 | PL330 abort lines on INTIDs 144 and 177 (now collide with event 0) | P1 |
| 5 | CP-01 | CP DRAM `0x10000000..0x1B7FFFFF` is live WB but unmapped by default | P1 |
| 6 | CP-02 | CP windows `0x40000000..0x7FFFFFFF`, `0xC0000000..0xCFFFFFFF`, `0xD0000000..0xD3FFFFFF` not modelled | P2 |
| 7 | AP-07 | `pcie_i` capability chain and x4 link width (emulator: x1, no PM/MSI) | P2 |
| 8 | AP-05 | Per-INTID GIC targets (the emulator sends every SPI to CPU0) | P2 |
| 9 | AP-06 | SMP default: the camera has four CPUs, the emulator defaults to one | P2 |
| 10 | AP-10 | DRAM: 4 GiB with carve-outs, the emulator defaults to 512 MiB | P2 |

Status (2026-12-14): AP-01 to AP-10, AP-13, AP-15 and CP-02/CP-03 are modelled default-on with
`=off` controls and paired regression runs (commits `85651cb..8517363`; per-item receipts in
prism-research E6700019 section 3); CP-01 was already default-on (`cp-dram-window`). The "this model"
and "by default" remarks in the live reference above describe the machine before those commits (for
example, the defaults are now 4 CPUs and 4 GiB). Open items: E6700019 section 5. Each change keeps
its `=off` control (AGENTS.md section 10).

## Boot contract (from the updater partition and `kemco.txt`)

`/boot/loadaddr.txt` on `nflasha1` reads `0x400080000,0x408000000,0x400001000,0x400002000`: kernel,
initrd, command-line blob (`kemco.txt`), device tree. `kemco.txt` carries the camera's real
parameters (`mem=4G`, `initrd=0x408000000,0x1000000`, `memrsv=...` incl. `:uc` windows,
`adrs_conv.*`, `console=ttynull0`). Without them the DMA module fails with `arch_phys_to_noncache`
errors; with them it loads.

## Build and run

QEMU 11.1.4 is the default tree (`bins/current`, E9460; tarball SHA-256 `2ec793f6...7458`).
10.0.0 trees (tarball SHA-256 `22c07560...3896`) are frozen: they still build, but no new
receipt is made with them.

The build root (`<build root>` below: frozen `bins/`, private trees) is `A6700_QEMU_BUILD`. Default: on macOS
`<prism-research>/artifacts/toolchains/qemu-a6700-build` (the checkout comes from
`PRISM_RESEARCH_ROOT` or the sibling lookup; without one the script stops and asks for
`PRISM_RESEARCH_ROOT` or `A6700_QEMU_BUILD`), elsewhere `~/qemu-a6700-build`. The
prism-research `--write-config` pins absolute paths; re-run it when the checkout moves.

```sh
sh emulators/qemu-a6700/build_qemu.sh /path/to/qemu-11.1.4
# parallel agents: clone and build a private tree, then run with the printed QBIN=...
sh emulators/qemu-a6700/build_qemu.sh /path/to/qemu-11.1.4 <build root>/<agent-id>
# freeze the result as <build root>/bins/<id>-<sha8>/ with a tree.json manifest (F-113)
A6700_BIN_ID=<id> sh emulators/qemu-a6700/build_qemu.sh /path/to/qemu-11.1.4 <build root>/<tree>
# one TCG plugin (tools/<name>.c) without rebuilding QEMU: the single plugin build entry point (F-112)
bash emulators/qemu-a6700/build_plugin.sh /path/to/qemu-tree <name> <out dir>
sh emulators/qemu-a6700/run_first_boot.sh /path/to/qemu-11.1.4/build /path/to/kernel-dir 30 /path/to/emmc.img
# GPE command model (default on; GPE_EXECUTE=1 is kept for old command lines)
GPE_EXECUTE=1 EXTRA_QEMU="-device loader,file=/path/to/av-cam.bin,addr=0x401000000,force-raw=on" \
  sh emulators/qemu-a6700/run_first_boot.sh /path/to/qemu-11.1.4/build /path/to/kernel-dir 30 /path/to/emmc.img
```

## Result (about 10 s of guest time, one CPU)

Reached, in order: EL3 to EL1 hand-off, device-tree parse, GIC probe, the CXD clock driver, the
2 MHz timer, five PL011 UARTs, USB PHY init bits, initrd ext2 root, the real `/sbin/init`, then
`devno.ko`, `dma330.ko` (both controllers), `crypt-emmc.ko`, `emmc.ko`, the encrypted nflasha7
reads and `pci_ep_cp.ko`. Contracts found by disassembling the modules and by tracing the bus
(each is an observation, not a model of the hardware):

- `crypt-emmc.ko` reads key bytes from `0xFFFFB800..`: the AP mask-ROM scramble pad, picked through
  two 32-entry index tables in the module's `.rodata` (E6700002; the tables equal the A7IV loader
  table). By default the window reads zeros (`ap-bootrom=FILE` maps a ROM file there). It uses a
  register block at `0xF10E0000` (status `+4` needs bits 18 and 20 set
  and bit 0 clear) and a 64 MiB PIO data window at `0xF8000000`. No AES-XTS is performed; data
  passes through. The block and window are stubs.
- The eMMC SDHCI is at `0xF10D6000` (size `0x2000`, `IRQ_EMMC0` = 208, SPI 176; Sony's GPL
  `platform.c` and `irqs.h`). The driver requires the ADMA2 capability and reads capabilities at
  `0x40`; the machine advertises `0x156CC8B0` (bit 28 is set because the driver only selects
  ADMA2-64 when 64-bit system addressing is advertised). The vendor block at `0xF10D7000` is not
  identified.
- The driver assumes the boot loader left the card initialised: it starts with CMD13 for RCA 1 and
  keeps `ocr = 0x40000000`. The machine replays that hand-off (CMD0, CMD1, CMD2, CMD3 with RCA 1,
  CMD7) once the VM starts.
- `patch_sd_emmc.py` also accepts the driver's CMD1 voltage window `0x80` and sets the capacity bit
  for eMMC; without that edit (previously skipped because of an idempotency bug) the driver's
  re-init timed out in CMD2. Each edit is now applied independently.
- ADMA descriptors are 12-byte ADMA2-64 entries (`{attr,length,addr64}`) at a **16-byte stride**
  (4 bytes padding); QEMU's stock 12-byte stride misread the second entry. The machine sets the
  opt-in `adma64-16byte` SDHCI property. Descriptor data addresses are full 64-bit values
  (e.g. table `0x4_1CB4E800`, data `0x4_08502E00`).
- PARTITION_CONFIG (EXT_CSD[179]) must satisfy `(value & ~7) == 0x08` (boot partition 1 enabled),
  otherwise the driver panics; the machine sets `boot-config` 0x08. The driver accepts EXT_CSD
  revisions 5..8 only (jump table in `set_emmc_spec`); the machine uses 8. QEMU hard-codes
  revision 3, so `patch_sd_emmc.py` adds an `ext-csd-rev` property to QEMU's `hw/sd/sd.c`. The
  camera's real EXT_CSD values are not read yet.
- Partition table: sector 0 of the user area, magic `8246`, version `2.00`, entries from `partinf.conf`
  (`build_emmc_image.py` builds a local image). With it the driver registers `pnflasha1..`.
- The local image must be larger than 2 GiB (the driver reports 4096 MiB); a 2 GiB image is exactly
  QEMU's SDSC limit and is addressed in bytes, so a sector-`0xE4002` read returned byte `0xE4002`.
- 1.8 V is advertised because the driver switches the bus power after the first data read.
- DMA330: `emmc.ko` starts a non-secure PL330 channel (microcode at `0x103B4C20`, the low 32 bits
  of a DRAM address) that moves data from the window to RAM and signals event 7. Both PL330
  controllers get the DRAM-aliased DMA view; `PNS`/`INS` allow non-secure peripherals/events.
- Result: the nflasha7 read (26 blocks at sector `0xE43CE`) completes; the window first word is
  `0x00000500` (ext2 superblock). nflasha7 mounts on `/rootfs`, `pivot_root` proceeds and init2
  reaches the `/ #` shell. The other fstab partitions are FAT (not encrypted); the update image
  simply lacks their data at some slots, and a fresh build plus the live camera's `/setting` FAT
  (which holds `BACKUP.BIN`/`BACKUP.BAK`) makes all mounts succeed. The guest md5 of
  `/setting/Backup.bin` matches the host.
- `backup.ko` passes its path check but fails `backup_init() error (file_load)`; `osal_ulogio.ko`
  then has unknown `Backup_*` symbols, libMWF reports `[ulogio] failed to load config from driver!`
  and `FixedAreaTop/Size: 0`, `/dev/mem` mmap fails, and `im.elf` SEGVs in
  `libMWF.so+0x409d0` (`MonQueue::GetQueueRemain`, `r0 = 0`). The backup header is at
  `0x400000004` (preloaded first page verified by `/dev/mem`); the missing piece is the
  bootloader/WBI fixed-area hand-off, not the eMMC read or the page mapping. *Superseded:* the
  hand-off was resolved on 2026-11-28 ("Backup fixed-area hand-off" below), and later runs reach the
  UI (E9873).
- The PCIe controller window `0xF6000000..0xF7FFFFFF` and the `pcie_i` config windows are logging
  read-zero scaffold devices. The live `pcie_i` DBI reads all-ones at `+0x900` and the live driver
  uses the unrolled iATU at `0xF7300000`, which this scaffold did not model (live reference
  below; modelled since 2026-12-14 as `pcie-iatu-unrolled`, AP-01). With the scaffold, `dw-pcie f7000000.pcie_i` creates a host bridge and
  `pcie_if`, `pcieatu`, `osal_uipc`, `osal_utm` and `ldec` load; init starts `im.elf` (pid 455,
  `libIMDB.so`, `libjemalloc_ds.so.2`, `ld-2.25.so`).

Not yet explained: `GIC CPU mask not found`; CPU 1-3 fail to come online (use `maxcpus=1`); the
`osal_set_cpuset_cpus` cpuset write returns `-28`. The live camera brings all four Cortex-A35
CPUs up (live GICD_TYPER CPUNumber 3), so `maxcpus=1` is a control, not the camera's setup.
*Superseded:* the cpuset `-28` is an SMP=1 artefact (E9205); since commit `44c921a` (AP-06) the
machine defaults to four CPUs and boots to "Brought up 4 CPUs" (current head: prism-research
NEXT_SESSION "Regression heads").

## crypt-eMMC write-order model (opt-in, default off)

`crypt-window-wait=on` models the `0xF8000000` window as a flow-controlled producer. The
option is off by default; without it the window stays the previous RAM stub and no SDHCI
callback is installed.

- 64 MiB tracking window at `0xF8000000`; a CTRL `+0x0` write with bit 0 arms it and bit 5
  selects the write direction.
- In the write direction the SDHCI card-bound ADMA descriptor is deferred on the existing
  `transfer_timer` (100 ns) until a write into the window has filled the requested range.
  The DMA330 or the PIO path can be the producer.
- A 10 ms virtual-time bound ends a starved deferral with an ADMA error, never a silent
  success.
- Build dependency: `install_machine.sh` applies `patch_sdhci_crypt_wait.py` to QEMU 10.0.0
  (new `SDHCIState` fields plus the deferral and `MemTxAttrs.memory` window workaround).

Verified with a fresh overlay: `nflasha3`/`nflasha8` boot sectors equal the base sector with
byte `0x25` OR `0x01`; `/system` and `/setting` writes survive `drop_caches` and read back
exactly; the default-option control still zeroes both boot sectors and returns garbage.
Limits: ADMA only; the fill mark is a high-water mark (ascending producer writes assumed);
the window VMState carries the 64 MiB buffer and no cross-version migration is claimed.

## AP<->CP SPI0 link, CP slave PL022, NOR register commands (E6700003, opt-in)

Stream SPI, 2026-12-13 (record draft `record_spi.md`, decode `spi0_handshake.md` and the DECRYPT
stream's `ap_spi0_user.md`, all in the research notes folder `ilce7m4re-audit-20261213/`). Every
option below is default off; with all of them off nothing new is created and the default boot is
unchanged. Labels: [O] observed in a6700 bytes, [W] upstream A7IV lead, [I] inference, [A] assumption.

Device `hw/misc/a6700-spi0.c` (`a6700-spi0`): ARM PL022 register set at `0xF1017000` with **master
and slave** mode (QEMU's `pl022` has no peripheral mode). Words cross the link chardev as one
XFER/XFER_RESP pair per chip-select burst; nothing is answered without the peer. Slave TX underrun
repeats the last word [A, W]; a slave with SSE/MS clear answers `0xFFFF` [A]; snapshots are blocked
while a link chardev is attached. Wire: 4-byte header `{'S', type, u16 len}`; HELLO, XFER,
XFER_RESP, LINE (REQ/ACK levels), SCU (AP `+0xF1C`/`+0xF20`), SYNC/SYNC_RESP (host flow control
only), ERROR (see the file header).

| Machine | Option | Group | Meaning |
|---|---|---|---|
| sony-a6700 | `spi0-link=<chardev id>` | [harness] | AP SPI0 PL022 master at `0xF1017000`, IRQ SPI `0xC1` [O DTB]; AP SCU `+0xF1C` CP_RESET / `+0xF20` CP_BOOTMODE writes are forwarded ([O] a6700 writer: updater `ud_spicom_boot.elf -c`); CP_RESET is forwarded only with `scu-decode=on`; machine init refuses `spi0-link` with `scu-decode=off` (the SET/CLR alias would drop `+0xF1C`; E6700010, mirrors `cp-spi0-link` / `cp-scu-straps`) |
| sony-a6700 | `spi0-req=port.pin`, `spi0-ack=port.pin` | [param] | AP GPIO pins of the loader REQ/ACK handshake; default empty = not wired; the a6700 AP eMMC loader reads the same Backup ids as the CP (map B: REQ `17.8`, ACK `18.1`) [O, A map] |
| sony-a6700-cp | `cp-spi0-slave=on` | [stand-in] | needs `cp-loader-exec`; SPI0 becomes the slave-capable `a6700-spi0` (else QEMU `pl022` as before) with REQ input `cp-spi0-req` (default `17.8`) and ACK output `cp-spi0-ack` (default `18.1`) [O stock Backup LdrBkup map B, A map choice] |
| sony-a6700-cp | `cp-spi0-link=<chardev id>` | [harness] | connects the slave to the AP's `spi0-link` or to the host harness; AP CP_RESET bit 0 = 0 holds the CP (VM paused), 0 -> 1 resets the CP machine and resumes; AP CP_BOOTMODE bit 0 -> CP BOOTMODE bit 2 [I]; needs `cp-scu-straps=on` (E6700005; refused at init otherwise, the strap would be inert) |
| sony-a6700-cp | `cp-spi0-req`, `cp-spi0-ack` | [param] | pin overrides (map A values are `17.5` / `17.6`) |

Other E6700003 changes (no new option):
- `cp-bootrom` also sets the CPU `rvbar` property to `0xFFFF0000` (the ROM's RVBAR_EL3 read; reset PC unchanged).
- `cp-ospi-nor` now executes loader_nor's Macronix register commands: RDCR `0x15`, WRSR `0x01`
  (SR + CR, needs WEL), WRCR2 `0x72` (CR2 `0x0` bus mode, `0x300` dummy cycles, needs WEL); once CR2
  selects OPI every STIG command must carry CFG bit 30 and the inverted-opcode extension byte, else it
  refuses. Unknown commands still refuse with a log line. Register semantics per the MX25UM51245G
  datasheet [A]; own snapshot blob `cp-ospi`/6 (only with `cp-ospi-nor`).
- `a6700-gpio` has a named output `drive` (driven level per pin; [A] undriven pins read high), used only by the link.

Host harness (prism-research): `python -m tools.research.a6700_spi0_link monitor SOCK [--boot] status|read|write|entry|hash|spicom-boot ...`
drives the CP mask-ROM SPI monitor through `cp-spi0-link` ([O] a6700 `spicom.elf` protocol; [W]
upstream `cetus.c` for UPLOAD); `... handshake SOCK --cmd 1|2 --payload FILE` runs the loader_nor
REQ/ACK exchange with a caller-supplied payload (the cmd-1 layout is decoded from the a6700 AP loader,
but its runtime fields are [U], so no real payload exists yet). Not modelled: the eFuse block `0xF13B8000`
that the pushed DGU script reads first, followed by the DDR controller/PHY at `0xF105E000..0xF1061FFF`.
With `spicom-boot` the CP stops there, fail-closed (E6700003). Example CP side:

```sh
-chardev socket,id=spi0,path=$RUN/spi0.sock,server=on,wait=off \
-M sony-a6700-cp,cp-loader=on,cp-loader-exec=on,cp-bootrom=CETUS.bin,cp-spi0-slave=on,cp-spi0-link=spi0,...
```

## AP ROM boot, eMMC boot partitions, crypt-eMMC XTS, SPAcc, USB PHY CR (E6700004, opt-in)

Every option below is off by default; with all of them off the machine boots exactly as before.
The one default change is a log label: `0xF7FC0000..0xF7FFFFFF` (the SPAcc, a6700 DTB
`spacc@F7FC0000`) is its own log-only region `a6700-spacc` instead of part of `a6700-pcie`;
reads still return 0, writes are still ignored, lines keep the unimplemented-device format.
Upstream (DavidBuchanan314/ILCE-7M4-RE `38edb6da`, A7 IV) facts are [W] leads, not a6700 data.

| Option | Group | What it does |
|---|---|---|
| `ap-rom-boot=on` | stand-in | Every core resets at RVBAR `0xFFFF0000` into `ap-bootrom` (required) at EL3. No reset trampoline at 0, no kernel; `-kernel`/`-initrd`/`-dtb` are refused. The loader hand-off of the eMMC card (CMD0..CMD7 at VM start) is skipped: the ROM initialises the card itself. |
| `emmc-rom-warm=on` | stand-in | Needs `ap-rom-boot` and `emmc-boot-size`. At VM start the card is brought to Standby with boot partition 1 selected (CMD0, CMD1, CMD2, CMD3, CMD7, CMD6 PARTITION_CONFIG `0x09`, CMD7 deselect) so the ROM takes its warm path (CMD5 awake, CMD7, reads with partition mode `0xFF` = no CMD6, `0xFFFF2DA8..2DB4`). Standby stands in for Sleep: QEMU 11.1.4 `sd.c` refuses every command but CMD0 in Sleep and asserts in `sd_mode()`. Without it the ROM takes its cold path, the eMMC boot operation (CMD0 `0xFFFFFFFA`), served by the opt-in `emmc-boot-op` (E6700010). `emmc-rom-sleep=on` puts the card into real Sleep instead. |
| `ap-bootmode=N` | param | SCU BOOTMODE `0xF1388F10` reads `N` (read-only; needs `scu-decode=on`). The a6700 strap is [U]; 0 (default) takes the eMMC path of the A7IV ROM. |
| `emmc-boot-size=S` | param | The eMMC card gets QEMU's `boot-partition-size=S`: the IF_SD index 0 drive holds boot0 (offset 0), boot1 (offset S) and the user area (offset 2 S); EXT_CSD[226] = S / 128 KiB. No QEMU source is patched. |
| `crypt-emmc-xts=on` | stand-in | AES-256-XTS in the `0xF8000000` window with the key `crypt-emmc.ko` programs at `0xF10E0040..0x7C`, so a raw (encrypted) eMMC image is served. Needs `crypt-window-wait=on` (the default). Snapshots are blocked. |
| `spacc-id=on` | stand-in | SPAcc ID `+0x180` = `0x00010850`, CONFIG `+0x184` = `0x16710080` [W upstream `spacc.h`]; the job engine is the opt-in `spacc-engine` (E6700010). |
| `usb-phy-cr=on` | stand-in | USB3 PHY CR space `0xF10A0000..0xF10BBFFF` (a6700 DTB `usbs` reg-name `phy_cr`, written by the GPL `cxd-phy.c`/`dwc3-of-cxd.c`) as plain read/write storage. |

**ROM boot.** [O, static decode of the A7IV Mira ROM `CXD90057_Mira_0xFFFF0000.bin`, sha256
`f93eaef4...`] The reset code parks cores 1..3 on the eSRAM mailbox (`0xFE00501C + core` byte,
then the word at `0xFE00500C + 4 * core`) and runs core 0 at `0xFFFF091C`. BOOTMODE bits 3, 2, 1
and 7 are cached at `0xFE010010..1C`; with all clear the ROM initialises the SDHCI
(`0xF10D6000`, vendor page `0xF10D7000`), selects boot partition 1 with CMD6 (EXT_CSD[179]
clear bits 7, then set bits), reads the 0x800-byte EXBL header to `0xFE040000` and `[0x74]` bytes
from sector `[0x68]` to `[0x6C]`. If header words `0x280..0x28C` hold the plaintext marker
(`0x8CB102DC 0x0CF29719 0x2CF25621 0x79317729`, the same words as the Cetus ROM) it skips its
SPAcc AES-XTS decrypt (`0xFFFF3864..0xFFFF38B8`); otherwise it derives the boot0 key from the pad
and runs SPAcc DDT jobs, which no model here performs (`spacc-id` only answers the identity
words; the ROM's SRC_PTR/DST_PTR read-back probe at `0xFFFF4D54` fails on the log-only window).

**Inputs** (prism-research, git-ignored; the tool is `tools/native/a6700-ap-boot`, `cargo build
--release`). The primary boot input is the a6700 eMMC boot area captured read-only on
2026-12-13 (`artifacts/dumps/a6700-live-2026-12-13-boot/nflashaB0.bin` sha256 `bc3f8b82...`,
`nflashaB1.bin` `bb9f8df6...`, 4 MiB each, boot1 all zero) [O]. Its EXBL header has the A7IV
layout (start sector 4, load `0xFE040800`, length `0x2E000`, entry `0xFE049000`) and no
plaintext marker. The A7IV upstream boot0 is kept as a [W] comparison only. The ROM has no
SPAcc job engine to decrypt the raw boot0, so a ROM-to-loader run needs a plaintext-marker
boot0 built offline. The A7IV ROM pad decrypts the a6700 loader ("eMMC Loader Ver.00.76"), so
the two ROMs share those pad bytes [I]:

```sh
T=tools/native/a6700-ap-boot/target/release/a6700-ap-boot
U=artifacts/upstream/ilce-7m4-re-38edb6da
D=artifacts/dumps/a6700-live-2026-12-13-boot
$T show $D/nflashaB0.bin                       # header, marker, identity
# decrypt the loader offline (a6700-emmc, Mira pad) to the eSRAM image at 0xFE040000
tools/native/a6700-emmc/target/release/a6700-emmc boot0 --mira $U/bootrom/CXD90057_Mira_0xFFFF0000.bin \
  --image $D/nflashaB0.bin --out OUT/a6700-esram-0xfe040000.bin
# plaintext-marker boot0: a6700 boot0 + that decrypted loader
$T plain-exbl --boot0 $D/nflashaB0.bin --esram OUT/a6700-esram-0xfe040000.bin --out OUT/boot0-plain.bin
# zero-copy drive boot0 | boot1 | user as a monolithicFlat VMDK; prints emmc-boot-size
$T compose --boot0 OUT/boot0-plain.bin --boot1 $D/nflashaB1.bin --user USER.raw --out-dir OUT/drive
qemu-img create -f qcow2 -b OUT/drive/emmc.vmdk -F vmdk RUN/emmc.qcow2
qemu-system-aarch64 -M sony-a6700,ap-rom-boot=on,emmc-rom-warm=on,ap-bootrom=$U/bootrom/CXD90057_Mira_0xFFFF0000.bin,emmc-boot-size=4194304,spacc-id=on \
  -smp 4 -m 4G -drive if=sd,format=qcow2,file=RUN/emmc.qcow2 -serial file:RUN/uart0.log -d unimp -D RUN/unimp.log ...
```

How far it gets (E6700004, A7IV Mira ROM, so the ROM itself is [W]):

- Raw a6700 boot0, cold: the ROM sends the boot operation, gets no data, and ends in its error LED loop at `0xFFFF5E28`.
- Raw a6700 boot0, warm: the ROM reads the header and loader, then its SPAcc probe fails (no job engine) and it ends at `0xFFFF5E28`.
- Plaintext boot0, warm: the ROM jumps to the loader at `0xFE049000`. The loader logs "eMMC Loader Ver.00.76", initialises the eMMC (HS200 tuning CMD21 is unknown to QEMU) and the SPI0 PL022, then stops with fatal error -305 in step `DwnCom:InitCom`. The cause is all-zero Darwin replies on AP SIO ch0 (`0xF1005000`), which is not modelled.

*Update 2026-12-13:* the list above describes the state before the MIRA and DARWIN streams. With the sections
"ROM UART boot mode, SPAcc job engine, eMMC boot operation (E6700010)" and "AP<->Darwin SIO link and the Darwin
sub-MCU machine (E6700011)" below, the encrypted boot0 boots through `spacc-engine`, the cold path works through
`emmc-boot-op`, and with `darwin-link` the loader passes `DwnCom:InitCom` and Setup PCIe and stops at Wake DDR
(DDR PHY `0xF105E400`/`0xF105F400`).

**crypt-emmc-xts contract** [O, `crypt-emmc.ko` 2.00 and `emmc.ko` disassembly; details in the
source comment]: key words at `+0x40..+0x7C`; per operation the tweak `+0x30..+0x3C`, LENGTH
`+0x24`, CTRL `+0x00` (bit 0 start, bit 5 the write/encrypt direction, bit 3 the `bypass`
module parameter) and then CONFIG `+0x20` (`unit << 16`, bit 1 = keep the loaded key: the
driver wipes the key words before such operations [I]; bit 3 = key type 1, set by
`setKeyCovertly`, the only `setKey` caller [O-neg, relocations]; the default boot writes CONFIG
`0x0030000C` [O]; a clear bit 3 has an unknown key source and refuses). The model latches the parameters on
the first window byte of an armed operation and transforms each data unit in place once all of
its bytes are written (tweak + unit index, [W] upstream format). Unknown shapes refuse and stop
the run (`a6700-crypt-xts: REFUSE ...`). Only key fingerprints are logged, in the
`a6700-emmc key` format, so the guest-programmed key can be compared with the tool's offline
derivation without printing key bytes. Keys are never in the repository.

## ROM UART boot mode, SPAcc job engine, eMMC boot operation (E6700010, opt-in)

All options below are off by default. With all of them off the machine behaves as before, and the
E6700004 ROM boot is unchanged. The ROM facts come from a static decode of the A7IV Mira ROM
(`CXD90057_Mira_0xFFFF0000.bin`), which is a [W] input. The a6700 ROM itself is [U].

| Option | Group | What it does |
|---|---|---|
| `ap-uart-boot=<chardev id>` | harness | The line of the mask ROM's UART boot mode. With BOOTMODE bit 3 the ROM samples SCU BOOTMODE `0xF1388F10` bit 0 against hwtimer1 (receiver `0xFFFF0FA0`, byte receiver `0xFFFF494C`). Needs `ap-rom-boot` and `ap-bootmode` bits 3 and 4 set, bit 0 clear (`0x18`): bit 4 selects the 4 MHz timer table [I]. The chardev speaks the upstream RP2040 bridge protocol (`uart_boot.ino`, "uart_boot 1") [W], so upstream `push_payload.py` runs unchanged against `-chardev pty`. Bits are clocked in virtual time at the bridge's 96 kHz PIO rate. RESET is a system reset that restarts the cores at RVBAR [A]. Blocks snapshots. |
| `spacc-engine=on` | stand-in | Needs `spacc-id`. SPAcc DDT jobs as the ROM's boot0 decrypt issues them (`0xFFFF15B8..0xFFFF1BE0`; init probe `0xFFFF4D54`): AES-256-XTS through QEMU crypto. The key comes from the context page (key type 1: `+0x00..+0x1C`, `+0x30..+0x4C`) and the tweak from page `+0x20`. Any other job shape (cipher word, offsets, IRQ enable, DDT sum) refuses and stops the run. Logs only key fingerprints (`a6700-emmc key` format). Blocks snapshots. |
| `emmc-boot-op=on` | stand-in | Needs `ap-rom-boot` and `emmc-boot-size`, excludes `emmc-rom-warm`. The ROM's cold path: CMD0 `0xFFFFFFFA` streams the boot partition selected by EXT_CSD[179] through the SDHCI SDMA (`0xFFFF1DEC`, `0xFFFF20C4`: block-gap stop, CLKCON resume). Uses `patch_sd_boot_op.py` (card and SDHCI property `a6700-boot-op`). Blocks snapshots. |
| `emmc-rom-sleep=on` | stand-in | With `emmc-rom-warm`: CMD5 sleep after the CMD7 deselect, so the ROM's CMD5 awake finds a sleeping card (card property `a6700-sleep-fix`). |

Other E6700010 changes: machine init refuses `spi0-link` with `scu-decode=off`.

**Core patch `patch_sd_boot_op.py`** (QEMU 11.1 trees, after `patch_sd_emmc.py` and
`patch_sd_inserted_fast.py`; all-or-nothing, refuses partial trees). In `hw/sd/sd.c`: boot operation
state, CMD0 `0xFFFFFFFA` in Idle, boot-area reads in `sd_read_data()`, CMD5 in Sleep, and no
`sd_mode()` abort for Sleep/bus-test states. All of this is gated by the new properties. In
`hw/sd/sdhci.c` and `include/hw/sd/sdhci.h`: boot DMA start, chunk end with block-gap stop
(NORINTSTS bit 14), and resume on CLKCON SDCLK_EN. Host control byte 2 bits 5..7 are stored only with
the property. No vmstate field is added. The core files differ from the base tree, so build_qemu.sh's
F-060 check warns.

**Running the UART boot** (prism-research run scripts in `tmp/mira/scripts/`, push venv with
pyserial/tqdm):

```sh
qemu-system-aarch64 -M sony-a6700,ap-rom-boot=on,ap-bootrom=Mira.bin,ap-bootmode=0x18,ap-uart-boot=ub0,emmc-boot-size=4194304 \
  -chardev pty,id=ub0 -icount shift=1,sleep=off ...      # HMP "info chardev" names the pty
push-venv/bin/python push_payload.py -p /dev/ttysNNN -u 0x2CF25621 --no-forward fastboot.bin
```

## AP<->Darwin SIO link and the Darwin sub-MCU machine (E6700011, opt-in)

The AP eMMC loader's step 6 "DwnCom:InitCom" (`0xFE04E75C` -> `0xFE06070C` -> `0xFE053A78`) sends
one 128-byte frame `{0x11, 0x06, 0...}` over AP SIO channel 0 and needs one valid Darwin status
frame (command 0x10, CRC-16/CCITT at `+0x7E`) within 3 s, else -305 (E6700004 stopped there).
Darwin is the camera's Cortex-M3 power/system controller; its firmware `darwin_core.bin`
(0x38320 bytes, link base 0x4200, sha256 `e4b4b5f1...ad27`) runs unmodified on its own machine.

| Option | Machine | Group | What it does |
|---|---|---|---|
| `darwin-link=ID` | `sony-a6700` | harness | Creates the AP SIO channel 0 at `0xF1005000` (`a6700-sio`, IRQ GIC SPI 0xE5 [O GPL `irqs.h` IRQ_SIO_BASE 261]) as link master on chardev `ID`. Without it `0xF1005000` stays in the `a6700-soc` catch-all. Blocks snapshots. |
| `darwin-image=FILE` | `sony-a6700-darwin` | param | `darwin_core.bin`, mapped at 0x4200 in a 0x4000..0x3FFFF flash (rest 0xFF [A]); size and vector words are checked. Required. |
| `darwin-link=ID` | `sony-a6700-darwin` | harness | The slave end of the link (chardev `ID`, socket server). Empty: Darwin runs alone. |
| `darwin-adc=U.C:V/...` | `sony-a6700-darwin` | param | 12-bit ADC input per unit/channel [A]. A conversion of a channel without a value refuses. |
| `darwin-pins=PXY:L/...` | `sony-a6700-darwin` | param | Input level of FM3 pin `PXY` (hex port, hex pin). Others read their pull-up enable. |

**AP SIO channel** (`hw/misc/a6700-sio.c`). [O] loader primitive `0xFE04DD3C`: `+0x10 = 0x01000000`,
rate at `+0x14/+0x18`, `+0x00 = 0xD8000000`, `+0x04 = 0x30000000`, XCS low (GPIO P4.2, Backup map A),
`+0x08 = 0`, `+0x0C = (n-1) << 24`, TX bytes at `+0x100`, `+0x00 |= bit 29`, poll until bit 29
reads 0 (0x10000 reads, else error 3), RX bytes from `+0x100`. The START write sends one XFER and
reads the reply on the same chardev before it returns (blocking, the BQL held), so the AP's
instruction count does not depend on host timing. Without a greeted peer bit 29 stays set
(fail-closed). Bit 31/30 writes clear the done/error status [I sio.ko]; `+0x10` bit 24 gates the
IRQ [I]. 8-byte accesses are valid (split in two): the loader's RX copy is `ldp w3, w4` at
`0xFE04C100` [O].

Result (E6700011, run `dw-rom2`): one exchange (AP `{0x11, 0x06}`, Darwin status 0x10, CRC
valid) passes "DwnCom:InitCom" and "Setup PCIe"; the loader then stops in step 8 "Wake DDR"
polling the unmodelled DDR PHY status `0xF105E400`/`0xF105F400` (`a6700-soc` catch-all).

**Darwin machine** (`hw/arm/sony-a6700-darwin.c`, `-M sony-a6700-darwin`, its own process:
an M-profile vCPU in the AP's round-robin/icount schedule would change AP guest time).
ARMv7-M (cortex-m3, 48 IRQs, 4 priority bits, bit-band on), VTOR 0x4200 at reset (the firmware
never writes VTOR [O-neg]; the absent boot block 0..0x41FF is unmapped), SRAM
`0x20000000..0x20003FFF` [O range check `0x4E58`], SYSCLK 40 MHz [I], dual timer `0x40015000` as
QEMU's SP804 at 5 MHz on NVIC 14 [I/O]. The I/O window `0x40000000..0x400FFFFF` holds exactly the
blocks the firmware touches before its first exchange [O harness]: CRG (ready bits = enables [I]),
GPIO (PDIR from DDR/PDOR/pull-ups/`darwin-pins`), two ADC units (immediate conversion with
`darwin-adc`, comparator on unit 1 [I]), CRC-16 unit, IRQ batch-read `+0x4C`, MFS5 CSIO slave
with 128-byte FIFOs (NVIC 21/22), and plain-storage blocks (flash IF, WDT, base timers, CR trim,
ext-int, LVD/deep standby, MFS0/MFS3, RTC, DMAC). Every other access, a flash write in
programming mode, a DMA channel enable, UART output, CRC32 or an enabled scan interrupt is a
REFUSE: one stderr line, then the run stops. A store to flash in read mode is logged and dropped
[I]: the firmware's own NVIC-enable helper `0x7470`, called with -2/-5 at `0x6A78`/`0x6A80`, wraps
to `0x0000E0FC` [O]. MFS3 (I2C to the charger at 0x6B [I]) has no bus: the firmware's timeout path
runs [A]. An AP XFER is served when the slave is armed (SMR mode 2, SCR 0x40|RXE|TXE), once per
arming; until then the AP waits inside its START write.

Run (Darwin first; the AP connects as client):

```sh
D=artifacts/a6700-boot/analysis/notes/ilce7m4re-audit-20261213/docs-work/0640_darwin/darwin_core.bin
$QBIN -M sony-a6700-darwin,darwin-image=$D,darwin-link=dw,\
darwin-adc=0.0:0x800/0.1:0x800/0.2:0x800/0.3:0x800/1.4:0xE00,darwin-pins=P5B:1 \
  -icount shift=5,sleep=off -display none -nodefaults -no-reboot \
  -chardev socket,id=dw,path=$RUN/dw.sock,server=on,wait=off &
$QBIN -M sony-a6700,ap-rom-boot=on,...,darwin-link=dw -chardev socket,id=dw,path=$RUN/dw.sock ...
```

The ADC values are assumptions chosen inside the firmware's accept windows (unit 0 ch 3 passes at
<= ~1100 and 2048..2700; unit 1 ch 4 at 0xE00 is switch position 0, comparator quiet); `P5B:1`
holds the AP's XPWR_OFF line high [I] (low: Darwin requests power-off, cause 2).

## Backup fixed-area hand-off (resolved offline, 2026-11-28)

`backupfile_init` (`backup.ko` `0x6540`) reads the first 0x100 bytes of `/setting/Backup.bin`, checks the
cookie `0xAAAAAAAA` at `+4`, and takes header word 0 (`0x04000000`) as a 32-bit physical address that the
boot loader has already filled with the file. `arch_p32_to_p64` maps it to `PA 0x404000000` (inside
`memrsv=0x00C00000@0x404000000`). The machine did not provide that copy, so `Data_init` failed
and `backup_init() error (file_load)` followed. Observation: with
`QEMU_EXTRA="-device loader,file=Backup.bin,addr=0x404000000,force-raw=on" run_first_boot.sh ...`
`backup.ko` loads, and the `im.elf` SEGV in `MonQueue::GetQueueRemain` no longer occurs in a 60 s run.
New boundary: `UsbPortMonitor` (pid 432) takes a kernel instruction abort at PA/VA 0 (NULL function
pointer) after `dwc3 f10c0000.usb: failed to initialize core: -19`; the USB device is not modelled.
Not verified on the camera; the loader address is inferred from the module and `kemco.txt`.

## Next steps (first-boot list, historical)

Status 2026-12-14: items 1 and 2 are done (hand-off resolved 2026-11-28, above), item 4 is done
(four CPUs by default since `44c921a`, GIC targets since `978c7a5`), item 3 is far along (PCIe models
AP-01/AP-07/AP-08, display path to the first frame E6700001). The current next steps are in
prism-research `docs/a6700-cp/NEXT_SESSION.md`.

1. Reconstruct the bootloader/WBI hand-off of the backup fixed area (the live `Backup.bin` header
   at `0x400000004`, `Backup_load=0`) so `backup.ko` initializes and `osal_ulogio` loads; this is
   what currently leaves libMWF's `MonQueue` NULL and makes `im.elf` SEGV.
2. Then identify the `im.elf` user-space fault at `libMWF.so+0x409d0`.
3. The PCIe register contract (the scaffold returns zero), then USB, display and sensor.
4. Secondary CPUs (spin-table) and the GIC CPU mask.
5. A USB or TCP debugger only after that: the repository's native debugger
   (`tools/native_camera/a6400_usb_debugd.c`) is ARM32 and written for the a6400.

The local eMMC image is built with
`python emulators/qemu-a6700/build_emmc_image.py partinf.conf images-dir emmc.img 4096` (inputs stay local).

## Scrubbed copies of the captured partitions

`scrub_dump.sh <captures-dir> <output-dir>` makes privacy-scrubbed COPIES for the owner's local
emulator use (the captured images are only mounted read-only). Each FAT partition is rebuilt
as a new image that keeps the generic files and none of the free-space remnants (old DHCP
leases, MAC addresses); the settings backup (owner name, serial number), the face-registration
data, the service token, the client certificate and private key, the network and access logs
and the updater history are left out or zero-filled, and the unreadable MPR backup is
zero-filled. A scan of the results finds no owner name, serial number, MAC address, lease,
private IP, private key or personal e-mail pattern. This is data hygiene, not a factory reset
of the camera and not a licence to redistribute Sony's firmware.

## Warm snapshots (savevm/loadvm)

`artifacts/a6700-boot/snap/save_snapshot.sh <tag> '<uart-marker-regex>' [smp]` cold-boots on a qcow2 overlay of `emmc.img` (never modified) and runs `savevm <tag>` when the marker appears.
`artifacts/a6700-boot/run_from_snapshot.sh <rundir> <tag> [smp]` resumes via `-loadvm` on a private overlay copy, stops on the crash markers or a UART stall like `run_until_crash.sh`.
Rebuilding `qemu-system-aarch64` or changing machine flags/SMP invalidates snapshots: re-run `save_snapshot.sh`. Needs `qemu-img` (brew qemu, only for `qemu-img`).

## Boot checkpoint of the ROM power-on (`checkpoint` property)

`hw/arm/a6700-ckpt.c` saves one paused machine to `PATH` and `PATH.ram` and loads it into a fresh process of the same
binary and options. It is driven only by `a6700 power-on` (prism-research `tools/research/a6700.py`, `--boot auto|real`),
which owns the key; the write-only machine property takes `base` (before the first `cont`), `save:PATH` and `load:PATH`.
The continued boot is the uninterrupted one: same icounts, registers, logs and pictures. macOS hosts only (fixed
addresses through a restart without address randomisation); elsewhere the property refuses and the boot is real.

- State of the machine sources: all their variables and allocations, moved to two address ranges by `hw/arm/a6700-ckpt.h`
  (include it after QEMU's headers, before the machine's own). A new model or variable needs no list and no vmstate.
- QEMU's devices: their objects are in the same range, plus their vmstate. Their vmstate alone is not complete: `sdhci`
  leaves out Host Control 2, and a 32-bit CPU with EL3 loses SCR and one bank of the banked cp15 registers; the CPU
  registers are therefore stored as they are in memory.
- A save refuses, with the address, when a changed variable holds a pointer to the process's own heap (`a6700_ckpt_host()`,
  `a6700_ckpt_strdup()` and the arena versions of the GLib queue, byte array and timer functions are the ways out). A
  load compares the fresh process with the stored one after machine init before it writes anything.

## Per-run web UI and live keys (E6700008, interactive, not evidence)

Every `a6700_run` (AP), `a6700_cp_run` (CP) and link-harness co-sim run starts
`tools/a6700_panel.py --run <rundir>` (prism-research `tools/research/a6700_webui_hook.py`). It binds
127.0.0.1 on a free port, writes `<rundir>/webui.json` `{url, pid, port}` and the runner prints
`a6700-webui: http://127.0.0.1:<port>/ (run <rundir>)` on stderr. Open that URL in a browser on the same
host (from Windows into WSL: the same `localhost` URL; over SSH: `ssh -L <port>:127.0.0.1:<port>`).
A co-sim has one server in the harness directory for both sides. Opt out with `--no-webui` or
`A6700_WEBUI=0`; `A6700_WEBUI_LINGER=S` keeps the server S seconds after the run (default: it stops with
the runner, after `summary.json`).

- **Observer-free.** Every view is a file the runners already write, tailed from disk and pushed as
  Server-Sent Events (`/events`): AP/CP UART, `run.out`/`stderr.log`, `unimp.log`, `runctl.jsonl`, `gates.json`,
  `pc_gates.log`, `loop_watch.log`, `harness.log`, the display-scanout tap (newest complete frame per surface,
  draw list; needs `--scanout`), `summary.json`/`harness.json`, the QEMU command and machine options. No CDN,
  no external request. The optional observer mode (QMP `timebase-boundary` once per second) is off by
  default, labelled as perturbing, and refused while the runner or the link harness owns the QMP socket.
- **Camera control: `ap-keys-live=<chardev id>`** (`[param]`, opt-in, default empty/off; input-bound). Runner
  flag `a6700_run --webui-control` (co-sim: `--ap-extra "--webui-control"`) adds
  `-chardev socket,id=apk,path=<rundir>/keys.sock,server=on,wait=off` and `ap-keys-live=apk`. A request line
  `<key> press|release` or `<key> tap <hold_ms>` is resolved by the same parser as an `ap-keys` file line (same
  names, raw `adc<u>.<p>=<level>` / `gpio<p>.<pin>=<0|1>` inputs and prerequisites; anything else is refused
  with an `a6700-keys: live refused` line) and applied by the same code from a virtual-clock timer at the first
  whole guest millisecond at least 10 ms after receipt. Each applied event is logged
  (`a6700-keys: live #N guest ... icount ...`) and answered as JSON; the panel appends it to
  `<rundir>/keys.live.jsonl` with its ap-keys line (`schedule`), `guest_ns`, `icount` and `late_ns`.
  Replay: `a6700_panel.py --export-keys <rundir>/keys.live.jsonl > keys.txt` (or `/keys.live.txt`) and run with
  `ap-keys=keys.txt`; `late_ns > 0` marks an event that does not replay exactly. The property adds a
  migration blocker (no savevm/rung from a run with host-made input); `--webui-control` refuses
  `--snapshot-on`/`--snapshot-at`. Keys the machine has no input model for (shutter, movie, Fn, C1-C3, dials,
  mode dial, touch) are shown disabled with "no hardware model"; without `--webui-control` the control panel
  is read-only and says how to enable it.

## Option groups and snapshot subsections (P-004 E1, E2)

Every machine property has its group as the first token of its description; `options_manifest.py`
writes them to `a6700_options.json` (`--check` in the tests): `[model]` (verified hardware models,
default on), `[stand-in]` (opt-in, listed explicitly), `[diagnostic]` (log-only, outside the machine
identity and the rebind token lists), `[param]` and `[harness]`.

- `models=verified` (default) keeps the verified models on; `models=none` switches every `[model]`
  bool that the command line did not set off. An explicit `name=on/off` always wins, in any order,
  so old commands stay valid. A model whose prerequisite is switched off by `models=none` still
  refuses an explicit `=on` (for example `cp-vph-pnl-frame` needs `cp-vph-sync`).
- At machine-init-done each machine prints one line, `a6700-options: {...}` (schema
  `a6700-effective-options`: `models`, `model_on/off`, `stand_in_on/off`, `diagnostic_on`,
  `harness_set`, `params`); the harness copies it into `harness.json`.
- State that exists only with an opt-in or stand-in option goes in its own blob registered only with
  that option, or in a vmstate subsection with a `needed` callback, never in an existing whole-struct
  section (F-054). `a6700-layout.h` reports `needed` per vmsd; `a6700_layout check-build` (run by
  `build_qemu.sh`) compares the binary with every pinned rung's recorded layout. Known leftovers that
  cannot move without breaking the pinned rungs: the cp-peer, ap-send-trace, cp-link-pull and E9417
  fields inside `A6700Pciedma`, and the `pcie_rtsta_w1c`/`pcie_link_gen3` mirrors in `A6700Regs`.
