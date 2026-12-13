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
No UI, USB or TCP debugger exists yet. Inputs are camera-derived and stay under the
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

## The machine (`hw/arm/sony-a6700.c`, QEMU 10.0.0)

Everything comes from the camera's device tree: DRAM at `0x4_0000_0000`, GIC-400 (GICv2,
480 interrupts) at `0xF13A1000`, five `arm,pl011` UARTs from `0xF1000000` (SPI `0xDA`..),
generic timer at 2 MHz. The SoC windows `0xF0000000-0xF1FFFFFF` and `0xFE000000-0xFEFFFFFF`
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

The SYSV timing sub-block at `0xF3402000` is a separate opt-in model:
`-machine sony-a6700,sysv-clock=on[,sysv-tick-ns=<u64>]`. It provides the INTID 69 (SPI 37)
status/enable pair, the 64-bit counter at `+0x108/+0x10c`, the 16-bit phase at `+0x94`, and the
field parity at `+0x28`. Its `16666667` ns default tick is **[A] a placeholder, not a verified
a6700 frame period and not a 60 Hz camera claim**; the period register `+0x3c` is stored and
logged but its unit is unknown. The source enable at `+0x008` resets to `0x100` (bit 8): the
first interrupt is one-shot and acknowledged by the guest, so no storm occurs. That reset
value is a run-derived contract, not a hardware measurement. A 200 us per-tick pulse
variant was tested and reverted: it lost the one-shot bootstrap (`liro-69` stayed 0 at
guest 22.99 s), so the held level is the only verified delivery variant. The held level
could storm if a later GIC re-enable is not followed by the handler's `dis_int(0x45)`;
no storm was observed through guest uptime 27.90 s (`liro-69` stable at 1), but a re-enable
beyond that window remains unmeasured. `sysv-clock` defaults to off, which leaves the
`a6700-f2` catch-all reading zero.

### Opt-in ADC result model (`adc-complete`, `adc-released`)

`-machine sony-a6700,adc-complete=on` also latches a released conversion value into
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
own 4-byte-strided slot, so one 32-bit word never carries two ports. The default
machine (`adc-complete=off`) has no ADC device and is unchanged.

### Opt-in GPIO block (`gpio-model`)

`-machine sony-a6700,gpio-model=on` maps `a6700-gpio` over the 0xF0000000 catch-all
at `0xF101D000 + 0x1000*port` for 19 ports (0..18). The layout is the Sony GPL
`platform.h`/`regs-gpio.h` one: DIR `+0x00/+0x04/+0x08`, RDATA `+0x10`, INEN
`+0x20/+0x24/+0x28`, FUNC `+0x30/+0x34/+0x38`, WDATA `+0x40/+0x44/+0x48`. RDATA reads
the WDATA latch on DIR=1 (output) pins and the external qdev level on DIR=0 (input)
pins. Port 17 (GPIO_INT) drives level IRQs: bits 0..23 to GIC inputs 56..79 (INTID
88..111), bit 24 to input 187 (INTID 219), bit 25 to input 186 (INTID 218). All 19x32
pins are qdev GPIO inputs. External lines reset low, and
`gpio-reset-high=17.11:17.12:17.15` (comma, colon or semicolon separated) drives
the listed lines high at reset. **Hazard:** with `gpio-model=on` and no
reset-high list, every active-low input reads as pressed (active-low keys, and
likely the eye sensor). `reset-high`/`gpio-reset-high` is an operator input
derived from a decoded key table, not a decoded key table itself: the a6700 key
table is not decoded, and this model invents no key values or polarity. Do not
treat `gpio-model=on` alone as a "no key" state. `gpio-model=off` is the default
and creates no GPIO device.

The same `0xF102E000` page is registered twice by the GPL platform: as `gpio_p17`
(`platform.c:104-127`) and as the FUSB CH0 channel named `usbgpio`
(`platform.c:341-352`); the kernel's embedded UDIF table has both descriptors for PA
`0xF102E000`. The observed FUSB VBUS path uses the kernel GPIO API
(`gpio_get_data_bit(17, 11/12)`), i.e. GPIO RDATA `+0x10`, not a separate FUSB
register bank. The FUSB `gpioint` base logged at boot is `0xF1030000`, one page past
this 19-page model. Only the documented GPIO offsets are decoded; all other offsets
read zero and ignore writes. If the FUSB/OTG probe regresses with `gpio-model=on`,
fall back to `gpio-model=off` (default) and add a port-17 pass-through or exclusion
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

Licensing: `sony-a6700.c` is written against the QEMU 10.0.0 API and is released under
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

## Boot contract (from the updater partition and `kemco.txt`)

`/boot/loadaddr.txt` on `nflasha1` reads `0x400080000,0x408000000,0x400001000,0x400002000`: kernel,
initrd, command-line blob (`kemco.txt`), device tree. `kemco.txt` carries the camera's real
parameters (`mem=4G`, `initrd=0x408000000,0x1000000`, `memrsv=...` incl. `:uc` windows,
`adrs_conv.*`, `console=ttynull0`). Without them the DMA module fails with `arch_phys_to_noncache`
errors; with them it loads.

## Build and run

```sh
sh emulators/qemu-a6700/build_qemu.sh /path/to/qemu-10.0.0        # tarball SHA-256 22c07560...3896
# parallel agents: clone and build a private tree, then run with the printed QBIN=...
sh emulators/qemu-a6700/build_qemu.sh /path/to/qemu-10.0.0 ~/qemu-a6700-build/<agent-id>
# freeze the result as <build root>/bins/<id>-<sha8>/ with a tree.json manifest (F-113)
A6700_BIN_ID=<id> sh emulators/qemu-a6700/build_qemu.sh /path/to/qemu-11.1.4 ~/qemu-a6700-build/<tree>
# one TCG plugin (tools/<name>.c) without rebuilding QEMU: the single plugin build entry point (F-112)
bash emulators/qemu-a6700/build_plugin.sh /path/to/qemu-tree <name> <out dir>
sh emulators/qemu-a6700/run_first_boot.sh /path/to/qemu-10.0.0/build /path/to/kernel-dir 30 /path/to/emmc.img
# opt-in GPE command model (executes the C-FIFO register writes and the PE-unit sync)
GPE_EXECUTE=1 EXTRA_QEMU="-device loader,file=/path/to/av-cam.bin,addr=0x401000000,force-raw=on" \
  sh emulators/qemu-a6700/run_first_boot.sh /path/to/qemu-10.0.0/build /path/to/kernel-dir 30 /path/to/emmc.img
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
  bootloader/WBI fixed-area hand-off, not the eMMC read or the page mapping.
- The PCIe controller window `0xF6000000..0xF7FFFFFF` and the `pcie_i` config windows are logging
  read-zero scaffold devices. With them, `dw-pcie f7000000.pcie_i` creates a host bridge and
  `pcie_if`, `pcieatu`, `osal_uipc`, `osal_utm` and `ldec` load; init starts `im.elf` (pid 455,
  `libIMDB.so`, `libjemalloc_ds.so.2`, `ld-2.25.so`).

Not yet explained: `GIC CPU mask not found`; CPU 1-3 fail to come online (use `maxcpus=1`); the
`osal_set_cpuset_cpus` cpuset write returns `-28`.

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

## Next steps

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
