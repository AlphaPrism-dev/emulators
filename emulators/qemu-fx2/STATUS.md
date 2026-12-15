# sony-fx2 QEMU machine — status

Milestone 1 target: boot the captured FX2 (CXD90057 / BIONZ XR) AArch64
Linux 4.9.337-scel `Image` + initrd to a serial console / BusyBox shell,
the first step toward running the camera UI without hardware.

Test harness (snapshot/REC scripts, plugin option sets, msg_2040.bin) for Milestones 12-13: `harness/`
(see `harness/README.md`; copied from the local work folder on 2026-12-02).

## ✅ RESULT (2026-11-29): Milestone 1 REACHED — interactive BusyBox shell

The stock Sony kernel boots on the `sony-fx2` machine to a working serial
console and an **interactive BusyBox ash shell** that runs commands:

```
BusyBox v1.34.1 (2024-07-17 18:09:30 JST) built-in shell (ash)
/ # uname -a
Linux (none) 4.9.337-scel #1 SMP PREEMPT Sat Oct 11 02:39:37 JST 2025 aarch64 GNU/Linux
```

Reproduce: `FX2_SHELL=1 TIMEOUT=0 ./run.sh` (interactive shell on stdio).
Full log: `boot-shell.log`.

**The key fix (the boot blocker):** this kernel **ignores the x0 DTB pointer**
and reads the DTB from a **fixed physical address, RAM base + 0x2000
(`0x400002000`)** — the Sony boot contract. Proven by disassembling
`setup_machine_fdt()` → `fixmap_remap_fdt()` and reading the live registers at
its magic-read instruction (`dt_phys = X20|X26 = 0x400000000|0x2000`). QEMU's
loader had put the DTB high (`0x408600000`), so the kernel read zeros and hung in
`cpu_relax()`. `sony_fx2.c` now sets `skip_dtb_autoload` and writes the
fixed-up DTB itself at exactly `RAM base + 0x2000`. Second fix: the initrd is an
ext2 ramdisk (not initramfs), so the cmdline uses `root=/dev/ram0`.

**Full `/sbin/init` (default `./run.sh`)** also gets to userspace: root mounted,
`Freeing unused kernel memory`, the Sony rc scripts start `insmod`-ing the `.ko`
drivers — and stop at the **first unmodelled peripheral driver: `dma330`
(PL330 DMA, `__udif_driver_init`), a NULL data abort** caught by Sony's
exception monitor. That PL330 DMA controller is the next peripheral to model to
let the stock init script continue toward `im.elf` / the camera UI.

The earlier diagnosis sections below are kept as the record of how the blocker
was found.

## ✅ Milestone 2 (2026-11-29): stock `/sbin/init` drives the real eMMC stack

`TIMEOUT=0 ./run.sh` (no shortcuts) now runs Sony's own init scripts, loads
`devno`, `dma330`, `crypt-emmc` and `emmc` without errors, and the Sony eMMC
driver fully initialises the emulated card:

```
cmdline override at 0x400001000
dma330_probe: Controller 0 prepare / Controller 1 prepare
eMMC: BKWDCMPT mode
eMMC: 8184MiB, Unknown QEMU!! (rev 0x01, date 0x29, serial 0xdeadbeef)
partition table invalid          <- blank image: no Sony SDM table yet
mount: mounting /dev/nflasha7 on /rootfs failed
```

Fixes, each derived from the firmware itself (no guessed addresses):

| Blocker (symptom) | Root cause (evidence) | Fix in `sony_fx2.c` / `run.sh` |
|---|---|---|
| `dma330` NULL memcpy after `ERROR:arch_phys_to_noncache:pa=0x4102e4000` | No uncached DRAM carve-out: those come from the Sony cmdline `memrsv=...:uc` (`insmod dma330.ko phy_inst_area=0x4102E4000` in `insmod_drv1`) | Write the real `/setting/kemco.txt` as the `kemco` block at **RAM base + 0x1000** (kernel: "cmdline override at 0x400001000"); guest RAM 4 GiB (`mem=4G`). Only edits: `console=ttyAMA0` + `earlycon` |
| `crypt-emmc` `BUG()` at `cryptEmmc.c:117` | Engine at **PA 0xf10e0000** (not in dtb; from the access trace) must report status `+0x4` bits 20 and 18 (two `tbz` checks in the driver) | Minimal register model: read-back + `+0x4 = 0x140000` (no crypto performed) |
| `emmc` `BUG()` "Not supported ADMA2" | eMMC host is a standard **SDHCI at PA 0xf10d6000** (Host Ctrl/Timeout/Version/Caps accesses in the trace); dtb `/soc/emmc0` = `arasan,sdhci` | QEMU SDHCI v3 + QEMU eMMC card on `-drive if=sd` |
| "irq_handler didn't work" | IRQ not in the dtb; GIC enable trace: DMA lines match their dtb SPIs, the two DMA abort lines are 144/177, so eMMC = **INTID 208 (SPI 176)** | Wire SDHCI IRQ to SPI 176 |
| First command `CMD13 RCA=1` times out | Bootloader hands the card over already identified (transfer state, RCA 1); driver runs "BKWDCMPT" mode | Replay CMD0/1/2/3(RCA 1)/7 after every reset (deferred 1 ms via a virtual timer, after device resets) |
| `CMD8 EXT_CSD` ADMA error | All DRAM is above 4 GiB; descriptor `0x4_1db20800` truncated by 32-bit DMA | Advertise 64-bit system bus (+ 8-bit eMMC) in SDHCI caps |
| panic "PARTITION_CONFIG value is wrong: 0x0" | Driver expects EXT_CSD[179] = 0x08 (its CMD6 `0x03b30800`) | eMMC `boot-config=0x08`, 4 MiB boot partitions [size assumption, matches a6400 dumps] |

### Next blocker: storage contents (needs a decision / input)
The driver reads LBA 0 of the user area and wants Sony's **SDM partition
table** (`82461.00` magic, parsed by `tools/research/qemu_boot_inputs.py`),
then the rootfs `fstab` mounts `nflasha2 /setting`, `3 /system`, `7` (rootfs),
`8 /cp`, `10 /tmp,/etc,/var`, `11 /log`, `12 /cert`, `15 /usr`, `18 /lens`.
The FX2 update package only carries partitions **3, 5, 7, 8, 15** and no table.
Two ways forward:
1. **Faithful:** an FX2 eMMC dump (SDM header + boot partitions + nflasha*.bin),
   laid out with the existing a6400 tooling (`qemu_boot_inputs_17part.py`).
2. **Fixture:** synthesise an SDM table, place the five real partitions, build
   `/setting` from `0800_appli/setting/` and blank FAT for 10/11/12/18. Clearly
   a fixture (no calibration/`Backup.bin` truth, no `/cert`).

The eMMC image path is `EMMC=` (default `artifacts/qemu-fx2/emmc.img`, git-ignored).

## ✅ Milestone 3 (2026-11-29): fixture eMMC — Sony partition table accepted

The owner chose option 2 (fixture). `tools/build_emmc_fixture.py` writes
`artifacts/qemu-fx2/emmc-fixture.img` (+ `.json` manifest, both git-ignored);
`run.sh` now uses it automatically when present. It is a **fixture, not a
dump**: layout from the firmware's own `0300_partconf/partinf.conf` (30
entries, types/flags verbatim), the five real update images (3, 5, 7, 8, 15),
FAT filesystems made like the official ones (32 sectors/cluster, 32 reserved,
512 root entries), `/setting`, `/lens`, `/tmp` seeded from `0800_appli/`,
everything else empty. User area 4 GiB (QEMU needs a power of two ≤ 2 GiB).

The Sony partition-table format came from `emmc.ko`'s own defaults
(`.init.text` 0x5e8–0x738): magic `"8246"`, version **`"2.00"`** (the a6400
uses `82461.00`), count at `+0x08`, `{start,size,type,flag}` entries at
`+0x20`, 512 bytes, user-area sector 0, `ptbl_part_max` 30.

Result with stock `/sbin/init` (`artifacts/qemu-fx2/logs/04-…`):

```
eMMC: 4096MiB, Unknown QEMU!! (rev 0x01, date 0x29, serial 0xdeadbeef)
 pnflasha: pnflasha1 pnflasha2 pnflasha3 pnflasha5 ... pnflasha18 pnflasha22 pnflasha23 pnflasha30
WBI: wb_default_device: sector_size=0x200,phys_sector_size=0x200
```

One more machine fix on the way: emmc.ko aims ADMA at the **cmmc buffer
window, PA 0xf8000000, 64 MiB** (size from the kernel's UDIF table, decoded in
`artifacts/analysis/fx2-qemu-driver-regmaps.md`); it is now backed by RAM
(semantics are an assumption; no crypto).

### Next blocker (exact): the encrypted-read data path
- Stop: kernel thread **`kalcnflasha7`** (crypt view of the rootfs) → "ALFReD :
  Fatal Error!" panic ~83 s. The driver's own command trace: `CMD23 2`,
  **`CMD18 0x000de002`** (the ext2 superblock of nflasha7) → `hw_data_wait()
  -110` after 6.2 s, then a recovery `CMD0/CMD1/CMD2` (fails: card still
  selected).
- Why: init's `setup_nflash` links `/dev/nflashaN` to `pnflashaN` and then
  **re-links it to `cnflashaN`**, so `mount /dev/nflasha7` reads through
  `va_emmc_do_decrypt` → `dma330_peri_transfer_async` → crypt engine, and waits
  in `emmc_crypt_dma330_wait`. Our PL330 is only an unimplemented stub, so the
  DMA never completes. (Writing the rootfs entry as type 5 was tested and does
  not remove the crypt view — `logs/05-…`.)
- `crypt-emmc bypass=1` exists but only changes the engine's transform; emmc.ko
  still moves data with the PL330.
- To cross it: wire QEMU's real PL330 model (`hw/dma/pl330.c`, it executes the
  driver's microcode from `phy_inst_area` 0x4102E4000) at 0xf1056000/0xf1057000
  with the dtb/UDIF IRQs, and model the crypt engine as an **identity** DMA FIFO
  peripheral (the fixture data is plaintext). Unknowns: the engine's FIFO
  register offsets and peripheral-request numbers — read them from
  `va_emmc_do_decrypt` / `emmc_crypt_dma_enable` and the dma330 transfer setup.
  → **Resolved in Milestone 4** (no FIFO model was needed).

## ✅ Milestone 4 (2026-11-29): camera userspace runs, `im.elf` launches

With the encrypted-read data path working, stock `/sbin/init` mounts the
rootfs through `cnflasha7`, pivots, runs `init2`, mounts `/usr`, loads the
`/usr/kmod` drivers, and **starts the camera UI application `im.elf`**
(`artifacts/qemu-fx2/logs/07-…`). `im.elf` then dies with SEGV (NULL data
abort in userspace, PC `0x7f79d519d0`), caught by Sony's exception monitor.

How the read path was made to work (evidence from `emmc.ko` / `dma330.ko`):
- `va_emmc_do_decrypt` rewrites every S/G segment to `0xf8000000 + offset`
  (cmmc window); a helper builds 12-byte `{len, src, dst}` descriptors
  (read: src = cmmc window, dst = buffer) and calls
  `dma330_peri_transfer_async(ch 15)`; `emmc_crypt_dma330_wait` returns
  -110 on timeout (the `hw_data_wait -110` seen before).
- `dma330`'s `make_peri_inst` patches a microcode template; QEMU's real
  **PL330** model now executes it. Both controllers are instantiated at
  0xf1056000 / 0xf1057000 (8 channels, event IRQs from the dtb, abort IRQs
  144/177). Channel 15 = controller 1 channel 7.
- The PL330 is a **32-bit master**: `DMAGO` pointed at `0x103b4c20` for
  microcode at `0x4_103b4c20`, and destinations are stored with 32-bit
  stores. Its DMA view now aliases 32-bit `[0, 0xf0000000)` → DRAM at
  `0x4_0000_0000` and keeps `[0xf0000000, 4 GiB)` as MMIO [inference from
  those facts]. Trace after the fix: `DMALD 0xf8000000 → DMAST 0x22a56400`,
  4 × 256 B, `DMASEV 7` (IRQ), `DMAEND`.
- The eMMC host uses **16-byte (128-bit) 64-bit ADMA2 descriptors**; QEMU
  stepped 12 bytes, so the first 26-sector read decoded descriptor 1 as
  `addr=0xf800100010000021 len=0`. Fixed with a small QEMU patch,
  `patches/qemu-v11.1.3-sdhci-adma2-desc128.patch` (property
  `adma2-desc-128bit`, applied by `setup-qemu.sh`).

### Next blockers (in order of impact)
1. **`backup.ko` (camera settings store) fails:** `backup_init() error
   (selct_path)` → `insmod backup.ko: Input/output error`. Stock line:
   `insmod /usr/kmod/backup.ko Backup_load=0`; the module uses
   `/setting/Backup.bin` and a bootloader-filled RAM image (PA
   `0x4_0430_0000` per the UDIF decode). The fixture `/setting` has no
   `Backup.bin` (camera-specific, not in the update). Every driver importing
   `Backup_*` then fails: `osal_ulogio`, `input`, `ioexp`, `indctr`, `udate`,
   `dmm`, `usb_portMonitor`, `kikilog`, `upm` → `im.elf` crashes downstream.
   **Needs the camera's real `/setting/Backup.bin`** (not fabricated).
2. **CPUs 1–3:** affinity scripts pin to CPU 3 → `osal_set_cpuset_cpus …
   err=-28` warnings. Needs `-smp 4` with the Sony spin-table release
   (peer: mailbox at kernel load address + 0x60ee50).
3. **Companion chip / PCIe:** `dw-pcie f7000000.pcie_i` probe fails (IRQ 198
   flags mismatch `dw-plat-pcie-msi` vs `PCIeDMAC`); `pciedma.ko`,
   `pci_ep_zq.ko` are absent from the image (expected). Inter-chip backup and
   sync messages will need companion stubs later.

## ✅ Milestone 5 (2026-11-29, paused by the owner mid-run): SMP + real time

- **4 CPUs** (`-smp 4` now default): CPUs 1–3 park in a WFE stub at RAM base
  + 0x800 polling the Sony spin-table mailbox **PA 0x4_0068_ee50**
  (= Image + 0x60ee50; the kernel ignores the dtb `cpu-release-addr`).
  Result: `Brought up 4 CPUs … All CPU(s) started at EL2`, `hwtimer cpu0..3 OK`.
- **Timer frequency:** CNTFRQ/counter set to the dtb's **2 MHz**. Before,
  QEMU's 62.5 MHz counter made guest time run ~31× fast (shell prompt at
  1.1 s wall vs printk 31.7 s), so every guest timeout was ~31× too short.
  Now guest time ≈ wall time (shell at ~3 s).
- **GIC SPI targets:** the Sony kernel never writes `GICD_ITARGETSR` for SPIs
  (only IRQs 232–235); firmware owns that on this shared GIC. With >1 CPU
  every SPI targeted no CPU (eMMC "irq_handler didn't work", `logs/09-…`).
  The post-reset firmware-handover timer now routes all SPIs to CPU0.
- Status at pause (`logs/08-…`, interrupted at ~8 s guest): the
  `osal_set_cpuset_cpus err=-28` warnings no longer appear; stock init again
  reaches `backup_init() error (selct_path)`, the PCIe IRQ 198 conflict, and
  `im.elf`. **Not yet re-verified to the im.elf crash with SMP** (run was
  stopped on request).

### Update (later): SMP has an intermittent race → default back to 1 CPU
- `logs/10-…` (SMP=4): a `busybox` process (PID 359) crashed during the
  root pivot at ~3.5 s; Sony's exception monitor then NULL-dereferenced in
  `em_open_elffile` → `strcmp` while dumping it, and the system hung.
- `logs/08-…` (SMP=4, earlier run) got past that point to `im.elf`, so the
  failure is **intermittent** — a race. `logs/11-…` (SMP=1, 2 MHz timer):
  no busybox crash, boot proceeds to the drv2 scripts as before.
- Prime suspect: the encrypted rootfs read path under SMP (shared cmmc window
  0xf8000000 / PL330 channel 15, or the SDHCI→PL330 ordering), corrupting a
  binary read from the rootfs. Not yet proven.
- `run.sh` now defaults to `SMP=1` (reliable); `SMP=4 ./run.sh` to test SMP.
  The 2 MHz timer and GIC SPI-target fixes stay on in both modes.

### SMP race root-caused to the emulator's threading (2026-11-29, later)
Reproduction (logs `12-*`): with 4 guest CPUs, **multi-threaded TCG**
corrupted rootfs reads in **4 of 9** runs; **single-threaded TCG**
(`-accel tcg,thread=single`) in **0 of 7** (6 reached the Backup/im.elf
point, 1 stalled early under heavy host load). Corruption signature
(`12-race-5`): `busybox` dies inside `ld-2.25.so` (+0x42c4) dereferencing
ASCII bytes (`r0 = 0x505f54554f415f44`, "D_AOUT_P") where pointers belong,
i.e. a page read from the encrypted rootfs kept stale contents.

Ruled out by evidence:
1. Copy before fill: trace order is `CMD18` → ADMA fills the cmmc window →
   transfer complete → only then `DMAGO`.
2. Missing serialization: `cryptEmmc_lock` is a kernel mutex (no HW
   semaphore my model could break).
3. Stale microcode: QEMU's PL330 fetches every instruction from memory (its
   i-cache properties only fill ID registers).
4. Early completion: the live channel-15 program (dumped from guest RAM at
   `0x4_103b4c20`) ends `… DMAWMB → DMASEV ev7 → DMAEND`, and QEMU's DMAWMB
   waits for the channel's write queue to drain.
5. 32-bit alias gap: Linux only gets 236 MB (all `memrsv` excluded), so every
   page-cache destination is far inside the alias.

Since the guest is equally concurrent in both TCG modes, the remaining cause is
a **host-side race** between device DMA (SDHCI/PL330 on host threads) and vCPUs
on parallel host threads. Exact line not pinned yet.
**Mitigation:** `run.sh` uses single-threaded TCG whenever `SMP > 1` (unless
`QEMU_EXTRA` is set). `SMP=4 ./run.sh` is verified to reach the Backup/im.elf
point (`12-smp4-default`). Default stays `SMP=1`.

### PCIe / companion: survivable as is (2026-11-29)
Per `artifacts/analysis/fx2-qemu-irq-pcie.md` (peer static analysis): the IRQ
198 "Flags mismatch" comes from the built-in `pciedma` (`PCIeDMAC`) claiming
virq 198 by a hard-coded number (no trigger type) before the runtime-enabled
`pcie_i` node maps it level-high; the `pcie_i` probe then fails, which is
survivable (no companion device, `pci_ep_cp` never binds). The eDMA status
registers already read 0 (no `BUG()` in `pcidma_intr`). GPIO P17 bit 4 is
left at 0: with 0, `pcie-if` simply skips "init done" (no wait loop); setting
it would start the inter-chip protocol toward a companion that isn't
modelled. No PCIe change made; revisit when a companion model is planned.

### Where to resume
1. (Optional) Pin the MTTCG race: e.g. compare a rootfs file checksum from the
   guest against the image under multi-threaded TCG; suspects are cross-thread
   visibility of DMA writes into RAM written by SDHCI/PL330 device models.
2. PCIe: who registers `PCIeDMAC` on IRQ 198 before `dw-plat-pcie-msi`
   (trigger-type flags 0x80 vs 0x84), then the peer's companion-absent recipe
   (GPIO port 17 bit 4, PHY/link bits, DBI 0xf7000000+0x900, DMA status
   0xf7380000).
3. UPM bits (0xF1388F50 bit 0 = 1, F60 bit 8 = 0) once `upm.ko` can load.
4. Main blocker remains the camera's `/setting/Backup.bin` (owner to supply).

## ✅ Milestone 6 (2026-11-30): Backup.bin, eMMC writes, 4 CPUs stable

- **backup.ko passes.** `insmod backup.ko Backup_load=0` does not read
  `/setting/Backup.bin`; it maps the RAM copy the bootloader leaves at the
  address in the file's first word (`0x04000000` → `arch_p32_to_p64` →
  PA `0x4_0400_0000`, the kemco `memrsv=0x00600000@0x404000000`), and
  `Data_init()` rejected the empty RAM (`backup_init() error (file_load)`;
  gdbstub probe at `arch_phys_to_cache`). `run.sh` now loads the camera dump
  `firmware/Backup.bin` there (`-device loader`, `BACKUP=none` to skip), and
  `build_emmc_fixture.py` also copies it into `/setting` for `selct_path`.
- **Encrypted eMMC writes** (`/dev/cnflashaN`): emmc.ko issues CMD25 with ADMA
  pointed at the cmmc window and fills the window with PL330 ch15 afterwards;
  QEMU's synchronous ADMA sent stale window bytes to the card, so every rw
  vfat mount rewrote its boot sector with garbage ("mount: Invalid argument"
  on the next boot for all of nflasha2/3/8/10/11/12/18). `sony_fx2.c` now arms
  on the crypt op register (`+0x020` bit 1 with `+0x000` bit 5) and writes the
  window to the card at LBA `+0x030` once the PL330 has filled `+0x024` bytes
  (the PL330 bus view carries an I/O overlay on the same RAM; SDHCI ADMA needs
  real RAM). Verified byte-exact single/multi-block writes and a file created
  on `/setting` read back from the host with mtools. All fstab mounts succeed.
- **SMP livelock** (all 4 vCPUs in `_raw_spin_lock_irqsave` from the tmonitor
  `add_trace_entry`): QEMU's WFE returns at once inside an exclusive region, so
  a waiter burned its whole round-robin slice while the owner could not run.
  `patches/qemu-v11.1.3-wfe-exclusive-yield.patch` makes it yield.
- **SMP rootfs corruption root-caused** (the "D_AOUT_P" ld.so crash of
  `logs/12-race-5`): QEMU's SDHCI processes 5 ADMA descriptors per call and
  finishes the rest from `transfer_timer`. Traced: a 132-sector crypt read,
  the PL330 window→page copy ran after descriptor 5, and /lib/ld-2.25.so page
  0x1b (window +0xe000) received the previous transfer's bytes = /bin/busybox
  page 0x64 (same +0xe000 of LBA 0xe0112). Not a host-thread race: it also
  happens in round-robin TCG. `patches/qemu-v11.1.3-sdhci-adma-one-shot.patch`
  completes the ADMA in one call. Result: 5/5 SMP=4 boots (3 round-robin,
  2 multi-threaded) reach the same deterministic point; `SMP=4` is the default.
  Ruled out on the way (notes in the local work folder, not in the repo): disk-read content (md5
  of /usr/lib matches under 4 readers), TLB flushes, TB staleness, PC
  restoration on faults, cortex-a35 feature mismatch (QEMU MMFR1 = 0).
- **Next stop (deterministic):** `im.elf` thread `AppFw`, SEGV in
  `libBTUtils.so` `BTUtils_::BTBlog::BTBlogErrorRecord(uchar,ushort,uint)`
  (+0x3784, `ldrb w0,[x0]` with x0 = NULL), ~116 s guest time, right after
  `[U]**UIPC ERROR** free_dynamic_msgq_id`. Bluetooth error logging on an
  uninitialised object, downstream of the inter-chip (UIPC) path with no
  companion chip modelled. With `SMP=1` the stop is still the cpuset
  `usb_portMonitor` kernel exception.
- **That stop, root-caused at runtime** (gdbstub breakpoints, `norandmaps`):
  not the companion chip. `InfraBluetooth::initialize()` fails in
  `pvtCoreSecGetPairingInfo` (returns 7): `sony_sec_get_pairing_info` is a
  sync UIPC request (op 0x11) to the BT core queue `0x81a1058b`, served by the
  Bluetooth stack that drives the Qualcomm controller on `/dev/ttyAMA3`
  (PL011 `serial@f1003000`, not modelled). So InfraBluetooth never registers
  its queue `0x819e0580`; the BLE constructor's `CT_ID_START_BT_SETTING`
  request then fails (`pvtSendInfraBTMsg` = 6), its cleanup nulls `m_pBlog`
  (the "UIPC ERROR free_dynamic_msgq_id" line is printed by libosal_uipc in
  im.elf), and the next error log dereferences it. Backup.bin has Bluetooth
  enabled (`0x019e0012 = 1`). Ways past: an opt-in emulator policy that skips
  the Bluetooth modules, or modelling ttyAMA1-3 plus a minimal HCI responder.

## ✅ Milestone 7 (2026-11-30): past Bluetooth, GPE, LIRO entry, PLL and hwtimer

Recommended run (all opt-ins this milestone needs):
```
python3 tools/build_emmc_fixture.py --no-bluetooth
QEMU_EXTRA="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on -accel tcg,thread=single" ./run.sh
```
- **Bluetooth (opt-in `--no-bluetooth`, emulator-only fixture policy):** skipping
  the BT modules in libIMDB was tried and refuted: appFw asserts in
  `infra_wrapper_bluetooth::load_im` (`infra_wrapper_bluetooth.cpp:1682`). The
  policy instead makes `BTBlog` NULL-safe in the fixture's libBTUtils.so (the
  two `ldrb w0,[x0]` at +0x3728/+0x3784 become `mov w0,#3`; each site found by
  its unique 1 KiB ext2 block and checked before writing; recorded in the
  manifest). BLE init now fails cleanly ("double free detected" is its cleanup).
- **GPE 2D engine** (default device, opt-in execution): ported from
  `qemu-a6700` after checking the FX2 libgpe.so (`80fc6236…`, a different build)
  has the same contract (GPE0/1 at 0xF3090000/0xF3190000, free count at +0x0,
  FIFO 1 at +0x120, header 0x48000000, terminator 0xdecaface, sync bits
  0x01000000 / 0x10000000). Before it im.elf spun in `cglWaitCFifoAvailableMC`
  (53.5M reads of 0xF3090000). With `gpe-execute` the PE-unit sync completes.
- **LIRO / av-cam.bin** (`run.sh`, `AVCAM=none` skips): the bootloader leaves
  av-cam.bin at PA 0x401000000 (memrsv `:ex`); liro.ko checked the "ORIL" magic
  there ("Magic unmatched 0 != 4c49524f"). Loaded like Backup.bin.
- **SCU PLL** (default, readiness only): av-cam entry_pre spun at +0x2d978 on
  PLL0 bit 27 (gdbstub + `gva2gpa`: 0xF1388100). SCU modelled as DATA/SET/CLR
  groups with plain PLL words; a requested PLL also reports lock (bit 24).
  `entry_pre` and `entry_main` now complete (~35 ms).
- **PBL timer** (default counter, opt-in `hwtimer-irq`): ported from
  `qemu-a6700`. After LIRO started, CPU0 spun in `hwtimer_read_clock_cpu`
  (0xffffff8008320410, same kernel address as the a6700 E9207 record) from
  utimer.ko and starved the threaded eMMC IRQ handler ("irq_handler didn't
  work", eMMC timeouts). With the counter the eMMC warnings are gone.
- **Next stop (all CPUs idle, ~54 s guest):** the UI blocks waiting on
  something. `/tmp/uipc_stat_kernel.txt` (written by osal_uipc at ~345 s, read
  from the clone with mtools) shows `oom triggered by qid:0x92b4086f` (queue
  0x86F, A=317): per a6700 E9212 that is the GPS thread's public-dispatch queue
  to the PCIe companion, independent of the UI. The UI wait itself is not yet
  pinned; the a6700 equivalent (E9213) is AppFw waiting forever in
  `udtr_ufp_exit` for CP-forwarded queue 0x912503D0, and our GMSGQ row `3D0`
  has one outstanding allocation, consistent with that but unverified.

### Companion-chip boundary (2026-11-30, later)
- Confirmed statically and by effect: `udtr_ufp_exit` (libupdaterufp.so) sends an
  8-byte command to the companion queue 0x912503D0 and waits in
  `osal_rcv_msg_tmo(.., -1)` for `{same command, status 0}`. Opt-in fixture policy
  `--no-companion-ufp` acknowledges its two helper calls (0x5e3c/0x5e84 →
  `mov w0,#0`). Effect: the GMSGQ row `3D0` (one outstanding allocation) is gone
  from `/tmp/uipc_stat_kernel.txt`, so the UI passed this wait.
- Next wait (same pattern): a new outstanding allocation on row `15E`; candidate
  `mpr::capidtbl::SendCapIdTblCommand` (libmpr.so 0x132468) → companion queue
  0x9004015E, then `osal_rcv_msg_tmo(.., -1)` (not yet confirmed at runtime; appFw
  also builds 0x9284015E).
- Scale: 828 companion-queue references (`movk #0x9[0-7]xx, lsl #16`) in 24
  libraries; appFw.so alone has 484. Per-site patches are not a viable route; a
  generic companion responder (at the pcie-if transport or in libosal_uipc's
  public send path) is the next design decision.

### Generic companion responder (opt-in TCG plugin, 2026-11-30)
`plugins/cp_responder.c` (`./plugins/build.sh`), loaded with
`QEMU_EXTRA="... -plugin plugins/build/libcp_responder.dylib,log=/tmp/cp.log,user=on"`.
It hooks `blr x2` at osal_uipc.ko +0x3d94 (module always at 0xffffff80005c9000),
where osal_snd_msg hands a public (companion-bound) message to pcie-if. For a
request that names a reply queue (u32 at payload-0xc) it zeroes payload word 1
and redirects the call to `osal_snd_msg(src, payload)`: the request comes back
as the acknowledgement `{command, 0}`. No firmware file is changed; with it the
UFP request passes without `--no-companion-ufp`.
- Measured, all with the Milestone 7 options and `--no-bluetooth`:
  - ack every request with a reply queue: 72 acks incl. kernel-module requests
    (e.g. 17x `0x9092083f` from `0x80920021`) → eMMC timeout and
    "ALFReD : Fatal Error!" kernel panic at ~62-77 s (2/2 runs);
  - `only=912503d0:9004015e`: no eMMC error; next outstanding request
    `0x92840747` from user queue `0x81cf61d2`;
  - `user=on` (reply queue low 16 bits 0x6000..0x7fff, i.e. a process-local
    user queue): 1 run panicked (it also acked `0x9061003c` and `0x909a015a`), 1
    run went much further: appFw `model::sequence_cold_boot::init_hdmi()`
    (`sequence/sequence_cold_boot.cpp`) raised "SEQUENCE FATAL ERROR" →
    `lib::assert::notify_model_system_error` → abort in thread `SeqQueueCommon`.
- Limits: an echo is a wrong answer for any service that returns data (the
  likely cause of the init_hdmi failure, unverified); the allocation counters of
  the companion queues drift (`A=-1` warnings on the reply queues). Next: decode
  which request init_hdmi waits on and what it checks, and find which of
  `0x9061003c` / `0x909a015a` / kernel requests break the eMMC.

### Past init_hdmi, card and version queries; PL330 MFIFO fixes (2026-11-30, later)
Run line now (fixture built with `--no-bluetooth`; plugin from `plugins/build.sh`):
```
QEMU_EXTRA="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on -accel tcg,thread=single \
  -plugin plugins/build/libcp_responder.dylib,log=cp.log,user=on,status=1:2,sink=92b4086f,or=9061003c@0@80000000,syncok=4b024e" ./run.sh
```
Each stop below was measured; each plugin option is an explicit opt-in assumption.
- **init_hdmi step 1** (appFw `0x385bbcc` -> `0x3881efc`): request to `0x92840747` through
  appFw's generic helper `0x387bdbc` (99 call sites, 66 with a 12-byte reply). Reply result is
  the u32 at byte 8, 0 = OK. `status=1:2` zeroes reply words 1 and 2.
- **libObj.so leak**: 1504-byte one-way messages to `0x92b4086f` are kept by the transport;
  at ~345 s osal reports `oom triggered by qid:0x92b4086f`. `sink=92b4086f` frees them with
  the kernel's `osal_free_msg` (osal_uipc.ko `+0x4650`).
- **init_hdmi step 2** (`0x385d6cc` -> `0x388aa1c`): request to `0x909a015a`, same format.
  Answering it is safe (the earlier `deny=` of this queue is not needed).
- **icdt open** (appFw `0x38ed2ec`, queue `0x9061003c`, 40-byte message): reply s16 at byte 2
  negative = failed. `or=9061003c@0@80000000` answers "failed" (no companion media). A plain
  OK hands appFw a zero handle.
- **PL330 (QEMU model bugs, two patches)**: icdt's transfer uses PL330 channel 0 with a
  program that loads more than it stores. QEMU kept the surplus in the shared MFIFO:
  (1) DMAEND stalled on it and raised LOCKUP_ERR (`pl330-dmaend-flush.patch`);
  (2) the surplus at the MFIFO head blocked channel 7 (eMMC crypt), which then also got
  LOCKUP_ERR -> `DMA330 transfer error -5` -> "ALFReD : Fatal Error!" panic
  (`pl330-mfifo-per-channel.patch`: stores take their own channel's bytes). After both:
  0 PL330 faults, no eMMC panic in 5 boots. This was the cause of the earlier panics blamed
  on answering `0x9061003c` / `0x909a015a`.
- **model::get_current_version** (model_setting_value.cpp:1486): sync send to local queue
  `0x004b024e` (infra_wrapper_updater get_version) returns -1020: the queue exists but no
  callback is registered, and no server for it was found in the firmware files.
  `syncok=4b024e` returns 0 (reply = request: status 0, version 0.00).
- **Stop now (not deterministic, 2 boots)**: appFw sends 6..9 more requests to `0x92840747`;
  then either a new `notify_model_system_error` assert (caller not yet identified) or a
  kernel NULL dereference inside av-cam.bin (LIRO thread `liro-kliro_147`,
  `0xffffffc0012ff348`, reads `[NULL+0x100]`). No CMF doorbell yet: nothing drawn.
- Diagnostics added: plugin `trace=<off>` (register/payload log at osal_uipc offsets) and a
  "sync qid=... has no callback" line for every failed local sync send. Other local queues
  that fail the same way: `0x00720018` (~1500x), `0x0094016a`, `0x012303c9`.

### UI engine starts; next device is LDEC (2026-11-30, evening)
Run line (supersedes the one above):
```
P=plugins/build/libcp_responder.dylib
A="user=on,status=1:2,sink=92b4086f,syncok=4b024e,cp=909c015b@2@3"
A="$A,noreply=92840747:116:11b:145:150:154:155:159:42a:42c"
A="$A,or=9061003c@0@80000000+9281074e@0@80000000"
QEMU_EXTRA="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on -accel tcg,thread=single -plugin $P,log=cp.log,$A" ./run.sh
```
Stops cleared after the version query (each seen in 2..3 boots, then gone):
- **scoped_qid assert** (`scoped_qid.h:52`, `osal_stat_msgq` fails): appFw's send-only helper
  `0x387cc64` (10 call sites, 9 commands to `0x92840747`) names a reply queue and never reads
  it. The echo stayed queued (`free_dynamic_msgq_id ... M=1`) and the next queue allocation
  failed. `noreply=` frees those requests instead of answering.
- **av-cam.bin NULL dereference** (`SetTransferDate`, `0xffffffc0012ff348`): av-cam asks
  `0x9281074e` for a transfer buffer; reply status u16 at byte 2 = 0 means "address at +0x18
  is valid", and the echoed address is in none of av-cam's 4 memory regions.
  `or=9281074e@0@80000000` answers "failed".
- **sequence_hdmi_ctrl::run()** (sequence_hdmi_ctrl.cpp:27; appFw `0x3886dd8`, queue
  `0x909c015b`, 16-byte reply): needs result 0 at byte 8 and the request's value byte echoed
  at byte 12. `cp=909c015b@2@3`.
- **Stop now (2/2 boots, ~140 s wall)**: thread `uxengine_res1` (the UI engine's resource
  loader, libObj.so) aborts: `Lz77Decoder::decodeImpl() Error`, `error_code = 5`,
  "ldec decompress error" (libObj `+0x15ab90`). The UI decompresses its images with the
  **LDEC hardware LZ77 decoder** (`ldec.ko`: `hw_ldec_set/process/wait`, IRQ, fed through
  `dma330_mem_transfer_async`). No LDEC model exists in this machine or in qemu-a6700.
  Next: take the register contract and IRQ from `ldec.ko` and the dtb, the stream format from
  libObj's Lz77Decoder, and model the device.
- Still no CMF doorbell: nothing drawn yet.

### LDEC modelled; boot sequence reaches the media step (2026-11-30, night)
Run line (supersedes the ones above):
```
P=plugins/build/libcp_responder.dylib
A="user=on,status=1:2,sink=92b4086f,syncok=4b024e,cp=909c015b@2@3,also=90040193:90030001"
A="$A,noreply=92840747:116:11b:145:150:154:155:159:42a:42c"
A="$A,or=9061003c@0@80000000+9281074e@0@80000000"
QEMU_EXTRA="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on -accel tcg,thread=single -plugin $P,log=cp.log,$A" ./run.sh
```
- **LDEC device** (`sony_fx2.c`, always on): registers at `0xf1055000`, IRQ INTID 224 (kernel
  UDIF table), input window `0xfc000000` (64 KiB, fed by `dma330_mem_transfer_async`),
  contract read from `ldec.ko`; stream = the Sony LZ77 already in `fwtool/lz77` and
  `src/a6400/execution/lz77.py`. Traced job: 1345 bytes, 3 records -> 8800 bytes at DRAM
  offset `0x10ae6400`; the driver's `hw_ldec_wait` returns 0 and `uxengine_res1` continues.
  (The "PL330 channel 0 to 0xfc0003dc" transfer of the earlier section was this job, not icdt.)
- **Reply-queue accounting** (cp_responder, always on): `osal_free_msg` decrements the s16
  allocation count at queue+2 of the queue the requester names; an echoed message was never
  counted there, so every answer left `A=-1`, the kernel refused to release the dynamic
  queue id, and after ~70 answers the id pool was empty (ids stopped at `0x81cf620e`) and
  `scoped_qid` asserted. The plugin now adds 1 to that count when it delivers an echo
  (hook at osal_snd_msg `+0x3c78`). `A=-1` lines: 0; ids are reused.
- **infra_wrapper_imaging** (`execute_infra_cmd_i`, queues `0x90040193` / `0x90030001`): the
  reply goes to IWrapperImaging's static queue `0x80020002`, must carry the service queue as
  message source, and is matched by the u16 api id at byte 2. `also=` answers them and sets
  the source. SeqQueueCommon was blocked on the first one (std::future).
- Dataflow-infra queues (`0x9058003f`, `0x9059000e`, `0x905a0048`, `0x90590818`): answered
  with the default rule; not answering them fails `regist_beep_signals_bundle`
  (sequence_boot.cpp:3446). `raw=` (unchanged echo) was tried and is not needed.
- **Stop now (1 boot, ~95 s wall, 90 answers)**: SEGV in thread SeqQueueMedia:
  `mpr::SetStillRecParam` -> `mpr::capidtbl::RemakeCapIdTbl` (libmpr `+0x1333b4`) reads
  through a NULL global pointer (libmpr .bss `0x3adce8`). Not yet traced to its writer;
  suspect: the cap-id table lives in memory obtained through icdt (`0x9061003c`), which the
  responder answers "failed".
- Still no CMF doorbell: nothing drawn yet.

## ✅ Milestone 8 (2026-11-30): the stock UI draws its shooting screen
`artifacts/qemu-fx2/screens/fx2-ui-first-sprites.png` (git-ignored) is the 640x480 UI surface
at DRAM offset `0x38996100` after 25 sprites: NO CARD, RAW, AF-C, M, DRO AUTO, 3500K, MECH,
PP OFF, +-0.0 and the other shooting-screen icons are readable. Colours are wrong
(yellow boxes): the pixel format / blend of the sprite path is an assumption.
Run line: the one of the previous section plus `-machine ...,gpe-sprite=on`
(`FX2_GPE_DUMP=<file>` in the environment writes the raw 16 bpp surface every 4 sprites).
Colours are fixed in "GPE sprite colours" below.
- **Kernel now enters at EL1** (`has_el2 = false`, always on). At EL2 Linux used the GIC's
  split EOI/deactivate mode, but the vendor LIRO interrupt path for the GPE (INTID 54,
  "liro-54") only writes EOIR, never DIR (traced: EOIR 0x36 twice, no write at 0x1000). The
  interrupt stayed active, the SP-sync completion was never delivered, and libgpe / the UI
  main thread waited in `GRM_gpermRectblit`. After the change: "All CPU(s) started at EL1",
  8 SP-syncs handled, 31 CMF doorbells.
- **GPE sprite path** (`gpe-sprite=on`, opt-in): a UI draw command sets PE[0x20]/[0x21]
  (destination, stride << 16 | format 0x14), PE[0x461..0x464] (texture enable, address,
  stride, format 0x14), SP registers 3/4 (corners) and 1, then a type 0x1 sprite
  `{0x00001010, y<<16|x, (h-1)<<16|(w-1), 0}`. The textures are the LDEC outputs (first icon:
  8800 bytes = 80 x 55 x 2). The model copies 1:1 as ARGB4444 source-over: assumptions.
- The open points of this section (type 0x2 sprite, async commands, the event queue) are
  closed in "Milestone 9" below; still no display-controller (panel/HDMI) model, the
  surface is read from DRAM.

### GPE sprite colours (2026-11-30, later)
`artifacts/qemu-fx2/screens/fx2-ui-shooting-screen.png` (RGBA, git-ignored) and
`...-over-grey.png` (same, composited over flat grey 0x404040 because there is no live
video): orange NO CARD, white icons with soft shadows, no boxes. Made with
`tools/gpe_surface_png.py <FX2_GPE_DUMP file> out.png --over 404040`.
- **Format 0x14 is RGBA4444, alpha in the low nibble** (was modelled as ARGB4444).
  Measured: `FX2_GPE_DUMP=<file>` now also writes each of the first 64 textures to
  `<file>.texNN_WxH`; the 25 shooting-screen textures hold `0xddd0`/`0xfff0` around the
  glyphs (transparent), `0xdddf` and `0x000f` in them and `0x000N` shadows. libgpe packs a
  4-byte colour the same way (`+0xb8f8`), and the CXD90045 OSD planes are the same format
  (E0298). The "yellow boxes" were the transparent padding read as opaque.
- **Blend** (decoded from `mpgpe::BitBlit`, libgpe `+0xbbb4`): blend flag -> `PE[0x710]=1`,
  `PE[0x770]=0x05040501`, `PE[0x760]=1` (or 3 with a constant alpha in `PE[0x774]`); no
  flag and alpha 0xff -> `PE[0x760]=0`. All 25 sprites use 0x760=1. The model draws
  0x760=0 as a copy and 1/3 as colour = src*As + dst*(1-As), alpha = As + Ad*(1-As).
  The meaning of the factor codes in 0x05040501 is an assumption (it matches the picture);
  the constant-alpha function 0x09080901 is not modelled and was not seen.
- The format table for the blit `format` parameter (libgpe `+0x15b30`): 1 -> 0x00,
  2 -> 0x21, 3 -> 0x1a, 4 -> 0x03, other -> 0x14. Only 0x14 is modelled.

## ✅ Milestone 9 (2026-11-30): the UI keeps running, draws text, and receives key presses
Images (git-ignored, `artifacts/qemu-fx2/screens/`): `fx2-ui-shooting-screen*.png` and
`fx2-ui-system-error*.png` (the stock "System Error" dialog, text drawn by the firmware).
Run line: the one below plus `-machine ...,gpe-sprite=on,adc-model=on,gpio17-model=on` and, for key presses,
`-qmp unix:qmp.sock,server,nowait`.
- **Why the UI stopped reading its event queue**: the AppFw main thread waited in
  `GRM_gpermRectblit` (libObj `+0x10748c`) for the completion of the one command the model
  rejected (the type 0x2 sprite). No oom was seen after the fix in runs of up to 130 s
  guest time; longer runs are untested.
- **Command completion** (libgpe `mpgpe::FillRect` `+0xb7cc`, `BitBlit` `+0xbd3c`):
  `PE[0]` is the completion request, not a start strobe. Every command draws; `PE[0] = 1`
  asks for the sync status bit, `PE[0] = 0` is an asynchronous call without a callback.
  The model used to skip `PE[0] = 0` commands (28 per boot) and to run the previous
  PE-unit fill again after every sprite command. Now the PE-unit fill/blit runs only when
  the command wrote `0xB10..0xB14`.
- **Stretch sprite** (type 0x2, `cslMakeZoomSprite` libgpe `+0x146d4`), **texture origin**
  (last word of the type 0x1 sprite), **8-bit text textures** (format 0x21 with the
  constant colour `PE[0x741]`) and **blended 16 bpp fill** (op 0xE3, `PE[0xB01] = 1`,
  `PE[0xB02] = 0x05040501`): see the comments at `fx2_gpe_sprite_draw` and
  `fx2_gpe_draw_execute`. Assumptions: nearest-neighbour sampling; the 8-bit texture is
  coverage; the meaning of blend function 0x05040501. One boot: 683 commands, 0 rejected.
- **Screens** (the firmware prints them on the console): `scr0039_boot -> rep_boot ->
  rep_shooting / scr0087_0005 -> scr0132_0001`, then either `scr0087_0005 -> rep_shooting`
  or `scr0087_0005 -> scr0039_0002` = "System Error". Which one a boot takes is not
  deterministic; the cause of the error is open.
- **Key input path** (input.ko, decompiled and checked at run time):
  three utimer callbacks (10/20/100 ms) poll GPIO keys with `gpio_get_data_bit`, the ADC
  ladders with a sync message `{0xfff1, u8 unit}` to queue `0x00720018` ("liro_adc", served
  by av-cam; reply = twelve u16 at byte 6), "front" keys at `0x90280132` and grip keys at
  `0x918a04d1`. Events go to queue `0x807a0020` as `{code, 0, value, opt, 1}`.
  The key table is readable in the guest: `echo table > /proc/udm/input; cat
  /proc/udm/input` (modes `table get adc front gpio vgrip`; debug prints with
  `echo 1 > /sys/module/input/parameters/Input_debug`). FX2 table:
  ADC unit 0 port 0: `0..0x5b` -> key `0x1ac`, `0x5c..0x111` -> `0x3`, `0x112..0x1b7` ->
  `0x15`, `0x1b8..0x257` -> `0x30`, `0x258..0x304` -> `0x1af`; ports 4/5/6: `0x70f7`
  (sub 4/8, 2/1, 0x10) and `0x70f8`; GPIO port 0x11 bits 14/18/21 (active low): `0x704b`,
  `0x66`, `0x718c`. Front and grip tables are empty.
- **ADC model** (`adc-model=on`, opt-in; `fx2_create_adc`): av-cam now completes its scans
  (mask 0xfff on both units) and `/proc/udm/input` reads `03FF` instead of `FFFF`.
  `tools/fx2_key.py qmp.sock adc0-port0 0x207 1.5` sets that machine property for
  1.5 s; measured: `kbd send osal type:1 code:30 value:1` then `value:0`. Same for
  `0x2d` -> code `0x1ac`.
- **Second stall, fixed by policy**: at ~120 s the AppFw main thread blocked in
  `osal_valloc_msg_wait` (wchan `vpool_alloc`, 0x368 bytes for queue `0x9088076b`).
  `/tmp/uipc_stat_kernel.txt` (written by the kernel at "oom"): 419 messages allocated on
  companion queue `0x76B`, 88 on `0x74E`, 68 on `0x83F`, all one-way and kept by the
  transport because nothing answers; 152 unread on the UI event queue `0x3E0`. The same
  class as `0x92b4086f`. Plugin argument now
  `sink=92b4086f:9088076b:9281074e:9092083f` (replaces `sink=92b4086f` in the run line
  below): no oom in 170 s, and the key queue `0x807a0020` shows M=0 with a callback, so the
  UI side takes the key messages.
- **"System Error" is not deterministic**: 5 of 11 boots with identical arguments ended in
  `scr0087_0005 -> scr0039_0002`, 6 in `scr0087_0005 -> rep_shooting`, 100..125 s guest
  time. Not tied to the serial shell (a boot with one shell command was clean), to the oom
  (also seen with the sinks) or clearly to a key press. Cause open.
- **The UI answers key presses** (after the sink fix; same result in 3 clean boots):
  ADC value `0x164` (key `0x15`) -> `open screen: scr0132_0001 -> toggle_feedback`, toast
  "Zebra Display: On"; `0x2ae` (key `0x1af`) -> toast "Peaking Display: On"; `0xb6`
  (key `0x3`) -> `scr0132_0001 -> rep_shooting -> scr0132_0001`, the icons are hidden
  (display mode); `0x207` (key `0x30`) -> `exclusionreason_2line`, a full-screen box with an
  "OK" footer and no body text drawn; `0x2d` (key `0x1ac`) and port 6 `0x2d` -> nothing.
  Images: `fx2-ui-key-zebra*.png`, `fx2-ui-key-peaking-over-grey.png`,
  `fx2-ui-key-0x30-dialog-over-grey.png`. So this ladder is custom/function keys, not MENU.
- **GPIO keys** (`gpio17-model=on`, opt-in; `fx2_create_gpio17`): input.ko reads
  `0xF102E010` (port 0x11 RDATA) ~27,000 times per boot; on the stub it read 0, so the three
  active-low keys were held down from power-on. The model serves only that register from
  the machine property `gpio17-in` (reset `0x00244000` = released). Measured with
  `tools/fx2_key.py qmp.sock gpio17-in <value> 1.2` (2 clean boots, same result):
  bit 18 low (`0x204000`, key `0x66`) -> `exclusionreason_2line`, the same box as ADC key
  `0x30`; bit 21 low (`0x044000`, key `0x718c`) closes that box; bit 14 low (`0x240000`,
  key `0x704b`) -> the three empty value boxes at the bottom of the shooting screen go away.
- **No key of input.ko's table opens the menu.** All ten were pressed (ADC `0x1ac 0x3 0x15
  0x30 0x1af`, joystick port 6, GPIO `0x704b 0x66 0x718c`); the joystick directions (ports
  4/5, "check-only gpio ref:0109") were not tried.
- **MENU key code** (static, appFw.so): the event-name table at file `0x560aad0` holds
  pairs `{id | (strlen+1) << 32, name}`; `EVENT_INPUT_TACT_MENU_ON` = `0x0201000f`, `_OFF` =
  `0x02010010`. The table at `0x5b81c60` maps InfraInput key codes to `{on, repeat, off}`
  events: `0x2` UP, `0x6` DOWN, `0x4` LEFT, `0x16` RIGHT, `0x14` ENTER, **`0x13` MENU**,
  `0x22` PLAY, `0x23` DELETE, `0x8d` FN, `0xe`/`0xdf`/`0xe4` CUSTOM1..3. Code `0x13` is also
  in InfraInput's key list in Backup.bin (records with the "KEY!" tag from file `0x579e0`).
  The FX2 input.ko table (Backup id `0x01120000`, "BIN!" header at file `0x765cc`, one table,
  14 records) has no `0x13`, so on this firmware MENU does not come from input.ko's ADC or
  GPIO lines. Every key event reaches InfraInput on queue `0x807a0020` (traced with
  `trace=3bf8`: input.ko sends `{code, 0, value, opt}`); other senders of that queue are
  InfraDial, InfraHotshoe, InfraSircs, InfraTp (libObj), libInfraRemote, libUsbControl,
  BLE and appFw's own key API (`0x3929d9c`, type 3).
- Joystick: ADC ports 4/5 and the `0x70f7` sub `0x10` entry on port 6 are "check-only gpio
  ref:0109" and produced no event when pressed (the referenced GPIO line, port 1 bit 9, is
  not modelled). Port 6 `0x2d` sends `0x70f8` (no visible effect).
- Open, in order:
  1. Where MENU comes from. The front (sub-micro) and grip tables of input.ko are empty,
     so the remaining path is InfraInput's own receive thread (`I-InputRecv`, libObj
     `+0xd0228`, log string "received InputPhyKeyInternal" with a `from_type` field), fed by
     av-cam or the companion. Not traced yet.
  2. "System Error" in about 4 in 10 boots (10 of 24 in this run series, across builds); cause
     open. In such a boot keys do nothing. Two boots in parallel is the practical workaround.
  3. The `exclusionreason_2line` box shows its frame and "OK" but no body text: the four
     text sprites are sent (format 0x21, 321x38 at (159,92), 304x38, 175x42, 153x38) and the
     surface stays `0x000f` there, so their textures were empty when drawn. The same path
     draws "System Error", "Zebra Display: On" and "OK" correctly. Who fills these textures
     and when is not traced. The body would say what keys `0x30` and `0x66` are.
  4. PE-unit blit op 0x01 is executed as 32 bpp (`blit32`, ported from qemu-a6700); the UI
     uses it for 6x6 copies between 16 bpp bitmaps (format 0x14), so its width is probably
     wrong here. The SP registers 3/4 rectangle is not applied as a clip.
  5. No display-controller model (`FX2_GPE_DUMP` now writes the surface after every command
     that drew sprites on a 640-wide target; two surfaces alternate).

## ✅ Milestone 10 (2026-11-30): the stock menu opens and can be navigated
Images (git-ignored, `artifacts/qemu-fx2/screens/`): `fx2-ui-menu-setup-dial-customize.png`,
`fx2-ui-menu-focus-afmf.png`, `fx2-ui-menu-shooting-image-quality.png`,
`fx2-ui-menu-file-format-needs-movie-mode.png`.
Run line: Milestone 9's plus the plugin argument `keymap=70f8>1ab` (below), with
`-machine ...,adc-model=on,gpio17-model=on` and `-qmp`.
- **Key codes, decoded from appFw.so** (corrects the guesses in Milestone 9): the table at
  file `0x3a53fc8` maps the input.ko/InfraInput key code to an index (`{code, index}`), and
  the table at `0x5b81c60` maps that index to `{on, repeat, off}` events (names from
  `0x560aad0`). Results: `0x1ab` MENU, `0x1ac` ENTER, `0x3` UP, `0x30` DOWN, `0x15` LEFT,
  `0x1af` RIGHT, `0x66` C1, `0x704b` C7, `0x718c` HOME, `0x1f7` PLAY, `0x1f8` DELETE,
  `0x7095` FN. So the ADC ladder on unit 0 port 0 is the control wheel / multi-selector
  (UP = display toggle, LEFT/RIGHT/DOWN = custom functions on the shooting screen, which
  is why they showed Zebra / Peaking toasts), the GPIO keys are C1, C7 and HOME.
- **MENU (`0x1ab`) has no line in the FX2 input.ko table** (14 records). Opt-in emulator
  substitution `keymap=70f8>1ab` in `plugins/cp_responder.c`: input.ko's message for code
  `0x70f8` (ADC unit 0 port 6, value `0x2d`) has its code rewritten to `0x1ab` at
  `osal_snd_msg` entry before InfraInput reads it. Everything after that is the stock
  path. Measured: `open screen: scr0132_0001 -> rep_menu -> scr7001_1003` (Setup > Dial
  Customize, the last-used page), and with the real wheel keys the main tabs, sub-pages and
  items move one step per press (hold 0.2 s; 0.4 s triggers the firmware's own key repeat,
  300 ms then 50 ms). Path to the recording settings: MENU, LEFT, LEFT, UP x5 (Shooting),
  RIGHT, RIGHT = Shooting > Image Quality/Rec: JPEG/HEIF, Image Quality (RAW), Aspect 3:2,
  movie File Format = XAVC S 4K, Movie Settings, Log Shooting Setting, APS-C S35 = Off.
- **Movie File Format and Movie Settings answer "A basic setting for movie shooting. You can
  set all items when set to movie mode."** The camera is in still mode (M). The FX2's
  Still/Movie/S&Q selector is not found yet. Candidates: the multi-bit entry `0x70f7`
  (ADC unit 0 ports 4/5/6, two 3-level lines; input.ko sent `{0x70f7, 0, 0x0a, 0x109}` with
  port 4 = `0x200`, port 5 = `0x2d` held) whose index `0xf1` has no key event (a status,
  like a switch position), or InfraDial (no model). `0x70f8` itself (port 6) is a custom
  key: unmapped it opened "Select Face to Track".
- **Still/Movie selector search** (open):
  - `0x70f7` is the multi-selector joystick, not a switch: input.ko latches its four
    direction bits (ADC ports 4/5) only while bit `0x10` (port 6 low) is set, unless
    `multi_selector_soft` is toggled in `/proc/udm/input` (input.ko `0x1016c0`).
  - Code `0x71c7` is `EVENT_INPUT_TACT_EXPOSURE_MODE_ON` (a MODE button). Injected with
    `keymap=70f8>71c7`, appFw asserts at `cons/master_controller.cpp:26664` in
    `process_EXPOSURE_MODE_ON` for the `mode_dial_screen` group: this body expects a mode
    dial (`EVENT_INPUT_OTHER_MODE_DIAL` / `_MODE_MAIN` / `_MODE_SUB`, ids `0x2240000/2/3`),
    not a MODE button. Those events are not in the key index table, so the dial position
    reaches appFw by another route (not traced). Do not inject `0x71c7`.
  - One boot with ADC port 4 = `0x200`, port 5 = `0x3ff` showed `scr0039_shutdown` at
    ~165 s; not reproduced and not explained.
- Drawing fixes for the menu: texture wrap from SP register 1, sprite header `0x00001000`,
  columns past the surface width dropped (see `fx2_gpe_sprite_draw`). One menu boot: 0
  rejected commands except sprites that start beyond x = 640 (animation, dropped).

## ✅ Milestone 11 (2026-11-30): movie mode, File Format and Movie Settings
Images (git-ignored, `artifacts/qemu-fx2/screens/`): `fx2-ui-still-mode-shooting-screen.png`,
`fx2-ui-movie-mode-shooting-screen.png`, `fx2-ui-menu-movie-image-quality-rec.png`,
`fx2-ui-menu-file-format-list.png`, `fx2-ui-menu-file-format-list-end.png`, `fx2-ui-menu-movie-settings.png`.
Run line: Milestone 10's with the plugin argument `keymap=70f8>1ab:66>71c9=2` (below), then press
C1 (`tools/fx2_key.py qmp.sock gpio17-in 0x204000 0.4`) once the shooting screen is up.
- **Where the Still/Movie/S&Q switch enters appFw** (static, Ghidra addresses = file/vaddr + 0x100000):
  appFw `FUN_01bc7430` (vaddr `0x1ac7430`, called from `0x21b06b4`) turns an InfraInput key
  record `{index, ?, status, ?, ?, sub}` into a `ds_event`; `index` comes from the code->index
  table (file `0x3a53fc8`). It emits the mode events: index `0x1c5` (key code **`0x71c9`**) ->
  `EVENT_INPUT_OTHER_MODE_MAIN` (`0x2240002`) with the status word passed through unchanged;
  `0x1c6` (`0x71ca`) -> `MODE_SUB` (`0x2240003`) likewise; `0x1c7` (`0x71dd`) -> `MODE_MAIN`, two
  positions; `0xca`/`0xcb` (`0x70d2`/`0x70d3`) and `0x2a` (`0x7025`) -> mode-dial forms gated by the
  per-body tables at file `0x3a5d6e0` / `0x3a5c020`, indexed by `feature_manager::update_product_model`
  (`FUN_01bccd64`). In Backup.bin's InfraInput key list ("KEY!" records, 0x30 bytes from file
  `0x579e0`) `0x71c9`, `0x71ca` and `0x7025` carry flag `0x40` in word 10 (status keys, unlike
  MENU/ENTER).
- **Position values**: `get_exposure_status` (`cons/master_controller.cpp`, `FUN_01f1c028`) maps
  `MODE_MAIN` value 1 -> `shoot_mode_switch_position` 0 (still), 2 -> 1 (movie), 3 -> 2 (S&Q).
- **Emulator substitution** (opt-in, `plugins/cp_responder.c`): `keymap=<from>><to>=<value>` now
  also replaces the value word, on presses only; releases and input.ko's boot-time state report
  (value 0) pass unchanged. A first version that also rewrote value-0 messages turned the boot
  report into "switch = movie" during start-up and both boots ended in "System Error" at ~105 s.
  `66>71c9=2` sends C1's press as switch position 2. The real source of `0x71c9` on the FX2 is
  not known (not in input.ko's table; probably the same route as MENU).
- **Measured** (2 of 2 boots, identical): the press reopens `rep_shooting` twice and the shooting
  screen becomes the movie screen ("Fixed 25 fps", 4K, S709, 4000EI/6.0E/H, exposure mode "F",
  no still-only icons). The Image Quality/Rec page in movie mode (5/61) lists File Format
  (XAVC S 4K), Movie Settings, FPS, Log Shooting Setting, Proxy Settings, APS-C S35 Shooting
  (Off), Lens Compensation. **File Format** (`scr7001_1005`): XAVC HS 4K, XAVC S 4K (selected),
  XAVC S HD, XAVC S-I 4K, XAVC S-I HD, XAVC S-I DCI 4K. **Movie Settings** (`scr7001_1004`):
  Rec Frame Rate 25p, Record Setting 140M 4:2:2 10bit. Key path after the C1 press:
  MENU, L, L, U x5, R, R (cursor on File Format), ENTER; or D, ENTER for Movie Settings.
- Not done: the Rec Frame Rate and Record Setting lists, other File Format choices, S&Q
  (value 3), card model ("NO CARD"), REC.

## Milestone 12 (2026-11-30, in progress): memory card and REC — the card state comes from the Front micro
The camera still shows "NO CARD". Findings, in the order they were checked:
- **SD is not on PCIe on this body.** mmc_drv's `mmc_pci_init` (decompiled `0x10c798`) configures
  BayHub PCI SD slots (vendor 0x1217, device 0x8750/0x8751, or 0x8520 "FUJIN2") only when
  `mcmnd_api_get_bus_connect_type` returns 2/3 or 1. The values come from Backup ids
  `0xD900FA`, `0xD90102`, `0xD9010A` (mcmn_drv `mcmnd_bkup_readbkupinfo`); read in the guest
  with `/usr/bin/bk.elf r <id>`: all three are 0. So the SD slots use the SoC's own "mmc"
  hosts (UDIF table: `0xf10d2000`/INTID 0xd4, `0xf10d4000`/0xd6, `0xf10d8000`/0xd2).
- **pcie_n root complex model** (opt-in `pcie-n=on`, `fx2_create_pcie_n`): DesignWare DBI
  config space, iATU viewport, config window, INTx, link-up (`0x72c` and Sony's
  `dw_plat_pcie_linkup` = PHY `0xf11201b8` bit 1) and the write-1-to-clear error word at DBI
  `0x104` that Sony's `dw_pcie_rd_conf` checks after every endpoint access. Measured with
  QEMU's sdhci-pci under BayHub ids as a test endpoint: Linux enumerated `0004:01:00.0`,
  assigned BAR0/BAR1 and called mmc_drv's probe, which answered "Not found a corresponding
  slot", as the connect types predict. The test endpoint was removed; an endpoint can be added
  with `-device <type>,bus=pcie-n,addr=0`. Correction (2026-12-01): pcie_n is not the
  CFexpress Type A slot; that is pcie_m0 (domain 1, mcmn target 0xb0 -> kernel
  `pcie_ch_name[1]`), see Milestone 13.
- **SD slot model** (opt-in `sd-slot=on`, card `-drive if=sd,index=1`, `fx2_create_sd_slot`):
  QEMU SDHCI on mmc channel 0 (slot 1 on channel 0 is an assumption) and the card-detect bit
  mcmn_drv reads for slot 1: SCU `0xf1388f44` bit 24 (slot 2: bit 26; `mcmnd_insmedia_arch_getinsll`
  `0x110fc0`, not inverted). **Not exercised yet**: in 3 boots nothing read `+0xf44` and no
  driver touched any of the three mmc channels.
- **Why nothing asks:** mcmn_drv's RM thread (`FUN_00101028`, thread "RMCMND-RM") waits on
  queue `0x8028017c` for the media state from the **Front** sub-micro: message >= 7 bytes, the
  u32 at byte 3 holds per-slot bits (bit 0/1/2 = slot state, bits 8/9, 16/17, 24/25 and nibbles
  12/20/28 more per-slot fields), printed once as "[MCMND][RM] First Event From Front" and
  forwarded to the queue user space registers (`mcmnd_rm_setosalidformedianotify`). No such
  message is ever sent in the emulator (two one-way messages go *to* the Front, queues
  `0x902808ad` and `0x90280964`, and get no answer). This matches the missing keys: MENU, REC,
  the Still/Movie/S&Q switch and media insertion are not in input.ko's table either, so the
  Front micro is the likely source of all of them [inference].
- Key codes found (static, appFw tables): REC = `EVENT_INPUT_KEY_TACT_STARTSTOP` (`0x2150012`),
  code **`0x51`** (index 0xd); media slot 1/2 insertion = `EVENT_INPUT_KEY_MEDIA_INOUT00/01_IN`,
  codes **`0x7089`** / **`0x708a`**. Caveat: the same decoding names code `0x1ab` (index 0x13)
  CUSTOM7, yet `0x1ab` opens the menu in the emulator (C7 may be assigned to MENU on this body);
  REC was not pressed (with no card it cannot record). Injecting `0x7089` = 1 through
  `keymap=718c>7089=1` (HOME key) changed nothing on screen and still no `+0xf44` read
  (1 clean boot; 3 of 4 boots of this test ended in the random "System Error").
- Next: emulate the Front micro's media-state message to `0x8028017c` (needs a new plugin
  feature: an unsolicited message to a local queue, from a source other than 0xd9), with the
  slot 1 bit set; then see whether mcmn asks `+0xf44` and powers the mmc host. **Done
  2026-12-01**, see "The Front media message, card detect polarity, first SD commands".

### The Front media message, card detect polarity, first SD commands (2026-12-01)
- **Message layout** (mcmn_drv RM thread `FUN_00101028`, `mcmnd_rm_getportstate` `0x101390`,
  `mcmnd_rm_getholdstatus` `0x101638`): >= 7 bytes (size = u32 at payload-8), source
  (u32 at payload-0xc) != 0xd9 (0xd9 = the thread's own exit message). Bytes 0..2 are kept,
  byte 3 = "valid" bit per port 0/1/2, bytes 4/5/6 = that port's state (bit 1 = port state,
  bits 0..1 == 3 = "hold", high nibble printed). The state is kept and sent on to the queue
  user space registers with `mcmnd_core_setosalidformedianotify`; if user space registers
  after the first event, it gets the stored state at once. "Hold" only shortens a sleep in
  `mcmnd_insmedia_checkinsertedmedia`. What the ports are physically is not known.
- **Plugin `inject=<trigger>><target>@<hex>`** (`plugins/cp_responder.c`): the first one-way
  message to `<trigger>` that reaches the transport hook is overwritten with the bytes, gets
  `<trigger>` as its source and goes to the local queue `<target>` instead. Trigger used: the
  kernel's single boot-time one-way message to the Front queue `0x902808ad` (size 36).
  `inject=902808ad>8028017c@00000001020000` (port 0 valid, state bit 1; an assumption):
  "[MCMND][RM] First Event From Front. 00010001, 00000000, 00000000" at ~21 s in 5 of 5
  boots, and from then on mcmn reads the card-detect register (SCU `+0xf44`).
- **Card detect is active low** (the sd-slot model had it the wrong way round). Slot config:
  mcmn_drv `.rodata 0x116400` holds 8 records {index, flag, target, Backup id}; the Backup
  bytes pick each record's media type (read in the guest with `bk.elf r`):
  `0xD9013E` = 2 (target 0x20, SCU bit 24), `0xD9013F` = 3 (target 0x21, bit 26),
  `0xD90142` = 1 (target 0xb0 = GPIO port `0xF90853`=17 bit `0xF90854`=20), the others 0.
  Types 2 and 3 have one detect line each (flag 2): `FUN_00111310` maps a set bit to 0
  ("no media") and a clear bit to 3, the code `mcmnd_mediapwr_prepoweroncheck` powers a
  slot for. With bit 24 set (the old model "card present") the camera brought up PCIe
  controller pcie_m0 (dtb domain 1, DBI `0xf6800000`, phy `0xf1140000`, Sony ids 104d:911d
  written to the root port) and showed `MOUNT_ERR_EXTMEDIA_SLOT1_FOR_AUTO_TRIGGER`
  (`scr0087_0005 -> dlg_dbl021_base`); the SD card got no command (3 of 3 boots, empty and
  exFAT card). Fixed in the model: with `sd-slot=on`, `+0xf44` reads bits 24 and 26 set
  (empty) and bit 24 clear when `-drive if=sd,index=1` is attached.
- **First SD commands** (card detect fixed, 2 of 2 boots, empty and exFAT card): mmc_drv
  identifies the card on mmc channel 0 = slot 1 (CMD0, CMD8, ACMD41, CMD2, CMD3, CMD9,
  CMD7, CMD16: QEMU `-trace sdcard_*`), then the first data read, ACMD51 (SCR, 8 bytes, ADMA),
  fails with "Set ADMA error flag" and a CMD12 timeout, three times, then the whole
  sequence again; the camera still shows `MOUNT_ERR_EXTMEDIA_SLOT1_FOR_AUTO_TRIGGER`.
- **ADMA fixed** (two model changes on the slot host, both in `fx2_create_sd_slot`): the
  eMMC host's 16-byte ADMA2 descriptor stride (`adma2-desc-128bit`, assumed, same SoC), and
  a DMA view = system memory plus the 32-bit DRAM alias of `fx2_dma32_view` below
  `0xf0000000`. The ACMD51 descriptor was read correctly (`addr=0x0cc5b4a0, len=8,
  attr=0x23`, `-trace sdhci_adma_loop`) but its data address is a 32-bit one, and the write
  to plain system memory failed. With both: no sdhci error; mmc_drv runs the whole SD
  bring-up (ACMD51, ACMD6 bus width, CMD6 high speed, ACMD13, ACMD42, CMD13) and reads the
  card: CMD18/CMD17 at LBA 0, 0x13, 4, 0x1a, 2 (twice), then 0; with an MBR it also reads
  the partition start (LBA 0x800). No write. 8 of 8 boots (empty card, exFAT without a
  partition table, MBR + exFAT; images made on the Mac with `newfs_exfat` / `diskutil`).
- **Still `MOUNT_ERR_EXTMEDIA_SLOT1_FOR_AUTO_TRIGGER`** with every card so far; the dialog
  (`dlg_dbl021_base`) is drawn empty (frame, no text) and comes back by itself
  (`dlg_dbl021_base -> rep_shooting -> scr0132_0001 -> dlg_dbl021_base`). ENTER at ~101 s
  and again at ~142 s: after the second the camera went to `scr0039_shutdown` in 2 of 2
  boots, at the same guest time, so it may be a timer and not the key [open]. Note: the
  32 GiB image is larger than SDHC's maximum (C_SIZE 0xFF5F), i.e. an SDXC card; whether the
  camera wants exFAT laid out per the SD Association rules, or FAT32 on a smaller SDHC card,
  is not checked.
- The trigger message is not always sent: in 1 of 6 boots no message to `0x902808ad` came,
  only one to `0x90280964`; the plugin now takes a list
  (`inject=902808ad:90280964>8028017c@00000001020000`, 2 of 2 later boots used `90280964`).
- One boot (of 13) ended in the known im.elf SEGV (`PC ...d3f4` in ld-2.25.so, address
  `0x20400000008`) before the trigger.
- Run line (work-folder `keyrun.sh`; `card.img` = sparse 32 GiB):
  `BACKUP_BT=off MX=",sd-slot=on" QX="-drive if=sd,index=1,format=raw,file=card.img"
  PA=",inject=902808ad:90280964>8028017c@00000001020000" ./keyrun.sh <tag>`.
- **Correct message bytes** (static analysis pass; its raw reports are
  not in the repo): the sender is the companion firmware (cpapp-b `FUN_470db9f0`),
  7 bytes `{2, 0, 0, EnFlag, rm1, rm2, rm3}`; user space (libInfraMediaDetect,
  `InfraMediaDetectThreadRM::ParseInternalMessage`) rejects byte 0 != 2; EnFlag bits 0/1/2 =
  RM1/RM2/RM3 enable; rmN bit 0 hold, bit 1 port_state (1 = present), bits 4..7 RemoveCnt.
  RM1 = CFexpress (target 0xb0), RM2 = MMC0 (slot 0x102), RM3 = MMC1 (slot 0x103 with RM1).
  Without a message within 10 s of ThreadInit user space assumes "all out" = NO CARD.
  So the bytes used above (`00000001020000`: byte 0 = 0, RM1) were wrong; now
  `inject=902808ad:90280964>8028017c@02000002000200` (RM2 = MMC0 present).
- **SDHCI v4 mode** (same report): mmc_drv sets Host Control 2 `0x3000`, writes the 32-bit
  block count at offset 0x00 and never 0x06, and with DMA select 0b10 uses 16-byte
  descriptors. New patch `patches/qemu-v11.1.3-sdhci-v4-adma2-blkcnt.patch` (only for hosts
  with `adma2-desc-128bit`, only when VERSION4 is set).
- **First mount and first writes** (correct bytes + v4 patch, MBR + exFAT card): the camera
  mounted the card (`scr0087_0005 -> scr0008_0003`, then `dlg_avi023`), wrote 78 multi-block
  and 11 single-block writes and created `PRIVATE/DATABASE/DATABASE.BIN` (9,670,656 bytes)
  and an empty `PRIVATE/M4ROOT` (image copy mounted read-only on the Mac). Empty card: no
  write, `MOUNT_ERR` as before. Then, in both, `pcie_m0` came up in a loop ("phy link never
  came up", 4 times from ~103 s) and `MOUNT_ERR_EXTMEDIA_SLOT1_FOR_AUTO_TRIGGER` followed:
  the CFexpress card detect (target 0xb0 = GPIO port 17 bit 20, active low per
  `FUN_001113b0`) read 0 = "card present" from the gpio17 model. Model reset value now
  `0x00344000` (bit 20 high = no CFexpress card). So the MOUNT_ERR in the earlier runs was
  most likely this phantom CFexpress card, not the SD card [inference].
- **After the CFexpress fix** (2 boots: MBR + exFAT, empty): no pcie_m0 any more. The
  kernel logs `[MMC0][SD] BUS MODE: HIGH_SPEED` and `mmca: mmca1` at ~88 s; the exFAT card
  gets the same database writes. `MOUNT_ERR_EXTMEDIA_SLOT1_FOR_AUTO_TRIGGER` still appears,
  now right after `mmca1` (both cards), so its cause is open: the name string is not in the
  appFw pseudocode (table-driven), and "SLOT1" may be the second slot in 0-based numbering
  [open]. `scr0039_shutdown` at ~171-175 s in both (no key pressed), ~142 s in the ENTER
  test: probably a timer such as auto power-off [open].
- **REC tried** (2 boots, MBR + exFAT card, keymap `718c>51=1` = HOME key -> code 0x51,
  pressed at ~95-120 s, once in still mode, once after the mode switch to movie
  `66>71c9=2`): the plugin rewrote the key both times, the screen only toggled
  `rep_shooting <-> scr0132_0001`, and the card got no write beyond the database writes
  (135 CMD13, 78 CMD25, 11 CMD24, the same as without REC). Not recorded: whether 0x51 is
  the REC code (static decode, uncertain) or the caution blocks recording.
- GPIO17 key presses must now keep bit 20 high: C1 = `0x304000`, HOME = `0x144000`
  (the old values `0x204000` / `0x044000` report a CFexpress card while pressed).
- **`scr0039_shutdown` is the harness kill**: in 3 of 3 boots it opens ~0.2 s of guest
  time before QEMU prints "terminating on signal 15" (keyrun.sh's pkill), at whatever time
  that is (142 s, 167 s, 175 s). Not a camera timer [inference from timing].
- **REC code = `0x1f0`, not `0x51`** (static, 2026-12-01): the event table at appFw
  file `0x5b81c60` (157 rows `{key_index, on, repeat, off}`) is looked up by its column 0
  (`FUN_01bc8464` builds `map[col0] = row`), not by row number; the old decode used the index
  as a row. Corrected: `0x1f0` (index 0x1c, row 0xd) = `EVENT_INPUT_KEY_TACT_STARTSTOP_ON/
  REPEAT/OFF` (`0x2150012/14/13`); `0x51` has no row (no event). Also `0x1af` RIGHT,
  `0x66` CUSTOM (C1), `0x704b` CUSTOM7, `0x718c` HOME, `0x1f7` PLAY, `0x71d3` grip REC.
  Milestone 10's key names were right by luck; `0x7089`/`0x708a` (media IN) need a re-decode.
  Full list: a local key-map file (not in the repo). REC is assignable (Backup assignment table near
  appFw file `0x3fd9ee0`); handler `process_MOVIE_ON` (`FUN_01f8ef28`).
- **REC with `0x1f0`** (`keymap=...:718c>1f0=1`, 2 boots, movie and still mode, MBR + exFAT
  card): the key was rewritten, nothing was recorded (no card writes beyond the database).
- **Caution 0x272 decoded** (static): CAUTION_ID table at appFw vaddr `0x56195c0`
  (`{u32 id, u32 len, char *name}`): MOUNT_ERR_EXTMEDIA_SLOT1 = 0x243, ..._FOR_AUTO_TRIGGER =
  0x272. Condition function `0x1cb4a00` (caution table `0x58098b8`, 0xa0 bytes per id):
  `media_mount_state_slot1 == 2 && media_error_slot1 == 1` plus "recording media = slot 1 and
  slot 2 cannot take over". "SLOT1" is the first physical slot. `media_error_slot1` (model id
  0xf12) is set by `model::sequence_media_mount::exec_mount` (`0x380e708`) when the in-process
  infra Mount (libInfraMediaMount, id `0xb08170`, delivered in user space: bit 15 set) fails,
  or when the media id is missing from the infra media list.
- **Kernel side of the mount succeeds**: with `ktrace=` on mmc_drv `mmc_log_ioctlin_log` /
  `mmc_log_ioctlout_log` (module base `0xffffff8000b4b000` + `.text` 0x25ea8 / 0x25f50),
  every ioctl on hwid 0 returns 0 (`0xfb`, `1`, `5`, `0x104`, `0x10e`, `0x113` x8, `0x10a`,
  `0x10b`, `0x115` ...). Sync sends to InfraMediaConfig `0x80cf016d` are queued (osal_uipc
  `__osal_snd_sync_msg` with a non-NULL check function `base+0x148`), so their reply cannot
  be read at return. New plugin diagnostics: `syncdump=<qid>`, `ktrace=<va>`, x3 in `trace=`.
- **Camera logs readable** (guest shell): `/usr/bin/mwf_monio.elf </dev/null >/tmp/mon.log 2>&1 &`
  drains the MonLib queue (MonLib::ConPutStr: `[InfraMediaMount]`, `[InfraIPTC]` ...; the
  queue keeps the earliest lines, so it can be started late), and
  `/usr/bin/ulogio dk 0x405000000 0x778000 /tmp/ulog.bin` dumps appFw's ulogio ring
  (`[SEQ]`, `[INFRA_WRAPPER]` lines). The slot-1 mount error, 2 of 2 boots:
  `[InfraMediaMount][ERR] InfraMediaMountThread.cpp(896) Mount` /
  `MCMN_E_NOMEDIA -> DefInfraMediaMount::ER_NO_MEDIA`.
- **mcmn insert checks traced** (`ktrace=` on mcmn_drv, base `0xffffff8000ac4000`):
  `mcmnd_core_checkinsertedmedia(0x103)` -> getins `0xb0`, `0x21` (x3), then `(0x102)` ->
  getins `0x20`, then mmc_drv's `mcmnd_api_checkinsertedmedia(0x20)` -> getins `0x20` (x2).
  With the model's levels these all read "slot 1 SD present, slot 2 and CFexpress empty".
- **The NOMEDIA is the empty camera slot 1** (a static analysis pass, verified static):
  line 896 comes only from `mcmn_drv_open` (libInfraMediaMount `0x9e14`); for "/nondev/rm3"
  libInfraMediaCommon `mcmn_drv_rm_mount` (`0x3cb70`) asks mcmn_drv cmd 2 for target 0x103
  three times (100 ms apart, `0x3ccb0`) and returns `MCMN_E_NOMEDIA` = `0x80010002` (line
  0xbc1) when the answer stays 0 — exactly the three measured 0x103 checks (0xb0 then 0x21,
  both empty). The 0x102 check (MMC0) returned 3 and rm2 mounted `/dev/mmca` fine. So the
  card was in the camera's slot 2; the camera's slot 1 (default recording media, caution
  "SLOT1") is physical slot 0x103 = MMC1 + CFexpress [the rm3 = UI slot 1 link inferred from
  the caution]. Model change: `sd-slot=on` now creates SDHCI hosts on mmc channel 0
  (`0xf10d2000`, INTID 0xd4, card `-drive if=sd,index=1`, detect bit 24) and channel 1
  (`0xf10d4000`, INTID 0xd6, card `-drive if=sd,index=2`, detect bit 26).
- **Card in camera slot 1** (`-drive if=sd,index=2`, Front message
  `inject=902808ad:90280964>8028017c@02000004000002` = RM3 present): `[MMC1][SD] BUS MODE:
  HIGH_SPEED`, ` mmcb: mmcb1`, no `MOUNT_ERR` any more (6 of 6 boots that did not crash). New
  caution `DB_DAMAGED_SLOT1_MOVIE`; the movie screen (`artifacts/qemu-fx2/screens/
  fx2-ui-movie-slot1-db-error*.png`, Fixed 25 fps, AF-C, 4K, s709) shows the slot-1 icon and a
  database **ERROR** icon. The camera again writes `PRIVATE/DATABASE/DATABASE.BIN` and an
  empty `PRIVATE/M4ROOT` (78 CMD25 + 11 CMD24, same as slot 2). REC (`718c>1f0=1`) opens
  `dlt01` and returns to the shooting screen; ENTER and a second REC change nothing.
- **appFw logs on the host**: QMP `pmemsave 0x405000000 0x778000 ulog.bin` (give a relative
  file name: HMP rejects the work folder's absolute path, "invalid char 'p' in expression";
  QEMU's cwd is the run folder). Records are `{u32 len, u16 0x83, u16 2, u32 time, u32 0,
  text}`, values printed into the text. In order: `notify_initial_media_status slot1: 0x1,
  slot2: 0x1`, `mpr_err [0x2]` (`convert_infra_mpr_err_to_model_err(349)`), `mpr_err [0x3]`,
  slot 2 `Mount err_code 6` (empty, expected), `mpr_err [0x2]`, `sidb_err [0x409]`; files
  looked up: `DATABASE/DATABASE.BIN`, `AVF_INFO`, `DCIM`, `M4ROOT/MEDIAPRO.XML`,
  `M4ROOT/{CLIP,SUB,THMBNL}/*.*`, `SCREADER.DAT`, `/nondev/rm3/RQ_LIC.DAT`. Many
  `[INFRA_WRAPPER]` sync sends fail with `0xFFFFFC04` (no server: DICAM server, set_server_info).
- **REC sometimes crashes the kernel** (3 of 7 boots with the card in slot 1, always at the REC
  press; 0 of ~20 with the card in slot 2, where REC did nothing): `Unable to handle kernel paging
  request at ffffffc110a0fe70`, PC `mspace_malloc+0x820 [grm_ma]`, from grm_ma's osal callback
  (.text `0xa8` -> `0x190` -> `ma_malloc_impl`) inside `__osal_snd_sync_msg` from a user ioctl
  (the `uipc_oom+0x88` frame is a static function after `uipc_oom`). Requested sizes in
  non-crashing boots are normal (0x340..0x96000, `ktrace=` on grm_ma), so the heap metadata is
  corrupted earlier.
- **Crash fixed: GPE op 0x01 was 32 bpp** (a static analysis pass): `mspace_malloc+0x820` is
  dlmalloc's `set_foot` after splitting a free chunk whose size word had become `0xfff0fff0`
  (texels); the arena is the UI bitmap heap (base PA `0x4_10ae6040`, libObj GRM_bitmap). The
  model ran PE op 0x00/0x01 as a 32 bpp blit (ported from qemu-a6700) while the FX2 UI uses it
  for 6x6 copies between 16 bpp (format 0x14) bitmaps (Milestone 9 note 4), so each copy wrote
  past its destination. Now 16 bpp: **0 Oops in 4 boots** (was 3 of 7). Also not modelled yet:
  the sprite scissor (SP regs 3/4).
- **Two more fixes for the movie database**: (1) plugin `noreplyw=9004015e@1@1003:1005`:
  libmpr capidtbl sends commands 0x1003/0x1005 without waiting (SendCapIdTblCommand
  `0x1325d4`); their echoes piled up and the next 0x1001/0x1002 wait read a stale one (mpr
  error 2). (2) The eSRAM window `0xfe000000` (16 MiB) is now RAM (was an unimplemented stub):
  libmpr writes and reads back its capidtbl table at the reply address `0xfe600000`.
- **Root cause of DB_DAMAGED: the camera clock is 0000-00-00.** Traced with the new plugin
  option `ltrace=<offset>/<opcode>` (user library at an unknown base; libmpr's base moves
  between boots even with `APPEND=norandmaps`): `mpr::ReCreate` -> `MkMultiDir` (0, creates the
  empty `M4ROOT`) -> `MakeMediaPro` -> `0x17fb5c` -> MediaProfile method `0x183094` ->
  `0x187db0` -> `0x18450c` returns **103**: it formats the creation time as
  `YYYY-MM-DDThh:mm:ss+zz:zz` from a LocalTime struct and its validator (`0x1842d4`) rejects
  it; 103 maps to `mpr_err 3`. The time comes from `mpr::time::GetLTM` (`0x2c61b0`):
  `osal_snd_sync_direct(0x0090013d, cmd 2)`; a non-zero status gives an all-zero date. appFw also
  logs `trustTime valid:0 ... Sync:0-0-0 00:00:00`. On the real camera the clock lives in the
  helper chip (clock battery) [inference]; udate.ko uses a RESOURCE queue `0x900140`.

### Clock fixed: MEDIAPRO.XML and the full M4ROOT tree are written (2026-12-01)
- **Why the date is zero (static, udate.ko; confirmed by a static analysis pass).** udate.ko
  serves kernel queue `0x90013d` itself (`udate_open_kif` registers callback `.text +0x15a8`;
  cmd 0 = set date, 2 = get local time, 3 = initial date from Backup). `udate_init_clock` loads
  only the time zone and the floor date from Backup and leaves the clock struct (u16 year, u8
  month..second, u16 ms, state byte at +0xc) all zero with state 3 = "no data". Nothing on the
  main SoC sets it afterwards: on the camera the date comes from a cmd-0 set (or the
  inter-chip distribution, queue `0x9005c5`) sent by the companion side, which this machine
  lacks [inference: the RTC is on the companion/Front side]. So cmd 2 returns **status 0 and
  a zero date** (STATUS above said "non-zero status": that path exists in the code but is not
  what happens), and libmpr's GetLTM, which checks only the status, copies the zero date.
- **Fix (opt-in emulator stand-in for the companion's clock): plugin option `rtc=<YYYYMMDDhhmmss>`.**
  At udate.ko `.text +0x1698` (`ldp x19, x20` right after cmd 2's `strh w0, [x19, #2]`) the
  plugin writes status 0 and that date into the reply, only while udate's own date is still
  all zero. Found by its 3-instruction sequence at page offset 0x698 (udate.ko loads at
  `0xffffff8000667000`, page-aligned, from `/proc/modules`). The date is fixed: it does not
  advance [shortcut: a cmd-0 set from the guest shell would make it run, e.g.
  `sndcmd.elf --sync ... 0x90013d` with a 32-byte payload {cmd 0, date, state 1, tz flag 1,
  mode 1} (static analysis result, not run); use it if clip times must advance].
- **Measured (run r1, r2: card in slot 1, `rtc=20261201120000`):** log `rtc udate cmd 2 ...
  status 0 -> 0, date set`. The camera now writes `PRIVATE/M4ROOT/MEDIAPRO.XML` (405 bytes:
  `MediaProfile createdAt="2026-12-01T12:00:00+02:00" version="2.30"`, `systemKind="ILME-FX2"`,
  `masterVersion="XAVC-M4@2.00.00"`, `mediaKind="AffordableMemoryCard"`) and the folders
  `CLIP`, `GENERAL/LUT`, `SUB`, `TAKE`, `THMBNL`. The database error icon is gone.
- **Next blocker: REC is refused for card speed.** HOME (mapped to REC 0x1f0) in movie mode
  raises caution `XAVC_TRANSFER_RATE_DISABLE_UNDER_100MBPS_MEDIA_SLOT1_MSG` (dialog `dlt25`);
  `CLIP` stays empty. QEMU's SD Status register (ACMD13, read by mmc_drv
  `mmc_mmcp_get_ssr`) was all zero; new patch `patches/qemu-v11.1.3-sd-ssr-speed.patch` adds
  sd-card properties `ssr-speed-class`, `ssr-uhs-grade`, `ssr-video-class` (default 0 =
  unchanged) and `sony_fx2.c` sets Class 10 / U3 / V30. **Not enough** (run r2: same caution).
  Traced (a static analysis pass, static) and measured (run r3):
  - libmpr `RateCheck::GetMediaTransferRateInh` (0x1056c4) compares the media rate in Mbps
    (Fsys DriveInfo+0x64) per check type: type 1 needs >= 80 (else InhBit 0x800), type 2 > 120
    (0x1000), 3 > 400 (0x2000), 4 > 600 (0x4000), 5/6 > 1350/2700 (0x8000).
  - The rate comes from libInfraMediaCommon `mcmn_drv_mmc_open` (0x2f3d4): SSR SPEED_CLASS
    code 0/1/2/3/4+ -> 3/16/32/48/80 Mbps; only when mmc_drv reports a UHS-I bus mode
    (rootdev+0x70 = 1 or 2) does UHS grade U1/U3 raise it to 80/240.
  - **Measured: the SSR now reaches the camera, rate = 0x50 = 80** (`ltrace=1057ac/b9022ba0`, x0
    at the store of the rate, 5 calls). QEMU trace `sdcard_app_command` shows ACMD13 sent twice.
    80 passes type 1, so the caution comes from a stricter check. **Run r4: only the type-2
    check runs** (`ltrace` at 0x105864 `mov w0,#0x78`: 4 hits; 0 at type 1 / type 3): the current
    movie format needs > 120 Mbps, and caution UNDER_100MBPS = InhBit 0x1000. The camera log says `[MMC1][SD] NON UHS MODE`,
    `BUS MODE: HIGH_SPEED`: QEMU's sd-card answers ACMD41's S18R without S18A and has no CMD11,
    so it is never a UHS-I card and the rate can never pass 80.
- **UHS-I card (2026-12-01, run u1): the speed caution is gone.** New patch
  `patches/qemu-v11.1.3-sd-uhs-i.patch` (applies after `sd-ssr-speed`; the whole sd/sdhci
  patch chain was re-applied to pristine files and matches the built tree byte for byte):
  sd-card property `uhs-i` (default off) answers ACMD41's S18R with S18A (SDHC/SDXC only),
  implements CMD11 (card drives CMD/DAT low until the host switches to 1.8 V, then releases
  them in `sd_set_voltage`), reports SDR12..SDR104 in CMD6 group 1 (no DDR50) and CMD23 in the
  SCR (mmc_drv refuses SDR104 without it); sdhci: a tuning CMD19 now drains the 64-byte block
  and raises Buffer Read Ready (mmc_drv waits for it, `mmc_hw_exec_tuning` 0x128aa0).
  `sony_fx2.c` sets the host `uhs=1` (UHS_I) and the card `uhs-i=on`. Sequence and register
  checks mapped statically (a static analysis pass: `mmc_mmcp_detect_uhs` 0x124e38 ACMD41 ->
  CMD11 -> DAT low check -> HOSTCTL2 bit 3 -> 1.8 V readback -> DAT high check; card+0x38 = 2
  -> user-space uhs flag 1).
  Measured: `card_ocr:0xFFFF00`, `[MMC1][SD] UHS-I MODE`, `BUS MODE: SDR104`; the rate the
  check reads is now **0xf0 = 240 Mbps** and REC no longer raises the caution. The movie screen
  shows slot 1 with **28 min** left, 4K, 25p (`artifacts/qemu-fx2/screens/
  fx2-ui-movie-slot1-uhs1-28min.png`, not committed).
  Open: after SDR104 the driver steps the bus down by itself
  (`[MMC][SPEED_LIMIT] SD UHS mode limit ... 8 -> 7`, then `7 -> 6`) and settles on **SDR50**
  [cause not traced: a later command fails at SDR104/SDR104_Low; rate stays 240 at SDR50].
- **REC now does nothing visible** (runs u1-u3, m2): no screen change, no REC indicator, no
  appFw ulog record and no MonLib (`mwf_monio.elf`) line after the press, `CLIP` stays empty.
  Not the keymap: with `718c>1f0` (no `=1`) both the press (value 1) and the release (value 0)
  arrive as 0x1f0 (cp.log), same result. Traced (a static analysis pass, static): key 0x1f0
  -> appFw `process_MOVIE_ON` (file 0x1e8ef28) -> caution requester (blr 0x1e8f53c) -> model
  API 0x38d8 (body call 0x2a29a58, deferred branch 0x2a298c4) -> sequence 0x41
  `sequence_start_movie_recording` (enqueue 0x35bcca8) -> `start_recording_movie` (0x381b914)
  -> `mpr_RecStart` wrapper (text ulog at 0x3918304 before `mpr::RecStart`) -> libmpr exec
  queue: EncOpen / Ready / EncStart / LensProfile / event 0x1006. The codec step waits with
  no timeout for AVBBC (`SendMsgToAvbbc` 0x27c1b0 -> queue 0x8055001f, cond_wait 0x27c2fc),
  which this machine does not have: a later blocker. (appFw.so and libmpr.so are ET_DYN with
  file offset = vaddr; appFw Ghidra = offset + 0x100000.)
  Measured (run p1, 12 `ltrace` probes, C1 then REC twice): **0x38d8 never runs (neither
  0x2a29a58 nor 0x2a298c4), no sequence 0x41/0x42/0x43, no `start_recording_movie`, no
  `mpr_RecStart`, and the EnterRec wait 0x3917fe0 is not hit either.** So the press dies inside
  `process_MOVIE_ON` or the requester, before any recording code. (Probe 0xdd8b4 `blr x1`
  matched another library's code: ignore.)
  Runs p2/p3 (24 branch probes over `process_MOVIE_ON` from a static analysis pass, plus the
  working 0x35bcca8 as a control: 307 hits): **no probe fires, not even the MODEL handler's
  call sites (0x1e8fec8, 0x1e8ff20), and `caution_module::request` (0x1bb8dfc) is never
  called.** So key 0x1f0 never reaches the movie REC handler. The speed caution seen before
  (r1/r2) most likely came from the periodic rate check (type-2 `RateCheck`, hit 4 times in
  r4), not from the key [inference].
  **Correction (a static analysis pass, runs p4/p5): those probes covered only the
  "reprocess" path.** 0x1f0 is the body REC code (only code for key index 0x1c; table at file
  0x3a53fc8). Measured route of one press (p4, 24 probes): App main loop remap 0x1acf320 (index
  0x1c, word 6 = 1, not the 0xb drop) -> key handler 0x21b06b4 (not masked) -> event 0x2150012
  STARTSTOP_ON -> custom-key conversion (screen check passes, movie REC function 0x553 from
  Backup setting 0x367) -> **EVENT_FUNC_CUSTOM_MOVIE_ON 0x2060002** -> lock_A stub 0x1e14450 ->
  lock_A wrapper -> `bl 0x1e8ade4` (lock_A's own copy of `process_MOVIE_ON`, same code as
  0x1e8ef28 shifted by -0x4144). Inside the copy (p5, the 0x1e8ef28 probes shifted and their
  opcodes re-read): all pre-switch gates pass (0x1e8b054), mode case 3 = movie (0x1e8b4e0),
  "not recording" (0x1e8b624), then **`FUN_02d029c0` (global 0x08778278) == 2** (0x1e8ba24) and
  it returns silently before the caution check / record API (0x1e8b88c, 0x1e8b924 not hit);
  the release does the same.
  **That value is PRM 0xfe6 `movie_recording_state` = 2 = INVALID** (enum strings
  `VAL_movie_recording_state_MOVIE_RECORDING_STATE_{STANDBY,RECORDING,INVALID}` = 0/1/2;
  a static analysis pass). A real camera idle in movie mode is 0 (STANDBY, also the boot
  default); with STANDBY the code goes on to the record API 0x38d8. The INVALID branch never
  records (byte `FUN_02d2e344` = inhibit flag of function 0x38d8, 0 = allowed, makes it return
  silently). No code stores the constant 2 directly.
  **Who writes the 2 (runs p6-p9; plugin `ltrace` now also logs `lr`, and `lwalk=on` the user
  x29 frame chain):** exactly one write at boot, accessor 0x2b0faa8 with value 2, from the
  generic setter `FUN_029747bc(id 0xfe6, 2)` <- 0x28748c0 <- 0x2874a94 <- **0x27ddbf8 in
  `FUN_028dd978`, the ExcMgr rule-evaluation loop** (table 0x08726f58..0x08740740, 24-byte
  entries; log "[ExcMgr] model_update ...") <- 0x2838878 <- 0x29468b8 <- 0x2aa5544 <- 0x2aa6db0
  <- 0x23e9d2c <- 0x23eadf0 <- 0x21af9a4 (process_event). So INVALID is derived by an
  exclusion rule from other PRMs.
  **ExcMgr decoded (a static analysis pass):** 42 rules target 0xfe6 (rule list at v
  0x5faf8b0): 41 force INVALID, 1 forces RECORDING; inputs include card mount/supported/
  recordable state per slot, lens (lens_information, release-without-lens), focus/zoom init
  errors, temperature, custom WB, HDMI/streaming combos and **date_time_set_status (PRM
  0x1bf) NOT_SET/UNKNOWN (rule r23)**. Measured (run p10: probes at the rule write 0x27dd6f4
  and the raw setters of all inputs): the card/slot rules fire only before the mount
  completes and the temperature rule only early; the rule still firing at the end is **r23,
  date_time_set_status = 3 (UNKNOWN)**. Lens info = 2, focus/zoom = no error, slot 1
  recordable = ENABLE (0), slot 2 DISABLE (empty).
  **Fix:** `rtc=` now also writes the clock state byte (payload +0x10) = 0 (LOCAL), as udate
  does for a valid clock; with state 3 ("no data") appFw derived UNKNOWN. Run q1:
  `movie_recording_state` is now written 0 (STANDBY) and card files get the real date in their
  FAT timestamps (2026-12-01).
- **Next REC blocker: the REC-start inhibit flag.** Run q1/q2: REC now takes the STANDBY
  branch (0x1e8b6d4), the screen check passes (screen state 0), but the function-inhibit
  byte for function 0x38d8 (REC start; `set_inh_func` file 0x2c44698, 1 = inhibited) is 1, so
  record start is skipped. Run q3 (`lwalk=on` at 0x2c446a8): it is written by ExcMgr too (via
  0x2875198 <- 0x27db66c <- run loop 0x27ddbac): 1 at boot, 0 once on a later event, then 1
  again. **Decoded (a static analysis pass):** target = ExcMgr id 4028
  `FUNC_rec_start_movie`; inhibit is a reference count (v 0x860f238) fed by 48 "islands"
  (per-value inhibit lists at v 0x4fd1bd0 + 16*src; all action type 6 on 4028): lens, focus/
  zoom errors, temperature, date set, card slot combos, streaming, HFR/S&Q lens power, etc.
  **Measured (run q4: probes at `get_exclusion_info` 0x27db618 = island, `set_inh_status`
  0x27db668 = assert/release):** at boot slots-both-DISABLE (2360), slot1-DISABLE (2362) and
  temperature countdown assert; after mount and the movie switch they all release and the
  count reaches 0 (REC allowed for a moment), then **island 2709
  `update_required_xavcs_file_name_reel_number` (PRM 0x3494) asserts and stays.** Run q5
  (setter 0x2b723e8 from the accessor table, `lwalk=on`): that PRM is itself derived by
  ExcMgr: 2 (OFF) at boot, then after the movie switch 0 (UNSETTLED) and 1 (RUNNING), never
  done. **Decoded (a static analysis pass):** no ExcMgr rule computes 0x3494 (rule list
  empty); ExcMgr only commits model writes. `model_api::detail::change_exposure_mode`
  (0x2a861dc) writes 1 (RUNNING, "reel number must be checked") when entering movie with
  File Name Format PRM 0x5b2 `setting_xavcs_auto_naming` = REEL ("Camera ID + Reel", so the
  emulator's Backup has that setting). Ten resolver sequences write 2/3 after
  `mpr::CheckCamIdReelNoFile` (any result, errors included, gives 2 or 3), but only if their
  own snapshot of 0x3494 (taken when the sequence object is built) is 1; the still->movie
  `sequence_mode_transition` snapshots it in its constructor (0x35ab2b8). It stays 1, so no
  resolver ran with a snapshot of 1 [likely: the transition object is built before RUNNING
  is committed].
  Tried (runs q6, q7): plugin keymap `66>71c9@2` (new form `@<value>`: every message of the
  key, boot state report included, rewritten) - the boot report is rewritten but the camera
  still boots in still mode and does the transition at C1, same race; MENU open/close before
  REC - no resolver, flag stays 1.
  **Order confirmed (run b2, probes from a static analysis pass):** on the emulated switch,
  `change_exposure_mode` runs, then the transition object is built and snapshots 0x3494 = 0
  (UNSETTLED, 0x35ab2b8), and only after that is 1 (RUNNING) written. Sony's code assumes the
  model API finishes before the transition is requested; on our 0x71c9 substitute route it
  does not [the real dial route is not traced: candidates MODE_MAIN 0x71dd, dial forms
  0x70d2/0x70d3/0x7025].
  **File Name Format Backup id: 0x02cf02a1** (`BKID_APP_SETTING_XAVCS_AUTO_NAMING`; ids are
  0x2cf0000 + item from the appFw BKID table at v 0x55fcbe0; 1 byte at file offset 0x955ac of
  `firmware/Backup.bin`, value 01 = REEL, 00 = STANDARD; BK4 offset rule from backup.ko: SID
  table at 0x100 (6-byte {count, first}), item table after it ({attr, off}), data at off &
  0xffffff). `bk.elf w 0x02cf02a1 0` in the guest is too late (appFw has the value already).
  **New opt-in `BACKUP_XAVCS_NAMING=standard` in run.sh** (same temporary copy as
  `BACKUP_BT=off`): byte 0x955ac -> 0. Run s1: the REC-start inhibit is 0 after the switch and
  **REC reaches the record API**: 0x1e8b8c0 -> 0x1e8b924 -> model API 0x38d8 (0x2a29a14, body
  0x2a29a58); the inhibit goes 1 ("starting") then 0.
- **Next blocker: sequence 0x41 never runs.** Run s2: the REC press enqueues sequence 0x41
  `sequence_start_movie_recording` (0x35bcca8, x0 = 0x41) with dependencies (0x33e311c), but
  `start_recording_movie` (0x381ce68) never runs and no `mpr_RecStart`. With b2 (resolver launch
  0x3738e8c not reached) this points at the still->movie transition itself stalling before
  its end and holding the shared group-0 worker. Scheduler mapped (a static analysis pass):
  one worker per group (loop 0x35a3fa4: pop 0x35a4078, dependency futures 0x33e2364 with
  begin/end logs 0x33e23a8/0x33e23e8 (x0 = waiting id, x1 = waited-on id), synchronous run()
  via `blr [vtable+0x10]` 0x35a40a0, run-end 0x35a40a8, promises 0x35a4108); 0x30 and 0x41 are
  both group 0 (table file 0x4a05e40), so 0x41 cannot start while another group-0 run() hangs.
  Run t1 (20 probes): over the boot 155 pops vs 150 run ends; the DataflowInfra pin waits
  (`ReceiveASync(-1)` 0x38a896c) all return before the switch; **at the switch sequence 0x456
  waits for sequence 0x3f1 and that wait never ends** (0x3f1's run() does not return). Being
  traced: what 0x3f1 is and where it blocks (a static analysis pass). Suspect from the static
  map: `send_and_wait_cmp_histogram_notify_i` (0x387c91c) waits for two replies on its reply
  queue (0x387cb64 12-byte completion, 0x387cb90 0x800-byte notify cmd 0x200d/0x210c) and the
  plugin echoes only one.
  **Named (a static analysis pass):** 0x3f1 = `sequence_clear_delamination_processing_status`
  (group 6, run() 0x3413318 only clears property 0x3295: no IPC), 0x456 =
  `sequence_set_bluetooth_function_off` (group 35), 0x467 = `..._bluetooth_remote_power_mode`,
  0x30 = `sequence_mode_transition` (group 0), 0x41 = `sequence_start_movie_recording` (group 0;
  static dependencies 0x387/0x388/0x38e/0x3ac/0x445, all group 6). Id -> class via the enqueue
  stub table v 0x53341e0; static dependency map filled by the scheduler ctor (0x380498c).
  **Run t2 (probes at pop 0x35a4078 / run start 0x35a4084 / run end 0x35a40a8, x0 = id):** runs
  that start and never end: **0x2b (group 0)**, **0x31d (group 6)**, 0x4ca (group 2), 0x4d8
  (group 10). So the group-0 worker (needed by 0x41) and the group-6 worker (needed by 0x3f1
  and by 0x41's dependencies) are each stuck in one run(). The model_lock contended waits
  (0x31a6d14) all return: not a lock deadlock.
  **Named (a static analysis pass):** 0x2b = `model::sequence_boot` (run() 0x3405b34),
  0x31d = `model::sequence_stop_smartphone_pc_remote` (run() 0x3849fb8, enqueued at the movie
  switch); 0x4ca = `sequence_still_record` and 0x4d8 = `sequence_ftp_transfer` are resident
  event loops by design (no one depends on them).
  Run t3: 0x31d's `set_path` (0x392b5f4) sends to 0x91670464 and waits with no timeout on
  the static reply queue 0x81690472; the plugin answers only dynamic reply queues. **Fix
  (run t4): plugin `also=...:91670464` and `set=...+91670464@9@0`** (the caller checks reply
  word 9 = 0; the echo carried 0x50000000 there): 0x31d now finishes (`set_path`,
  `stop_function` future and run end all hit) and 0x3f1 runs. [These two additions are in the
  work-folder args file `args_31d.txt` only; to be folded into the documented run line.]
  Still stuck: **0x2b `sequence_boot`**: run_i and both awaits return (all 5 jobs done), then
  it enters `read_notify_ee_cap_val` (0x386753c, called at 0x3405bd0, branch taken because of
  the boot_factor/ee_cap values) and never returns: it waits for the IWrapperImaging notify
  api 0x20a3 `NID_LIROSEQUENCER_END` (imaging sequencer), which nothing sends here. Group 0 stays
  busy, so 0x41 never starts.
  **Fixed (a static analysis pass, run t5):** the companion's LIRO sequencer (cpapp-b) sends
  once per power-on `{u16 6, u16 0x20a3, u32 0, u32 result}` with source 0x90bf0274 to
  IWrapperImaging's queue 0x80020002 (receiver 0x38c685c, source filter {90030001, 90040193,
  8102021f, 90bf0274}; case 0x20a3 latches result 0 -> ee_cap 1). The plugin's `inject=` now
  takes several rules joined by `+`, an optional `/<src>` and an optional arm condition
  `!<dst>.<api>` (fire on the next trigger after each request to <dst> with that api):
  `inject=902808ad:90280964>8028017c@02000004000002+91170319>80020002/90bf0274@0600a3200000000000000000`
  (trigger 0x91170319 = a boot-time one-way message that comes after IWrapperImaging init).
  Measured: "case 0x20a3" hit, `read_notify_ee_cap_val` returns 1, **`sequence_boot` finishes**;
  `scr0039_shutdown` no longer appears.
- **Next: the boot-time `sequence_mode_transition` (0x30, into still mode) never finishes**
  (it starts at boot, before C1; group 0). Runs t6-t8 (generic probes on the wait primitives
  with `lwalk`, filtered by the worker frame 0x35a40a4, then return probes): it stops in the
  second await (0x3721bc4 at 0x3733e20) for two async jobs; job 0x372b84c -> imaging
  0x38612a8 -> 0x38e062c sends command 0x4073 to 0x90030001 (answered) and then waits for the
  IWrapperImaging notify **0x2040** (waiter key 0x2040 registered at 0x38e06f4; receiver case
  0x38c7c28 copies 0x6f8 bytes of the notify and fulfils it).
  Run t12 with `+9281074e:9092083f>80020002/90030001!90030001.4073@060040200000000000000000`
  (triggers = frequent undeliverable one-way messages): the notify reaches case 0x2040 and
  finds the waiter (0x38c7c50 non-zero, 0x38e0750 hit), **but then `assert at
  infra_wrapper_imaging.cpp:369` -> System Error**: after the wait, 0x38e07a8.. converts ~60
  fields of the copied 0x6f8-byte imaging status (enum bytes at many offsets) with helper
  functions that assert on out-of-range values; an all-zero payload is not a valid status.
  Open: build a valid 0x2040 status payload (per-field valid values from the converters
  0x38c2bac, 0x38b5a94, 0x38b36a8, ... called from 0x38e07a8-0x38e09xx), or find where a real
  one could come from. Run line for this state (work folder): `rtcrun.sh` with
  `ARGS=args_31d.txt BACKUP_XAVCS_NAMING=standard INJ2="+91170319>80020002/90bf0274@0600a3200000000000000000"`.
- **Valid 0x2040 status: the Still transition goes on, then dmm alloc fails (2026-12-01).**
  A static analysis pass decoded the conversion 0x38e07a8..0x38e11cc (return). With
  payload offset P = message offset - 0xc, an all-zero payload is valid except: **P 0x420 = 1**
  (0x38b5c34 accepts 1..3, 0 asserts at line 1177), **P 0x66c u32 = 60 and P 0x670 u16 = 1**
  (0x38bebec looks up the (num 1, den 60) = 1/60 s row of the 79-row shutter table at
  0x4a73178; (0,0) asserts at line 3109). The receiver copies a fixed 0x6f8 bytes = the whole
  message incl. header (`0x38c7c5c mov x2,#0x6f8; memcpy(node+8, msg, 0x6f8)`), so the
  12-byte inject read 0x6ec bytes of pool leftovers. Zero is the first enum value, not a
  proven still-mode state [assumption].
  New plugin option `lpatch=<off>/<opcode>/x<n>+<add>/<cond_off>=<u16>/<file>` writes a file
  into the receiver's own copy after the memcpy (no pool block is grown):
  `lpatch=38c7c68/f94002a0/x21+8/2=2040/<msg_2040.bin>` (header 060040200000000000000000 +
  the payload, 0x6f8 bytes). Run t15/t16 (same line as t12 plus lpatch): `lpatch ... wrote
  1784 bytes (hit 1)`, no infra_wrapper_imaging assert; appFw then sends 0x4102, 0x403d,
  0x4028, 0x40ee (the transition proceeds). At ~84 s: `[INFRA_WRAPPER]alloc_core(114)
  alloc_core ERROR!(ret_code = 0xFFFF8000(-32768)` -> `assert at
  sequence/sequence_mode_transition.cpp:15497(error:0000000e)` in
  `common_preparation_sequence_of_face_registration` -> System Error. Earlier in the same boot:
  `dmm_get_unit_size(546) ... 0xFFFF8000` right after NID_LIROSEQUENCER_END, and a first
  alloc_core failure before `model_user_lut_files ERR` / `Failure set_lut_data`. Open: why
  dmm refuses (a static analysis pass). Gotcha: overwriting the plugin dylib in place makes
  macOS SIGKILL the next QEMU that loads it (code signature cache): `rm` then `cp`.
- **Companion DMM answered by the plugin (`cpdmm=`): alloc_core succeeds, next stop is icdt
  (2026-12-01).** 0x9061003c is the CP's DMM service (appFw infra_wrapper_memory, selector 1),
  not "icdt open". Forwarding it to dmm.ko (`fwd=9061003c>61003c`, run t17) was the wrong
  model: dmm.ko serves the CP alloc from its own pool, so the next local alloc of unit 0x63a
  is parked (dmm 0x4eb0 returns 3 -> `dmm_ctrl_CmdEnqueue`, no reply) and appFw hangs in
  rcv(-1) (runs df3/df4, kernel ktrace). The UIPC "double free 0x01a0e043" is unrelated: a
  firmware bug in libInfraBluetoothLowEnergy's constructor error path (frees its queue, then
  `DeleteInstance` frees it again), in 108 of 111 older boots. New plugin option
  `cpdmm=9061003c@fe800000@800000@80000`: cmd 0x18 gets size 0x80000, cmd 0x20 gets the next
  0x80000 of eSRAM 0xfe800000.. and handle 0x8000|n (bit 15: free_core comes back to the
  plugin) [window and size are emulator choices]. `fwd=` now counts on `<to>` only when its
  queue object differs (`qid & 0x7fff`); 9061003c and 61003c share one object. Run cd1
  (`args_cpdmm.txt` = args_dmm.txt with `cpdmm=` instead of `fwd=`, extra PA + `ltrace=38ee088/b90002a0:38ed4e4/f9000660`):
  6 CP allocs (units 63a x2, 62a, 1d9, 1da, 1db) and get_unit_size all succeed, the local
  0x63a allocs too; ulog has no `alloc_core ERROR` and no 15497 assert; UI reached
  (`rep_shooting -> scr0132_0001`). **New stop** in the same function: `dmm_free
  handle[0x41c]`, `interchip_transfer_async(138) err = 0x00000006` -> `assert at
  sequence_mode_transition.cpp:16274(error:00000117)`; kernel `[Icdt](594)ChipType Error
  SRC(0) DST(0)` and `[Icdt](498)get dmm address ret NG(42)` / `dmm unit handle open error`;
  im.elf `notify_model_system_error` at ~103 s, console silent after that. The REC presses
  did nothing (card has no files). Double free still printed (72 s), as expected.
- **icdt interchip transfer completed by the plugin (`cpdmm` 0x2a reply + `pcidone=`): the 16274
  assert is gone (2026-12-01).** Path: appFw 0x372f84c builds {src = local handle of unit 0x1d9,
  dst = its CP handle 0x8004, size 0x64000} -> infra_wrapper_icdt 0x38ac8dc -> libInfraInterchipDatatrans
  sync msg 0x2820746 -> icdt .text 0xf40 -> core .text 0xa50. icdt's "ChipType" is bit 15 of each
  handle (equal bits = line 594, return 2). For each handle icdt asks for its extents with msg 0x2a
  (icdt .text 0x2c8) on 0x9061003c (bit 15) or 0x8061003c and wants 0x802a / s16 status 0 / count at
  +8 / {u64 addr, u32 size} at +0x18 (dmm.ko's own reply, dmm .text 0x5270). The plugin echoed 0x2a
  back unchanged, so "get dmm address ret NG(42)" (42 = the echoed id) -> return 6 -> 0x117 = the
  assert. dmm.ko was never asked about 0x8004. Then icdt builds a DW eDMA linked list (24-byte
  elements {ctrl, size, SAR, DAR}, icdt .text 0x5d0) and calls the built-in `pcidma_transfer_async`
  (vmlinux 0xffffff80083220c8; image offset 0x2a20c8 from .text 0xffffff8008080000). With no PCIe
  endpoint, pci_ep_cp never calls `pcidma_connect`, so a queued request never completes and appFw
  would wait in future::get (run pd1, wrong pcidma VA: no assert, no completion). Plugin changes:
  cpdmm now answers 0x2a for its handles (0x802a, count 1, {pa(handle), blk}; unknown handle ->
  status < 0); new `pcidone=<pcidma_transfer_async>@<icdt cb>` copies the list SAR->DAR with
  hwaddr reads/writes and calls icdt's done callback (.text 0xd0) with status 0, only for requests
  whose [req+0x18] is that callback [emulator stand-in for the eDMA done IRQ]. Args =
  `args_pcidone.txt` = args_cpdmm.txt + `,pcidone=ffffff80083220c8@ffffff80009fc0d0` (icdt at
  0xffffff80009fc000 in every boot so far). Runs pd2, pd3 (rtcrun, same INJ2/lpatch as cd1): 3
  transfers per boot, all main->CP on channel 5 (handles 8004/8006/8005, sizes 0x64000/0xd100/0xc800,
  SAR 0x424000000.. -> DAR 0xfe980000/0xfea80000/0xfea00000); no 498/558/481, no
  `interchip_transfer_async` error, no 16274 assert, no System Error, `dmm_alloc_share
  handle[0x8006]` follows; the card mounts (`scr0087_0005 -> scr0008_0003`,
  `notify_completed_media_mount`, `mpr_GetMovieRecFileName name:C0001`), M4ROOT and DATABASE
  written. **Still open:** the two REC presses arrive as key 0x1f0 (press/release x2) but ulog has
  no RecStart/mpr record line and CLIP stays empty [cause not traced]. `[Icdt](594)ChipType Error
  SRC(0) DST(0)` keeps coming (~290 per boot, both handles local): another caller, not appFw's
  infra_wrapper, and harmless so far [caller not traced]. The CP addresses are main eSRAM; a real CP
  DMM would return CP DDR 0x81xxxxxxx (CP DmmCfg parents 0x1f/0x21), which does not matter here.
- **REC blocker 1 = the movie `sequence_mode_transition` (0x30) never ends because av-cam's MC never
  completes EncOpen; plugin `mccomp=` stands in for that completion (2026-12-01).** Chain (runs
  rm1-rm8, av1): C1 -> movie 0x30 -> job 0x371ac7c -> `mpr::EnterRec` -> libmpr `mpr::Codec::EncOpen`
  -> `SendMsgToAvbbc` (0x27c1b0; PayloadMpr msgid 0x210 cmd 0 at +0x24/+2, expected event
  `GetExpEvt(0x210,0)` = 0x1001) -> queue 0x8055001f. 0x8055xxxx is **not** a companion queue:
  it is the user-space AVBBC server in libInfraAvbbc.so (InfraAvbbcMsgManager, file offset ==
  vaddr). Its `InfraMovieEncoderSeqEncOpenAstra` (SetParameter 0xb34a4) runs `ExecCmd_MC_EncOpenAstra`
  (sends 0x02012003, mid 0x520, 0x38 bytes to av-cam's MC queue 0x805700f9; wants res mid 0x8501),
  then `ExecCmd_SRC_EncOpenAstraAck` (forwards the ack to libmpr 0x80c70047 as msgid 0x4e0 cmd 0 =
  event 1, then waits for res mid **0x8502**), then `ExecCmd_SRC_EncOpenAstraComp` (sends msgid
  0x4e0 cmd 1 = event 0x1001 = what libmpr's cond_wait 0x27c2fc waits for). av-cam (LIRO) answers
  the 0x8501 ack and never sends 0x8502 [where inside av-cam not traced; its encoder state machines
  `sfmc_enc` / `imola_enc_sm` wait for `VIDEO_ENC_OPEN_COMP`, presumably from codec hardware this
  machine lacks]. MC messages reach AVBBC as dataflow messages {0, 0xa0a0a0a0, u16 count, u16 0x14,
  u32 offset 0x14, ..} + {u16 0x2003, u16 0x8201, u16 len @+4, raw mid u16 @+0xa, ..}; raw mid ->
  res mid via `ObjAvbbcCmnTable::midConvTableFromMc` (0x16c0f8: pairs 0/1 -> 0x8501/0x8502, 2/3,
  ..., ack cat 1, comp cat 0). They do not pass osal_uipc's `osal_snd_msg` (a hook there saw
  nothing, av2/av3). New opt-in plugin option `mccomp=<carrier>[:..]@<mid>[:..]`: at libInfraAvbbc
  `BizDataflowInfraReceiver::ReceiveASync`'s memcpy (0x140ca8, opcode 0x97fd6dce: x1 = message,
  x2 = size, w21 = own queue, [x19+0x10] = source) an MC ack with a listed raw mid is copied with
  mid+1 and sent to the same queue from the same source on the next one-way message to a carrier
  queue (as `inject=`). This is a stand-in for the codec's completion: nothing is encoded. A first
  version without the dataflow header (av4/av5) was delivered but dropped (`GetMsgType` 0).
  Measured, run av7 (`mccomp=92b4086f:9088076b:9092083f:9281074e@0:2:4:6:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a`,
  carrier 0x9088076b, 888 bytes): `mccomp ack dst=80550122 src=805700f9 mid=0 size=72` ->
  `mccomp deliver` -> AVBBC sends msgid 0x4e0 **cmd 1** to 0x80c70047 -> `CallbackFromAvbbc` ->
  `27c300 x0=0` (EncOpen returns) -> the 0x4073/0x2040 handshake of this transition runs -> **END
  0x30** (first time for the movie transition). Runs av8/av9/av10/av11 (W1=55..70 s): REC ->
  0x38d8 (`2a29a58`) -> `movie_recording_state` 1 -> ENQ 0x41 -> **START 0x41** ->
  `start_recording_movie` (`381ce68`) -> `mpr_RecStart` (`3918304`) -> libmpr sends msgid 0x210
  cmd 1 to AVBBC. Timing: W1=180 s (av7) is too late: REC at 278 s ran another 0x30 and opened
  `scr0039_shutdown`; W1=55..60 s works. Next stop (av10/av11): the RecStart sequence's
  `ExecCmd_DMM_Alloc_usePrmCtrl` (0x12864c) asks the CP DMM `0x9061003c` (cmd 0x20, unit 0x2ef) from
  reply queue 0x80550123 (not a user queue, so the plugin passed it to the void, av8); with cpdmm
  serving it (av10) AVBBC still stops: its receiver takes a raw reply only from source 0x61003c
  (`ReceiveASync` 0x140cb0) and `ResCmd` (0x128708) wants res mid 0x8401 = u16 0x8020 at +0
  (`midConvTableFromMmgr` 0x16cb18: 0x8020..0x8025 -> 0x8401..0x8406), s16 0 at +2, u16 count 1 at
  +8, handle +0xc, addr +0x18, size +0x20 (dmm.ko's own reply format). cpdmm now does that for
  non-user requesters only (appFw's user queues keep the old reply).
- **REC blocker 2 = av-cam's MC does not acknowledge EncStart (2026-12-01).** Runs av14, av16, av17
  (same args + the cpdmm reply fix; keys from work-folder `rtcrun_ev.sh` / `keyrun_ev.sh`: C1, then
  REC only once cp.log shows the second END 0x30 and con.log `scr0008_0003`, +8 s; W2=30): the CP
  DMM reply is accepted (`128708 x2=8401`, mem `00008020 00000000 00000001 00008007 .. feb00000 ..
  00080000`), the RecStart sequence frees/allocates its local DMM units and sends
  `ExecCmd_MC_EncStart` (0x12c17c) to av-cam's MC 0x805700f9 (`02012003 00000038 000122a0 ..
  00000210`, i.e. libmpr cmd 1). Its ResCmd (0x12c2dc) wants res mid 0x8503 (raw mid 2); av-cam
  sends **no** MC message at all after it (no `mccomp ack`, nothing on 0x80550122) up to the end of
  the run (~30 s later). `movie_recording_state` goes 1 at REC and back to 0 at the second press;
  ulog has `mpr_RecStart numOfRecStartMedia:1, mediaId[0]:0x1000`; the screen shows red REC with
  the red frame and no time counter (av16 step2); the card has only DATABASE.BIN and MEDIAPRO.XML,
  CLIP empty (av14/av16/av17, `readcard.sh`). Raw mids double as libmpr cmd codes (inner +8 is the
  PayloadMpr: EncOpen cmd 0 -> 0/1, EncStart cmd 1 -> 2/3). Inference: av-cam's MC is still in its
  own "opening" state because its encoder never completed EncOpen (the 0x8502 was ours), so it
  ignores EncStart; `mccomp=` only works around the missing completion message, not av-cam's
  state. A pure plugin stand-in for the whole MC (ack + comp for each command) would get further
  but nothing would be encoded and libmpr's ES/event path (0x1006 ...) would starve. Next: find
  what av-cam's `sfmc_enc` / `imola` open waits for (codec IRQ/hardware, or the CP: av-cam's
  steady `0x9281074e` cmd 0x2001 transfer-buffer requests are still answered "failed" by
  `or=9281074e@0@80000000`) [not traced]. Gotcha: `ltrace` offsets 0x13b984/0x13bd48 also match
  other libraries (check `base=`); libInfraAvbbc's base was 0x7f7x..0x7f9x in these boots.
- **REC writes a real clip: plugin `mcsim=` stands in for the encoder MC (2026-12-01).** Snapshot
  runs s1..s13 (work folder `snap_cfx.sh load c1 <tag>`, about 1.5-6 min each; full boots ms1..ms4
  before). What the plugin does (`cp_responder.c`, opt-in): (1) `mccomp=...@<mids>@1:3` answers
  AVBBC's MC commands EncStart/EncStop itself with ack + comp (raw 2/3, 6/7) built from an MC ack
  template; a built-in template (av-cam's EncOpen ack from ms1..ms4) is used when no av-cam ack was
  seen, which is the case after `-loadvm`. (2) `mcsim=<es file>[@<filler bytes>]` fills libmpr's
  VideoInfo/AudioInfo/MetaInfo rings and the ES rings named by `AvbbcApi_EncOpen` (or by
  `mcapi=<12 words>` after `-loadvm`) from EncStart to EncStop and writes the type 7 end entries.
  (3) At EncStart it also sends libmpr (queue 0x80c70047) the "dot thumbnail done" notice, msgid
  0x4e0 cmd 0x48 = event 0x3002. Three blockers were found and fixed on the way:
  - **Backlog.** The writer (`XavcsMovieWriter::FillStreamBuffer`) takes one frame per pass and
    copies every pending entry in each pass. With a 25 fps producer it consumed 5 entries in the
    first second, then one per 1, 2, 4, 6 s (s5/s6, `ltrace` with host `t=` ms). Fix: at most
    `MCSIM_AHEAD` = 4 entries ahead of libmpr's read index. The emulated writer then manages about
    4-5 frames per host second (s13: 78 frames in about 19 s; p1 92, p2 109, p3 138 frames in 20 s),
    so a clip is recorded slower than real time. (The s5..s11 run folders were not kept; the
    numbers quoted from them below are from the run log only.)
  - **64 MiB write unit (corrected: the filler is not needed).** libmpr writes to the card only when `[writer+0x90c]` = 0x4000000 bytes of
    stream are buffered (`11f20c x1=<accumulated> x2=4000000`, check at .so 0x11f210); the gray
    IDR + P-skip stream is far too small. Fix: `@200000` adds a filler NAL (type 12) of that many
    bytes to every frame. s8 then created `CLIP/C0001.RSV`; s9 wrote it (`Fsys_PGStartWriteThru`,
    `Fsys_Write(0x61, .., 0x4000000)`), then `C0001.BIN` (0x11b8 bytes) and `C0001.MP4` (0x8000) with
    two `Fsys_Combine` calls that both return 0 (s11 `1194d8 x0=0`, `119a18 x0=0`). The card still
    showed only a 64 MiB RSV, because libInfraFsys (PrFILE2, user space) keeps the directory changes
    in its own cache until the clip is finalised. Correction (runs p1/p2, same plugin, with and
    without `@200000`): without the filler the clip is finalised all the same (p2: `C0001.MP4`
    67,146,558 bytes, 109 frames). The stop path flushes a partial unit; the MP4 size is the
    64 MiB `C0001.RSV` preallocation (0x4000000) plus the moov/stream tail, not 64 MiB of stream.
    The `@<n>` value is decimal (`@200000` = 200,000 bytes per frame).
  - **Thumbnail.** `RecvWriterEvtStopCmp` (0xdbc4c, event 0x40000001) skips
    `ProcessWriterEvtStopCmp` while the ThnmbnailControl has +0x140 set and +0x15c clear (0xdbe00);
    `RecvCodecEvtDotThmEncCmp` (0xdc108, event 0x3002 = `ConvertAvconEvent(0x4e0, 0x48)`, .so 0x27d7fc)
    runs it later. Nothing sent 0x3002 (s12). With the notice (s13): `dc45c x0=3002` -> `dc108` ->
    after the writer stop `db338` (ProcessWriterEvtStopCmp) -> `d54d8` (FileQueueStopCmp) -> opens
    `CLIP/C0001M01.XML`, `THMBNL/C0001T01.JPG`, `AVF_INFO/AVIN0001.INP/.BNP/.INT`, then EncClose (cmd 4,
    answered by av-cam via `mccomp` mid 8, `27c300 x0=0`).
  Run s13 (snapshot c1, plugin from `plugins/build.sh`, `W2=20 W3=200 MAX=550`), extra options:
  `,mccomp=92b4086f:9088076b:9092083f:9281074e@0:4:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a@1:3,mcsim=<workdir>/mcsim_es.bin@200000,mcapi=455700000:24400000:47b800000:1200000:4fce28000:4b0:4fcba8000:4b0:4fcc15000:300:4fcc23000:4fcc24000`
  (`mcsim_es.bin` from `tools/mcsim_es.py`; the mcapi words are the `mcsim EncOpen api` line of ms1..ms4).
  Card after REC + 20 s + REC stop (`readcard.sh`): `CLIP/C0001.MP4` 67,146,052 bytes,
  `CLIP/C0001M01.XML` 1,350, `THMBNL/C0001T01.JPG` 2,032,424, `MEDIAPRO.XML` 805 (was 405; it now lists
  `./CLIP/C0001.MP4`, `videoType="AVC140_3840_2160_H422P@L51"`, `audioType="LPCM16"`, `fps="25p"`,
  `dur="78"`, with the M01 XML and the JPG as RelevantInfo), `AVF_INFO/AVIN0001.INP/.BNP/.INT`.
  ffprobe/mediainfo of the MP4: brand `XAVC` (compatible `XAVCmp42iso2`), 3.12 s; video `avc1`
  3840x2160 25 fps, 78 frames; audio `twos` (LPCM 16-bit big-endian) 48 kHz 2 ch; data track `rtmd`
  (Sony real-time metadata) 78 samples; creation time 2026-12-01 10:00 UTC. The screen while recording
  shows red REC, the red frame and `C0001`, no time counter
  (`artifacts/qemu-fx2/screens/fx2-ui-rec-running.png`, s13 step1). Remaining: (a) the video does not
  decode: the avcC has profile 122 (High 4:2:2) level 5.1 and an SPS of length 0 and no PPS, so libmpr
  did not take the parameter sets from the type 4 VideoInfo entries (the stream's SPS is also
  High 4:2:0 8-bit, not 4:2:2 10-bit) [why not traced]; (b) the JPG content is whatever the
  thumbnail buffer held [not checked]; (c) the clip runs at about 9 frames per host second, and it
  needs at least one full 64 MiB write unit before the first card write [corrected below: it does
  not]; (d) the thumbnail notice and its source queue are assumptions, see the code comments.
- **The clip decodes: parameter sets fixed (2026-12-01, runs p1, p2, p3).** Cause of the empty avcC:
  libmpr reads each parameter set through `XavcsMovieWriter::DataCopy` (.so 0x118344), a DMA
  (`DmacLib` vtable +0x10/+0x20) from the ES ring to a bounce buffer, then a memcpy. The loop at
  .so 0x11beb8 found the type 4 VideoInfo entry with the right fields (p1, `ltrace` at 0x11bf28:
  type 4, flags 6, PA 0x455700100, size 0x17, group B 0xf bytes/1 set, group C 8 bytes/1 set), but
  `GetParameterSetPerInfo` read the 4-byte length as 0 (0x11bcf8 `x19=0`) and registered an SPS of
  0 bytes (0x11be7c) [which DMAC `DmacLib` drives, and why nothing arrives, not traced]. VideoInfo
  type 4 layout read by 0x11beb8: data at +8; group g is used when bit g of +1 is set and its u8
  count is not 0; A (ParameterSetType 2) bytes +0x28 / count +0x2a / id +0x2b, B (type 0 = SPS)
  +0x2c/+0x2e/+0x2f, C (type 1 = PPS) +0x30/+0x32/+0x33; B starts after A's bytes, C after B's;
  +0x30 is never read; each set is a 4-byte big-endian length + NAL; an id already seen is skipped
  (0x1176a8). So the review's "+0x30 unwritten" was not the cause (it is now written anyway).
  Fix (plugin, active with `mcsim=`): at DataCopy's memcpy (0x118410, `ldr x1, [x23]`) the plugin
  copies each area (x25 vector, 0x18-byte entries: source PA = +0 - +0x10, size +8) into the bounce
  buffer (x23 +0 = user VA). p3 log: `mcsim datacopy 455700100 -> va 7f3703e000, 4 bytes, first word
  0000000b`, then the 11-byte SPS `67640033..`, the PPS length 4 and `68ce3c80`; 0x11bcf8 `x19=b000000`.
  Run p3 (snapshot c1, `W2=20 W3=200 MAX=550`, no filler):
  `,mccomp=92b4086f:9088076b:9092083f:9281074e@0:4:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a@1:3,mcapi=455700000:24400000:47b800000:1200000:4fce28000:4b0:4fcba8000:4b0:4fcc15000:300:4fcc23000:4fcc24000,mcsim=<workdir>/mcsim_es.bin`
  Card: `CLIP/C0001.MP4` 67,147,047 bytes, `C0001M01.XML` 1,352, `THMBNL/C0001T01.JPG` 2,032,424,
  `MEDIAPRO.XML` 806 (`dur="138"`), `AVF_INFO/AVIN0001.*`. avcC now `01 7a 00 33 ff e1 000b
  67640033acb401e0021f20 01 0004 68ce3c80 fe fa fa 00`; ffprobe: h264 High 3840x2160 yuv420p 25 fps,
  138 frames, 5.52 s, pcm_s16be, rtmd; `ffmpeg -i C0001.MP4 -map 0:v -f null -` decodes every frame
  with no error (a flat gray picture). Remaining: (a) the avcC header says profile 122 / 4:2:2 /
  10-bit (from the camera mode) while the SPS is High 4:2:0 8-bit (`tools/mcsim_es.py`); ffmpeg goes
  by the SPS; a 4:2:2 10-bit stream would match the mode; (b) `C0001T01.JPG` has a valid SONY
  ILME-FX2 Exif header but its image data does not decode (ffmpeg: invalid data): nothing produces
  a real thumbnail; (c) about 5-7 frames per host second; (d) no time counter on screen; (e) not
  re-tested on the full-boot path (`rtcrun_ev.sh`).
  **Correction (Milestone 14b):** "closed, re-checked in Milestone 14" overclaimed. (b) is closed only by the plugin's
  injected stand-in JPEG (`mcthm=`), (c) only in the opt-in multi-threaded speed mode on snapshot loads, and (e) was
  not re-run in Milestone 14; it was re-run in Milestone 14b (runs r2_fb_cfx_t3, r2_fb_sd), which needed three
  changes to the fb1 recipe below. See Milestone 14b.
  **Where each item was addressed (2026-12-02):** (a) bullet "avcC
  header and stream SPS now match" (ES `mcsim_es.py --422 --level n`, `harness/avcc_check.py`); HS: `hvcc_check.py`
  in the HS bullet; (b) "Thumbnail `THMBNL/C0001T01.JPG`" in the frame-rate bullet (plugin `mcthm=`); (c) section
  "Speed: REC now runs at real time" (multi-threaded TCG, opt-in; the PL330 patch is in both trees since Milestone
  14; behaviour-neutral is an [assumption], see Milestone 14b); (d) section "The REC time code display is a companion widget" (plugin `cpwidget=`, an emulator overlay, not
  the camera's rendering); (e) the next bullet (run fb1).
- **Main QEMU tree brought up to date; full-boot REC writes a clip (2026-12-01, run fb1).**
  `~/sony-fx2-qemu-11.1.3` got `patches/qemu-v11.1.3-nvme-msi.patch` and
  `qemu-v11.1.3-sdhci-vmstate.patch` (`git apply`; the resulting sdhci.c, nvme ctrl.c/nvme.h are
  byte-identical to the `~/sony-fx2-qemu-cfx` clone; the other patched files already matched) plus
  the current overlay `sony_fx2.c`, rebuilt. Full boot, no snapshot (`rtcrun_ev.sh fb1`, `W1=20 W2=20
  W3=200 MAX=900`, args_pcidone.txt, `BACKUP_XAVCS_NAMING=standard`, extra
  `,lpatch=38c7c68/f94002a0/x21+8/2=2040/<msg_2040.bin>,mccomp=92b4086f:9088076b:9092083f:9281074e@0:4:8:c:e:12:14:16:18:1e:20:22:24:2a:2c:80:82:84:86:88:8a@1:3,mcsim=<mcsim_es.bin>`;
  no `mcapi=`: a full boot learns the rings from `AvbbcApi_EncOpen`): card `CLIP/C0001.MP4`
  67,147,307 bytes, `C0001M01.XML`, `THMBNL/C0001T01.JPG`, `MEDIAPRO.XML` 806, `AVF_INFO/*`;
  ffprobe h264 High 3840x2160 25 fps, 154 frames, 6.16 s, pcm_s16be, rtmd; ffmpeg decodes every
  frame. So (e) above is done. `scr0039_shutdown` opened ~200 s after the stop press, as before.
  [Milestone 14b: this recipe as written no longer gives a clip with the current harness and plugin; it needs the
  INJ2 inject rules, mccomp `@0:1:3:4` with W3=200, and no `sinkpass=` from power-on. Exact passing commands in
  Milestone 14b, "Full boots".]
- **`scr0039_shutdown` is NOT the harness kill** (corrects the note above): in
  run m2 it opens ~90 s after REC with no kill pending. In all runs it comes at ~170-200 s of
  uptime, with or without REC [cause not traced: an auto power-off / power or companion event
  timer is the guess].
- Also seen at C1 (movie mode): dialog `dlg_rec_249_slot1` once [meaning not traced].

### Real eMMC partitions from the camera (2026-11-30, late)
The kit's read-only dump (user's FX2 1.01, `/dev/cnflashaN` = the decrypted view the camera
mounts; private, git-ignored: `kit/windows/camera_private/nflash_dump_20261130T192351Z/`) has
nflasha1, 2, 6, 10, 13, 17, 18, 22, 30 (each exactly its partinf size; SHA-256 checked against
its manifest) and nflasha16 (high entropy, no filesystem: not used). Written over a copy of
the fixture at the partinf offsets (a local helper `overlay_dump.py`, not in the repo; the fixture builder is
unchanged). The real `/setting` has files the fixture lacked: `defdet.bin` (5 MiB), `psd.bin`,
`bt_conf.cnf`, `Backup.bak`, `.hasp`, `mode/`, `gps/`; its `Backup.bin` is 2,509,712 bytes and
differs from `firmware/Backup.bin` (2 MiB, what run.sh loads into RAM) from byte 33 on [open:
which one the bootloader really leaves in RAM].
Measured (boots in pairs, so equal host load):
- All real partitions: 7 of 7 boots fail, 6 with "System Error" on a **new path**
  `scr0132_0001 -> scr0039_0002` (from the shooting screen; the fixture's random error is
  `scr0087_0005 -> scr0039_0002`), 1 with an im.elf SEGV (`PC 0x7f7fbfd3f4` in ld-2.25.so,
  address `0x20400000008`). Same-load fixture boots: 1 of 2 clean.
- Only the real `/setting` (nflasha2): 3 of 3 the old `scr0087_0005` error. All real except
  `/setting`: 1 of 3 clean, 2 the old error. Neither subset shows the new path, so it needs
  `/setting` together with another real partition.
- **The random "System Error" depends on host load**: 4 boots at once (fixture subsets) gave
  4 of 4 errors, 2 at once gives ~50%. A guest-side timeout that slow emulation misses is the
  likely cause [inference]. The real partitions do not remove it.
- **Full Backup in RAM** (the kit run compared the two files: same BK4 record and header,
  firmware string 45002_02.20251010101, 1577 bytes of this camera's settings differ in the
  first 2 MiB; `firmware/Backup.bin` is the same record cut at 0x200000, the real file is
  2,509,712 bytes). `BACKUP=<real /setting/Backup.bin>` with all real partitions: 2 of 2 still
  the new `scr0132_0001 -> scr0039_0002` error, so the truncated record is not what causes it.
  (A first batch with the fixture plus the full Backup stopped at ~11 s in 4 of 4 boots; a
  re-run later, with fewer boots at once, reached the UI normally, so that stop was a host
  problem, not a Backup mismatch.)
- Next: bisect the new path (real `/setting` + one other partition at a time), and find the
  timeout behind the random error (it decides every run's reliability).

### The random "System Error": what decides it (2026-11-30, late; open)
- **Not an appFw assert**: `lib::assert::notify_model_system_error` (appFw `0x3a496fc`,
  Ghidra address) ends in `__assert_fail` (a crash), while the "System Error" screen is a
  normal UI state (`scr0039_0002`). No "assert at" line is printed before it.
- **It is decided in the first seconds of the companion traffic.** cp_responder logs (same
  load, 2 boots at a time): every clean boot sends command 4 to companion queue `0x912503d0`
  5 times; every "System Error" boot sends it 6–7 times (all real eMMC partitions: 9). The
  difference is a **third early request** (answer #5, right after #3 and #4), long before the
  error screen at ~100–125 s. Request: `{4, w1, 0x77777777, w3}` with w1 = `0xffffff80` or
  `0x7f` and w3 = 0 or `0x7f` (0x77777777 is an unset word). Zeroing reply word 3 for this
  queue (`set=912503d0@3@0`) changed nothing (2 of 3 errors, control 2 of 3). The sender is
  not found: `0x912503d0` is built in code only in libupdaterufp, libInfraGetVersion and
  libInfraLensCommunicator, none with an obvious command 4; the reply queues (`0x811d61xx`)
  are dynamic ids, reused (at probe time `61D6` belonged to utimer.ko), so
  `/proc/osal/uipc` does not name the sender after the fact.
- **Deterministic time (`-icount shift=N,sleep=off`)**: 4 of 4 boots (shift 2, 3, 4; 2 at a
  time) reach the shooting screen and then go `scr0132_0001 -> scr0039_shutdown`, at any
  shift, so it is not a timeout in guest time but an ordering/event dependency. (The one
  unexplained `scr0039_shutdown` seen earlier in Milestone 10 is probably the same.)
  Without icount the outcome stays ~50% clean at 2 boots at a time, 4/4 errors at 4.
- Candidate (not checked): power/battery state, which on this body may also come from the
  Front micro that reports media state (Milestone 12); with nothing reporting it, the
  power manager may shut down or flag an error depending on which check runs first.
- Host note: the Mac's disk had 10 GB free; 4-boot batches that stalled at ~11 s guest time
  (fixture + full Backup in RAM; the `set=912503d0@3@0` first batch) were host trouble: the
  re-run of fixture + full Backup reached the UI. Free disk space before long batches.
  (Later: the 11 s stall could not be reproduced in 38 boots; see the next section.)

### Who sends the extra early request (2026-11-30, night; open)
New diagnostics in `plugins/cp_responder.c` (opt-in): `who=<qid>` logs, for each answered
message to that queue, the kernel return addresses (x29 chain) and the user-space PC/LR/SP plus
user frame chain of the sender (pt_regs at the top of the 16 KiB kernel stack);
`uhook=<va>` logs x0..x2 and the text at x1 when user code at a fixed address below 4 GiB runs
(im.elf is not PIE: 0x400000; busybox maps the same addresses, so filter its hits). Work-folder
`maps.sh` + `resolve.py` map the addresses to libraries from `/proc/*/maps`.
- **Sender of command 4 to `0x912503d0`**: im.elf (pid 516/517) -> libosal_uipc -> libupdaterufp
  `udtr_ufp_exit` (+0x5e84 `bl 0x2300`, return +0x5e88). Command 4 is sent only there (the
  other callers of helper 0x2300 send command 3). The request is 8 bytes: words 2/3 in the log
  are beyond the message (0x77777777 is unset memory), word 1 is not set by udtr_ufp_exit.
- **im.elf is the module manager**: it loads libraries and calls their `.init`/`.exit` symbols
  (dlsym at 0x405644, call at 0x40565c); module load = 0x406374 (x0 = module id, x2 = 0x94),
  unload = 0x4066b0 (`IMDB_find_entry(id)`). In a clean boot the first command 4 (#3) follows
  `unload(0x11d)` -> dlsym("udtr_ufp_exit"); the later ones did not pass through 0x405644.
  So a failing boot has one more early updater-module exit; why is not captured yet: the 6
  boots run with the hooks were all clean or stalled (below).
- **Stalls at ~11 s guest time** (seen in 3 batches of 2-4 boots on 2026-11-30 evening): the
  console stops after kikilog's "Mon Buf Size" line. The last `-d unimp` line was a crypt-emmc
  start write, but QEMU's `-D` log is buffered and lost when the run is killed, so that is
  **not** evidence of a crypt-emmc hang. Not reproduced afterwards: 0 of 38 boots with the
  stall harness (a local helper `stall.py`, not in the repo: stops on 45 s without console output before guest
  40 s and dumps CPU state, SDHCI `0xf10d6000`, crypt-emmc, PL330#1 ch7 and `info irq`
  through QMP), 26 with the plain options and 12 with `who=`/`uhook=` and the GPE dump, up to
  12 boots at once. The cause (host trouble at that time, e.g. the disk at 99%, or a rare
  race) is open; the harness is ready if it comes back.
- Next: catch a failing boot with `who=912503d0,uhook=4066b0:406374:405644` (compare the
  module unload/load sequence around answer #5).

### The random "System Error": cause = Bluetooth on with no controller (2026-12-01)
- **Marker** (78 boots in the logs, no exception): every failing boot has 1 failed sync send
  to appFw's local queue `0x81a00581` and 0 to `0x819e0580`; every clean boot has 30-38 and 5.
  (`who=` now also logs the sender of a failed sync send.) In a failing boot the single
  request comes from a libObj thread in the GPS/power-state code handling a Bluetooth state
  change (`PsmGpsMainEvtBluetoothChgState` / `PsmGpsMainBluetoothProcess`, libObj `+0x19cf40`,
  `+0x19d084`); in a clean boot the ~36 requests come from appFw (`0x3891908`, 0x7a8-byte
  message, on the UI thread) and 5 from the Bluetooth libraries. The extra early
  `udtr_ufp_exit` (previous section) is a consequence of the same early divergence.
- Answering the queue (`syncok=4b024e:81a00581`) does not help: 3 of 8 errors vs 4 of 8.
- **Fix by policy** (opt-in `BACKUP_BT=off` in `run.sh`): Backup id `0x019e0012` (Bluetooth) = 0.
  The byte is at file/RAM offset `0x7c703` of this BK4 record (found by saving guest RAM at
  PA `0x404000000` before and after `bk.elf w 0x019e0012 0x00`, then confirmed: with only that
  byte changed `bk.elf r` returns 00). Measured in mixed batches, 8 boots at a time:
  **Bluetooth off: 16 of 16 clean; unchanged: 10 of 16 clean, 6 "System Error"**.
  The real camera has its controller; the emulator has none (no ttyAMA3 HCI model), and
  `--no-bluetooth` in the fixture only makes the logger NULL-safe.
- Not checked: `-icount` runs with Bluetooth off (they ended in `scr0039_shutdown`), and the
  real-eMMC image (its new error path) with a Bluetooth-off copy of its own larger Backup.

### UI main thread reaches its first draw call (2026-11-30, late night)
Run line (supersedes the ones above; 3/3 boots identical: 103 answers, 29 LDEC jobs, 0 `A=-1`, no crash):
```
P=plugins/build/libcp_responder.dylib
A="user=on,status=1:2,sink=92b4086f,syncok=4b024e,cp=909c015b@2@3"
A="$A,also=90040193:90030001:92850750,raw=9004015e"
A="$A,noreply=92840747:116:11b:145:150:154:155:159:42a:42c"
A="$A,or=9061003c@0@80000000+9281074e@0@80000000"
A="$A,set=9004015e@0@1+9004015e@2@fe600000+9004015e@3@0"
QEMU_EXTRA="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on -accel tcg,thread=single -plugin $P,log=cp.log,$A" ./run.sh
```
- **libmpr cap-id table** (`mpr::capidtbl::Init` -> `SendCapIdTblCommand`, queue `0x9004015e`,
  24 bytes): reply needs word 0 = 1, word 1 = the command unchanged, and for command 0x1000
  a non-zero u64 table address at byte 8. `raw=` + `set=` build it. The address
  `0xfe600000` is an assumption (inside the esram window av-cam lists, 0xfe000000 +
  0x6c0000); the companion's real address is unknown. The table sync (queue `0x92850750`,
  reply to static `0x8285074f`) is answered through `also=`. This removed the
  `RemakeCapIdTbl` SEGV.
- **cp_responder accounting bug**: the echo's reply queue was matched by callback vcpu index,
  which differs between the two hooks in some boots (armed on 0, delivered on 2). That made
  the first ~16 answers miss the count fix in about half the boots and gave two different
  stops. Now matched by queue id.
- **Stop now (3/3)**: no crash. The main thread `AppFw` is in
  `ux::core::GraphicsImage::clear` -> `GRM_gpermRectblit` (libObj) and waits for the result;
  `grm_gpe` and `MPGRM_GPE0` (libgpe) wait in `osal_rcv_msg_tmo`. Unread UI events pile up
  on appFw queue `0x005503e0` until osal reports oom at ~225 s.
  Measured: the GPE interrupt INTID 54 is registered as `liro-54` (edge) and counted once
  (the PE-unit sync). The model then raised the line again for the SP-sync
  (status `0x10000000`) and nothing read the status afterwards. So the completion that
  libgpe waits for is the SP-sync, handled on the av-cam (LIRO) side. Why the second edge is
  not taken is open (line masked by LIRO, or wrong status bit / line for SP-sync).
- No CMF doorbell yet, so nothing is drawn.
- **Snapshots for fast REC tests (2026-12-01).** A `savevm` taken in movie mode just before
  REC now resumes with `-loadvm` into a guest that behaves like the full boot. The first try
  (binary without the changes below) died right after loading: eMMC `irq_handler didn't work`,
  -110 timeouts, `ALFReD dump`, kernel exception. Cause: `load_snapshot()` resets the machine
  before it loads state, and some state was in no VMState section. The worst case was the eMMC
  handover timer. The reset armed it, and it fired just after resume: it routed every GIC SPI
  back to CPU0 (undoing Linux's per-CPU hwtimer targets 232-235) and replayed CMD0..CMD7 on the
  eMMC under the running driver [inference from the code; the GIC targets were not read back].
  Changes:
  - `sony_fx2.c`: the loose statics (crypt-emmc registers, SCU registers, deferred
    encrypted-write state, handover timer) are gathered into `fx2m` and saved as the
    `fx2-machine` section. New `fx2-adc` (registers, results, busy/done, completion timer) and
    `fx2-ldec` (registers, status, progress, pending input bytes) sections.
  - `patches/qemu-v11.1.3-sdhci-vmstate.patch`: subsection `sdhci/hostctl2`, which upstream does
    not migrate (VERSION4, 1.8 V and the UHS mode would read 0 after a load).
  - Not saved yet: FX2PcieState (pcie-n/m0 are off in this test), the `dat_lines`/`cmd_line`
    of sd.c (only matter mid-CMD11), and the cp_responder plugin state (the harness re-seeds
    the cpdmm count).
  Commands (work-folder harness, clone `~/sony-fx2-qemu-cfx` with all patches):
  `FX2_QEMU_DIR=~/sony-fx2-qemu-cfx snap.sh save c1` (boot, C1 movie mode, `savevm prerec`)
  and `snap.sh load c1 <tag>` (copy the qcow2 overlays, `-loadvm prerec`, REC, wait 30 s,
  stop). A snapshot only loads in the same binary with the same `-machine` flags.
  Measured: save 210 s wall (boot 94 s, movie ready 94 s later; 312 MiB vmstate); load 58.5 s
  and 64.7 s wall, two loads run in parallel. Both loads: no eMMC/SDHCI message in the console
  or the debug log, no kernel exception, the UI kept running (console to 263 s guest time,
  `rep_shooting` <-> `scr0132_0001` on each REC press). The REC probes match the full boot
  (av16) in order: `+2a29a58`, `+2b0faa8 x0=1`, START 0x41 (`+35bcca8`/`+35a4084 x0=41`),
  `+381ce68`, `+3918304`, then `+2b0faa8 x0=0` on stop. No clip file appears on the card
  (`M4ROOT/CLIP` empty; whether av16 wrote one was not checked). Note: HMP `xp` on the GIC distributor (0xf13a1000) segfaults QEMU (no
  current CPU in `gic_get_current_cpu`), so do not read GIC registers from the monitor.

## Inputs (all already on disk, never modified)
- Kernel: `firmware/.../0700_part_image/dev/nflasha3_unpacked/vmlinux.bin`
  (raw ARM64 `Image`, `ARMd` @0x38, text_offset 0x80000, image_size 0x6af000).
- initrd: `firmware/.../0700_part_image/dev/nflasha3_unpacked/initrd.img` (ext2 BusyBox).
- DTB: `firmware/.../0800_appli/setting/cxd90057.dtb` (model CXD90057) — see `DTB_DECODE.md`.

## QEMU
- Mainline QEMU **11.1.3** (the version `tools/toolchain.json` already pins),
  built from source with the `sony-fx2` machine overlay.
- Build: `./setup-qemu.sh` (clones to `$HOME/sony-fx2-qemu-11.1.3`, applies the
  overlay, configures `--target-list=aarch64-softmmu`, `ninja`). Deps:
  `brew install qemu ninja pkgconf` (qemu brings glib+pixman).
- Machine model: `qemu-overlay/hw/arm/sony_fx2.c` (~195 lines). Minimum the
  kernel needs to reach a console, every address taken from the dtb:
  4× Cortex-A35 (EL2 on, EL3 off), GIC-400 (GICv2) at the dtb GICD/GICC,
  PL011 @0xf1000000 wired to SPI 218, arch-timer PPIs, RAM at **0x4_0000_0000**,
  `iomem`/`esram` windows stubbed as unimplemented-devices.

## Run
```
FX2_SHELL=1 TIMEOUT=0 ./run.sh    # boot to the interactive BusyBox shell (stdio)
TIMEOUT=0 ./run.sh                # real Sony /sbin/init (stops at dma330 driver)
DEBUG=int,guest_errors ./run.sh   # qemu exception trace -> qemu-dbg.log
```
Boot takes ~30 s of emulated time to reach the prompt (TCG, single CPU).
Quit QEMU with `Ctrl-A` then `X`.

## Smoke test on generic `-M virt` (before the custom machine)
Booting the stock kernel on QEMU `-M virt` (cortex-a53, generated DTB) produces
**no console output at all**, even with `earlycon=pl011,0x09000000`. A CPU-level
trace (`-d int`) shows an early **Data Abort on CPU 0**, immediately followed by
an endless loop of Undefined-Instruction exceptions at `PC 0x200` (the EL1 sync
vector) — i.e. the kernel faults before it installs its own exception vectors,
so earlycon never runs. The stock kernel cannot boot on `virt`: it needs its
real memory map (RAM at PA 0x4_0000_0000) and CXD90057 peripherals. This is why
the custom `sony-fx2` machine exists.

## Boot result on sony-fx2 (2026-11-29)

The real kernel now **executes** far past where `-M virt` died. Observed with
`DEBUG=int,cpu,in_asm ./run.sh` (QEMU 11.1.3, -smp 1, 512M):

1. QEMU boot stub enters the kernel at **PA 0x400080000** (RAM base 0x4_0000_0000
   + text_offset 0x80000), with **x0 = 0x408600000** = the DTB physical address.
2. The Sony SMP code writes the secondary mailbox at **esram 0xfe005010..1f**
   (same scheme as the a6400's `0xFE005010`).
3. The kernel performs the **EL2 -> EL1 drop** (`Exception return ... to EL1
   PC 0x40063000c`), enables the **MMU**, and runs ~2500 translation blocks of
   early C at kernel VA `0xffffff8008080000+`.
4. It then parks forever in a `yield; b .` loop at VA **0xffffff8008633738**
   (reached by an *unconditional* branch, no fault, no polled MMIO).

### First unmet dependency (exact)
The CPU register dump at the hang holds the printk text being copied into the
(not-yet-flushed) log buffer:

> "... [m]isaligned and must n[ot] ... 2 MB in size\n\nPlease check your bootlo[ader]."

This is arm64 `setup_machine_fdt()` in `arch/arm64/kernel/setup.c`, whose
failure path is `pr_crit("... The dtb must be 8-byte aligned and must not
exceed 2 MB in size ... Please check your bootloader.")` followed by
`while (true) cpu_relax();`. Because this runs **before `parse_early_param()`**,
earlycon is not yet active, so the panic is invisible on the UART — hence the
silent hang.

**It is not an obvious DTB defect.** Verified from guest RAM (QMP `pmemsave`):
the DTB that QEMU hands the kernel is well-formed — magic `d00dfeed` at the
8-byte- (indeed 2 MB-) aligned address `0x408600000`, totalsize `0xd1b2`
(~52 KB << 2 MB), structurally valid to `FDT_END`, with `/memory` rewritten to
base `0x400000000` size `0x20000000` and correct `/chosen` bootargs + initrd
range. So `setup_machine_fdt()` is taking its failure branch for a subtler
reason — most likely `fixmap_remap_fdt()` returning NULL for this vendor 4.9
build (candidate causes, in order: a physical-address-width / PHYS_OFFSET
assumption that mishandles the DTB pointer living above 4 GB at 0x4_08600000;
or an `early_init_dt_scan()` check specific to this build).

### Concrete next steps
1. **Symbolize** `vmlinux.bin` at VA base `0xffffff8008080000` (load the raw
   Image into Ghidra/REA as AArch64, base = that VA). Decompile around
   `0xffffff8008633738` and its caller to confirm whether the NULL came from
   `fixmap_remap_fdt` or from `early_init_dt_scan`, and read the exact predicate.
2. If it is the >4 GB DTB-pointer path: place the DTB (and initrd) in a lower
   sub-window, or add a low RAM alias, so `x0` is a < 4 GB physical address, and
   retest. (`arm_load_kernel` currently puts the DTB high, after the initrd.)
3. Once past `setup_machine_fdt`, `parse_early_param()` should bring up
   earlycon=pl011 and real UART output begins; from there model the next polled
   peripheral the kernel waits on (per step 3 of the task: the CXD90057
   `clock-controller` ready bit is the prime suspect, cf. the a6400's
   `CRCDC 0xF2A31000 +0x30 bit0`).

### Notes / not done
- SMP left at 1 CPU (the dtb's spin-table secondaries with `cpu-release-addr 0x0`
  would only matter after the console is up).
- No camera RAM dump is needed for this milestone; av-cam bring-up (which will
  need `av-cam.bin` / ORIL RAM) is a later stage.
- All work is under `emulators/qemu-fx2/`.

## Milestone 13: CFexpress Type A

Date: 2026-12-01. Plan: `notes/cfexpress-plan.md`. Nothing committed.

**Result (runs e3 and e4, measured):** with an emulated NVMe card on PCIe controller pcie_m0, the
camera enumerates it, Linux creates `/dev/nvme0n1` (+ `p1`), user space mounts it, and the camera
writes `PRIVATE/DATABASE/DATABASE.BIN` (9,670,656 bytes) and `M4ROOT/` (`MEDIAPRO.XML`, `CLIP`,
`GENERAL/LUT`, `SUB`, `TAKE`, `THMBNL`) to the card. The shooting screen shows the slot 1 icon
with 1055 RAW shots left. Screenshots (git-ignored): `artifacts/qemu-fx2/screens/
fx2-ui-cfexpress-slot1.png` (RGBA) and `fx2-ui-cfexpress-slot1-over-grey.png`.

### Model changes
- `sony_fx2.c`: `FX2PcieState` is per instance (`FX2PcieParams`: name, bus, root bus path, DBI,
  config window, PHY link word, SPI, MSI). New machine option **`pcie-m0=on`**: DBI
  `0xf6800000`/`0x380000`, config `0xc8010000`/`0x20000`, PHY link word `0xf11601b8` reads 0x2,
  SPI 0xa8, bus `pcie-m0`, root bus path `0001:00` (all from the dtb). pcie_n keeps its values
  (type renamed `fx2-pcie-n` -> `fx2-pcie`; region names unchanged).
- DesignWare MSI controller (pcie_m0 only): DBI 0x820/0x824 = target address, 0x828 enable,
  0x82c mask, 0x830 status. A 4-byte trap region at priority 10 over RAM sits at the target
  address while the address is non-zero **and** 0x828 != 0; an endpoint write there sets
  `status |= BIT(data) & enable` and raises SPI 0xa8 while `status & ~mask`; data >= 32
  (vectors of DesignWare controllers 1..7, not modelled) is logged as a guest error and dropped.
  0x830 is write-1-to-clear (as on DesignWare); a read only returns it. `msi_nonbroken = true`
  when pcie_m0 exists.
- New QEMU patch `patches/qemu-v11.1.3-nvme-msi.patch`: nvme property **`x-msi-only`** (no MSI-X,
  BAR0 = registers only, one 64-bit MSI vector without masking, `msi_notify` on completion).
  Deviation (commented in the patch): INTMS/INTMC are ignored while MSI is on; the spec applies
  them to plain MSI too, Linux does not use them.
- Two fixes found on the way (both in `fx2_create_pcie`, so pcie_n gets them too):
  - The host bridge was realized before its PCI bus was created, so the bus was never realized,
    `pcibus_machine_done` never ran and the endpoint's bus-master address space stayed empty:
    every endpoint DMA failed (measured: `pci_nvme_err_addr_read addr 0x40eeac000`, controller
    fatal status, Linux "I/O ... QID 0 timeout", "Identify Controller failed (-4)", with BME set
    in the command register). Now realized after `pci_root_bus_new`.
  - First MSI trap version was mapped whenever the address was non-zero. Sony's msi_init writes
    the address with enable 0 on every probe and the page is freed after `dw_plat_pcie_remove`,
    so the trap ate CPU writes to reused RAM (measured in the RC-only run: trap writes with
    data 0x10496df, 0x4000000, ... and enable 0). Now gated on 0x828 != 0.
- Doc fixes: the pcie_n comment in `sony_fx2.c` (pcie_n is not the CFexpress slot; inbound iATU
  remark) and the pcie_n guess in Milestone 12 above.

### Build (clone, so the main QEMU tree stays untouched)
```
cp -c -R ~/sony-fx2-qemu-11.1.3 ~/sony-fx2-qemu-cfx
cd ~/sony-fx2-qemu-cfx && git apply <repo>/emulators/qemu-fx2/patches/qemu-v11.1.3-nvme-msi.patch
cp <repo>/emulators/qemu-fx2/qemu-overlay/hw/arm/sony_fx2.c hw/arm/
cd build && ninja qemu-system-aarch64
```
Caveat: the copied `build/build.ninja` still has `-iquote ~/sony-fx2-qemu-11.1.3/include` (and
the original tree's pyvenv), so `include/` headers come from the original tree. None of the
changes here touch `include/`, and quoted includes next to the source (`hw/nvme/nvme.h`) come
from the clone. A fresh `setup-qemu.sh` tree has no such issue.

### Run line (run e3)
```
BACKUP_BT=off FX2_QEMU_DIR=~/sony-fx2-qemu-cfx FX2_GPE_DUMP=surf.raw EMMC=<clone of
  artifacts/qemu-fx2/emmc-fixture.img> TIMEOUT=600 QEMU_EXTRA="-machine gpe-execute=on,
  sfifo-complete=on,gpe-draw=on,hwtimer-irq=on,gpe-sprite=on,adc-model=on,gpio17-model=on,
  sd-slot=on,pcie-m0=on -accel tcg,thread=single -qmp unix:qmp.sock,server,nowait
  -d unimp,guest_errors -drive if=none,id=cfa,format=raw,file=cfa.img
  -device nvme,bus=pcie-m0,addr=0,serial=FX2CFA0001,drive=cfa,x-msi-only=on
  -trace pci_nvme_irq* -trace pci_nvme_admin* -trace pci_nvme_err* -D dbg.log
  -plugin libcp_responder.dylib,log=cp.log,user=on,status=1:2,sink=92b4086f:9088076b:9281074e:9092083f,
  syncok=4b024e,noreply=92840747:116:11b:145:150:154:155:159:42a:42c,cp=909c015b@2@3,
  or=9061003c@0@80000000+9281074e@0@80000000,set=9004015e@0@1+9004015e@2@fe600000+9004015e@3@0+91670464@9@0,
  also=90040193:90030001:92850750:91670464,raw=9004015e,
  inject=902808ad:90280964>8028017c@02000004000002+91170319>80020002/90bf0274@0600a3200000000000000000,
  noreplyw=9004015e@1@1003:1005,rtc=20261201120000" emulators/qemu-fx2/run.sh < con.fifo
# within the first seconds (before the Front message at ~21-30 s), card present, no hold time:
tools/fx2_key.py qmp.sock gpio17-in 0x244000
```
(The `QEMU_EXTRA` value is one line; it is wrapped here.) `cfa.img` = `cp -c` of a 32 GiB
sparse MBR + exFAT image made on the Mac (empty). No SD card (`sd-slot=on` with no
`-drive if=sd,index=1`). The console's stdin was a fifo, so shell commands could be sent
(`echo '<cmd>' > con.fifo`; the console has a BusyBox prompt).
The plugin was a snapshot copy of the dylib in use (the shared file was rebuilt in place during
the run series, and macOS then kills QEMU with "Code Signature Invalid" when it maps it).

### Test sequence (notes/cfexpress-plan.md section 4)
1. **Build**: done. `info mtree` (paused at start, `pcie-n=on,pcie-m0=on`): `fx2-pcie-m0-dbi`
   `0xf6800000-0xf6b7ffff`, `fx2-pcie-m0-cfg` `0xc8010000-0xc802ffff`, `fx2-pcie-m0-phy-link`
   `0xf11601b8`; pcie-n regions at their old addresses. The disabled `msi-trap` region is not
   listed by `info mtree` while disabled. `info qtree`: nvme on `bus: pcie-m0`. The MSI
   capability was seen by the guest (step 4: config writes to 0x42/0x44/0x48 =
   control/address lo/hi; `/proc/interrupts` `PCI-MSI 0 Edge nvme0q0, nvme0q1`), no MSI-X.
2. **pcie-n regression**: enumeration unchanged, the nvme probe on pcie_n hangs.
   - Run pn (after both fixes) was `-machine ...,pcie-m0=on,pcie-n=on` with
     `-device nvme,bus=pcie-n,addr=0` (nvme defaults, so MSI-X/MSI were offered because
     `msi_nonbroken` was true). Run pn2 (after the review fixes) is the clean case:
     `-machine ...,sd-slot=on,pcie-n=on` (pcie-m0 off) with the same nvme endpoint.
   - Both: `PCI host bridge to bus 0004:00`, `0004:01:00.0 BAR 0: assigned [mem
     0xc2000000-0xc2003fff 64bit]`, `nvme nvme0: pci function 0004:01:00.0` (pn2 at 102.4 s):
     the same enumeration as with the sdhci-pci test endpoint in Milestone 12.
   - Both: the nvme probe then hangs. pn2: `[107.38] irq 206: nobody cared` ... `Disabling IRQ
     #206`; pn also logged `PCIe:STALL:dw_pcie_read:12326` at 91.26 s (pn2: no STALL). dbg.log
     of pn has one `pci_nvme_irq_pin` and no admin completion. Cause: nvme raises INTx on SPI
     0xae, which Sony's pcie_n driver only handles as its MSI/DMA interrupt (`pcidma_intr`,
     `dw_plat_pcie_msi_irq_handler`); with no MSI controller on pcie_n, 0x830 reads 0, so
     nobody claims it. Milestone 12 did not see this because its sdhci-pci endpoint never raised
     an interrupt. Not fixed: pcie_n has no known endpoint on this camera.
   - pn2 also shows the stock pcie_m0 behaviour with `pcie-m0` off and gpio17 card-present:
     `phy link never came up` x3, then `MOUNT_ERR_EXTMEDIA_SLOT1_FOR_AUTO_TRIGGER`.
   An RC-only pcie-n boot (first build) also gave `PCI host bridge to bus 0004:00` and `PCI
   bridge to [bus 01-ff]`.
   **Default options** (no pcie option), new binary vs `~/sony-fx2-qemu-11.1.3`: paused at start
   (`-S`) with the UI run's `-machine` flags minus pcie, `info qtree` is identical and `info mtree
   -f` has the same lines (only the FlatView order differs). No full default boot was run.
3. **RC only** (`pcie-m0=on`, gpio17-in 0x244000, no endpoint; first build): at ~86 s
   `dw-pcie f6800000.pcie_m0: link up`, `PCI host bridge to bus 0001:00`, root bus resources
   `[mem 0xc8030000-0xcc00ffff]` and `[mem 0xcc010000-0xcffeffff pref]`, `PCI bridge to
   [bus 01-ff]`; no "phy link never came up"; config reads to bus 1 answer "no device"
   (0xffffffff); no "no CFG iATU region". With no endpoint, the camera removes the RC
   (`dw_plat_pcie_remove 697: Remove PCIe RC Complete`), retries, and shows
   `MOUNT_ERR_EXTMEDIA_SLOT1_FOR_AUTO_TRIGGER`. Also `PCI1: PHY SRAM timeout` (harmless, as
   the plan says) and `PCI1: /PRSNT IRQ=108`.
4. **Endpoint** (run e3): `0001:01:00.0 BAR 0: assigned [mem 0xc8100000-0xc8101fff 64bit]`
   (bridge window `0xc8100000-0xc81fffff`), `nvme nvme0: pci function 0001:01:00.0`. MSI:
   0x820/0x824 = `0x0e9e7000`/`0x4` (DRAM, 64-bit), 0x828 = 0x1; per completion one trap write
   (data 0), one 0x830 read (0x1) and **one 0x830 write of 0x1** (so the irq chip ack writes
   0x830: plan unknown 3 answered; e3 ran the first model, where a read also cleared the status). nvme.ko falls back from MSI-X to single MSI on its
   own (plan unknown 5): admin and I/O queue share vector 0. Admin commands: Identify x3,
   Set Features, Create CQ/SQ (qsize 1023), Async Event, Identify ...
   Harmless: `of_irq_parse_pci() failed with rc=-22` (no INTx mapping, as the plan predicted).
5. **Block device**: `nvme0n1: p1` at 85.25 s; `/dev/nvme0`, `/dev/nvme0n1`, `/dev/nvme0n1p1`;
   `/sys/class/nvme/nvme0 -> .../f6800000.pcie_m0/pci0001:00/0001:00:00.0/0001:01:00.0/nvme/nvme0`;
   `dw-plat-pcie-msi` on GIC 200 (= SPI 0xa8) counted 214 by ~140 s.
6. **User-space mount**: `scr0087_0005 -> scr0008_0003 -> rep_shooting` (the same screens as the
   first SD mount), no `MOUNT_ERR`, slot 1 icon with 1055 shots; the card copy (mounted
   read-only on the Mac) holds `PRIVATE/DATABASE/DATABASE.BIN` and `M4ROOT/...` dated
   2026-12-01 12:00 (the `rtc=` time). The mount is in user space: `mount` in the guest lists no
   nvme filesystem. Plan unknowns 1, 2 and 6 (link speed check, ASPM on a root port with no
   PCIe capability, `dsm_seq_req_enabled` sysfs) did not block anything in this boot; no PCIe
   capability was added to the RC and plan B (INTx dtb) was not needed.
7. Both cards (SD + CFexpress): not run.

**Review fixes and re-run e4** (same run line as e3, model with 0x830 write-1-to-clear only
and the data >= 32 check): `nvme nvme0: pci function 0001:01:00.0` at 86.27 s, `nvme0n1: p1` at
88.21 s, screens `scr0087_0005 -> scr0008_0003 -> rep_shooting`, no `MOUNT_ERR`. dbg.log: 0x820 =
`0x0e9d5000`, 0x824 = 0x4, 0x828 = 1, 0, 1; 213 trap writes, 213 non-zero 0x830 reads, 213 0x830
writes, no `pci_nvme_err`, no data >= 32. The card copy holds `PRIVATE/DATABASE/DATABASE.BIN`
(9,670,656 bytes) and `M4ROOT/{CLIP,GENERAL,MEDIAPRO.XML,SUB,TAKE,THMBNL}` dated 12:00. So the
mount is now reproduced in 2 boots (e3, e4).

Not checked: more than 2 boots to the mount, REC to the CFexpress card, `checkinsertedmedia(0x103)` = 7 and the hot-add
command (internal, not logged), the 0x82c mask semantics (the guest never wrote 0x82c; 0x828 was written 0x1, 0x0, 0x1).
- **Snapshots with the CFexpress card; REC writes a decodable clip to CFexpress (2026-12-01, snapshot
  f1, loads fl1 and fl2).** `sony_fx2.c`: `FX2PcieState` has a VMState (`fx2-pcie` v1: DBI/RC
  config bytes `own[0x1000]` incl. the MSI registers 0x820..0x82c, `viewport`, `atu[8][7]`, INTx
  `level[4]`, `msi_status`, `msi_warned`); `post_load` re-maps the MSI trap from 0x820/0x824/0x828.
  Nothing else to save: the PHY link word (always 0x2) and DBI 0x72c are constants, the SPI level
  is restored by the GIC. QEMU's nvme already migrates (`nvme_vmstate`, no blocker for one
  namespace); with `x-msi-only` the MSI state is in PCI config space (`VMSTATE_PCI_DEVICE`), so the
  nvme patch needed no change. Built in `~/sony-fx2-qemu-cfx` only. **gpio17-in is not in any
  VMState** (a static in `fx2_create_gpio17`), so the harness sets it on every run: the load starts
  with `-S -loadvm prerec`, sets gpio17-in 0x244000, then `cont`; key presses clear bit 20 too
  (C1 0x204000, REC 0x044000), because a press with the SD values (0x304000/0x144000) would drop
  card-present for the hold time.
  Harness `<workdir>/snap_cfa.sh` (copy of snap_cfx.sh): `-machine ...,sd-slot=on,pcie-m0=on`,
  no SD drive (empty slot), `-drive if=none,id=cfa,format=qcow2,file=card.qcow2 -device
  nvme,bus=pcie-m0,addr=0,serial=FX2CFA0001,drive=cfa,x-msi-only=on` on a qcow2 overlay of a
  `cp -c` of `card-mbr.img`, args_pcidone.txt + the snap_cfx.sh plugin options.
  - `snap_cfa.sh save f1`: `nvme0n1: p1` at 89.4 s, `scr0008_0003 -> rep_shooting` 102 s after
    start, C1, movie ready 22 s later, savevm at VM clock 2:23.5 (314 MiB VM state); 2:26 wall.
    nvme pre_save: admin SQ/CQ head = tail 0x17/0x16, I/O queue 0xbc/0xbc (idle).
  - Load fl1 (`snap_cfa.sh load f1 fl1`, W2=30 W3=20): post_load restored both queues, no
    `pci_nvme_err*`, no MSI guest errors, 41 MSI trap writes after the load (I/O completes);
    screen while recording: red REC, red frame, `C0001`, slot 1 icon with 27 min. W3=20 is too
    short: the card had no clip yet (remaining-time bars still drawn), as on SD. 58 s wall.
  - Load fl2 (`W2=20 W3=200 MAX=550 snap_cfa.sh load f1 fl2 "<p3 extra: mccomp ...@1:3, mcapi=...,
    mcsim=<workdir>/mcsim_es.bin>"`, the same mcapi words as p3; the plugin started the encoder
    stand-in, `mcsim encoder stop after 208 frames`): CFexpress card holds `M4ROOT/CLIP/C0001.MP4`
    67,148,183 bytes, `C0001M01.XML` 1,352, `THMBNL/C0001T01.JPG`, `MEDIAPRO.XML` 806,
    `AVF_INFO/AVIN0001.*`; ffprobe h264 3840x2160 25 fps 208 frames, 8.32 s, pcm_s16be, rtmd;
    `ffmpeg -map 0:v -f null -` decodes with no error. 336 MSI trap writes, no `pci_nvme_err*`.
    `scr0039_shutdown` at the end as on SD. 3:49 wall.
  Not checked: formats that need CFexpress (RateCheck types 3/4) were not selected yet; the mcapi
  words were taken from the SD runs (they matched in ms1..ms4 and the encoder ran here).
- **CFexpress vs SD at REC: media type 4, same RateCheck path (2026-12-01, run fl3; SD runs sl3/sl4).**
  Plugin: `ltrace=<off>/<op>@<r>` now dumps 40 words (was 16) so one probe at libmpr 0x1057b8
  (`bl` log call, x0 = x29+0x220 = {0x2314, 2, rate, check type, ..., DriveInfo from +0x18})
  reaches DriveInfo+0x68 (the u16 that types 3/4 compare with 4, x29+0x2a0); 0x105854 (second
  log call) gives the result: +8 return value, +0xc flag byte, +0x10 InhBit.
  - fl3 (`snap_cfa.sh load f1 fl3`, same encoder options as fl2 plus these probes): two
    `GetMediaTransferRateInh` calls, ~90 s after REC start (after the stop); rate 0xf0 = 240 Mbps,
    **check type 2** (> 120 Mbps), **media type 4** (CFexpress), result 0, flag 1, InhBit 0. DriveInfo
    also carries the nvme model string `QEMU NVMe Ctrl` and serial `FX2CFA0001`. [Where the 240
    for nvme comes from was not traced.]
  - SD (snapshot c1, sl3 W3=5, sl4 W3=120, same probes): no RateCheck call after REC in either
    run, so SD's media type was not read here; the known SD values (rate 240, type 2) are from
    runs r4/u1 (Milestone 12). The current format (AVC140 3840x2160 H422P@L51 25p) needs only
    type 2, which SD at 240 passes too: type 3/4 (400/600 Mbps + media type 4) is not exercised.
  - Card (read from a converted copy): `M4ROOT/` sits at the **volume root** on CFexpress
    (`/M4ROOT/CLIP/C0001.MP4` 67,147,439, `C0001M01.XML`, `THMBNL/C0001T01.JPG`, `MEDIAPRO.XML`
    806, `/AVF_INFO/AVIN0001.*`), while SD has `/PRIVATE/M4ROOT/`; `PRIVATE/DATABASE` is on both.
    MEDIAPRO.XML: `videoType="AVC140_3840_2160_H422P@L51"`, 25p, dur 162, still
    `mediaKind="AffordableMemoryCard"`. ffprobe: h264 3840x2160 25 fps 162 frames 6.48 s,
    pcm_s16be 48 kHz, rtmd; `ffmpeg -map 0:v -f null -` no errors. No `pci_nvme_err*`. No new
    blocker. Frame count differs from fl2 (208) because the mcsim encoder is host-paced.
- **Formats that need a faster card: XAVC S-I selected by menu keys, refused on a non-VPG card, recorded
  with a VPG200 rate (2026-12-01, runs m1, ms1, m3..m11; snapshot f2).**
  - **Which formats (static, libmpr):** `getMediaTransferRateCheckType_Normal` (0x105168) picks a
    table by codec (movieRecParam +0x178: 0/2 AVC long 4K, 1/3 AVC long HD, 9/0xc AVC Intra 4K, 0xa
    AVC Intra HD, 4/0xd HEVC 8K, 5/7 HEVC 4K); each table row is {+0x17c record-setting code, frame
    rate class from +0x180 (table at 0x2d0088: 2,3 -> 2; 4,6 -> 1; 5,7 -> 0; 8,9 -> 4; 10,11 -> 5;
    else 3), +0x1a6, check type}. Tables are in .data (file offset != vaddr; script
    `<workdir>/ratetab.py`). Every AVC Intra row (S-I 4K, S-I HD; S-I DCI 4K uses the same codec
    values [assumed, not selected]) is **type 4** (> 600 Mbps), or 5 when +0x1a6 = 1. AVC long 4K and
    HEVC 4K reach type 3 (> 400) only with frame-rate class 4 (codes 46/22) or code 22 with +0x1a6 = 1
    [+0x1a6 not identified]. Measured codes: XAVC S 4K 25p 140M 4:2:2 = codec 2, code 37, class 2,
    type 2; XAVC S 4K 50p 200M 4:2:2 (the highest XAVC S setting in this region's menus: 50p/25p,
    200M 4:2:2 10bit / 150M 4:2:0 8bit) = codec 2, code 22, class 0, type 2; XAVC S-I 4K 25p 250M =
    codec 9, code 20, class 2, type 4. So on this body only XAVC S-I needs more than 240 Mbps.
  - **Correction to the fl3 bullet above:** the u16 at DriveInfo+0x68 that types 3/4 compare with 4
    is **4 on SD too** (ms1: rate 0xf0, +0x68 = 4), so it is not a CFexpress marker [meaning not
    traced]. Types 3/4 are rate checks; the camera's own text names both card kinds: "use a memory
    card higher than SDXC V90 or a memory card higher than CFexpress VPG200". SD rates come from
    `mcmn_drv_mmc_open` (V90 on a UHS-II bus = 720, which would pass type 4); the emulated SD card is
    UHS-I (240).
  - **CFexpress rate:** `mcmn_drv_nvme_open` sets the rate to a fixed 240 (libInfraMediaCommon
    0x35ef4/0x35f04 `str w1,[x20,#0x50]`). A higher rate needs VPG: the camera checks a
    signature at Identify Controller bytes 0xc00/0xc77 (`isvpgsupportsignatureexist` 0x32b30) and
    reads a 4 KiB VPG page with vendor I/O command **0xce** (nsid 1, cdw10 0xf, 0x330a4); vpgLevel
    0xc8 (VPG200) -> 1600, 0x190 (VPG400) -> 3200 (0x33a60). QEMU's nvme has neither.
  - **Selection by keys** (harness `<workdir>/snap_menu.sh <snap> <tag> <keys> [extra]`: loads a
    snapshot like `snap_cfa.sh load`, SD=1 for the SD snapshot, presses nav.sh letters, keeps each
    surface, then REC/stop and copies the clip files off the card): MENU, L, L, U x5, R, R, ENTER
    (File Format list), D, D, ENTER = XAVC S-I 4K. Then D, ENTER = Movie Settings: S-I 4K shows
    Rec Frame Rate 25p (50p/25p) and Record Setting 250M 4:2:2 10bit (fixed).
  - **Non-VPG card (m1, snapshot f1) and SD UHS-I (ms1, c1):** at ENTER the RateCheck ran with
    check type 4, rate 240, InhBit 0x4000, and dialog `dlg_rec_246_slot1` appeared ("To perform
    shooting with this setting, use a memory card higher than SDXC V90 or a memory card higher
    than CFexpress VPG200. Slot 1"); REC then gave caution `dlt25` ("Cannot record in this recording
    setting. ... or change the Record Setting.") and `CLIP` stayed empty. Same on SD.
  - **VPG200 card by policy (snapshot f2):** new plugin option `lset=<off>/<opcode>/x<n>=<hex>`
    (sets x0..x3 before a user-library instruction); f2 = `PA2=",lset=35f04/b9005281/x1=640"
    snap_cfa.sh save f2` (hit once at the nvme open; the rate is fixed at mount, so a loaded f1 cannot
    get it). Shortcut, commented in the plugin: the emulated card still has no VPG answer; upgrade
    = answer 0xce in the nvme model. With f2 the S-I selection passes (type 4, rate 0x640, InhBit 0),
    no dialog, and the recording screen shows red REC, `C0001`, 15 min left (27 min at 140M).
    snapshot f1 was deleted for f2 (at most 2 snapshots: c1 SD, f2 CFexpress-VPG200).
  - **Encoder stand-in after a format change** (all on f2): the format change makes libmpr close
    and reopen the encoder (av-cam cmd 4, then EncOpen cmd 0). After a load, av-cam acks the first
    close (mid 8) but never acks the EncOpen or a second close [cause not traced], so sequence 0x41
    never reaches `start_recording_movie` (m3, m8, m10). The stand-in now also answers them:
    `mccomp=...@0:1:3` (m4..m6, m9) and `@0:1:3:4` (m11). New plugin options: `mcahead=<n>` (S-I:
    with the default 4 the writer read nothing, m4, because `WaitForVideoInfoAccumulation` 0x117994
    waits for more pending frames; m5 used 40) and `mcalign=on` (pads frames to 256 bytes);
    `tools/mcsim_es.py --intra` writes non-IDR I slices instead of P-skip (decodes as 16 I frames).
  - **S-I 4K result (m5: long-GOP ES; m6: `--intra`; m9: `--intra` + `mcalign=on`; mcahead=40,
    W2=60):** the card holds `/M4ROOT/CLIP/C0001.MP4` (m9: 67,146,011 bytes), `C0001M01.XML`,
    `THMBNL/C0001T01.JPG`, `MEDIAPRO.XML`, `AVF_INFO/*`; MEDIAPRO `videoType="AVC_3840_2160_H422IP@L51"`
    (S-I; was `AVC140_..._H422P` for XAVC S), 25p, dur 529; M01 `VideoFrame videoCodec=
    "AVC_3840_2160_H422IP@L51" captureFps="25.00p"`; ffprobe: brand XAVC, avc1 3840x2160 25 fps 529
    frames, pcm_s16be 48 kHz, rtmd. **The video does not decode** (2350 ffmpeg errors, "Invalid NAL
    unit size"): for every frame after the first the mdat holds the first L bytes of that frame and
    then the whole frame (L = 16 in m6, 120 in m9 = 16 + the 104-byte filler), while the sample table
    assumes frames back to back, so every later sample points into the wrong bytes. Blocker: the S-I
    writer copies an extra per-frame piece whose length it takes from somewhere the stand-in does not
    fill [the S-I copy path in libmpr was not traced; real S-I frames carry header NALs that the
    gray stand-in lacks]. No `pci_nvme_err*`.
- **S-I 4K decodes: the PL330 model kept each copy segment's surplus load (2026-12-02, runs wmb2,
  wmb3; SD regression wmbsd).**
  - **Cause (not libmpr, VideoInfo or the fake ES):** dma330.ko stream-copy programs load whole
    bursts and store the exact byte count (one 0x7f00 segment loads 0x7f78: a 128-byte prefetch vs
    an 8-byte drain), and several segments share one DMAGO, each ended by DMAWMB. QEMU's pl330.c
    kept the surplus (120 bytes per 0x7f00 segment, 124 for a 4-byte item) in the channel's MFIFO,
    so every later segment of the program was shifted by it: S-I frames got the previous segment's
    tail in front (the "first L bytes" seen in m6/m9), and in XAVC S every audio chunk (the second
    segment of each program) started with 120 bytes of video. Evidence: the microcode read from guest
    memory (run xia2, instruction area 0x4102E4000) and the pl330 trace of lvsi10 (24 segments,
    loaded - stored = 24 x 120).
  - **Fix (QEMU model):** `pl330_dmawmb` waits until the channel has no queued store and no queued
    load (with no store left, remaining loads can only be surplus), then drops the channel's MFIFO
    data. `patches/qemu-v11.1.3-pl330-wmb-flush.patch` (on top of the dmaend-flush patch), applied
    to `~/sony-fx2-qemu-cfx` and rebuilt (`ninja qemu-system-aarch64`); snapshots c1 and f2 still
    load. [Assumed from the driver's design, no hardware document: real hardware drops the surplus
    at the segment boundary. Risk: a program that loads ahead across a DMAWMB would now stall; none
    seen.] No plugin change.
  - **ES:** new `tools/mcsim_es.py --si`: High 4:2:2 Intra (profile 122, constraint_set3), 4:2:2
    10-bit, every frame an IDR (idr_pic_id 0/1 alternating), the mode the camera writes into the
    avcC; the writer copies the SPS bytes into the avcC (now `01 7a 10 33`). `--intra` output is
    byte-identical to before.
  - **S-I run wmb3:** `W2=30 W3=120 MAX=600 snap_menu_w3.sh f2 wmb3 ".MLLUUUUURRE.DD.E." "<lvx3
    options with mcsim=<workdir>/esi422/mcsim_es_si.bin>"` (mccomp ...@0:1:3, mcapi as p3,
    mcahead=40, mcalign=on). MEDIAPRO `videoType="AVC_3840_2160_H422IP@L51"` dur 450; ffprobe: brand
    XAVC, h264 High 4:2:2 Intra yuv422p10le 3840x2160 25 fps 450 frames 18.0 s, pcm_s16be, rtmd;
    `ffmpeg -map 0:v -f null -` and `-map 0:a`: 0 errors, all 450 frames. Saved with M01, MEDIAPRO
    and frame0.png (flat gray) in `artifacts/qemu-fx2/clips/2026-12-02-si-cfexpress/`. wmb2 (same,
    `--intra` ES): High 4:2:0, 481 frames, 0 errors. W3=20 is too short for S-I (wmb1: card held
    only `C0001.RSV`, 0 bytes; lvsi10 likewise).
  - **SD regression wmbsd: SUPERSEDED, did not test the fix.** Its con.log shows the run.sh default
    binary `~/sony-fx2-qemu-11.1.3` (FX2_QEMU_DIR unset; snap.sh does not set it), which then had no
    wmb fix. Its claims (165 frames, audio chunk at 0x17300) prove nothing about the patch.
  - **SD regression rvsd (patched binary):** `FX2_QEMU_DIR=~/sony-fx2-qemu-cfx W2=20 W3=120 MAX=450
    snap.sh load c1 rvsd "<p3 extra>"` (con.log confirms the cfx binary): brand XAVC, h264 High
    3840x2160 yuv420p 25 fps, 161 frames, 6.44 s, pcm_s16be, rtmd; `-map 0:v` and `-map 0:a`: 0 errors
    (rechecked by hand). First audio packet (0x14a98) is all zeros, max_volume -91 dB: no video bytes.
  - **Main tree:** the wmb patch was then applied to `~/sony-fx2-qemu-11.1.3` too and rebuilt;
    `hw/dma/pl330.c` and `hw/arm/sony_fx2.c` are now identical in both trees, so the run.sh default
    has the fix.
- **XAVC S 4K 50p 200M 4:2:2 writes all frames: the stand-in's frame rate must match the Rec Frame
  Rate (2026-12-02, runs m13..m18, snapshot f2).**
  - **Symptom (m13..m15, plugin before this change):** 50p (codec 2, code 22, class 0) wrote
    `C0001.MP4` with 2 video frames (MEDIAPRO dur 2, 3840 audio samples) although the stand-in
    made 40..155 frames. In m15 (mcahead=120) libmpr read the parameter set and 2 frames (rp v=3
    a=2), stayed there, then jumped to v=123 a=115 (exactly the stand-in's backlog); in m14 and m18
    (mcahead=40) it reached v=43 a=40. None of it beyond the first pass reached the file. The
    implementer reported that the firmware ended the recording itself, EncStop 12..30 host s after
    EncStart (m13 13.7 s, m14 13.1 s, m15 29.6 s, m18 12.5 s) [NOT reproducible from the kept logs:
    cp.log has no timestamps, dbg.log/.raw were deleted, and ulog1 (before the REC-stop key) shows no
    ENC_STOP in m14/m16; the m14/m18 counts are equally explained by the writer stalling at v=43
    under mcahead=40 back-pressure]. Either way "N frames in W2 s" is not a 25p pacing figure.
    The appFw ulog rings (printable strings of ulog0..2.bin) show extra `mpr_err [0x2]` lines right
    after `mpr_RecStart` (2 in m15, 3 in m13 and m18; 25p run m17 has none); no named error.
  - **Cause:** the stand-in always made a 25 fps stream (timestamps step 3600 at 90 kHz, 7680 audio
    bytes = 40 ms per frame). libmpr computes each pass's video duration from the frame count and
    its own frame rate (`WaitForVideoInfoAccumulation` 0x117aa4: count x 90000 x scale / rate, scale
    and rate from 0x81570 on the frame-rate index at writer+0x55c) and matches audio to video by
    timestamp in `WaitForAudioInfoAccumulation` (0x11cd2c, called at 0x11f49c with the first
    VideoInfo's timestamp). At 50p the 25 fps timestamps disagree with that, and the writer stops
    after the first pass [the exact branch that drops the later frames was not traced]. Likely
    mechanism (static reading only): on the LPCM path 0x11cdd0 does `sub x19, x5, x6` (video time
    minus audio time) with no compare (the `cmp x5,x6` at 0x11cd94 is only for audio combs 3/4).
    enc_start writes one extra audio entry (index 0) besides each frame's own, so audio leads by one
    entry: harmless at 25p (40 ms entry = one 40 ms frame, x19 = 0), but at 50p a 40 ms entry is two
    20 ms frames, x5 < x6, x19 wraps and the loop 0x11d1a0..0x11d1e0 never finishes.
  - **Plugin change:** new option **`mcfps=<n>`** (default 25; after review it must be 1..120 and
    divide 192000, i.e. 24/25/30/50/60/100/120, checked before narrowing): timestamps step by 90000 / n, one audio
    entry per frame of 192000 / n bytes (3840 at 50p), at most n frames per host second. Also
    corrected: VideoInfo +0x18 is a u64 timestamp (FillStreamBuffer 0x11f318 reads +0x18 low and +0x1c
    high), and AudioInfo +8 a u64; the plugin used to write the 32-bit value into +0x18, +0x1c,
    +0x20 and +0x24, so libmpr saw ts x (2^32 + 1). Now +0x18 and +0x20 [assumed DTS, = PTS without B
    frames] hold the u64 timestamp.
  - **m16** (`SETTLE=55 W2=90 W3=150 MAX=800 snap_menu.sh f2 m16 "MLLUUUUURRE.E.DE.E.UE."
    "$(cat menu_extra04.txt),mcahead=40,mcfps=50"`): 387 frames made, writer kept up (rp v=359 at
    frame 375); MEDIAPRO `videoType="AVC200_3840_2160_H422P@L52"` dur 387, M01 captureFps 50.00p;
    ffprobe h264 High yuv420p 50/1, 387 frames, 7.74 s, pcm_s16be 371,520 samples (7.74 s), rtmd 387;
    `ffmpeg -map 0:v` and `-map 0:a`: 0 errors.
  - **m18** (same as m16 without `mcfps`, so the new u64 layout at 25 fps): dur 2 again, 2 frames.
    So the frame rate is the cause; whether the u64 fix is also needed at 50p was not isolated.
  - **25p regression m17** (`W2=60 snap_menu.sh f2 m17 "" "$(cat menu_extra04.txt)"`, XAVC S 4K 25p
    140M, mcahead default 4): `AVC140_3840_2160_H422P@L51` dur 560, h264 25/1 560 frames 22.4 s,
    audio 1,075,200 samples; 0 errors video and audio. (560 frames in 60 s, more than the ~4 per
    second of run s13; not analysed.) S-I 25p was not re-run with this plugin.
  - The XAVC S 4K 50p 150M 4:2:0 8bit setting and the stand-in at 50p on SD were not run.
- **50p fix verified, clip saved, regressions pass with the mcfps plugin (2026-12-02, runs m16,
  m20, m21; plugin build of 02:09, unchanged since apart from comments).**
  - **Cause:** the stand-in's stream was always 25 fps (90 kHz step 3600, 7680-byte = 40 ms audio
    entries) while the camera recorded 50p; libmpr ends the recording after its first pass
    (2 frames). **Fix:** plugin option `mcfps=50` (step 1800, 3840-byte audio entries). It is not
    detected from the guest: every non-25p mode must pass the matching `mcfps`.
  - **50p clip m16** (command in the bullet above; read-only copy of C0001.MP4, C0001M01.XML,
    MEDIAPRO.XML in `artifacts/qemu-fx2/clips/2026-12-02-50p-200m-cfexpress/`, MP4 md5
    767dd52dd07a0394b8bdd6ff7e97f275): MEDIAPRO `AVC200_3840_2160_H422P@L52` dur 387 = the 387
    frames the stand-in made; M01 captureFps 50.00p; ffprobe h264 High yuv420p 3840x2160 50/1,
    387 packets, 7.74 s; pcm_s16be 371,520 samples (7.74 s); rtmd 387. `ffmpeg -v error -i
    C0001.MP4 -map 0:v -f null -` and `-map 0:a`: 0 lines each. The stand-in made ~4.5 frames per
    host second (mcahead=40 back-pressure), so 387 frames are 7.74 s of 50p, not 90 s.
  - **"One frame short" explained:** the decoder outputs 386 of 387 frames (89 of 90 in m21)
    because the first video packet has pts -1000 and the discard flag (MP4 edit list starts at
    frame 1); not a decode error. S-I (all intra) decodes all 458.
  - **SD 25p regression m21:** `FX2_QEMU_DIR=~/sony-fx2-qemu-cfx W2=20 W3=120 MAX=450 snap.sh load
    c1 m21 "<p3 extra, as rvsd>"` (con.log: cfx binary). snap.sh now also copies MP4/XML to
    `<tag>/card/` from a read-only attach, as snap_menu.sh does (the first try, m19, had no copy).
    `AVC140_3840_2160_H422P@L51` dur 90, 25.00p; h264 High yuv420p 25/1 90 packets 3.6 s,
    pcm_s16be 172,800 samples, rtmd 90; video and audio 0 errors. (90 frames vs 161 in rvsd: the
    stand-in made only 90 this time, all of them written.)
  - **S-I 25p regression m20:** `W2=30 W3=120 MAX=600 snap_menu_w3.sh f2 m20 ".MLLUUUUURRE.DD.E."
    "<lvx3 options with mcsim=<workdir>/esi422/mcsim_es_si.bin>"` (as wmb3):
    `AVC_3840_2160_H422IP@L51` dur 458, 25.00p; h264 High 4:2:2 Intra yuv422p10le 25/1 458 frames
    18.32 s, pcm_s16be 879,360 samples, rtmd 458; video and audio 0 errors, 458 frames decoded.
  - Still open: the exact libmpr branch that ends the 25-fps-under-50p recording was not traced
    at runtime; 50p 150M 4:2:0, 50p on SD, 100p/120p and 59.94p modes (mcfps is an integer, so
    60000/1001 cannot be expressed) are not run.
- **Snapshots re-saved after reboot (2026-12-02, ~01:50 UTC; work folder `~/fx2-work`, which is what
  `<workdir>` above now means).** The Mac reboot at ~02:50 local wiped the old temporary work folder; c1 and f2 were re-saved.
  - **Why r50 (50p on the first re-saved f2) recorded nothing:** that f2 snapshot was taken while the camera's
    own power-off had already begun. Its ulog ring (dumped at savevm) has, after the movie-mode entry and with no
    REC pressed, `stop_parentchild_func`, `stop_ssh_client_func` and `set_server_info(REMOCON_START/STOP) NG`;
    after every load the camera logs `[Master][Shutdown] factor:00000011 type:00000002` and opens
    `scr0132_0001 -> scr0039_shutdown` at guest 152-177 s, i.e. 13-38 s after the load (snapshot VM clock 139.4 s).
    Measured: tA (load, no key) shut down at 177 s; tC (MENU at +8 s, which opened the menu) shut down at 152 s
    while in the menu; r50 (SETTLE=55) shut down at 177 s, before its first key, so no key had any effect and REC
    never started (cp.log: only the MENU and two REC key events). Not a key, gpio17, CPDMM_N or plugin-option
    problem: the menu opens when pressed before the shutdown (tB). The factor comes from UPM notify 0x920143
    (`upm2model_convert_shutdown_factor`, appFw Ghidra 0x3a41bf0: table at 0x56bf2b0 maps UPM factor 8 -> model
    0x11) [which UPM event sends factor 8 was not traced; the same idle shutdown is the `scr0039_shutdown` of
    Milestone 12, which comes at ~170-270 s uptime].
  - **Idle shutdown of good snapshots (measured, no key after the load):** c1 (VM clock 201.3 s) at 268 s uptime
    (+67 s), new f2 (VM clock 161.6 s) at 269 s (+107 s). REC and menu keys started before that work; runs that
    leave the camera idle longer than that after the load cannot work.
  - **snap_cfa.sh save** (harness copy updated) now refuses to save: if the boot never mounts the card (one re-save
    attempt hit the known random im.elf SEGV, `PC 0x7f995bd3f4` in ld-2.25.so, and would otherwise have pressed C1 and
    saved a dead boot), or if after the movie transition con.log has `scr0039_shutdown`/`scr0039_0002` or the ulog
    ring after the last `mpr_GetMovieRecFileName` has `stop_parentchild_func` or `Shutdown]` [assumption: outside a
    REC start that sequence only precedes a power-off]. The check stops the VM before the ulog dump, so the saved
    state is the checked one. One save was refused because the first version of the check also matched
    `scr0039_boot` (fixed). New f2: `PA2=",lset=35f04/b9005281/x1=640" ./snap_cfa.sh save f2` (save_f2d.out):
    mounted 118 s, movie ready 24 s later, savevm VM clock 2:41.6 (314 MiB), `lset +35f04 x1=640 (hit 1)`.
  - **snap.sh load** copies `C0001.MP4` and the XMLs to `<tag>/card/` from a read-only attach again (the block
    from snap_menu.sh; it was missing from the harness copy) and deletes card/eMMC images (run rsd3 checked it).
  - New helper `verify_clip.sh <run dir>` (harness copy): con.log line 1 binary, MEDIAPRO videoType/dur, M01
    captureFps, ffprobe streams with packet counts, ffmpeg `-v error` line counts for `-map 0:v` and `-map 0:a`.
  - **Regressions on the new snapshots** (all: `verify_clip.sh` shows 0 video and 0 audio error lines; every
    frame the stand-in made was written, "mcsim encoder stop after N frames" = packets):
    - 50p 200M on f2 (r50b): `SETTLE=55 W2=90 W3=150 MAX=800 ./snap_menu.sh f2 r50b "MLLUUUUURRE.E.DE.E.UE."
      "$(cat menu_extra04.txt),mcahead=40,mcfps=50"` (cfx binary): `AVC200_3840_2160_H422P@L52` dur 365, 50.00p;
      h264 High yuv420p 50/1 365 packets 7.30 s, pcm_s16be 365 packets, rtmd 365.
    - S-I 4K on f2 (rsi): `W2=30 W3=120 MAX=600 ./snap_menu_w3.sh f2 rsi ".MLLUUUUURRE.DD.E." "$(cat si_opts.txt)"`
      (si_opts.txt = lvx3 options with `mcsim=~/fx2-work/esi422/mcsim_es_si.bin`; cfx binary; pcie_n
      removed at +35 s): `AVC_3840_2160_H422IP@L51` dur 398, 25.00p; h264 High 4:2:2 Intra yuv422p10le 25/1 398
      packets 15.92 s, pcm_s16be, rtmd 398.
    - XAVC S 4K 25p 140M on f2 (r25cf2): `W2=60 W3=120 ./snap_menu.sh f2 r25cf2 "" "$(cat menu_extra04.txt)"` (cfx
      binary): `AVC140_3840_2160_H422P@L51` dur 447, 25.00p; h264 High yuv420p 25/1 447 packets 17.88 s. With the
      default W3=20 (r25cf) the card had only MEDIAPRO.XML (405 bytes): the writer had not finished 20 s after the
      stop; use W3=120.
    - SD 25p on c1 (rsd2, rsd3): `FX2_QEMU_DIR=~/sony-fx2-qemu-11.1.3 W2=20 W3=120 MAX=450 ./snap.sh load c1 rsd3
      "$(cat rv_sd_extra.txt)"` (main-tree binary, which has the wmb fix): rsd3 `AVC140_3840_2160_H422P@L51` dur 157,
      h264 High 25/1 157 packets 6.28 s; rsd2 dur 97 (97 packets, clip copied by hand with the same commands).
  - No clip was saved to artifacts: formats and checks match the saved clips; frame counts differ only because the
    stand-in is host-paced.
- **XAVC HS 4K (HEVC) records decodable clips on CFexpress (2026-12-02, runs hs2..hs4; regressions rg50, rgsi,
  rgsd).** Work folder `~/fx2-work`, snapshot f2 (c1 for SD).
  - **ES:** `tools/mcsim_es.py --hevc [--422] [--level n]` writes H.265: VPS, SPS, PPS, a flat 10-bit mid-gray
    IDR_W_RADL, then 15 TRAIL_R P pictures with every CTU skipped (19 NALs, 4-byte lengths). Main 10 4:2:0 by
    default, `--422` = Main 4:2:2 10 (profile 4, RExt flags as in the camera's hvcC constraint bytes `bd 08`), High
    tier, level 153 (5.1) by default. Coded 3840x2176 with a 16-row conformance window, 64x64 CTU = minimum CU, max TU
    32, SAO/deblocking/AMP/PCM/TMVP off; slice data CABAC (new arithmetic coder in the script, H.264/H.265 9.3
    tables). Check without the emulator: the Annex B conversion (`harness/es2annexb.py`) decodes with ffmpeg to 16
    frames of exactly 512 in every luma and chroma sample, for both chroma formats, 0 error lines. `--intra`, `--si`
    and default output are byte-identical to before (md5 of `mcsim_es.bin`, `esi/mcsim_es_intra.bin`,
    `esi422/mcsim_es_si.bin` regenerated and compared).
  - **Plugin:** an mcsim file of 19 NALs whose first NAL is a VPS (nal_unit_type 32) switches the stand-in to HEVC
    (`mcsim_hevc`): the type-4 VideoInfo gets group A = VPS (+0x28 bytes incl. its 4-byte length, +0x2a count 1,
    +1 = 7), frames are NALs 3..18. Not an option because the 18-NAL H.264 files keep the old path (+1 = 6, group A
    empty; libmpr's avc1 path asserts on ParameterSetType 2). Also new: `mcfps=<num>/<den>` (e.g. 24000/1001, only
    when 192000 * den / num is whole [SUPERSEDED: that rule was removed; the plugin now accepts every /1001 rate
    with the S(n) audio formula in the "Plugin: `mcfps=<num>/1001` for every NTSC rate" bullet below]: 8008-byte audio entries; timestamps 90000 * n * den / num rounded down); integer
    mcfps values behave as before. Parse checked: 24000/1001, 50, 25/2 accepted; 30000/1001 and 121 refused; an
    18-NAL, the S-I and the HEVC file load; a 37-NAL file is refused. 24000/1001 was not used in a guest run.
  - **Menu (PAL region):** File Format list order HS 4K, S 4K, S HD, S-I 4K, S-I HD, S-I DCI 4K. After the pcie_n
    removal (+35 s after the load, it closes an open menu, so use `snap_menu_w3.sh`): `MLLUUUUURRE.U.E.` selects HS
    4K and opens dialog `dlg_etc051` ("A corresponding environment is required for playback of movies recorded in
    XAVC HS 4:2:2 10bit."), `E.` closes it, `DE.` opens Movie Settings: Rec Frame Rate **50p**, Record Setting
    **200M 4:2:2 10bit** (the default). Rec Frame Rate gives caution `dlt04` "Cannot change when set to PAL", so 50p
    is the only HS frame rate this emulated state lets us pick [assumption, not traced: why the other rates are
    locked; it may be the emulated state rather than the region, since 100p is normally a PAL rate]. Record Setting list: 200M
    4:2:2, 150M 4:2:0, 100M 4:2:2, 75M 4:2:0, 45M 4:2:0 (all 10-bit). RateCheck at the selection (hs2, probes in
    menu_extra04.txt): VPC 7 (HEVC 4K 4:2:2), check type 2, rate 0x640, result 0, InhBit 0.
  - **hs3, default HS 50p 200M 4:2:2** (`W2=40 W3=120 MAX=600 ./snap_menu_w3.sh f2 hs3 "MLLUUUUURRE.U.E.E.DE.E.E."
    "$(cat hs422_opts.txt),mcahead=40,mcfps=50"`; hs422_opts.txt = menu_extra04.txt with
    `mcsim=~/fx2-work/eshevc/h422.bin` from `mcsim_es.py --hevc --422`; the last `E.E.` only showed the
    PAL caution, no change): cfx binary; MEDIAPRO `videoType="HEVC_3840_2160_M42210P@L51HT"` dur 171 = the 171
    frames the stand-in made; M01 captureFps 50.00p; ftyp XAVC minor 0x010b1fff, compatible XAVC/mp42/nras/iso2;
    ffprobe hevc Rext yuv422p10le 3840x2160 50/1, 171 packets, 3.42 s, pcm_s16be 171 packets, rtmd 171; `ffmpeg -v
    error ... -map 0:v` and `-map 0:a`: 0 lines each. hvcC (`harness/hvcc_check.py`): profile 4, High tier, compat
    0x08000000, constraint bd0800000000, level 153, chroma 2, 10/10-bit, lengthSize 4, arrays VPS/SPS/PPS
    (completeness 1, in that order) byte-equal to the ES and its header bytes equal to the SPS profile_tier_level.
  - **hs4, 50p 150M 4:2:0** (keys `MLLUUUUURRE.U.E.E.DE.DE.DE.`, hs_opts.txt with `eshevc/h420.bin` from `--hevc`):
    `HEVC_3840_2160_M10P@L51HT` dur 170 = 170 frames; hevc Main 10 yuv420p10le 50/1, 170 packets, 3.40 s; audio 170,
    rtmd 170; 0/0 error lines; hvcC profile 2, compat 0x20000000, constraint b00000000000, level 153, chroma 1,
    arrays and header equal to the ES. hs2 (4:2:0 ES under the 4:2:2 mode) also decoded with 0 errors but its hvcC
    says 4:2:2 while the SPS says 4:2:0: the hvcC header comes from the mode, the arrays from the ES, as predicted.
  - **Decoded frame count:** the HEVC clips have an edit list with media_time 2000 (2 frames at timescale 50000; the
    AVC 50p clip m16 skipped 1), so ffmpeg outputs 169 of 171 / 168 of 170 frames; every output frame is flat 512
    (framemd5 one value; first frame compared sample by sample). [Where libmpr takes the 2-frame offset was not
    traced; no ctts is written, the stand-in has no B frames.]
  - **Regressions with this plugin** (all `verify_clip.sh`: 0 video and 0 audio error lines, packets = frames made):
    rg50 (r50b command, 50p 200M AVC on f2, cfx) `AVC200_3840_2160_H422P@L52` dur 377, 377 packets; rgsi (rsi
    command, S-I on f2, cfx) `AVC_3840_2160_H422IP@L51` dur 446, High 4:2:2 Intra 446 packets; rgsd (rsd3 command, SD
    c1, main-tree binary) `AVC140_3840_2160_H422P@L51` dur 147, 147 packets.
  - Clips with M01 and MEDIAPRO: `artifacts/qemu-fx2/clips/2026-12-02-hs-cfexpress/50p-200m-422/` (MP4 md5
    44bea6496c6c1461f531ad4ea12b3682) and `.../50p-150m-420/` (94a958c6210a4afc4b01ed5a709de77e).
  - Plugin fix after review (2026-12-02): the `mcalign=on` / `mcsim=<file>@<pad>` filler wrote an H.264 filler
    header (0x0c) into HEVC streams too; it now writes the H.265 filler NAL (type 38, header 0x4c 0x01) when the
    file is HEVC. Checked with a standalone Annex B decode (ffmpeg, 0 error lines); no HS run uses these options.
  - Not run: HS 100M/75M/45M settings, HS on SD, HS 100p/24p (locked in this state, cause not traced), the 'nras' brand against a real clip.
- **Frame-rate targets, FHD, NTSC and the thumbnail JPG (2026-12-02, work folder `~/fx2-work`).** Every
  clip below: con.log line 1 = `~/sony-fx2-qemu-cfx/build/qemu-system-aarch64`, `verify_clip.sh` 0 video
  and 0 audio error lines, packets = "mcsim encoder stop after N frames", first frame flat Y = Cb = Cr = 128 (gray by
  design, no sensor or encoder). FHD runs use `esfhd/mcsim_fhd.bin` (`mcsim_es.py <out> 1920 1080`: High 4:2:0 8-bit,
  level 5.1 in the SPS) in place of `mcsim=` in menu_extra04.txt, plus `mcahead=40`; the 4K `mcapi=` ring words work
  unchanged for HD. avcC header = profile 100 with the mode's level (0x33 / 0x2a / 0x29 for 100p / 50p / 25p), the SPS
  inside says 5.1 [level mismatch accepted, as for the profile mismatch above]. Clips (MP4, M01, MEDIAPRO, frame0.png;
  NTSC folders also `C0001T01.JPG`) in `artifacts/qemu-fx2/clips/2026-12-02-<target>/`.
  - **FHD 100p (fh100):** `W2=90 W3=150 MAX=800 ./snap_menu_w3.sh f2 fh100 "MLLUUUUURRE.DE.DE.E.E." "$FHD,mcfps=100"`
    (100p / 100M 4:2:0 8bit, the snapshot's stored HD setting, screenshot k22): `AVC_1920_1080_HP@L51` dur 352,
    captureFps 100.00p; h264 High yuv420p 1920x1080 100/1, 352 packets, 3.52 s; pcm_s16be 352, rtmd 352. MP4 md5
    a49507c909a2e9dd7428b7581f16575e (`2026-12-02-fhd-100p`).
  - **FHD 50p (fh50):** keys `MLLUUUUURRE.DE.DE.E.UUE.DE.DE.` (50p, then Record Setting 50M 4:2:2 10bit -> 50M 4:2:0
    8bit, k30), `mcfps=50`: `AVC_1920_1080_HP@L42` dur 477, 50.00p; 50/1, 477 packets, 9.54 s; audio 477, rtmd 477.
    md5 dae68dbffe63f6e84dfaef27d2c70885 (`2026-12-02-fhd-50p`).
  - **FHD 25p (fh25):** keys `MLLUUUUURRE.DE.DE.E.UE.` (25p, 50M 4:2:0 8bit already current, k23), `mcfps=25`:
    `AVC_1920_1080_HP@L41` dur 375, 25.00p; 25/1, 375 packets, 15.00 s; pcm_s16be 750 packets (two per frame at 25p,
    896 + 1024 samples [measured, cause not traced]), rtmd 375. md5 78a5496779b71491fe51c844327e1294 (`2026-12-02-fhd-25p`).
  - **4K 100p: not offered for XAVC S 4K** [XAVC HS / S-I 4K NTSC lists not checked]. PAL XAVC S 4K Rec Frame Rate list = 50p, 25p (fr4k k19); NTSC = 59.94p, 29.97p, 23.98p
    (nidle k19). No 4K 100p/120p clip; the 100p/120p rows in libmpr's rate tables are not reachable from this body's
    menu [assumption: shared tables].
  - **NTSC/PAL switch and snapshot n1.** Path: Setup > Area/Date > NTSC/PAL Selector (3rd item): `MLUUURDDE.` opens
    `scr0203_0004` (not drawn on the GPE surface: the screenshot keeps the menu), then `U.E.` or `D.E.` confirms
    (ntx4, ntx5; a plain `E` does nothing: the cursor starts on the other button) -> `scr0039_shutdown`. The guest did not
    reset within 30 s (run.sh has `-no-reboot` anyway). `snap_menu_w3.sh BKDUMP=1` kept the Backup RAM (PA
    0x404000000, 2 MiB) after each key; after the confirm 25 setting bytes in 0x95000-0xb0000 change plus counters/logs
    elsewhere (3669 bytes in all). `BACKUP_SRC=<ntx4 bk19.bin> PA2=",lset=35f04/b9005281/x1=640" ./snap_cfa.sh save n1`
    (new env, harness copy updated): mounted 110 s, movie ready 20 s later, VM clock 2:29.6, shooting screen "Fixed
    29.97fps" 4K. A copy of the f2 backup with only those 25 bytes (n2) booted PAL ("Fixed 25 fps"), so the region flag
    is outside that range [Milestone 14b static: Backup id 0x10704fd, file offset 0x73bcc]; n2 and a second full-image save n3 were deleted. On n1 nothing removes
    pcie_n and the idle shutdown came at 186 s uptime (+37 s) in a run that waited for it (nm4k), so n1 runs use
    `snap_menu.sh` with `SETTLE=3` (keys start at once; no shutdown before 211 s in nidle, none during REC).
  - **Plugin: `mcfps=<num>/1001` for every NTSC rate.** Audio entry n holds S(n+1) - S(n) samples, S(n) = 48000 n den /
    num rounded down: identical sizes for every rate accepted before (checked for 25, 50, 100, 120, 24000/1001), a repeating 800, 801, 801, 801, 801
    samples at 59.94p (similar 400/401 pattern at 119.88p); the "192000 * den % num" check is gone. Measured sums: n4k60 321,120 samples
    for 401 frames (401 * 800.8 = 321,120.8), nfh120 176,976 for 442 (176,976.8).
  - **4K 59.94p NTSC (n4k60):** `SETTLE=3 W2=90 W3=150 MAX=800 ./snap_menu.sh n1 n4k60 "MLLUUUUURRE.E.DE.E.UE."
    "$(cat menu_extra04.txt),mcahead=40,mcfps=60000/1001,mcthm=..."` (59.94p / 200M 4:2:2 10bit default, k22):
    `AVC200_3840_2160_H422P@L52` dur 401, captureFps 59.94p; h264 High yuv420p 3840x2160 60000/1001, 401 packets,
    6.69 s; pcm_s16be 401, rtmd 401. md5 6a315846170bdeff0655bc68c0816c0a (`2026-12-02-4k-5994p-ntsc`).
  - **FHD 119.88p NTSC (nfh120):** keys `MLLUUUUURRE.DE.DE.E.E.` (n1's HD setting is 119.88p / 100M 4:2:0 8bit, nmhd2;
    HD list 59.94p, 29.97p, 23.98p, 119.88p; Record Setting 100M / 60M 4:2:0 8bit), `mcfps=120000/1001`:
    `AVC_1920_1080_HP@L51` dur 442, 119.88p; 120000/1001, 442 packets, 3.687 s; audio 442, rtmd 442. md5
    1fe6fcdaabcaf37a3a021c9e61f0a30e (`2026-12-02-fhd-11988p-ntsc`).
  - **FHD 59.94p NTSC (nfh60):** keys `MLLUUUUURRE.DE.DE.E.UUUE.DE.DE.` (59.94p, 50M 4:2:0 8bit, k31),
    `mcfps=60000/1001`: `AVC_1920_1080_HP@L42` dur 516, 59.94p; 60000/1001, 516 packets, 8.609 s; audio 516, rtmd 516.
    md5 9ad01bc9d65eaa259b95829572f4e0db (`2026-12-02-fhd-5994p-ntsc`). No 4K 120p in the XAVC S 4K lists of either region [HS and S-I 4K lists in NTSC not checked].
  - Also noted (n4k60, nfh60): the first two MP4 audio packets are 1024 + 577 samples (= the plugin's 800 + 801),
    regrouped after the plugin [where: not traced]; PAL runs show no split.
  - **Thumbnail `THMBNL/C0001T01.JPG`** (2,032,424 bytes in every run; the run scripts now also copy `*.JPG`). Before:
    SOI + a valid APP1 Exif (SONY ILME-FX2; Exif IFD 1280x720; IFD1 thumbnail at TIFF offset 0x2f0, length 0x2ffc) ending
    at file offset 0x3400, then only zeros (IFD1 area too): ffprobe mjpeg 0x0, `ffmpeg -v error` 13 lines "No JPEG data
    found" (fh100, fh25: same md5 31f1af31d2c666f4fc1e659df745c867). Writer: `stillrecord::record_xavc_thm` (.so
    0xe2ea8), one `Fsys_Write` at 0xe3080 of the header plus the encoder's area; no JPEG unit is modelled and the plugin's
    thumbnail-done notice carries no image, so it is a stand-in gap. Fix (plugin option `mcthm=<main.jpg>@<small.jpg>`,
    files from `harness/make_thm.sh`, flat gray 1280x720 and 160x120 baseline 4:2:2): at that Fsys_Write, when the
    buffer starts `ff d8 ff e1` and the 16 bytes after the APP1 are zero, the main JPEG (minus SOI/APP0) goes right after
    the APP1 and the small one into the IFD1 area; the file keeps libmpr's size (zeros after EOI). Log line `mcthm wrote
    7380-byte JPEG at file offset 0x3400 of 2032424, IFD1 thumbnail written (0x2f0, 0x2ffc)`. Result (rt50 4K 50p, rths
    HS 4:2:2 50p, rt50b, n4k60, nfh120, nfh60): ffprobe mjpeg 1280x720 yuvj422p, `ffmpeg -v error -i C0001T01.JPG -f
    null -` 0 lines, every sample 128 (gray, plausible for the gray video); exiftool's IFD1 thumbnail 160x120, 0 error
    lines; md5 870a6a39d20ab2eac66ac701c36b4b7c (Exif date fixed by `rtc=`). [Not traced: the encoder output buffer
    and the size field libmpr reads, `[MovieRecInfo+0x910]+0x40` at 0xdc240, so the stand-in writes at the file write.]
  - **Regressions** (mcthm + 1001 audio). Only rt50b ran on the final build (05:51); rths ran at 05:39 on an
    earlier build that already had mcthm (the audio formula gives the same 960-sample entries at 50p either way). rt50b (r50b command + `mcthm=`) `AVC200_3840_2160_H422P@L52`
    dur 389, 50/1, 389 packets, 0/0 error lines; rths (hs3 command + `mcthm=`) `HEVC_3840_2160_M42210P@L51HT` dur 171,
    171 packets, 0/0, MP4 md5 44bea6496c6c1461f531ad4ea12b3682 = the saved hs3 clip; rt50 (mcthm, before the audio
    change) dur 367, 0/0.
  - Not run: XAVC S 4K 23.98p/29.97p, FHD 29.97p/23.98p and HS in NTSC, S-I in NTSC, NTSC on SD, a guest reboot into NTSC (n1 comes from a
    Backup RAM image the camera wrote before its own shutdown, not from a reboot).
- **avcC header and stream SPS now match for every recorded XAVC S mode (open issue (a), 2026-12-02, runs m4k25,
  m4k50, mfhd50, mfhd25; work folder `~/fx2-work`, ES files in `es_match/`).**
  - **What libmpr writes** (new `harness/avcc_check.py` on the saved clips): the avcC header bytes (profile, level,
    and the High-profile extension chroma_format / bit depths) come from the camera mode; the SPS/PPS arrays are the
    ES bytes; the constraint byte matched the SPS in every clip (0 for XAVC S, 0x10 for S-I) [whether libmpr copies
    it from the SPS or from the mode is not traced; Milestone 14b static: from the mode, `CnvRecAttrToAvcProfCompati`]. Measured mode levels: 4K 25p 51, 4K 50p/59.94p 52, FHD 25p 41,
    FHD 50p/59.94p 42, FHD 100p/119.88p 51. No clip carries an in-band SPS/PPS (first sample = one IDR NAL; S-I: IDR
    + filler), so "the SPS in the stream" is the avcC/ES SPS. Before this change the 4K 4:2:2 clips had avcC
    122/L52/4:2:2/10-bit over an SPS 100/L51/4:2:0/8-bit, the FHD 25p/50p clips avcC L41/L42 over an SPS L51.
  - **ES:** `tools/mcsim_es.py <out> [w h] --422 [--level n]` (without `--hevc`) writes the same long-GOP stream
    (IDR + 15 skipped P) as High 4:2:2, profile 122, constraint byte 0, chroma_format_idc 2, 10-bit luma and chroma
    (crop in 4:2:2 SubHeightC units); `--level n` now also sets the H.264 level_idc (default 51; HEVC default still
    153). An output name starting with `-` (e.g. `--help`) now prints the usage instead of creating a file. Default,
    `--intra`, `--si`, `--hevc`, `--hevc --422` and `1920 1080` outputs are byte-identical to before (cmp against
    `mcsim_es.bin`, `esi/mcsim_es_intra.bin`, `esi422/mcsim_es_si.bin`, `eshevc/h420.bin`, `eshevc/h422.bin`,
    `esfhd/mcsim_fhd.bin`). Standalone check (`es2annexb.py` + ffmpeg): `h422_l51.bin`, `h422_l52.bin` (3840x2160) and
    `fhd422_l42.bin` (1920x1080) decode as h264 High 4:2:2 yuv422p10le, 16 frames, every sample 512, 0 error lines;
    `fhd_l41.bin` as High yuv420p level 41, every sample 128, 0 error lines. No plugin change (18-NAL H.264 path).
  - **Runs** (all cfx binary per con.log, f2 snapshot, options = menu_extra04.txt with `mcsim=<es_match/...>`,
    `mcahead=40`, `mcthm=thm/main.jpg@thm/small.jpg`; `verify_clip.sh` 0 video / 0 audio error lines; MEDIAPRO dur =
    video packets = "mcsim encoder stop after N frames"; `avcc_check.py <MP4> <ES>` exit 0: profile, constraint
    byte, level, chroma, luma and chroma bit depth equal between avcC and SPS, avcC SPS/PPS byte-equal to the ES;
    thumbnail mjpeg 1280x720 yuvj422p, 0 error lines; gray by design):
    - **4K 25p 140M 4:2:2 (m4k25):** `W2=60 W3=120 MAX=600 ./snap_menu.sh f2 m4k25 "" "<opts h422_l51>"`:
      `AVC140_3840_2160_H422P@L51` dur 236, 25.00p; h264 High 4:2:2 yuv422p10le 25/1, 236 packets, 9.44 s; pcm_s16be
      472 (two per frame at 25p, as before), rtmd 236; avcC `017a0033 ... 677a0033b6cb401e0021f2 ... fefafa00`.
      MP4 md5 a49c2ca9bd55c2d962cf883d1bda9585.
    - **4K 50p 200M 4:2:2 (m4k50):** `SETTLE=55 W2=90 W3=150 MAX=800 ./snap_menu.sh f2 m4k50
      "MLLUUUUURRE.E.DE.E.UE." "<opts h422_l52>,mcfps=50"`: `AVC200_3840_2160_H422P@L52` dur 370, 50.00p; High 4:2:2
      yuv422p10le 50/1, 370 packets, 7.40 s; audio 370, rtmd 370; avcC/SPS 122/0/52/4:2:2/10/10. md5
      3f91efe73bffec212091163bc5d1b7b3.
    - **FHD 50p 50M 4:2:2 10bit (mfhd50):** `W2=90 W3=150 MAX=800 ./snap_menu_w3.sh f2 mfhd50
      "MLLUUUUURRE.DE.DE.E.UUE." "<opts fhd422_l42>,mcfps=50"` (the fh50 keys without the last `DE.DE.`, which
      switched to 4:2:0): `AVC50_1920_1080_H422P@L42` dur 389, 50.00p; High 4:2:2 yuv422p10le 1920x1080 50/1, 389
      packets, 7.78 s; audio 389, rtmd 389; avcC/SPS 122/0/42/4:2:2/10/10. md5 adfea66dc2b176847a5e7e9a94d0d637.
    - **FHD 25p 50M 4:2:0 (mfhd25):** `W2=90 W3=150 MAX=800 ./snap_menu_w3.sh f2 mfhd25 "MLLUUUUURRE.DE.DE.E.UE."
      "<opts fhd_l41>,mcfps=25"`: `AVC_1920_1080_HP@L41` dur 354, 25.00p; High yuv420p 25/1, 354 packets, 14.16 s;
      audio 708, rtmd 354; avcC/SPS 100/0/41/4:2:0/8/8. md5 3064c5ec38181bd8e386aaba47cbb05d.
    - ffmpeg outputs N-1 frames for each (edit list, as noted for the earlier AVC clips). [Milestone 14b: the
      framemd5 comparison with the standalone ES decode is on disk only for the m4k50 clip (`~/fx2-work/r2b/fm/`):
      all 369 output frames have the one framemd5 of the 16 ES frames; the other three clips were not compared.]
  - **HS and S-I re-checked without new runs:** `hvcc_check.py` on the saved HS clips: 4:2:2 (profile 4, compat
    0x08000000, constraint bd0800000000, level 153, chroma 2, 10/10) and 4:2:0 (profile 2, 0x20000000, b00000000000,
    153, chroma 1, 10/10): arrays byte-equal to `eshevc/h422.bin` / `h420.bin`, header bytes equal to the SPS
    profile_tier_level. `avcc_check.py` on the saved S-I clip with `esi422/mcsim_es_si.bin`: all fields equal
    (122/0x10/51/4:2:2/10/10). [hvcc_check compares chroma/bit depth only by printing them; the ES SPS has 2/10/10
    and 1/10/10 by construction. Milestone 14b: hvcc_check.py now parses the H.265 SPS and its exit status requires
    hvcC chroma and bit depths to equal it; every HS clip folder was re-checked with it (exit 0).]
  - Clips (MP4, M01, MEDIAPRO, C0001T01.JPG, frame0.png, avcc_check.txt): `artifacts/qemu-fx2/clips/2026-12-02-match-
    4k-25p-140m-422/`, `...-match-4k-50p-200m-422/`, `...-match-fhd-50p-50m-422/`, `...-match-fhd-25p-50m-420/`.
  - Not run with matching levels: FHD 100p/119.88p (L51 = the old default, already equal), 4K 59.94p NTSC (L52,
    use `h422_l52.bin`), FHD 59.94p (L42, use `mcsim_es.py <out> 1920 1080 --level 42`), 4K 25p on SD (c1), HS levels
    150/156 at 25p/100p (no such HS rate selectable in this state). [The real camera's SPS fields beyond profile /
    level / chroma / bit depth (VUI, POC type, entropy coder) are not known; the stand-in ES still uses CAVLC, POC
    type 2, no VUI.]

### Speed: REC now runs at real time (2026-12-02, speed track, open issue (c))
Work folder `~/fx2-work`, run folders `sp0..sp11`, `sd1` (each has `verify.txt` = `verify_clip.sh` +
"encoder stop" line + PCIe:STALL count, `fps.log`, `cp.log`, `con.log`; card copies deleted after the check).
Scripts: `snap_menu_speed.sh`, `snap_speed.sh`, `speedrun.sh`, `speed120.sh`, `fps.sh` (copies + README in
`harness/`). Frames/host-second = "encoder stop after N frames" / REC seconds (W2). Host load during these runs
[not measured: no load log was kept; other emulators were running]; one emulator run of this track at a time.
[Milestone 14b: the decode results of sp0..sp11 and sd1 are self-reported in each `verify.txt`; their MP4s were
deleted after the check, so they cannot be re-checked.]
- **Where the time went (single-threaded TCG, baseline sp0, 50p recipe on f2, macOS `sample` 10 s during REC):**
  the one TCG thread is 100% busy; self time: `helper_lookup_tb_ptr` 30%, generated code 22%,
  `arm_get_tb_cpu_state` 5%, `helper_access_check_cp_reg` 5%, `pthread_jit_write_protect_np` 4.5% (W^X toggle
  per TB entry on macOS), `curr_cflags` 3%; TB translation ~0% (no tb_flush, so `tb-size` does not matter);
  plugin callbacks 6 samples of 4205 (<0.2%: every hook is already registered only on the instructions it needs,
  no memory callbacks, no per-TB callbacks), PL330 34 samples. The guest reads the generic counter very often
  (counter-read helpers, `mach_absolute_time`) and round-robin TCG gives all 4 vCPUs one host thread, so a vCPU
  that spins or polls takes the slice of the three that do the work. icount is not used.
- **Change 1: multi-threaded TCG (`-accel tcg,thread=multi`, no code change).** The vCPUs then wait 32-40% of
  their samples on a mutex (BQL); the BQL holders inside MMIO handlers were `pl330_iomem_write` 732 samples,
  `fx2_gpe_write` 137, `fx2_timer_write` 50 (sp1, `analysis/holders.py`), and 90% of the PL330 time was the MFIFO
  loops (pl330.c:1270): the MFIFO is 4 KiB here (data_width 64 / 4 x depth 256) and every 8/16-byte beat scanned it
  up to three times with a modulo per byte.
- **Change 2: patch `patches/qemu-v11.1.3-pl330-mfifo-tag-count.patch`** (per-tag byte counts + head fast path;
  same FIFO contents by construction, vmstate format unchanged, rebuilt in post_load; standalone test
  `harness/analysis/fifo_test.c`: 2,000,000 random operations identical). PL330 BQL time 732 -> 34 samples (sp3).
  `PCIe:STALL:dw_pcie_read` kernel warnings under multi: stock (unpatched) tree sp1 1 line, sp2 3, sp5 0, sp8 0;
  patched tree 0 in sp3, sp4, sp6, sp7, sp9, sp11 [too few runs to tie the warning to the patch].
- **Change 3: patch `patches/qemu-v11.1.3-arm-cnt-no-bql.patch`**, opt-in CPU property
  (`-global cortex-a35-arm-cpu.x-cnt-no-bql=on`): CNTPCT/CNTVCT reads skip the BQL when icount is off (1312 of
  3484 mutex-wait samples were counter reads under `helper_get_cp_reg64`, sp3). Small gain, within run-to-run noise.
- **Change 4: no `-d unimp,guest_errors`** (`DBGOPT=""`): the fx2-timer0 lines alone are ~1500/s (~560k lines per
  run), written under the BQL. Debug output only, no guest effect.
- Table (clip check = con.log binary, ffprobe, 0 video/0 audio error lines, MEDIAPRO dur = packets = encoder stop):

  | run | recipe | QEMU / options | frames in REC | frames/host-s | clip check |
  |---|---|---|---|---|---|
  | sp0 | 4K 50p f2, W2=90 | cfx, thread=single (as before) | 366 | 4.1 (5.3 steady) | pass, dur 366 |
  | sp1 | 4K 50p f2, W2=90 | cfx, thread=multi | 4426 | 49.2 (= mcfps cap) | pass, dur 4426, 88.52 s |
  | sp11 | 4K 50p f2, W2=90 | speed tree, multi + cnt-no-bql + no -d | 4446 | 49.4 (cap) | pass, dur 4446, 88.92 s |
  | sd1 | 4K 25p SD c1, W2=60 | 11.1.3 tree, thread=multi | 1489 | 24.8 (cap) | pass, dur 1489, 59.56 s |
  | sd2 | 4K 25p SD c1, W2=60 | speed tree, multi + cnt-no-bql (-d on) | 1474 | 24.6 (cap) | pass, dur 1474, 58.96 s (audio 2948 packets, 2 per frame as in rsd3) |
  | sp10 | FHD 119.88p n1, W2=14 | cfx, thread=single | 82 | 5.9 | pass, dur 82 |
  | sp5, sp8 | FHD 119.88p n1, W2=14 | cfx, thread=multi | 1246, 1341 | 89, 96 | pass |
  | sp6 | FHD 119.88p n1, W2=14 | speed tree (PL330 patch), multi | 1490 | 106 | pass |
  | sp4, sp9 | FHD 119.88p n1, W2=14 | + x-cnt-no-bql | 1525, 1585 | 109, 113 | pass |
  | sp7 | FHD 119.88p n1, W2=14 | + no -d log | 1702 | 121.6 (cap 119.88; the stop lands ~0.2 s after the key) | pass, dur 1702 |

  So the clip is now as long as the REC time (the plugin's `mcfps` frames per host second is the limit; it was 4-6),
  but only in the opt-in `thread=multi` mode on snapshot loads, and not for FHD 119.88p takes longer than ~16 s
  (next bullet). With the default `thread=single` REC still runs at 3-6 frames per host second.
  Not tried: `-smp` other than 4 (a snapshot must be loaded with the CPU count it was saved with; a full boot with
  fewer CPUs hits the cpuset pinning, see Milestone 5), `tb-size` (no translation in the profile), plugin hook
  narrowing (plugin cost <0.2%), the ES ring copy path (plugin `hw_wr`, not in the profile).
- **New behaviour that real time exposes (FHD 119.88p, sp3, W2=90; sp2 is a mislabelled run, see below):** the
  camera stops REC by itself after ~16 s: encoder stop after 1916 frames (cmd 3 from the camera, before the stop
  key), but MEDIAPRO dur and the packets are 1878, and the MP4 is 67,193,335 bytes (one 64 MiB write unit +
  header), so the clip check fails (dur != encoder frames). [Correction, Milestone 14b: sp2 ran the FHD 119.88p
  mode with the 4K ES `mcsim_es.bin` (con.log `mcsim=`), not the FHD ES; it shows the same 1920 / 1878 /
  67,193,335 pattern, but the finding rests on sp3. Milestone 14b repeated it: r2b_lt30 (W2=30) gives an MP4
  byte-identical to sp3's (md5 192802036a1abba5fdd4e5c4e82d1a7c), while takes stopped by the key before ~16 s pass.] [Cause not traced: a second write unit that is never started, or a
  guest-side rate/buffer check; at 5 fps no run ever reached 1878 frames. 4K 50p wrote 3 units, 201 MB, in sp1/sp11.]
  Short FHD 119.88p takes (W2=14) pass.
- **Risk [assumption]: multi-threaded TCG.** Milestone 5 measured rootfs read corruption in 4 of 9 full boots with
  multi-threaded TCG (host-side race, not pinned). All runs here load a snapshot (boot already done). All 12
  multi-threaded runs of this track (sp1..sp9, sp11, sd1, sd2) have 0 SEGV/assert lines, but not every clip passed:
  sp2 and sp3 fail the clip check (the ~16 s FHD 119.88p stop above). A dozen runs is not a proof; keep
  thread=single for full boots and snapshot saves until the race is found. The 4 vCPU threads also need 4 host cores:
  under heavy host load the gain should shrink [not measured; the load values once written here (~19, ~7) were not
  logged].
- Integration (not done here, shared trees untouched): apply the two patches to `~/sony-fx2-qemu-cfx` (and
  11.1.3 for the PL330 one), rebuild, and pass `ACCEL="-accel tcg,thread=multi -global
  cortex-a35-arm-cpu.x-cnt-no-bql=on"` and `DBGOPT=""` (or edit the run scripts' `-accel tcg,thread=single` and
  `-d unimp,guest_errors`). Built and tested in the APFS clone `~/sony-fx2-qemu-speed`.

### Idle shutdown = the camera's Auto Power Off; second limit at ~900 s = osal pool leak (2026-12-02, shutdown track)
Work folder `~/fx2-work`, run folders `shut2`..`shut6`, `shutr1`, `shutc2`, `shutrsd` (the first menu run
was called `sd1`; the speed track later reused that folder name, so its screenshots are gone). This answers the
`scr0039_shutdown` / `[Master][Shutdown] factor:00000011` bullets of Milestones 12 and 13.
- **Cause (static, upm.ko and appFw):** upm.ko `is_APO_off_factor` = UPM factor 8 or 9. `k_upm_mss_apo_cb` (upm.ko
  0x1006d8) sends notify 0x920141 with factor 8 when the MSS timer request with id 2 expires (MSS fire message
  0x920205, id in the low 12 bits) and the Backup value 0x920000 (an APO-disable flag) is 0. appFw
  `infra_wrapper_upm::detail::mss_add_request_apo` (Ghidra 0x3a3ffa0) adds request id 2 with a timeout in seconds taken
  from the Power Save Start Time setting: 1 -> 1800, 2 -> 300, 3 -> 120, 4 -> 60, 5 -> 20, 6 -> 10, 8 -> 15, 9 -> 30,
  10 -> 180, 11 -> 600, 0 -> no request. appFw maps factor 8 to model factor 0x11 (table 0x56bf2b0), the logged
  `factor:00000011`. So the idle shutdown is a real camera feature (power-off after the Power Save Start Time), not an
  emulation gap.
- **[Correction, Milestone 14b]** The folder `~/fx2-work/shut2` holds the speed track's run sd2 (it reused the name;
  see `shut2/README.txt`); the shutdown track's own shut2 files, `xbk13.bin` included, are lost. The page, values,
  dialog and byte change in the next bullet were re-made in run r2_shut2 (Milestone 14b), with one difference: in
  r2_shut2 the confirm step changed 3 other bytes, not 6. The "873 s" and "menu closed at 340 s" values of shut2
  below cannot be re-checked; r2_shut2 gave no shutdown and an oom at 882.3 s.
- **Menu (measured, run shut2 on f2; re-made in r2_shut2):** Setup > Power Setting Option (keys `MLUUURLDDDDDDDDR`, page 56/61): Monitor Off =
  Does not turn OFF, **Power Save Start Time = 1 Min**, Power Save by Monitor = Does Not Link, Auto Power OFF Temp. =
  High. List: Off, 30 Min, 5 Min, 2 Min, 1 Min, 10 Sec. Picking Off (`DEUUUUE`) opens dialog `dlg_uud018` (not drawn
  on the GPE surface); `U.E` confirms it (a plain `E` or `M` does not). Backup RAM byte 0x91e02 goes 4 -> 0 (4 = the
  1 Min enum of the table above); `firmware/Backup.bin` and the c1/f2/n1 backups have 4 there. [The other 6 changed
  bytes look like counters; not checked.]
- The old shutdown times fit a 60 s timer reloaded by some event: c1 +67 s, f2 +107 s after the load, n1 +37 s
  [inference: the f2 pcie_n removal at ~+35 s or a key reloads it; the reload senders (0x920204) were not traced]. No
  shutdown came while the menu was open.
- **With Off** (shut2: f2, set through the menu, menu closed at 340 s uptime): no shutdown up to 873 s (+711 s after
  the load, +533 s after closing the menu); then the guest hung (next bullets).
- **New snapshots with Power Save Start Time = Off** (c1/f2/n1 unchanged; [Milestone 14b: `shut2/xbk13.bin` is lost;
  `snaps/f3/backup.bin` has byte 0x91e02 = 0 and differs from r2_shut2's final Backup RAM `bk33.bin` in 2 bytes]): **f3** = `BACKUP_SRC=<shut2/xbk13.bin>
  PA2=",lset=35f04/b9005281/x1=640" ./snap_cfa.sh save f3` (the camera's own Backup RAM after the change, kept in
  shut2; mounted 124 s, movie ready 14 s later, VM clock 2:37.6, lset hit 1). **c2** = `FX2_QEMU_DIR=~/sony-fx2-qemu-cfx
  BACKUP_SRC=bk_psave_off.bin ./snap_shut.sh save c2` (`bk_psave_off.bin` = `firmware/Backup.bin` with only byte
  0x91e02 set to 0; `snap_shut.sh` = snap.sh with BACKUP_SRC, harness copy; boot 86 s, movie ready 110 s later, VM
  clock 3:36.0). Both menus show Off (shut6 `x1.png`, shutc2 `x16.png`), so the one-byte edit is accepted.
- **Second limit: oom at ~900 s uptime.** shut2 and shut3 (f3, no key) logged `[K]****** uipc_stat_kernel.txt
  Created.` at 873 s and 899 s. The file (read from guest RAM) starts `oom triggered by qid:0x80920871` (UPM framework
  core queue); after it the vCPUs spin in the kernel (sampled PCs, ticket-lock pattern) and nothing more is printed.
  osal's shared "normal vblock" pool (osal_uipc `vpool`, .bss +0x3d00, at 0xffffff80005d7700 in these snapshots; +0x20
  size 0x80000, +0x30 free bytes, +0x34 low-water mark) read with HMP `x` every 55 s: shut3 446,720 -> 172,672 free
  bytes between 218 s and 659 s uptime. Cause: one-way messages to 0x9281074e with source 0x8280074d (a static queue
  id, so `sink=` skips them and `user=on` does not answer them) are passed to the transport, which keeps them (plugin
  summary at 899 s: `passed dst=9281074e x3824`), about one per av-cam cmd 0x2001 request: 2,138 requests in the
  441 s window x 128 bytes = 273,664 bytes vs 274,048 measured. A first try that sent the requester's free of each
  echo back to 0x9281074e (shut4, shut5) changed nothing (128.2 bytes lost per request) and was removed.
- **Fix: plugin option `sinkpass=<qid>[:<qid>...]`** (defaults unchanged): messages to these queues that would be
  passed are freed with `osal_free_msg(<qid>)` instead. Nothing answered them before, so no reply changes. shut6 (f3,
  `,sinkpass=9281074e`, plugin `~/fx2-work/build_shutdown/libcp.dylib`, cfx binary, no key after the load): free bytes
  0x78400 +- 0x380 from 214 s to 1059 s uptime, no `scr0039_shutdown`, no oom, MENU at 1076 s (+918 s after the load)
  opened the menu. shutc2 (c2 on SD, same plugin and option): free 0x754c0..0x75ac0 from 276 s to 872 s, no shutdown,
  no oom, menu opened at 916 s (+700 s).
- **Regressions:** shutr1 (f3, `W2=60 W3=120`, menu_extra04.txt + `,sinkpass=9281074e`, cfx binary):
  `AVC140_3840_2160_H422P@L51` dur 625; h264 High yuv420p 25/1, 625 packets; pcm_s16be 1250; rtmd 625; 0/0 error
  lines; "encoder stop after 625 frames". shutrsd (c2, the rsd3 command, main-tree binary, shared plugin without
  sinkpass): dur 75, 75 packets, 0/0, encoder stop after 75.
- Use f3 / c2 instead of f2 / c1 when a run idles more than ~60 s, and add `,sinkpass=9281074e` to runs that go past
  ~800 s uptime. Not done: an NTSC snapshot with Off (n1 still has 1 Min), sinkpass in the shared
  `libcp_responder_cur.dylib` and the documented run lines, HS/S-I/FHD regressions on f3. [Not traced: what the
  0x8280074d messages carry and whether the real companion answers them; why av-cam sends cmd 0x2001 ~5 times a
  second; whether Auto Power Off reacts to the APO-disable Backup flag 0x920000 on this body.]

### The REC time code display is a companion widget; plugin stand-in `cpwidget=` (2026-12-02, open issue (d))
- **Who draws it (static, firmware binaries in the repo):** appFw draws no counter or time code on its own surface.
  `view_mp_tcub` (like the other `mp_*` views: AF window, tracking frame, ISO, shutter speed) only sends settings:
  `view_mp_tcub::send_to_mp_distributor` (appFw.so 0x1c51970) stores a 28-byte block of type 0x14 in the mp
  distributor table (0x1bca6d0), and 0x1bca780 sends the whole table ({u32 0, u32 total}, then {u32 type, u32 size,
  data} entries) to the companion queue 0x9088076b with `osal_snd_msg`. The block has no digits: word +0x14 is the
  display type 0/1/2 (appFw's `tc_ub_disp_setting`, through `translator_mp_tcub` 0x2839478 and the switch in
  0x1c51970) or 3 = hidden. The digits come from the companion: cpapp-b.bin (`AppFw-CP_191H`, nflasha8) has
  `CP_Distributor::receive`, `cpActTcubWidgetService` / `cpActTcubRemoteSendWidgetService`, the TC generator
  (`[TC]:SET_TIMECODE_REGEN_TC`, `..._REC_START_TRIG`, `..._COUNTER_RESET`, `..._DispTypeDurOrCnt`) and its own OSD
  (`FbManager`, `pGOsdPinIF ... mix buffer`, `UpdateOSD 15:Panel 16:EVF 17:HDMI`), so the CP draws the widget on its
  own plane and mixes it with the main OSD in its display output. The emulator has no companion (the plugin answers
  its messages) and dumps only the main GPE surface, so nothing ever drew the value. Not a missing input on the
  main SoC side: the REC screen already got everything appFw sends.
- **Display type in these snapshots = TC:** run ct1 logs one block `00000001 00000001 00000000 00000000 00000001`,
  type 1, and the ulog has `tc_ub_disp[1]`. appFw.so lists `VAL_setting_tc_ub_disp_setting_TC_UB_DISP_SETTING_COUNTER`,
  `_TC`, `_U_BIT` in that order, so 1 = TC [inference from the string order]. [Milestone 14b, static
  (`notes/m14_static_followups.md`): the code maps setting 0/1/2 through the translator (0x2739478 objdump) and the
  view (0x1b51970 objdump) back to block type 0/1/2, so type = setting value; the names COUNTER/TC/U_BIT/PRM_ALL for
  0..3 come from appFw's enum name table, not from code; that translator +0x30 and view +0x2a8 are the same field
  rests on the shared layout (offset 0x278) [inference].] At REC appFw sends
  `sys_set_timecode_regen_tc h:m:s:f 0:0:0:0` (ulog).
- **Stand-in (plugin, opt-in `cpwidget=<file>`, defaults unchanged):** keeps the last type 0x14 block from messages
  to 0x9088076b and writes a 640x480 RGBA4444 plane (the GPE surface format, alpha 0 = transparent) whenever the text
  changes: type 0 `H:MM:SS`, type 1 `HH:MM:SS:FF`, type 2 `00 00 00 00`, 3 or no block = empty.
  `tools/gpe_surface_png.py --cp <plane>` lays it over the surface. [assumption] The value is the mcsim frame count of
  the current/last clip / mcfps (the CP counts the frames it records, cpapp-b `rec_frame_cnt`); TC starts at
  00:00:00:00 at each REC (the regen value above; a second clip on the same card would continue from the last TC on
  a real camera [not modelled]) with the frame field in 25/30 units for 50/100 and 60/120 rates. [not traced]
  Position, font and colours are the plugin's own (5x7 digits x3, white with a black edge, centred at x 320, y 350),
  not cpapp-b's `widget_layout` / glyphs. This is an emulator overlay, not the camera's rendering.
- **Run ct1** (snapshot f3, cfx binary per con.log line 1, my plugin build `~/fx2-work/build_counter/libcp.dylib`,
  `PLUG=... W2=60 W3=120 MAX=600 DT=5 ./snap_menu_counter.sh f3 ct1 "" "<opts h422_l51>,sinkpass=9281074e,cpwidget=$HOME/fx2-work/ct1/cpw.raw"`):
  the TC advances during REC: +5 s `00:00:01:12`, +10 s `00:00:02:07`, +40 s `00:00:07:02`, +60 s `00:00:10:03`
  (about 5 frames per host second, single-threaded TCG); last value `00:00:10:09` at frame 259 = "encoder stop after
  259 frames". Clip check: `AVC140_3840_2160_H422P@L51` dur 259; h264 High 4:2:2 yuv422p10le 3840x2160 25/1, 259
  packets; pcm_s16be 518; rtmd 259; 0/0 error lines; avcc_check exit 0. Saved:
  `artifacts/qemu-fx2/clips/2026-12-02-counter-4k-25p-140m-422/` (MP4, XML, JPG, the two REC screenshots
  `rec-plus5s-tc-00-00-01-12.png` / `rec-plus40s-tc-00-00-07-02.png`, verify.txt, cpwidget.txt).
- Not done: the Counter (type 0) and U-Bit displays were not selected in the menu (rendering only, untested); no
  hidden (type 3) block was seen, so hiding under menus is untested; the real camera's TC widget position.

### Recording-mode table: every offered format x region x rate (2026-12-02, modes track)
Work folder `~/fx2-work`, run folders `mo_*` (each has `verify.txt`, `con.log`, `cp.log`, `k<n>.raw`; card
copies deleted after saving), scripts `modes/run.sh`, `modes/save.sh`, `modes/shots.sh` (harness copies `modes_*.sh`),
option files `modes/o_*.txt`, ES files `es_modes/`. Plugin = the shared `libcp_responder_cur.dylib` (no plugin or
QEMU change in this track). All runs: one at a time, `-accel tcg,thread=single`, con.log line 1 =
`~/sony-fx2-qemu-cfx/build/qemu-system-aarch64`, `mcahead=40` and `mcthm=thm/main.jpg@thm/small.jpg`.
NTSC = snapshot n1 with `snap_menu.sh`, `SETTLE=3`; PAL CFexpress = f2 with `snap_menu_w3.sh`; PAL SD = c1 with
`SD=1 snap_menu_w3_sd.sh`; W2=30-40, W3=150 (SD 120), MAX=600-700.
- **Clip check, every new clip below:** `verify_clip.sh` 0 video and 0 audio error lines; MEDIAPRO dur = video
  packets = rtmd packets = plugin "mcsim encoder stop after N frames"; M01 captureFps = the selected rate;
  `C0001T01.JPG` mjpeg 1280x720 yuvj422p, 0 error lines; `avcc_check.py` / `hvcc_check.py` against the ES used exit 0
  with profile, constraint, level, chroma and bit depths equal (hvcC: header bytes equal to the SPS profile_tier_level
  and arrays equal to the ES) [Milestone 14b: the hvcc_check.py used in this track always exited 0; every HS clip of
  this table was re-checked with the fixed script (Milestone 14 exit status plus the Milestone 14b SPS chroma/bit-depth
  comparison) and exits 0]; first frame flat gray (signalstats YAVG 512 at 10-bit, 128 at 8-bit) by design. ffmpeg outputs N-1
  frames for long-GOP clips (edit list, as before; HEVC 50p N-2) and all N for S-I. Each folder has MP4, M01,
  MEDIAPRO, JPG, frame0.png, verify.txt and `menu_setting.png` (the Movie Settings page just before REC).
- **The selected setting is proven by the screenshot, not the file:** videoType carries the bitrate only for the
  XAVC S 4:2:2 modes (`AVC140_`, `AVC100_`, `AVC200_`, `AVC50_`); XAVC S 4:2:0 (`AVC_3840_2160_HP@L51` for both 100M
  and 60M), HS (`HEVC_..._M42210P` / `M10P`) and S-I have no bitrate in MEDIAPRO or M01, and the stand-in stream has
  the same size at every bitrate (no real encoder).
- **Table** (CF = CFexpress f2, VPG200 by `lset=` policy; clip folder = `artifacts/qemu-fx2/clips/2026-12-02-<x>/`;
  "offered" = in the camera's list on a screenshot, not recorded; menu list screenshots in `2026-12-02-menu-lists/`):

| Format | Region | Rate | Record Setting (list order) | Result |
|---|---|---|---|---|
| XAVC HS 4K | PAL CF | 50p only (Rec Frame Rate gray, caution `dlt04` "Cannot change when set to PAL") | 200M 4:2:2 10bit | `hs-cfexpress/50p-200m-422` (earlier, hs3) |
| | | | 150M 4:2:0 10bit | `hs-cfexpress/50p-150m-420` (earlier, hs4) |
| | | | 100M 4:2:2 10bit | `hs-4k-50p-100m-422` (mo_phs100) |
| | | | 75M 4:2:0 10bit | `hs-4k-50p-75m-420` (mo_phs75) |
| | | | 45M 4:2:0 10bit | `hs-4k-50p-45m-420` (mo_phs45) |
| XAVC HS 4K | PAL SD (c1) | 50p only (same caution) | 200M 4:2:2 10bit | `hs-4k-50p-200m-422-sd` (mo_sdhs2, cfx binary): **not refused** |
| | PAL SD (c2) | | 150M 4:2:0 10bit | `r3-sd-pal-hs-4k-50p-150m-420` (r3u_c2_hs420, cfx; Milestone 14c) |
| | PAL SD (c2) | | 100M 4:2:2 10bit | [Milestone 14d: `r4-sd-pal-hs-4k-50p-100m-422` (r4b_c2_hs100, cfx), md5 1d5fb0354394447a3ecbe4f91cbd130c; ffmpeg decodes 189 of 191, the known HEVC edit list] |
| XAVC HS 4K | NTSC | list 59.94p, 23.98p | 59.94p: 200M 4:2:2 (default), 150M 4:2:0, 100M 4:2:2, 75M 4:2:0, 45M 4:2:0 | 200M: `hs-4k-5994p-200m-422-ntsc` (mo_nhs60); [Milestone 14c: 100M 4:2:2 `r3-ntsc-hs-4k-5994p-100m-422` (r3s_nhs60_100), 75M `r3-ntsc-hs-4k-5994p-75m-420` (r3s_nhs60_75), 45M `r3-ntsc-hs-4k-5994p-45m-420` (r3s_nhs60_45); 150M: Milestone 14b Runs C `r2-ntsc-hs-4k-5994p-150m-420`] |
| | | | 23.98p: 100M 4:2:2 (default), 100M 4:2:0, 50M 4:2:2, 50M 4:2:0, 30M 4:2:0 (all 10bit) | 100M 4:2:2: `hs-4k-2398p-100m-422-ntsc` (mo_nhs24b); [Milestone 14c: 100M 4:2:0 `r3-ntsc-hs-4k-2398p-100m-420` (r3s_nhs24_100), 50M 4:2:2 `r3-ntsc-hs-4k-2398p-50m-422` (r3s_nhs24_50h), 50M 4:2:0 `r3-ntsc-hs-4k-2398p-50m-420` (r3s_nhs24_50), 30M `r3-ntsc-hs-4k-2398p-30m-420` (r3s_nhs24_30)] |
| XAVC HS 4K | NTSC SD (ns1) | 59.94p | 200M 4:2:2 10bit | [Milestone 14d: `r4-sd-ntsc-hs-4k-5994p-200m-422` (r4b_ns1_hs60, main binary), md5 472d1aaee350dde77bef81093ca59c5b; ffmpeg decodes 291 of 293] |
| XAVC S 4K | PAL CF | list 50p, 25p | 50p: 200M 4:2:2 10bit, 150M 4:2:0 8bit | `match-4k-50p-200m-422` (earlier); `4k-50p-150m-420` (mo_p4k50b) |
| | | | 25p: 140M 4:2:2 10bit, 100M 4:2:0 8bit, 60M 4:2:0 8bit | `match-4k-25p-140m-422` (earlier); `4k-25p-100m-420` (mo_p4k25b); `4k-25p-60m-420` (mo_p4k25c) |
| XAVC S 4K | PAL SD (c2) | 50p | 150M 4:2:0 8bit | [Milestone 14d: `r4-sd-pal-4k-50p-150m-420` (r4b_c2_4k50, cfx), md5 fdd7fa92e2a797b9ab17cff0ce711cdb] |
| XAVC S 4K | NTSC | list 59.94p, 29.97p, 23.98p | 59.94p: 200M 4:2:2 (default; list not opened) [Milestone 14c: list = 200M 4:2:2 10bit, 150M 4:2:0 8bit (r3s_n4k60_list)] | `4k-5994p-ntsc` (earlier, 4:2:0 ES: avcC/SPS mismatch, not re-run); [Milestone 14c: 200M 4:2:2 `r3-n2-ntsc-4k-5994p-200m-422` (r3_n2_4k60), 150M 4:2:0 `r3-ntsc-4k-5994p-150m-420` (r3s_n4k60_150)] |
| | | | 29.97p: 140M 4:2:2 10bit (default), 100M 4:2:0 8bit, 60M 4:2:0 8bit | 140M: `4k-2997p-140m-422-ntsc` (mo_n4k30); [100M: Milestone 14b Runs C `r2-ntsc-4k-2997p-100m-420`; Milestone 14c: 60M `r3-ntsc-4k-2997p-60m-420` (r3s_n4k30_60); 140M again in `r3-tc-type0-duration-ntsc-4k-2997p-140m-422` (r3u_tc0) and `r3-tc-type2-ubit-ntsc-4k-2997p-140m-422` (r3u_tc2)]; [Milestone 14d full boot, NTSC SD, no snapshot: 140M `r4-fb-cfx-ntsc-sd-4k-2997p-140m-422` (r4_fb_ntsc5, cfx), md5 b5d03825ac518c443ba150b0357783bd] |
| | | | 23.98p: 100M 4:2:2 10bit (default), 100M 4:2:0 8bit, 60M 4:2:0 8bit | 100M 4:2:2: `4k-2398p-100m-422-ntsc` (mo_n4k24); [Milestone 14c: 100M 4:2:0 `r3-ntsc-4k-2398p-100m-420` (r3s_n4k24_100), 60M `r3-ntsc-4k-2398p-60m-420` (r3s_n4k24_60)] |
| XAVC S HD | PAL CF | list 50p, 25p, 100p | 100p: 100M 4:2:0, 60M 4:2:0 (8bit) | 100M: `fhd-100p-100m-420-thm` (mo_pfh100; replaces fh100, which had no thumbnail); 60M offered |
| | | | 50p: 50M 4:2:2 10bit, 50M 4:2:0 8bit, 25M 4:2:0 8bit | `match-fhd-50p-50m-422` (earlier); `fhd-50p-50m-420-thm` (mo_pfh50; replaces fh50); 25M offered |
| | | | 25p: 50M 4:2:2 10bit, 50M 4:2:0 8bit, 16M 4:2:0 8bit | 50M 4:2:0: `match-fhd-25p-50m-420` (earlier, already has a decoding thumbnail, so no re-run); [50M 4:2:2: Milestone 14b Runs C `r2-fhd-25p-50m-422`; Milestone 14c: 16M `r3-fhd-25p-16m-420` (r3s_pfh25_16, snapshot f3)] |
| XAVC S HD | PAL SD (c2) | 50p | 50M 4:2:2 10bit | `r3-sd-pal-fhd-50p-50m-422` (r3u_c2_fh50, cfx; Milestone 14c) |
| XAVC S HD | PAL SD (c2) | 100p | 100M 4:2:0 8bit | [Milestone 14d: `r4-sd-pal-fhd-100p-100m-420` (r4b_c2_fh100, cfx), md5 305439b887c7f5a6eec7efa0edccdd8e] |
| XAVC S HD | NTSC | list 59.94p, 29.97p, 23.98p, 119.88p | 119.88p: 100M / 60M 4:2:0 | 100M: `fhd-11988p-ntsc` (earlier); [Milestone 14c: 60M `r3-ntsc-fhd-11988p-60m-420` (r3s_nfh120_60)] |
| | | | 59.94p: 50M 4:2:2 10bit, 50M 4:2:0 8bit, 25M 4:2:0 (no 16M: menu screenshot, `r3-runs2-menu-lists`) | 50M 4:2:0: `fhd-5994p-ntsc` (earlier; SPS L51 vs mode L42); [50M 4:2:2: Milestone 14b Runs C `r2-ntsc-fhd-5994p-50m-422`; Milestone 14c: 25M `r3-ntsc-fhd-5994p-25m-420` (r3s_nfh60_25)] |
| | | | 29.97p: 50M 4:2:2 10bit, 50M 4:2:0 8bit (kept from 119.88p), 16M 4:2:0 | 50M 4:2:0: `fhd-2997p-50m-420-ntsc` (mo_nfh30); [Milestone 14c: 50M 4:2:2 `r3-ntsc-fhd-2997p-50m-422` (r3s_nfh30_422), 16M `r3-ntsc-fhd-2997p-16m-420` (r3s_nfh30_16)] |
| | | | 23.98p: 50M 4:2:2 10bit, 50M 4:2:0 8bit (kept) | 50M 4:2:0: `fhd-2398p-50m-420-ntsc` (mo_nfh24); [Milestone 14c: 50M 4:2:2 `r3-ntsc-fhd-2398p-50m-422` (r3s_nfh24_422)] |
| XAVC S HD | NTSC SD (ns1) | 59.94p | 50M 4:2:2 10bit | `r3-sd-ntsc-fhd-5994p-50m-422` (r3u_ns1_fh60, main binary; Milestone 14c) |
| XAVC S-I 4K | PAL CF | list 50p, 25p | fixed: 50p 500M 4:2:2 10bit, 25p 250M | 50p: `si-4k-50p-500m-422` (mo_psi50); 25p: `si-cfexpress` (earlier, no mcthm) |
| XAVC S-I 4K | PAL SD | | | refused at selection (`dlg_rec_246_slot1`, earlier run ms1); [Milestone 14d: same dialog at selection, r4b_c2_si4k, screenshots `r4-sd-pal-si-4k-v90-dialog`; closeout Task A ltrace r4z_c2_si4k_rc: RateCheck type 4, codec 0x9, 600 against 240 refuses] |
| XAVC S-I 4K | NTSC | list 59.94p, 29.97p, 23.98p | fixed: 600M / 300M / 240M 4:2:2 10bit | `si-4k-5994p-600m-422-ntsc` (mo_nsi60), `si-4k-2997p-300m-422-ntsc` (mo_nsi30b), `si-4k-2398p-240m-422-ntsc` (mo_nsi24) |
| XAVC S-I HD, S-I DCI 4K | both | not checked | | not checked here; Milestone 14b recorded S-I HD PAL 50p/25p and NTSC 59.94p, and found S-I DCI 4K offered but not reachable (needs a reboot into 24.00p) |
| XAVC S-I HD | NTSC CF (n2) | 29.97p, 23.98p | fixed (menu: 111M / 89M) | `r3-ntsc-si-hd-2997p-111m-422` (r3s_nsihd30), `r3-ntsc-si-hd-2398p-89m-422` (r3s_nsihd24) (Milestone 14c) |
| XAVC S-I HD | PAL SD (c2) | 50p | | refused at REC (`dlg_rec_246_slot1`, r3u_c2_sihd50; Milestone 14c); [Milestone 14d: RateCheck type 4 compares 600 with the card's 240 and refuses, ltrace r4c_c2_sihd] |
| XAVC S-I DCI 4K | PAL CF (d2) | 24.00p | | boots into D-4K movie mode; REC writes no clip (Milestone 14c Runs 3; why: Milestone 14d Runs C 3, run 0xf6 never ends) |
| XAVC S-I DCI 4K | NTSC CF (n2) | 24.00p (needs a reboot) | | [Milestone 14d: r4b_ndci, confirming the reboot gives `dlg_set112_002 -> scr0039_shutdown`, then nothing; screenshots `r4-ntsc-si-dci-4k-reboot-confirm`] |

- **Milestone 14c rows:** the rows and cells marked "Milestone 14c" are the 19 Runs 2 clips and the 5 Runs 3 clips
  (plus r3_n2_4k60 from Runs 1). Every one has a folder `artifacts/qemu-fx2/clips/2026-12-02-<name>/` and its md5 in
  the Milestone 14c tables. The Milestone 14b Runs C clips are named in brackets where they fill a cell.
- **Milestone 14d rows:** the cells marked "Milestone 14d" are the 6 round-4 Runs B results (4 clips, 2 screenshot
  folders), the r4_fb_ntsc5 full-boot clip and the r4c_c2_sihd ltrace. Clip folders are
  `artifacts/qemu-fx2/clips/2026-12-02-r4-<name>/`; each clip passed the round-4 pass rule (folder `pass.txt`).
- **4K 100p / 120p:** not offered by any 4K format in either region: XAVC S 4K (PAL 50/25, NTSC 59.94/29.97/23.98),
  XAVC HS 4K (PAL fixed 50p, NTSC 59.94/23.98), XAVC S-I 4K (PAL 50/25, NTSC 59.94/29.97/23.98). [Why HS 4K is held at
  50p in PAL and offers no 29.97p in NTSC was not traced; it may be the emulated state.]
- **New clips** (run, MEDIAPRO videoType, dur = packets = frames, MP4 md5):
  - mo_n4k30 `AVC140_3840_2160_H422P@L51` 173, 29.97p, High 4:2:2 30000/1001, audio 346 packets; c9fe89062bc378674aa924701d8663d3.
  - mo_n4k24 `AVC100_3840_2160_H422P@L51` 218, 23.98p, High 4:2:2 24000/1001, audio 436; 18c63f35b4b3586ce39375ed70d43694.
  - mo_nfh30 `AVC_1920_1080_HP@L41` 227, 29.97p, High 4:2:0; d102eeff3133e22618e68dae57afaf23.
  - mo_nfh24 `AVC_1920_1080_HP@L41` 172, 23.98p; 42d0ae890da5800d49ff119cee9af51d.
  - mo_nhs60 `HEVC_3840_2160_M42210P@L51HT` 190, 59.94p, Rext yuv422p10le; 677f21ad8551ebcbde7f1ddc9698145e.
  - mo_nhs24b `HEVC_3840_2160_M42210P@L5HT` 189, 23.98p. **Level 150 at 23.98p** (L5 = general_level_idc 150; the
    first try mo_nhs24 with the level-153 ES passed the clip check but its hvcC level 150 differed from the SPS, so it
    was re-run with `mcsim_es.py --hevc --422 --level 150`, `es_modes/h422_l150.bin`); 4ea1b739685ab56126fd661c22c00f2b.
  - mo_nsi60 `AVC_3840_2160_H422IP@L52` 577, 59.94p, High 4:2:2 Intra (ES `--si --level 52`); 2d2a19176f14421c7120e7651bd1cddd.
  - mo_nsi30b `AVC_3840_2160_H422IP@L51` 577, 29.97p; 8e050bc9faf64ab9d702e1e3d537c102.
  - mo_nsi24 `AVC_3840_2160_H422IP@L51` 542, 23.98p; ef1aea8107827ee0382fad9a0e6f946a.
  - mo_psi50 `AVC_3840_2160_H422IP@L52` 421, 50p (ES level 52); 053ed18919d417684775a24291dfca0d.
  - mo_phs100 `HEVC_3840_2160_M42210P@L51HT` 163, 50p; 64dd282df660dabf1805bab046ae4d6d.
  - mo_phs75 `HEVC_3840_2160_M10P@L51HT` 206, Main 10; 97d565fc60544e256e9067247c45bf42.
  - mo_phs45 `HEVC_3840_2160_M10P@L51HT` 171; 4489ac476e8e1fce4c2d8c14eba54f8a.
  - mo_sdhs2 (SD) `HEVC_3840_2160_M42210P@L51HT` 157, 50p, `mediaKind="AffordableMemoryCard"`; 27ddedeb76fb5c9bee400af8510f1ab7.
  - mo_p4k50b `AVC_3840_2160_HP@L52` 161, 50p, High 4:2:0 (ES `--level 52`); bdbe3a24a3dbdd766bcbd30124156f1d.
  - mo_p4k25b `AVC_3840_2160_HP@L51` 167, 25p (100M); c590c766aa01a93bdd2b12fce728a629.
  - mo_p4k25c `AVC_3840_2160_HP@L51` 162, 25p (60M); 2a944a5d5a36fd36ee7547dff3e9dd39.
  - mo_pfh100 `AVC_1920_1080_HP@L51` 169, 100p; 3da19e740d46e462f2a9d90b2e23975d.
  - mo_pfh50 `AVC_1920_1080_HP@L42` 161, 50p (ES `1920 1080 --level 42`); 24af55deebbe2509108ae531dde60ec7.
- **Measured mode levels added:** 4K 29.97p/23.98p XAVC S 51; FHD 29.97p/23.98p 41; S-I 4K 59.94p/50p 52, 29.97p/
  23.98p 51; HS 4K 23.98p 150 (L5), 59.94p 153 (L51); XAVC S 4K 50p 4:2:0 52, 25p 4:2:0 51.
- **Key strings** (letters as `nav.sh`; `.` = 5 s): File Format list = `MLLUUUUURRE.` (cursor starts on XAVC S 4K;
  `U` = HS 4K, `D` = S HD, `DD` = S-I 4K). HS adds dialog `dlg_etc051` ("A corresponding environment is required for
  playback of movies recorded in XAVC HS 4:2:2 10bit.") after the format and after picking any 4:2:2 setting: close
  it with `E.`. Then `DE.` = Movie Settings, `E.` = Rec Frame Rate list, `DE.` from the rate row = Record Setting list.
  Examples: NTSC 4K 23.98p `MLLUUUUURRE.E.DE.E.DE.DE.E.`; NTSC HS 23.98p `MLLUUUUURRE.U.E.E.DE.E.DE.DE.E.E.`; NTSC
  S-I 59.94p `.MLLUUUUURRE.DD.E.DE.E.UE.`; PAL HS 45M `MLLUUUUURRE.U.E.E.DE.DE.DDDDE.`; PAL 4K 25p 60M
  `MLLUUUUURRE.E.DE.DE.DDE.`; exact strings per run in `<run>.out`.
- **S-I after a rate change needs the second encoder close answered:** the earlier S-I options (`si_opts.txt`,
  `mccomp ...@0:1:3`) left the second av-cam cmd 4 unanswered after a format plus rate change (mo_nsi30: cmd 4 left,
  EncOpen, cmd 4 left, no clip, then the idle `scr0039_shutdown`). With `@0:1:3:4` (as in menu_extra04.txt; files
  `modes/o_si51c4.txt`, `o_si52c4.txt`) every S-I run wrote its clip. Same cause as the "Encoder stand-in after a
  format change" bullet; option choice only, no plugin change.
- **XAVC HS on SD is allowed in this state:** HS 4K 200M 4:2:2 on c1 showed only `dlg_etc051` at the selection and
  recorded (mo_sdhs2). RateCheck probes at REC: media rate 0xf0 (240 Mbps), check type 2, result 0, InhBit 0 (CF f2:
  rate 0x640). [Assumption, not traced: the 240 Mbps comes from the emulated SD card's speed reply; a real UHS-I card
  may report less, and a real camera may then refuse HS 200M on it.] S-I (type 4) stays refused on SD (earlier ms1).
- **Failed / not kept:** mo_nsi30 (see above); mo_nhs24 (passed, hvcC level mismatch, superseded by mo_nhs24b);
  mo_sdhs_badkeys (an extra `E.` reopened the File Format list and `DE.` switched back to XAVC S 4K; no clip with
  W3=60; not analysed); mo_sf (PAL HD survey under high host load [load value not logged]: the MENU key's screen came late and every later key
  landed on the wrong screen; repeated as mo_sf2). Two S-I NTSC runs gave exactly 577 frames each (mo_nsi30b,
  mo_nsi60) [coincidence or a limit, not traced; dur = packets in both].
- **Not done:** the offered-but-unrecorded settings in the table (they differ from recorded ones only in bitrate or
  in a chroma/bit depth already recorded at another rate); XAVC S-I HD and S-I DCI 4K; re-recording the earlier
  `4k-5994p-ntsc` and `fhd-5994p-ntsc` clips with matching ES headers (`es_match/h422_l52.bin`; `mcsim_es.py <out>
  1920 1080 --422 --level 42`) and the S-I PAL 25p clip with a thumbnail; NTSC on SD. [Impossible in the emulator:
  real image content and real per-setting bitrates (no sensor, no hardware encoder; the stand-in stream is the same
  for every bitrate).]

## Milestone 14: finishing pass (2026-12-02)
Integration of the four parallel tracks (header, shutdown, speed, counter; the modes track changed no code), then one
regression matrix on the final build. Work folder `~/fx2-work`, run folders `x_*` (each has `verify.txt`,
`con.log`, `cp.log`, `<tag>.out`, `r<n>.raw` / `c<n>.raw` / `rec<n>.png` = surface, cpwidget plane and both composed
every 5 s of REC), scripts `snap_menu_m14.sh`, `m14/run.sh`, `m14/queue.sh`, `m14/queue_speed.sh`, `m14/save.sh`
(harness copies `snap_menu_m14.sh`, `m14_*.sh`, README entry). Nothing committed, no branch switched.

### Fixes integrated, with evidence
- **Plugin `plugins/cp_responder.c`:** diffed as a whole against the copy from before the tracks
  (`~/fx2-work/cp_responder.c.before_mcthm`): the changes are `mcthm=` and the 1001 audio formula (frame-rate work),
  `sinkpass=` (shutdown track: header doc, globals, one check in the pass branch of `on_public_blr`, parser) and
  `cpwidget=` (counter track: header doc, `cpw_parse` / `cpw_update` block, one call in `on_public_blr`, parser).
  They touch separate code; every new behaviour is behind its own option, so the defaults are unchanged. One change
  here: the `cpwidget=` call now runs after `g_mutex_lock(&lock)` (it was before it, marked as a shortcut), because
  `cpw_tcub` / `cpw_last` / the log are shared between vCPUs once multi-threaded TCG is used; [superseded by Milestone 14b fix 2] `cpw_parse` /
  `cpw_update` take no lock themselves. `plugins/build.sh`: 0 warnings. Installed as
  `~/fx2-work/libcp_responder_cur.dylib` (rm + cp, md5 f01d55a82be95dece7919aca01699042); pre-M14 source kept as
  `~/fx2-work/cp_responder.c.before_m14`.
- **`tools/mcsim_es.py`:** default, `--intra`, `--si`, `--hevc`, `--hevc --422`, `1920 1080` and `--422 --level 51`
  outputs regenerated and byte-equal (`cmp`) to `mcsim_es.bin`, `esi/mcsim_es_intra.bin`, `esi422/mcsim_es_si.bin`,
  `eshevc/h420.bin`, `eshevc/h422.bin`, `esfhd/mcsim_fhd.bin`, `es_match/h422_l51.bin`; an output name `--help`
  prints the usage and creates no file.
- **Speed patches in both QEMU trees:** `qemu-v11.1.3-pl330-mfifo-tag-count.patch` (FIFO contents identical by
  construction, 2,000,000-operation standalone test, vmstate format unchanged) and `qemu-v11.1.3-arm-cnt-no-bql.patch`
  (an opt-in CPU property, off by default) applied with `git apply` to `~/sony-fx2-qemu-cfx` and
  `~/sony-fx2-qemu-11.1.3`. Afterwards `hw/dma/pl330.c`, `hw/arm/sony_fx2.c` (= `qemu-overlay/hw/arm/sony_fx2.c`) and
  the five `target/arm` files have the same md5 in cfx, 11.1.3 and the speed clone. A fresh `setup-qemu.sh` (glob
  order: dmaend-flush, mfifo-per-channel, mfifo-tag-count, wmb-flush) gives the same pl330.c (checked from the
  pristine file). Both rebuilt with `ninja`, 0 warnings; new binaries md5 cfx 055a736602bfe666552190ebaa1a819f, 11.1.3
  44745a1e4931005ab3b483a32101ee9f (the old ones are kept in `~/fx2-work/qemu_bin_before_m14/`). Every regression run
  below loads c1, f2 or n1 with the new binaries, so the existing snapshots still load. [assumption] The PL330 patch
  does not change guest-visible behaviour; the evidence is the standalone FIFO test, these snapshot runs and the two
  Milestone 14b full boots (thread=single, both trees), not a proof.
- **Speed options are not made the default.** `-accel tcg,thread=multi` is not behaviour-neutral (Milestone 5: rootfs
  read corruption in 4 of 9 multi-threaded full boots, cause not found) and `x-cnt-no-bql` only matters with it;
  dropping `-d unimp,guest_errors` loses diagnostics. The run scripts keep `thread=single` and `-d`; speed mode is
  opt-in: `snap_menu_m14.sh` with `ACCEL="-accel tcg,thread=multi -global cortex-a35-arm-cpu.x-cnt-no-bql=on"
  DBGOPT=""` (snapshot loads only; keep thread=single for full boots and snapshot saves).
- **Standard options:** new `menu_extra14.txt` = `menu_extra04.txt` with `mcsim=es_match/h422_l51.bin` (matches the
  default 4K 25p 140M 4:2:2 mode) plus `mcahead=40`, `mcthm=` and `sinkpass=9281074e` (the ~900 s oom fix, shutdown
  section). `cpwidget=` needs a per-run file, so `m14/run.sh` adds `,sinkpass=9281074e,cpwidget=<run>/cpw.raw` to
  every run. Every run below therefore had sinkpass on (`cp.log`: `sinkpass dst=9281074e src=8280074d freed instead
  of passed`) and drew the TC overlay.
- **`harness/hvcc_check.py`** now exits 1 unless the hvcC arrays and profile_tier_level bytes match the ES (before it
  always exited 0, so "exit 0" meant nothing for HS); checked: x_hs422 / x_hs420 exit 0, the 4:2:2 clip against the
  4:2:0 ES exits 1.

### Regression matrix (final build)
All runs one at a time; plugin = the installed `libcp_responder_cur.dylib`; binary = con.log line 1 (cfx =
`~/sony-fx2-qemu-cfx/build/qemu-system-aarch64`, main = `~/sony-fx2-qemu-11.1.3/build/...`);
`-accel tcg,thread=single` unless marked speed. Every row: `ffmpeg -v error ... -map 0:v` and `-map 0:a` 0 lines
each; MEDIAPRO dur = video packets = rtmd packets = plugin "mcsim encoder stop after N frames"; M01 captureFps = the
rate; thumbnail `C0001T01.JPG` mjpeg 1280x720 yuvj422p, `ffmpeg -v error` 0 lines; avcC/hvcC == SPS check exit 0
(`avcc_check.py` / `hvcc_check.py` against the ES used); first frame flat gray (YAVG 512 at 10-bit, 128 at 8-bit) by
design; 0 SEGV/assert and 0 `PCIe:STALL` lines; a REC screenshot with the TC overlay. ffmpeg outputs N-1 frames
(N-2 for HS 50p, N for S-I): the edit list, as before. Images are gray by design (no sensor, no real encoder).
Clips: `artifacts/qemu-fx2/clips/2026-12-02-m14-<name>/` (MP4, M01, MEDIAPRO, JPG, frame0.png, verify.txt,
`rec-plus<s>s-tc-<TC>.png`).

| Mode | Run (snap) | Bin | ES | MEDIAPRO videoType | ffprobe video | Packets v/a/rtmd | Err v/a | MP4 md5 | Before -> now (frames, W2) |
|---|---|---|---|---|---|---|---|---|---|
| SD 4K 25p 140M 4:2:2 | x_sd25 (c1, SD=1) | main | es_match/h422_l51 | AVC140_3840_2160_H422P@L51 | h264 High 4:2:2 yuv422p10le 3840x2160 25/1 | 315/630/315 | 0/0 | 53628029624ad087b59e7abbd995e203 | (rsd3 157 in 20 s) -> 315 in 60 s, 5.25/s |
| CF 4K 25p 140M 4:2:2 | x_cf25 (f2) | cfx | es_match/h422_l51 | AVC140_3840_2160_H422P@L51 | h264 High 4:2:2 yuv422p10le 3840x2160 25/1 | 260/520/260 | 0/0 | 8c9d64e64f76f0098e0ccd843697317e | m4k25 236 -> 260 (60 s), 4.33/s |
| CF 4K 50p 200M 4:2:2 | x_cf50 (f2) | cfx | es_match/h422_l52 | AVC200_3840_2160_H422P@L52 | h264 High 4:2:2 yuv422p10le 50/1 | 432/432/432 | 0/0 | 9d79ee4be85e650abb9a8c58530a1166 | m4k50 370 -> 432 (90 s), 4.80/s |
| S-I 4K 25p 250M | x_si25 (f2) | cfx | esi422/mcsim_es_si | AVC_3840_2160_H422IP@L51 | h264 High 4:2:2 Intra yuv422p10le 25/1 | 590/1131/590 | 0/0 | 299a44ac0ab754a932728aab7218e75c | rgsi 446 -> 590 (30 s), 19.7/s; first S-I PAL 25p clip with a thumbnail |
| HS 4K 50p 200M 4:2:2 | x_hs422 (f2) | cfx | eshevc/h422 | HEVC_3840_2160_M42210P@L51HT | hevc Rext yuv422p10le 50/1 | 193/193/193 | 0/0 | 4c3ba71092483015f99cac116919f45e | hs3 171 -> 193 (40 s), 4.82/s |
| HS 4K 50p 150M 4:2:0 | x_hs420 (f2) | cfx | eshevc/h420 | HEVC_3840_2160_M10P@L51HT | hevc Main 10 yuv420p10le 50/1 | 171/171/171 | 0/0 | 5acc0b41083d2d075eab0f584bd0510c | hs4 170 -> 171 (40 s), 4.27/s |
| FHD 100p 100M 4:2:0 | x_fh100 (f2) | cfx | esfhd/mcsim_fhd (L51) | AVC_1920_1080_HP@L51 | h264 High yuv420p 1920x1080 100/1 | 383/383/383 | 0/0 | 5a2ce6ebce42fb835c7f1c61255728bf | fh100 352 -> 383 (90 s), 4.25/s |
| FHD 50p 50M 4:2:0 | x_fh50 (f2) | cfx | es_modes/fhd420_l42 | AVC_1920_1080_HP@L42 | h264 High yuv420p 50/1 | 465/465/465 | 0/0 | 9b454b5d7a4e046d5fafe1520aabde2e | fh50 477 -> 465 (90 s), 5.16/s |
| FHD 50p 50M 4:2:2 (header-matched) | x_fh50m (f2) | cfx | es_match/fhd422_l42 | AVC50_1920_1080_H422P@L42 | h264 High 4:2:2 yuv422p10le 50/1 | 377/377/377 | 0/0 | d202fad93b843efc01f73ce31fb8e4c7 | mfhd50 389 -> 377 (90 s), 4.18/s |
| FHD 25p 50M 4:2:0 | x_fh25 (f2) | cfx | es_match/fhd_l41 | AVC_1920_1080_HP@L41 | h264 High yuv420p 25/1 | 366/732/366 | 0/0 | 6cd4c65de113cbb6835c1fe7f2ad5968 | mfhd25 354 -> 366 (90 s), 4.06/s |
| NTSC 4K 59.94p 200M 4:2:2 | x_n4k60 (n1) | cfx | es_match/h422_l52 | AVC200_3840_2160_H422P@L52 | h264 High 4:2:2 yuv422p10le 60000/1001 | 277/277/277 | 0/0 | 55fb4837d2631478586a480c6eecd1c4 | n4k60 401 -> 277 (90 s), 3.07/s (25 s with no frame during REC; host load [not measured]) |
| NTSC FHD 119.88p 100M 4:2:0 | x_nfh120 (n1) | cfx | esfhd/mcsim_fhd (L51) | AVC_1920_1080_HP@L51 | h264 High yuv420p 120000/1001 | 541/541/541 | 0/0 | caa87cc9a96f046164fecd6e04f8e59c | nfh120 442 -> 541 (90 s), 6.01/s |
| NTSC FHD 59.94p 50M 4:2:0 | x_nfh60b (n1) | cfx | es_modes/fhd420_l42 | AVC_1920_1080_HP@L42 | h264 High yuv420p 60000/1001 | 442/442/442 | 0/0 | d666bf96218c673e3f1a33a36899114b | nfh60 516 -> 442 (90 s), 4.91/s |
| speed: CF 4K 50p 200M 4:2:2 | x_sp50 (f2) | cfx, multi + x-cnt-no-bql, no -d | es_match/h422_l52 | AVC200_3840_2160_H422P@L52 | h264 High 4:2:2 yuv422p10le 50/1, 87.58 s | 4379/4379/4379 | 0/0 | ac0ff7f493abaaebc7ba2e86f93b758e (201,433,692 bytes, 3 write units) | sp11 4446 -> 4379 (90 s), 48.7/s = real time |
| speed: NTSC FHD 119.88p | x_sp120 (n1) | cfx, multi + x-cnt-no-bql, no -d | esfhd/mcsim_fhd | AVC_1920_1080_HP@L51 | h264 High yuv420p 120000/1001, 9.75 s | 1169/1169/1169 | 0/0 | 606dda532f7760d80a09cdc716707da1 | sp7 1702 -> 1169 (14 s), 83.5/s (host load [not measured]) |

- Header checks: every AVC row `avcC matches SPS: True` (profile, constraint byte, level, chroma, both bit depths;
  SPS/PPS byte-equal to the ES); HS rows `hvcC arrays match ES: True` (4:2:2 profile 4 compat 08000000 constraint
  bd0800000000 level 153 chroma 2 10/10; 4:2:0 profile 2 compat 20000000 constraint b00000000000 level 153 chroma 1
  10/10). With this matrix the 4K 59.94p NTSC and FHD 59.94p NTSC clips also have matching headers (the earlier
  `4k-5994p-ntsc` / `fhd-5994p-ntsc` clips did not).
- TC overlay: type-1 block (TC) in every run; examples (saved PNG names): x_cf25 +30 s `00:00:04:04`, x_si25 +15 s
  `00:00:08:06`, x_fh100 +45 s `00:00:01:20`, x_sp50 +45 s `00:00:44:01`; the last drawn value is within 2 frames
  of the encoder frame count / rate (e.g. x_cf25 `00:00:10:10` at frame 260), not always equal to it [corrected in
  Milestone 14b: 6 runs differ]: the plugin redraws only when a message to 0x9088076b arrives.
- Frames per host second with thread=single are unchanged in kind (3-6 per host second for long-GOP; the before/after
  differences above are within the run-to-run spread, e.g. x_n4k60 had 25 s with no frame [host load at that time not
  measured]); the PL330 patch matters only with thread=multi. Speed mode (opt-in, snapshot loads) gives real time at
  4K 50p (48.7 of 50) and 83.5 frames per host second at 119.88p in a 14 s take [host load not measured].
- **Failed and repeated:** x_nfh60 (first try, same command as x_nfh60b): the REC stop key had no effect: the
  encoder kept running (cp.log frame 900, no "encoder stop"), no clip on the card, no error dialog in con.log [cause
  not traced; host load [not measured]]. The repeat x_nfh60b passed (and three more repeats in Milestone 14b).
  x_si25 audio has 1131 packets for 590 frames (other 25p clips: 2 per frame); closed in Milestone 14b: the PCM is
  complete (4,531,200 bytes = 23.6 s x 48000 x 4), only the packet grouping differs.
- Disk: `~/fx2-work` card MP4 copies already saved in artifacts (md5 match, as recorded in each run's `verify.txt`;
  the card copies are deleted, so "artifact MP4 = card MP4" rests on those recorded md5s), all `ulog*.bin` dumps and `dbg.log`
  files over 10 MB of finished runs were deleted (3.6 GB); 14 unsaved card copies of earlier regression runs (r*,
  rg*, rt50*, shutr1, shutrsd, hs2, rsd*, rsi) were kept. snaps c1, c2, f2, f3, n1 untouched.

### Final status
The DONE / NOT POSSIBLE / STILL OPEN lists that were here overclaimed in places (thumbnail in every clip, SD
coverage, speed, the full boot). They are replaced by the lists at the end of Milestone 14c below (round 3).

## Milestone 14b: review fixes (round 2, 2026-12-02)
A review of Milestone 14 found claims broader than the evidence. This section lists every correction, the plugin and
script fixes, and the new runs that answer the open points (Runs A: full boots, f3/c2, long uptime, shut2 re-made;
Runs B: speed and repeat runs; Runs C: more modes, NTSC on SD, S-I DCI 4K) and a static pass
(`notes/m14_static_followups.md`). All key numbers below were re-read from the run folders' `verify.txt`, `cp.log`,
`con.log` and `pool.log` when this section was written. Nothing was committed, no branch was switched, nothing in
`firmware/` or in an existing clip folder was changed; new clip folders are `artifacts/qemu-fx2/clips/2026-12-02-r2-*`.
Only one emulator ran at a time. Images are gray by design (no sensor, no real encoder): no clip has real image content.

**Clip check used for every "pass" below:** con.log line 1 names the binary; MEDIAPRO `dur` = video packets = rtmd
packets = plugin "mcsim encoder stop after N frames"; M01 captureFps = the selected rate; `ffmpeg -nostdin -v error -i
C0001.MP4 -map 0:v -f null -` and the same with `-map 0:a` give 0 lines each; `C0001T01.JPG` decodes (mjpeg 1280x720
yuvj422p, 0 error lines); `avcc_check.py` / `hvcc_check.py` against the ES used exits 0; first frame flat gray (YAVG
512 at 10-bit, 128 at 8-bit); 0 SEGV/assert lines. `-nostdin` came in with fix 9 (round 2): the m14, modes, match
and counter verify.txt files were made without it. Round 3 re-ran both decodes with `-nostdin` over all 65 clip
folders: 0 lines each (`~/fx2-work/r3/recheck_all.log`). ffmpeg outputs N-1 frames for long-GOP H.264, N-2 for HS, N for
S-I (edit list, as before).

**Card type.** MEDIAPRO `mediaKind="AffordableMemoryCard"` is written for CFexpress and SD alike (all 30 m14/r2
folders), so it does not show the card type. The card type is the QEMU command line in con.log: CFexpress runs have
`-device nvme`, SD runs have only the SD drive. Earlier text that used mediaKind as SD evidence is weaker than it read.

**Addresses.** The static note found that the appFw/libmpr addresses in earlier sections are Ghidra addresses
(objdump + 0x100000), e.g. "appFw.so 0x1c51970" = objdump 0x1b51970. New static addresses below are objdump ones.

### Corrections to Milestone 14 and earlier sections
Each item is also fixed or marked in place above.
- **(a) TC overlay last value.** "The last value always equals frames / rate" is false in 6 runs. Correct: the last
  drawn value is within 2 frames of encoder frames / rate; the plugin redraws only when a message to 0x9088076b
  arrives.
- **(b) sp2 was mislabelled.** sp2 ran the FHD 119.88p mode with the 4K ES `mcsim_es.bin`. The ~16 s / 1878-frame
  finding rests on sp3, and now on r2b_lt30 (MP4 byte-identical to sp3's, below).
- **(c) Speed claims.** sp3 failed the clip check (encoder 1916, dur 1878), so "every clip passed" and "all 11
  multi-threaded runs passed" were wrong. What holds for every multi-threaded run: 0 SEGV/assert lines (20 snapshot
  runs: sp1..sp9, sp11, sd1, sd2, x_sp50, x_sp120, r2b_sp50, r2b_sp120, r2b_sp50n, r2b_lt15, r2b_lt17, r2b_lt30).
  Three of them fail the clip check (sp2, sp3, r2b_lt30), all at the FHD 119.88p ~16 s stop.
- **(d) PCIe:STALL.** sp1 also has 1 line (not only sp2's 3). Under multi: stock tree sp1 1, sp2 3, sp5 0, sp8 0;
  patched tree 0 in every run.
- **(e) shut2.** `~/fx2-work/shut2` holds the speed run sd2 (`shut2/README.txt`); the shutdown track's shut2 files
  (`xbk13.bin` included) are lost. Re-made in r2_shut2 (below): page 56/61 and its values, the `dlg_uud018` confirm
  and byte 0x91e02 4 -> 0 are confirmed; the "873 s" and "6 other bytes" values are not (r2_shut2: oom at 882.3 s,
  3 other bytes).
- **(f) "(a)-(e) closed, re-checked in M14"** overclaimed: (e) the full boot was not re-run in M14 (now re-run,
  below); (b) is closed only by the injected stand-in JPEG; (c) only by the opt-in multi-threaded speed mode.
- **(g) Thumbnail.** "Decodable thumbnail JPG in every clip" holds only for clips recorded with `mcthm=`. Of the 65
  clip folders, 57 have the stand-in JPG, 7 have no JPG (`50p-200m-cfexpress`, `fhd-100p`, `fhd-25p`, `fhd-50p`,
  `hs-cfexpress/50p-200m-422`, `hs-cfexpress/50p-150m-420`, `si-cfexpress`), 1 (`2026-12-01-first-rec`) has an
  undecodable one. Every JPG written by `mcthm=` (57 folders) is the same stand-in file (md5
  870a6a39d20ab2eac66ac701c36b4b7c), so it proves the write path only, not a camera thumbnail. `2026-12-01-first-rec`
  has a camera-written C0001T01.JPG (2,032,424 bytes, md5 31f1af31d2c666f4fc1e659df745c867) with an EXIF header and
  no image data; ffmpeg cannot decode it ("No JPEG data found in image"). The card copies of the shutr1 and shutrsd
  runs (no clip folder) hold the same camera-written, undecodable file (same md5), not "no JPG" as written before.
  Re-checked in round 3: `~/fx2-work/r3/recheck_all.log`.
- **(h) SD coverage.** SD recordings exist only for XAVC S 4K 25p 140M 4:2:2 (snapshots c1, c2 and the full boots),
  XAVC HS 4K 50p 200M 4:2:2 (mo_sdhs2) and, new in Runs C, NTSC XAVC S 4K 29.97p 140M 4:2:2 (c_nsd30). Nothing else
  was recorded on SD. [Milestone 14c: also S HD 50p 50M 4:2:2 and HS 4K 50p 150M 4:2:0 on c2, and NTSC S HD 59.94p
  50M 4:2:2 on ns1.]
- **(i) SD does not mean the main tree.** mo_sdhs2, r2_c2, shutc2 and the full boot r2_fb_cfx_t3 ran SD with the cfx
  binary; x_sd25, r2_fb_sd and c_nsd30 with the main (11.1.3) binary. The binary is con.log line 1, not the card.
- **(j) PL330 patch.** "Behaviour-neutral" is an [assumption]. Evidence: the 2,000,000-operation FIFO test, the
  snapshot runs, and now two full boots with thread=single on the patched binaries (r2_fb_cfx_t3, r2_fb_sd). One
  `PCIe:STALL` line appeared at 13.3 s of the r2_fb_cfx_t3 boot (thread=single) [not traced].
- **(k) Host load.** The values ~67, ~12, ~19, ~7, ~29, "high" and "4-8" were not logged: [not measured]. Runs B
  logged `uptime` every 10 s (1-minute load min/avg/max per run, below).
- **(l) TC display type mapping.** The static pass confirmed from code that block type = the setting value; the
  names (0 COUNTER, 1 TC, 2 U_BIT) come from appFw's enum name table; that the translator and view fields are the
  same field is an [inference] from the layout.
- **(m) Modes-track HS checks.** The `hvcc_check.py` used then always exited 0. All HS clip folders were re-checked
  with the fixed script (exit status plus the SPS chroma/bit-depth comparison below): all exit 0. [Round 2 kept no
  output. Round 3 re-ran it and saved it: all 11 HS folders exit 0, `~/fx2-work/r3/recheck_all.log`.]
- **(n) Speed scope.** "REC at real time" holds only in the opt-in `-accel tcg,thread=multi` mode on snapshot loads.
  FHD 119.88p takes that run into the camera's own stop at ~16 s fail the clip check. "Multi-threaded is safe for
  snapshot loads" rests on 20 runs, not on a found cause of the Milestone 5 race.
- **(o)** The decode results of sp0..sp11 and sd1 are self-reported in their `verify.txt`; the MP4s were deleted.
- **(p)** "Artifact MP4 = card MP4" rests on the md5s recorded at copy time (the card copies are deleted). For the
  r2 folders the saved MP4 md5 was re-checked against `verify.txt` when this section was written: all 15 match.
- **(q) Header-track framemd5.** Runs B compared only `match-4k-50p-200m-422` with its ES (`~/fx2-work/r2b/fm/`):
  all 369 decoded frames have the one framemd5 of the 16 ES frames (d2d2b4b3e2cab66d2b85fd8810b53d33), 0 error
  lines; after Annex B conversion the 15 P-picture packets are byte-equal to the ES and the IDR packet differs in
  length (32430 vs 32431 bytes) [not analysed]. The other three match clips were not compared.
- **(r)** STILL OPEN below now lists the full boot, f3/c2, the FHD 119.88p caveat and every [not traced] item left
  after the static pass.
- **Also:** the `mcfps` rule "only when 192000 * den / num is whole" (HS bullet) is superseded by the S(n) formula.
  The plugin writes one audio entry at EncStart (`enc_start` calls `enc_ainfo(0, 0)` with the type-4 VideoInfo)
  before frame 0's own, so its audio ring holds N+1 entries (the stop line reads `a=N+1`, e.g. x_cf25 "stop after 260
  ... a=261"). The MP4 audio is still exactly N frames long: PCM bytes = duration x 48000 x 4 in every clip checked
  (x_si25 4,531,200 = 23.6 s; m14 cf25 1,996,800 = 10.4 s; S-I HD 50p 2,449,920 = 12.76 s; NTSC S-I HD 2,152,548 =
  S(672) x 4). So libmpr writes one entry fewer than the plugin gives [which one: not traced]. **x_si25 audio is
  closed:** the 1131 packets for 590 frames hold complete PCM; only the packet grouping differs [grouping not traced].

### Plugin and script fixes (review round 2)
Source `plugins/cp_responder.c` md5 dd08f728285712bc65a5be5c6c751bfe (before: 492c34a733e9c4c3761a2ee1fd61dbab, kept as
`~/fx2-work/cp_responder.c.before_r2`); `plugins/build.sh` 0 warnings; installed by rm then cp as
`~/fx2-work/libcp_responder_cur.dylib`, md5 43267ed6953c09fe7ced71606415fea0 (before f01d55a82be95dece7919aca01699042).
Defaults, drawing, file formats and log texts are unchanged. Under thread=multi a text overtaken by a newer one is
neither drawn nor logged, so cp.log can have fewer 'cpwidget drew' lines; the last line is always the newest text.
1. `mcthm=` bounds (`on_mpr_thmwrite`): all offsets are 64-bit; the IFD entry loop checks the bound before reading
   an entry; the IFD1 range check is 64-bit.
2. `cpwidget=` write (`cpw_update` / `cpw_write`): the text is built under `lock`; the file write runs outside it
   under its own `cpw_wlock` with one reused plane buffer and a sequence number, so an older text cannot overwrite a
   newer one under thread=multi. Lock order is always `cpw_wlock` then `lock`.
3. `cpw_parse`: `uint32_t w[7] = {0}`.
4. Repeated `sinkpass=` / `cpwidget=` options free the earlier value. `m14/run.sh` (= `harness/m14_run.sh`) adds
   `,sinkpass=9281074e` only when the opts file has no `sinkpass=`, so menu_extra14.txt runs carry it once.
5. `tools/mcsim_es.py`: strict argument parsing (unknown flag, lone width, bad `--level`, extra or non-numeric
   arguments, `--help`: usage, exit 1, no file; [`--help` not re-run in round 3]). All 7 reference outputs are byte-identical (`cmp`): default =
   `mcsim_es.bin`, `--intra` = `esi/mcsim_es_intra.bin`, `--si` = `esi422/mcsim_es_si.bin`, `--hevc` = `eshevc/h420.bin`,
   `--hevc --422` = `eshevc/h422.bin`, `1920 1080` = `esfhd/mcsim_fhd.bin`, `--422 --level 51` =
   `es_match/h422_l51.bin` [round 2: output not saved]. Round 3 re-ran all 7 after fix 10 and saved it: all identical;
   8 bad-argument cases (including `--level ²`) exit 1 with no file and no traceback (`~/fx2-work/r3/mcsim_cmp.log`).
6. `harness/avcc_check.py`: chroma and bit depths are always compared with the SPS (4:2:0 8-bit assumed, and said,
   when the avcC has no High extension). `harness/hvcc_check.py`: new H.265 SPS parser; the exit status now also
   requires hvcC chroma / luma / chroma bit depths to equal the SPS. Self-test, round 2: a copy of `hs-4k-50p-45m-420` with the
   hvcC chroma byte set to 2 exits 1 (the old script exited 0) [output not saved]. Round 3 redid it and saved it: a
   copy of the 4:2:0 HS clip (x_hs420 / `2026-12-02-m14-hs-4k-50p-150m-420`) with hvcC byte 16 low bits set to 2
   (0xfd -> 0xfe) exits 1 with the new script ("(2, 10, 10), hvcC SPS (1, 10, 10): DIFFERENT") and 0 with
   `hvcc_check.py.before_r2`; the unmodified clip exits 0; the copy was deleted (`~/fx2-work/r3/hvcc_selftest.log`).
7. A fresh f2 4K 25p REC run with the new plugin (r2_cf25, cfx binary, sinkpass on) passes the clip check: dur 260 =
   260 packets = encoder stop 260, thumbnail written ("mcthm wrote 7380-byte JPEG at file offset 0x3400"), TC
   `00:00:10:10`; its MP4 (md5 8c9d64e64f76f0098e0ccd843697317e) is byte-identical to x_cf25's, so no new folder.
8. Noted only, no change (the review asked for a note): `patches/qemu-v11.1.3-pl330-mfifo-tag-count.patch:73`
   declares `int push_idx = ...;` after the `if (...) return PL330_FIFO_STALL;` statement in `pl330_fifo_push`
   (a declaration after a statement). Moving it means editing lines outside the hunk and the hunk header counts,
   and there is no unpatched tree here to test that the patch still applies. This item is the note.
9. `ffmpeg -nostdin` in `harness/verify_clip.sh` and `harness/make_thm.sh` (and the work-folder copies, plus
   `m14/run.sh`, `modes/save.sh`, `modes/shots.sh`). Before r2 the decode checks ran without it, so the m14, modes,
   match and counter verify.txt files predate it. No queue script feeds stdin. Round 3 re-ran both decodes with
   `-nostdin` over all 65 clip folders: 0 lines each (`~/fx2-work/r3/recheck_all.log`).
10. Round 3 checker nits (backups `~/fx2-work/*.before_r3`; `harness/avcc_check.py` and `harness/hvcc_check.py` are
   byte-identical to their work-folder copies; `tools/mcsim_es.py` has no work-folder copy):
   `harness/avcc_check.py` fails with "High extension missing" when the avcC profile is 100/110/122/144 and the
   record has no High extension (ISO 14496-15 requires it); no saved clip has that case (0 hits in the re-check log),
   and this branch has no test of its own. `harness/hvcc_check.py` prints a last line "header check (exit status):"
   with the value the exit status uses. `tools/mcsim_es.py` accepts only ASCII digits (`isascii()` and `isdigit()`),
   so "²" gives the usage text instead of a traceback.

**Header re-check of every 2026-12-02 clip folder with the fixed scripts** (ES from the run's con.log `mcsim=`,
found by MP4 md5 in `~/fx2-work/*/verify.txt`, else the ES named in this file): exit 0 for every m14, r2, match,
counter, modes-track and hs-cfexpress folder, and for `fhd-100p`, `fhd-11988p-ntsc`, `si-cfexpress`. Exit 1 (known
before, superseded by header-matched clips of the same mode): `fhd-50p`, `fhd-5994p-ntsc` (avcC level 42, SPS 51),
`fhd-25p` (41 vs 51), `4k-5994p-ntsc` and `50p-200m-cfexpress` (avcC 122 / 52 / 4:2:2 over a 100 / 51 / 4:2:0 SPS).
Round 2 kept no output of this re-check. Round 3 re-ran it over all 65 folders with the same ES rule (plus the run
STATUS names for the clip, e.g. fh25 / hs3 / m4k50 / ct1, when no verify.txt holds the md5) and saved it:
`~/fx2-work/r3/recheck_all.log`, one line per folder in `~/fx2-work/r3/recheck_summary.txt`. Result: 59 exit 0
(avcc 48, hvcc 11); the same 5 exit 1 with the same differing fields; `2026-12-01-first-rec` has no ES recorded
(ES unknown; its avcC 122 / 4:2:2 / 10-bit also differs from its own SPS 100 / 4:2:0 / 8-bit). Every folder: 0
video and 0 audio error lines with `ffmpeg -nostdin`. ES of `50p-200m-cfexpress` and `si-cfexpress` is the one this
file names (their run folders are gone).

### Runs A: full boots, f3 / c2, long uptime, shut2 re-made
Binaries: cfx `~/sony-fx2-qemu-cfx/build/qemu-system-aarch64` (md5 055a736602bfe666552190ebaa1a819f), main
`~/sony-fx2-qemu-11.1.3/build/qemu-system-aarch64` (44745a1e4931005ab3b483a32101ee9f); plugin 43267ed6...; all
`-accel tcg,thread=single`. Scripts in `~/fx2-work/r2/` (fb.sh, check.sh, long.sh, shut.sh, save.sh, queue2.sh;
copies in `harness/r2/` since round 3).

| Run (~/fx2-work) | Start | Bin | Result | v / a / rtmd packets | MP4 md5 | Clip folder |
|---|---|---|---|---|---|---|
| r2_fb_cfx_t3 | full boot, SD card | cfx | pass, 68 frames; 1 `PCIe:STALL` at 13.3 s | 68 / 136 / 68 | 96376bdb3ec6db5312bd3f150df2da7d | `2026-12-02-r2-fb-cfx` |
| r2_fb_sd | full boot, SD card | main | pass, 110 frames; 0 STALL | 110 / 220 / 110 | 457e99b5b0d1ce78caf6c07a7f7a01a6 | `2026-12-02-r2-fb-sd` |
| r2_f3 | snapshot f3 (CFexpress), menu_extra14 | cfx | pass, 367 frames, TC last `00:00:14:17` | 367 / 734 / 367 | 6a1734cfc9209a8ae6f35b8a6438acef | `2026-12-02-r2-f3-4k-25p` |
| r2_c2 | snapshot c2 (SD), menu_extra14 | cfx | pass, 314 frames | 314 / 628 / 314 | d47aef65d36e83d80f2aab7bdcafa58e | `2026-12-02-r2-c2-sd-4k-25p` |
| r2_long | snapshot f3, REC at 1175.7 s guest uptime | cfx | pass, 173 frames; 0 oom, 0 scr0039 | 173 / 346 / 173 | a091450ba6295550071d9afb153b947b | `2026-12-02-r2-long-950s-f3` |
| r2_shut2 | snapshot f2, menu to Off, no REC | cfx | oom at 882.3 s (no sinkpass) | - | - | - |
| r2_fb_sd_fail1 | full boot, sinkpass on, no INJ2 | main | no movie mode; `scr0039_shutdown` at 176.9 s | - | - | - |
| r2_fb_sd_fail2 | full boot, sinkpass on | main | C1 key had no effect; oom at 231.4 s | - | - | - |
| r2_fb_cfx_fail1 | full boot, sinkpass on | cfx | movie mode, REC key ignored; oom at 334.6 s | - | - | - |
| r2_fb_cfx_t2 | full boot, no sinkpass, mccomp `@1:3`, W3=120 | cfx | encoder stopped at 117, no cmd 4, no MP4 | - | - | - |

All five passing rows are XAVC S 4K 25p 140M 4:2:2 with ES `es_match/h422_l51.bin`, every check passes, and each
saved MP4 has the md5 of its card copy (re-checked). Each folder has MP4, M01, MEDIAPRO, JPG, verify.txt, frame0.png
and run.txt; the full-boot folders also `extra_pa.txt` (the full option string); r2_long also x1.png (menu at the
end, Power Save Start Time = Off), x2.png, rec1-6.png and pool.log.
- **Full boots.** The fb1 recipe needed three changes: (1) the INJ2 inject rules from snap.sh (`0x91170319` and the
  0x2040 arming rule); without them the camera never reaches movie mode and Auto Power Off (1 Min in
  `firmware/Backup.bin`) shuts it down (fail1, 176.9 s); (2) mccomp `@0:1:3:4` (as in menu_extra14.txt) with W3=200
  instead of `@1:3` with W3=120 (t2 got no clip) [which of the two matters: not separated] [separated in Milestone
  14c Runs 1: either alone gave a clip, n=1 each, cfx binary only]; (3) no `sinkpass=` from
  power-on. Also added: `mcsim=es_match/h422_l51.bin`, `mcahead=40`, `mcthm=`, and two ltrace points (35a4084,
  35a40a8) only so the script's "movie ready" wait sees its trigger. Passing commands (work folder):
  `NOSINK=1 MCCMD=0:1:3:4 W3=200 r2/fb.sh r2_fb_cfx_t3 $HOME/sony-fx2-qemu-cfx` and
  `NOSINK=1 MCCMD=0:1:3:4 W3=200 r2/fb.sh r2_fb_sd $HOME/sony-fx2-qemu-11.1.3`, which run
  `INJ2="+91170319>80020002/90bf0274@0600a3200000000000000000+9281074e:9092083f>80020002/90030001!90030001.4073@060040200000000000000000" FX2_QEMU_DIR=<tree> ARGS=args_pcidone.txt BACKUP_XAVCS_NAMING=standard W1=20 W2=20 W3=200 MAX=900 ./rtcrun_ev.sh <tag> "<extra>"`.
  Both boots ended with `scr0039_shutdown` during the 200 s wait after the REC stop, after the clip was written
  [inference: Auto Power Off, 1 Min in that Backup image].
- **sinkpass breaks full boots.** The two full boots with `sinkpass=9281074e` from power-on that got past the menu
  stage (fail2, cfx_fail1) never started REC and logged the oom file at 231 s and 334 s, 3-4 times sooner than the
  ~880-900 s oom without sinkpass [inference, n=2, not traced]. fail1 also had sinkpass but powered off at 176.9 s,
  so it shows nothing either way. menu_extra14.txt contains sinkpass: use it for snapshot loads only.
- **Snapshots f3 and c2.** `W2=60 W3=120 MAX=600 ./m14/run.sh r2_f3 f3 "" menu_extra14.txt "" es_match/h422_l51.bin`
  and the same with `SD=1` for c2 (cfx tree, the snap_menu_m14.sh default). Both pass (above).
- **Long uptime** (`r2/long.sh r2_long 950`: `NOREC=1 HOLD=1 snap_menu_w3_sd.sh f3` with menu_extra14.txt, sinkpass on,
  shared plugin): osal pool free bytes 0x78400 +- 0x180 from guest 168.7 s to 1160.1 s, low-water mark 0x6f800
  throughout; 0x75180 free at 1326.8 s after the REC. No oom, no `scr0039`, no shutdown. MENU at 1160 s opened Setup
  > Power Setting Option (Power Save Start Time Off); REC at 1175.7 s, stop at 1204.7 s, clip passes.
- **shut2 re-made (r2_shut2, f2, no sinkpass, `r2/shut.sh`).** Setup > Power Setting Option page 56/61 shows Monitor
  Off = Does not turn OFF, Power Save Start Time = 1 Min, Power Save by Monitor = Does Not Link, Auto Power OFF
  Temp. = High (k16.png). Picking Off opens `dlg_uud018`; `U` then `E` confirms (key 29: `dlg_uud018 -> rep_menu`);
  k29.png shows Off. Backup RAM byte 0x91e02 goes 4 -> 0 between bk28 and bk29; that step also changed 0x73b94,
  0x9c6f0 and 0x9c6f1 (3 bytes; 7 bytes differ between the first and last dump) [meaning not traced]. No
  `scr0039_shutdown`; pool free fell from 0x77080 (173 s) to 0xcc0 and the oom file appeared at 882.3 s.
  `snaps/f3/backup.bin` differs from r2_shut2's last dump bk33.bin in 2 bytes, which fits f3 having come from such a
  run [inference; its real source image is lost].

### Runs B: speed and repeat runs
`r2b/queue.sh` (one emulator at a time, `r2b/runb.sh` = m14/run.sh plus `NOCPW=1` and an `uptime` log; copies in
`harness/r2b/` since round 3). All cfx
binary, snapshots f2 / n1, menu options with sinkpass, plugin 43267ed6.... Every row: 0 SEGV/assert, 0 STALL,
thumbnail and header check pass, ffmpeg 0/0 error lines. Speed = `-accel tcg,thread=multi -global
cortex-a35-arm-cpu.x-cnt-no-bql=on`, no `-d`.

| Run | Mode, take | Accel | Encoder frames | MEDIAPRO dur = packets | Frames / host s | Load 1-min min/avg/max | Check | MP4 md5 |
|---|---|---|---|---|---|---|---|---|
| r2b_sp50 | 4K 50p 200M 4:2:2, W2=90, cpwidget on | speed | 4472 | 4472 | 49.68 | 6.84 / 9.6 / 14.16 | pass, TC last `00:01:29:11` | f05eb95a669350ce60ceab06451fcdad |
| r2b_sp50n | same, no cpwidget | speed | 4466 | 4466 | 49.62 | 5.30 / 6.5 / 7.80 | pass | 097a765a7f7d10024dfe11f62f164337 |
| r2b_sp120 | NTSC FHD 119.88p, W2=14 | speed | 1833 | 1833 | 130.9 (the stop lands after the key) | 4.55 / 5.7 / 6.60 | pass | 65fdcaff5f27d6cc067d0b37a7a8943c |
| r2b_lt15 | same, W2=15, DT=1 | speed | 1573 | 1573 | 104.9 | 6.96 / 8.4 / 10.67 | pass | d6b0dc471020f91a1df2d3f64f9b17d3 |
| r2b_lt17 | same, W2=17 | speed | 1612 | 1612 | 94.8 | 9.84 / 12.9 / 16.42 | pass | 2e27515a4cb52895e44336918ac0ea0d |
| r2b_lt30 | same, W2=30 | speed | 1916 | **1878** | 63.9 | 4.93 / 6.0 / 8.51 | **fail** (dur != encoder) | 192802036a1abba5fdd4e5c4e82d1a7c (= sp3) |
| r2b_nfh60_1 | x_nfh60 recipe, NTSC FHD 59.94p, W2=90 | single | 453 | 453 | 5.03 | 7.28 / 9.0 / 14.83 | pass | 8fb6a8f5251776fe3d147cbf8f1a2e9d |
| r2b_nfh60_2 | same | single | 405 | 405 | 4.50 | 5.58 / 7.5 / 9.00 | pass | 99c68958cf215c2bda115a7123fcf419 |
| r2b_nfh60_3 | same | single | 489 | 489 | 5.43 | 5.42 / 6.9 / 8.06 | pass | ac05d8aac9fc9e7a06599712b6affff5 |

- The speed mode still gives real time at 4K 50p after the cpwidget fix, with and without the overlay.
- **FHD 119.88p limit:** takes stopped by the key pass up to 1833 frames (15.29 s of video); the 30 s take runs into
  the camera's own stop (cmd 3, encoder 1916) and writes 1878 frames in a 67,193,335-byte MP4, byte-identical to
  sp3. So the failure is repeatable and does not depend on the run [cause: not traced; the static pass found the
  writer keeps up and the stop is libmpr's own EncStop at ~16.0 s].
- **x_nfh60's lost REC stop** did not recur in three repeats.
- No clip folder was made from Runs B. The card copy of r2b_sp50 (201,435,204 bytes) was deleted in round 3 under
  the disk rule (its verify.txt passes and the md5 is in the table above). No other copy exists: that clip now
  exists only as its md5, verify.txt and logs in `~/fx2-work/r2b_sp50/`.
- The framemd5 comparison (item (q)) is in `~/fx2-work/r2b/fm/`.

### Runs C: more modes, NTSC on SD, S-I DCI 4K
Run after the Runs B queue finished. Every clip passes the clip check; each folder has MP4, M01, MEDIAPRO, JPG,
frame0.png, verify.txt, `menu_setting.png` (the Movie Settings page before REC) and one REC screenshot with the TC
overlay. New ES files are in `~/fx2-work/r2c/` (`mcsim_es.py <out> 1920 1080 --si --level n`). Scripts and option
files: `~/fx2-work/r2c/` (`runc.sh`, `save.sh`, `queue1.sh`..`queue6.sh`, `d1_ok_dump.sh`, `o_si_*.txt`) plus
`snap_shut_bk.sh` and `snap_cfa_ok.sh`; copies in `harness/r2c/` and `harness/` since round 3 (ES files not copied).

| Clip folder `2026-12-02-r2-<name>` | Run (snap) | Bin | ES | MEDIAPRO videoType, rate | Frames | Audio packets | MP4 md5 |
|---|---|---|---|---|---|---|---|
| si-hd-50p-185m-422 | c_sihd50 (f2) | cfx | r2c/si_hd_l42 | AVC100_1920_1080_H422IP@L42, 50.00p | 638 | 612 | 0195038d6fa4167bacea0a6a1426434d |
| si-hd-25p-93m-422 | c_sihd25b (f2) | cfx | r2c/si_hd_l41 | AVC100_1920_1080_H422IP@L41, 25.00p | 590 | 1131 | 3d46878239bf18e43327d4a4dc96e732 |
| ntsc-si-hd-5994p-222m-422 | c_nsihd60b (n1) | cfx | r2c/si_hd_l50 | AVC100_1920_1080_H422IP@L5, 59.94p | 672 | 538 | e4de05e478879547c00c075433948f01 |
| ntsc-sd-4k-2997p-140m-422 | c_nsd30 (ns1, SD) | main | es_match/h422_l51 | AVC140_3840_2160_H422P@L51, 29.97p | 376 | 752 | 8a3c0ce57ff6e082d960d1d54548ca43 |
| ntsc-hs-4k-5994p-150m-420 | c_nhs150 (n1) | cfx | eshevc/h420 | HEVC_3840_2160_M10P@L51HT, 59.94p | 250 (248 decoded) | 250 | f8c08249541a1fd311c430bec232ffa8 |
| fhd-25p-50m-422 | c_pfh25m (f2) | cfx | es_modes/fhd422_l41 | AVC50_1920_1080_H422P@L41, 25.00p | 341 | 682 | 2aecbfaed3f6ad3a3052b1166137c211 |
| fhd-100p-60m-420 | c_pfh100b (f2) | cfx | esfhd/mcsim_fhd | AVC_1920_1080_HP@L51, 100.00p | 340 | 340 | 8b34b27026f9d7dbc2f01afa1f6a2193 |
| fhd-50p-25m-420 | c_pfh50c (f2) | cfx | es_modes/fhd420_l42 | AVC_1920_1080_HP@L42, 50.00p | 275 | 275 | aed10c2b0ec65037da8472886d99be75 |
| ntsc-4k-2997p-100m-420 | c_n4k30b (n1) | cfx | mcsim_es.bin | AVC_3840_2160_HP@L51, 29.97p | 316 | 632 | 0249116c3e6cfc862702a187f561e3f3 |
| ntsc-fhd-5994p-50m-422 | c_nfh60m (n1) | cfx | es_match/fhd422_l42 | AVC50_1920_1080_H422P@L42, 59.94p | 311 | 311 | 791c8eb37f9ff38c4a3b6cd12f259ed0 |

- Mode levels measured from the avcC header: S-I HD 50p 42, 25p 41, 59.94p 50 (the first try, c_nsihd60 with an L42
  ES, failed the header check and was re-run). The other levels match earlier rows. The bitrates in the folder names
  come from the menu screenshots: MEDIAPRO writes `AVC100_` for every S-I HD setting [not traced].
- S-I HD audio: fewer packets than frames at 50p / 59.94p, about two per frame at 25p (as x_si25); audio and video
  durations are equal, PCM bytes are complete (checked above), 0 audio error lines [grouping not traced].
- **NTSC on SD (snapshot ns1, kept in `~/fx2-work/snaps/`):** `FX2_QEMU_DIR=~/sony-fx2-qemu-11.1.3
  BACKUP_SRC=r2c/bk_ntsc_psoff.bin ./snap_shut_bk.sh save ns1` (boot 72 s, movie ready 28 s later).
  `bk_ntsc_psoff.bin` = the camera-written NTSC dump `bk_ntsc_ntx4.bin` (the image n1 came from) with byte 0x91e02 = 0
  (Power Save Start Time Off, as c2). `snap_shut_bk.sh` = snap_shut.sh with the 0x7C703 assert relaxed to (0, 1), as
  snap_cfa.sh. [assumption] A dump taken on f2 is fine for SD because c1/backup.bin and f2/backup.bin are
  byte-identical; the Off setting was not checked on a menu screenshot. In c_nsd30 the menu keys had no effect
  (SETTLE=8 was too short: the shooting screen was still being drawn), so the clip records the snapshot's stored mode,
  shown by the shooting screen ("Fixed 29.97fps", 4K; `menu_setting.png`) and by MEDIAPRO `AVC140_` 29.97p. Next
  NTSC-SD runs need SETTLE of about 40. [Superseded, Milestone 14c Runs 3: SETTLE=40 was not enough
  (r3u_ns1_fh60_fail1); wait for `rep_shooting -> scr0132_0001` with `run_w.sh WAITPAT=`.]
- **S-I DCI 4K: offered, not reachable** (screenshots in `2026-12-02-r2-menu-evidence/`). Selecting it opens
  `dlg_set112_002` ("Reboots after change ... 24.00p"); confirming goes to `scr0039_shutdown`. A Backup RAM dump after
  the change (c_dcibk; 3822 bytes differ from f2; `r2c/bk_dci24.bin`) boots to `dlg_set132_001` ("Reboots since the
  shooting mode was changed while the power is OFF") and never mounts the card; OK there gives `scr0039_shutdown` and
  the guest hangs (no reset in 120 s). Booting from the Backup RAM written after OK (`r2c/bk_dci24_after_ok.bin`, 31
  bytes changed) mounts the card, but C1 (movie mode) opens `dlg_set113_002` ("Reboots if changed to this shooting
  mode ... 24.00p"). So in the 24.00p system mode every change into movie mode needs a real reboot, which the
  emulator does not complete. The snapshot saved from that state (d1) and its REC run (c_dci) were discarded.
  [Superseded in part, Milestone 14c Runs 3: snapshot d2 boots straight into 24.00p D-4K movie mode with
  `keymap=66>71c9@2`; REC still writes no clip.]

### Static pass (`notes/m14_static_followups.md`)
Settled from code or logs:
- avcC constraint byte: from the mode, not the SPS (`libXavcMp4::CnvRecAttrToAvcProfCompati`, libmpr 0x220a24:
  0x10 when RecAttribute+0x34 == 1, 0x40 for heights 360/480/270, else 0; profile 77 at 720 lines, else 122 for
  4:2:2, else 100). That +0x34 is the intra flag is an [assumption].
- APO timer reload: every sender of 0x920204 reloads it (MSS state 2 calls `k_mss_reload_timer_nr`); senders listed
  in the note.
- Backup 0x920000 (byte 0x6686e) disables the APO notify in upm.ko when non-zero; it is 0 in Backup.bin, c1, f2, f3,
  n1. Not tried in a run.
- NTSC/PAL region flag: Backup id 0x10704fd, file offset 0x73bcc (0 PAL, 1 NTSC), written by appFw
  `lib::backup_set_ntsc_pal`. A boot with only this byte changed was not run.
- TC display type = setting value (see (l)).
- S-I "second encoder close": not S-I specific; each encoder-changing setting does one close + EncOpen, and after a
  snapshot load av-cam acks only the first close.
- "577 frames twice": coincidence; both stops follow the REC stop key.
- mo_sdhs_badkeys: REC started, the writer read nothing (rp 0) with mcahead=40 and only ~25 frames made; no stop key.
- `dlg_etc051` is an information notice (closes on Enter) and does not block HS on SD.
- SDR104 -> SDR50 step-down: mmc_drv.ko error recovery (`mmc_set_uhs_mode_limit` on a mount or UHS-I transfer error).
- 240 Mbps media rate: libmpr `RateCheck::GetMediaTransferRateInh` takes it from `Fsys_GetDriveInfo` and compares
  with 80/120/400; who fills the field is [not traced], so the earlier [assumption] stands.
- The 6 shutdown-track Backup bytes: the dump is lost; the f2 -> f3 diff was named with appFw's Backup id table.

### Final status
Replaced by the Final status at the end of Milestone 14d below (round 4).

## Milestone 14c: closing pass (round 3, 2026-12-02)
Round 3 closed the review's text points, re-checked every older clip, ran a static pass
(`notes/m14c_static.md`) and three run sets. All numbers in the tables below were re-read from the run folders
(`~/fx2-work/<tag>/verify.txt`, `cp.log`, `con.log`) when this section was written. All 27 saved round-3 MP4s
have the md5 that their verify.txt records (re-checked by the round-3 clip review: `~/fx2-work/r3review/results.jsonl`,
one line per folder with md5, run, videoType, dur, packets and decode counts), and a fresh `ffmpeg -nostdin -v error` decode of each saved copy gives
0 video and 0 audio lines (`~/fx2-work/r3/m14c/saved_decode.log`). Nothing was committed, no branch was switched,
nothing was installed, and nothing in `firmware/` or in an older clip folder changed. New clip folders are
`artifacts/qemu-fx2/clips/2026-12-02-r3-*` (27 clips, 3 screenshot-only folders). Only one emulator ran at a time.
Images are still gray stand-ins: no clip has real image content.

### Text fixes done (round 3)
These edits are already in the sections above (Milestone 14 and 14b):
- Milestone 14 plugin bullet: marked "[superseded by Milestone 14b fix 2]".
- Clip check: `-nostdin` came with fix 9; older verify.txt files were made without it. Round 3 re-ran both decodes.
- (g) thumbnails: 57 folders hold the stand-in JPG, 7 have none, 1 (first-rec) is undecodable. The shutr1 and
  shutrsd card copies hold the same undecodable camera JPG (md5 31f1af31...), not "no JPG" as written before.
- (m) and the header re-check: the round 2 outputs were not saved. Round 3 saved them (paths below).
- The thread=multi sentence; fix 5 (the 7 mcsim reference outputs), fix 6 (hvcc self-test), fix 8 named
  (`patches/qemu-v11.1.3-pl330-mfifo-tag-count.patch:73`, `int push_idx` declared after a `return`; note only).
- New fix 9 (`-nostdin`) and fix 10 (round 3 checker fixes: `avcc_check.py` fails a High profile avcC with no High
  extension; `hvcc_check.py` prints its exit status; `tools/mcsim_es.py` takes ASCII digits only).
- Runs A/B/C: their scripts are now in `harness/r2`, `r2b`, `r2c`.
- DONE NTSC 119.88p line, DONE header line and DONE speed line made exact (real time only for 4K 50p).
- The r2b_sp50 card MP4 was deleted after its verify.txt passed; that clip exists only as md5, verify.txt and logs.

### Re-check logs (round 3)
- `tools/mcsim_es.py`: all 7 reference outputs byte-identical; 8 bad-argument cases exit 1, write no file, print no
  traceback (`~/fx2-work/r3/mcsim_cmp.log`).
- `hvcc_check.py` self-test: one hvcC byte changed in a copy of the m14 HS 4:2:0 clip. New script exit 1, the
  pre-round-2 script exit 0, the unchanged clip exit 0 (`~/fx2-work/r3/hvcc_selftest.log`).
- All 65 older clip folders (`harness/r3/recheck.py`, `~/fx2-work/r3/recheck_summary.txt`, `recheck_all.log`):
  - decode: 65 of 65 give 0 video and 0 audio lines;
  - JPG: 57 stand-in (decode), 7 none, 1 undecodable (first-rec);
  - header check: 59 exit 0 (48 avcC, 11 hvcC); 6 exit 1. Five are the known older folders (fhd-25p, fhd-50p,
    fhd-5994p-ntsc, 4k-5994p-ntsc, 50p-200m-cfexpress); the sixth is first-rec, whose ES is unknown.
  - The new "High extension missing" check fires on 0 clips. It has no test clip of its own.
  - The ES for 50p-200m-cfexpress and si-cfexpress comes from STATUS text, not a con.log [inference].

### Static findings (`notes/m14c_static.md`)
Addresses are objdump ones.
1. **FHD 119.88p stop.** libmpr sends EncStop from 5 sites (d845c ReachRecordableTime, d85d0 EncError, d8bcc
   RecError, da04c user RecStop, da7b0 MediaFull). The limit is a frame count, not bytes. Run 3 then showed which
   site fires (below).
2. **Shooting mode at boot** follows the Still/Movie/S&Q switch (key 0x71c9). Backup keeps the last position at file
   offset 0xa60d2 (`SHOOT_MODE_SWITCH_POSITION`). A Backup image alone is not enough; the switch report must also
   say movie. Run 3 showed the plugin's existing `keymap=66>71c9@2` does this (no plugin change) [inference, one save
   each, scripts differ: d1x used keymap `66>71c9=2` and snap_cfa_ok.sh, d2 used `66>71c9@2` and snap_cfa_dci.sh, both
   from the same Backup image].
3. **APO-disable flag:** Backup file offset 0x6686e. upm.ko reads it once at init; non-zero drops the APO fire
   message. Run 1 confirmed it (below). Which appFw caller sends 0x920114 with word1 0x920000 is [not traced].
4. **sinkpass full-boot oom:** cause not found from code. Run 1 then ruled out the "normal vblock" pool (below).
5. **TC/UB display type:** `BKID_APP_SETTING_TC_UB_DISP_SETTING`, file offset 0x95ed8 (0 Counter/Duration, 1 TC,
   2 U-Bit). Type 3 is the view's "not displayed" state, not a value of this setting. The note's menu path guess
   was wrong; Run 3 found the real one.
- The note's recipes use a relative `BACKUP_SRC=`. snap_cfa.sh and snap_shut_bk.sh change folder first, so
  `BACKUP_SRC` must be an absolute path, or the boot runs with no backup.

### Runs 1: full-boot recipe, sinkpass full boot, snapshot n2, ns1 menu, APO flag
Scripts: `harness/r3/` (queue1.sh, queue2.sh, fbpool.sh, save.sh, apo_hold.sh, snap_menu_m14_hold.sh). Plugin
`libcp_responder_cur.dylib` md5 43267ed6...; cfx binary md5 055a7366... (not rebuilt this round).

| Run folder | What | Binary | Frames (dur = video = rtmd = encoder stop) | MP4 md5 | Result |
|---|---|---|---|---|---|
| r3_fb_a | full boot, SD, no sinkpass, mccomp `@0:1:3:4`, W3=120 | cfx | 91 = 91 = 91 = 91 (audio 182) | 7daae50f1e9d1dea4c5fc333a9456255 | pass |
| r3_fb_b | full boot, SD, no sinkpass, mccomp `@1:3`, W3=200 | cfx | 103 = 103 = 103 = 103 (audio 206) | 7cbf88648ad4768b3d3f62aa97cf6213 | pass |
| r3_fb_sp | full boot, SD, sinkpass on, `@0:1:3:4`, W3=200, pool log | cfx | none | - | fail: oom at guest 222.3 s, REC never started |
| r3_n2_4k60_fail1/2 | REC from the first n2 save | cfx | none | - | fail: dead snapshot (0 acks, no screens) |
| r3_n2_4k60 | REC from the second n2 save, 4K 59.94p 200M 4:2:2 | cfx | 427 = 427 = 427 = 427 (audio 427) | cd6ed5755f00b02b297306a7b50bc52d | pass |
| r3_ns1_menu | ns1 menu screenshots | main 11.1.3 | no REC | - | done |
| r3_a1_hold | snapshot a1 (APO flag 1), idle hold | cfx | no REC | - | pass: 0 shutdown lines to guest 739 s |

- **Full-boot recipe separated.** Either change alone gave a clip in one cfx full boot each (r3_fb_a: `@0:1:3:4`
  with W3=120; r3_fb_b: `@1:3` with W3=200). The main binary was tested only with both changes (r2_fb_sd, W3=200).
  r2's t2 failed only with both old values. Use `@0:1:3:4`: it removes the wait for av-cam's cmd 4. Both boots showed
  `scr0039_shutdown` (Auto Power Off) after REC; it did not stop the clips.
- **sinkpass in a full boot.** The pool at 0xffffff80005d7720 [assumption, address from long.sh] reads size
  0x80000; free went 0x7f1c0 -> 0x7cc80 and stayed flat (low-water 0x79000). So the "normal vblock" pool did not
  run out. The oom file, read from a guest RAM dump (`r3_fb_sp/uipc_stat_kernel.txt`), says
  `oom triggered by qid:0x910042` and `- fblock (618432) free=0`. cp.log: acknowledged 182, sunk 20, passed 105
  (no clip boots: r3_fb_a passed 9281074e x1212, r3_fb_b x1260). With sinkpass, 3 of 3 comparable full boots failed
  (fail2, cfx_fail1, r3_fb_sp; fail1 is left out because it lacked INJ2). Without it, 5 of 5 reached REC (t2 reached
  REC but wrote no clip) [inference, small n].
- **n2** (NTSC CFexpress, Auto Power Off = Off): `BACKUP_SRC=$HOME/fx2-work/r2c/bk_ntsc_psoff.bin
  PA2=",lset=35f04/b9005281/x1=640" ./snap_cfa.sh save n2`. Backup diff vs n1: one byte, 0x91e02, 04 -> 00. The
  first save loaded dead twice; it was probably saved before the shooting screen settled [inference]. The second
  save works: no shutdown and no oom up to 323 s after the load (n1 shut down at +37 s).
- **ns1 menu:** Setup > Power Setting Option shows Power Save Start Time = Off
  (`clips/2026-12-02-r3-menu-evidence/ns1_power_setting_option_psst_off.png`).
- **APO flag:** f2's backup with byte 0x6686e = 01 (only that byte changed), saved as a1. Idle from kernel time
  206.1 s to 739.0 s after the load (533 s of guest kernel time; VM clock at save 107 s; why the kernel time resumes
  at 206 s: [not traced]) with 0 `scr0039_shutdown` and 0 `[Master][Shutdown]` lines in con.log; c1 (same backup
  without the flag) shut down at +67 s. apo_hold.sh's hold.log recorded no guest times (monitor defect: g0 is set
  before con.log has a time stamp), so this rests on con.log alone. n=1. a1 was saved while "Preparing Image Database
  File" was on screen.

### Runs 2: offered settings not yet recorded
Scripts: `harness/r3/runs2/`. Every run: cfx binary (con.log line 1), snapshot n2 (NTSC CFexpress) unless marked
f3 (PAL CFexpress). Each clip folder also holds menu_setting.png (the last menu surface before REC).

| Run folder | Setting | MEDIAPRO videoType | Frames (dur = video = rtmd = encoder) | MP4 md5 | Result |
|---|---|---|---|---|---|
| r3s_nhs60_100 | HS 4K 59.94p 100M 4:2:2 | HEVC_3840_2160_M42210P@L51HT | 224 | 16b69ae438ac2cc2140e8e002e0e2e7b | pass |
| r3s_nhs60_75 | HS 4K 59.94p 75M 4:2:0 | HEVC_3840_2160_M10P@L51HT | 216 | d90372a3525bc953e980958eabb48550 | pass |
| r3s_nhs60_45 | HS 4K 59.94p 45M 4:2:0 | HEVC_3840_2160_M10P@L51HT | 188 | 34a1eb2066e9829645d56116ae6cb25d | pass |
| r3s_nhs24_100 | HS 4K 23.98p 100M 4:2:0 | HEVC_3840_2160_M10P@L5HT | 220 | 09564484a919c32301d73934fed33ca2 | pass (2nd try) |
| r3s_nhs24_50h | HS 4K 23.98p 50M 4:2:2 | HEVC_3840_2160_M42210P@L5HT | 210 | 08ef7bd38b5bf2727049bb6d4b7ca637 | pass |
| r3s_nhs24_50 | HS 4K 23.98p 50M 4:2:0 | HEVC_3840_2160_M10P@L5HT | 236 | 2aa757c662f40d2881d2795a743141d1 | pass |
| r3s_nhs24_30 | HS 4K 23.98p 30M 4:2:0 | HEVC_3840_2160_M10P@L5HT | 263 | 1d7ea4b29dd27bbfebc566fdac5071ef | pass |
| r3s_n4k30_60 | S 4K 29.97p 60M 4:2:0 | AVC_3840_2160_HP@L51 | 197 | bee784c3a34b1705046338f2d8f1e4e3 | pass |
| r3s_n4k24_100 | S 4K 23.98p 100M 4:2:0 | AVC_3840_2160_HP@L51 | 241 | 08a04b6e1bd4ca490db42e75d1d0ebf0 | pass |
| r3s_n4k24_60 | S 4K 23.98p 60M 4:2:0 | AVC_3840_2160_HP@L51 | 224 | a8f96651eef305c07c089a444633be9f | pass |
| r3s_n4k60_150 | S 4K 59.94p 150M 4:2:0 (found on the list) | AVC_3840_2160_HP@L52 | 225 | a392566a785b4fc9eefeba9e958b1699 | pass |
| r3s_nfh120_60 | S HD 119.88p 60M 4:2:0 | AVC_1920_1080_HP@L51 | 189 | cfcbf0c5d66d2accce104511718e5e84 | pass |
| r3s_nfh60_25 | S HD 59.94p 25M 4:2:0 | AVC_1920_1080_HP@L42 | 225 | c447176a9f0ab2764b7c989a7fc571af | pass |
| r3s_nfh30_422 | S HD 29.97p 50M 4:2:2 | AVC50_1920_1080_H422P@L41 | 195 | 48c67ce26ee71b9bc798f6a5551df54c | pass |
| r3s_nfh30_16 | S HD 29.97p 16M 4:2:0 | AVC_1920_1080_HP@L4 | 183 | ec873d745ece22fe1de0d35006815335 | pass (2nd try, ES level 40) |
| r3s_nfh24_422 | S HD 23.98p 50M 4:2:2 | AVC50_1920_1080_H422P@L41 | 232 | df0c8185947bc2a685e59fccdfcf4824 | pass |
| r3s_nsihd30 | S-I HD 29.97p | AVC100_1920_1080_H422IP@L41 | 702 | 49e87c92d5df8cb68b9430dfa5cef503 | pass |
| r3s_nsihd24 | S-I HD 23.98p | AVC100_1920_1080_H422IP@L41 | 690 | 2b5eff5833e7f2dd1a9dec4a6a914500 | pass |
| r3s_pfh25_16 | PAL S HD 25p 16M 4:2:0 (f3) | AVC_1920_1080_HP@L4 | 212 | b48848084af1555a466fc4e6e68b626a | pass |
| r3s_nhs24_100_fail1 | HS 23.98p 100M, 1st try | - | none | - | fail: host load about 16.5 [not logged: read by hand; uptime logging started with queue3.sh]; menu keys stopped working, no REC |
| r3s_nfh30_16_fail1 | 29.97p 16M, 1st try | AVC_1920_1080_HP@L4 | 178 | 1df9512938ff4693b19fbdcf60a0d835 | fail: header check (avcC level 40, ES 41); not saved |

- Every pass row: captureFps = the selected rate, both decodes 0 lines, thumbnail decodes (mjpeg 1280x720 yuvj422p,
  0 error lines), header check exit 0 against the ES used, 0 SEGV/assert and 0 PCIe:STALL lines.
- Levels measured from the headers: HD 16M = level 40 (NTSC and PAL); S-I HD NTSC = 41; HS 4K 23.98p 4:2:0 = 150;
  S 4K 59.94p 4:2:0 = 52. New ES: `tools/mcsim_es.py --hevc --level 150` and `1920 1080 --level 40`
  (option files in `harness/r3/runs2/`).
- **Not offered by the camera:** NTSC HD 59.94p 16M. The 59.94p list holds only 50M 4:2:2, 50M 4:2:0 and 25M
  (`clips/2026-12-02-r3-runs2-menu-lists/`).
- **S-I DCI 4K (PAL and NTSC):** picking it opens dlg_set112_002 (reboot into 24.00p). Not recorded here; see Run 3.
- Audio (per rate; real counts per clip in `~/fx2-work/r3review/results.jsonl`): 2 packets per frame at 23.98p, 25p
  and 29.97p (S-I HD 23.98p too: 1380 for 690); 1 per frame at 50p (r3u_c2_fh50, r3u_c2_hs420), 59.94p and 119.88p
  (r3s_nfh120_60). Only S-I HD 29.97p is irregular: 1124 audio packets for 702 frames [grouping not traced].
- Bitrate is shown only on the menu. MEDIAPRO has no bitrate for the 4:2:0 and HS settings, and the stand-in stream
  is the same at every bitrate.

### Runs 3: SD coverage, TC/UB types, S-I DCI 4K, FHD 119.88p stop
Scripts: `harness/r3/runs3/` (queue.sh..queue8.sh, check.sh, run_w.sh, snap_menu_w.sh, snap_cfa_dci.sh).

| Run folder | Setting | Snap | Binary | Frames | MP4 md5 | Result |
|---|---|---|---|---|---|---|
| r3u_tc0 | TC/UB Disp. Setting = Duration; 4K 29.97p 140M 4:2:2 | n2 | cfx | 144 | 1bbbedc561777ad607d271374bd001bc | pass; cp.log `type=0` |
| r3u_tc2 | TC/UB Disp. Setting = U-Bit; same mode | n2 | cfx | 155 | 3302f58705a65f66a4eaaea1105b0104 | pass; cp.log `type=2`; 1 PCIe:STALL line |
| r3u_c2_fh50 | SD PAL, S HD 50p 50M 4:2:2 (AVC50 L42) | c2 | cfx | 233 | 8ff6b49caa3e9d14ef83e4f088d90f30 | pass |
| r3u_c2_hs420 | SD PAL, HS 4K 50p 150M 4:2:0 | c2 | cfx | 205 | 7dd68e552bb677ecc621bedbca8ae4cf | pass |
| r3u_ns1_fh60 | SD NTSC, S HD 59.94p 50M 4:2:2 (AVC50 L42) | ns1 | main 11.1.3 | 260 | fad159b2a0bb54bdc536c2a049d8931b | pass |
| r3u_c2_sihd50 | SD PAL, S-I HD 50p | c2 | cfx | none | - | blocked: dlg_rec_246_slot1 (needs V90 / CFexpress) |
| r3u_ns1_fh60_fail1 | first ns1 try, SETTLE=40 | ns1 | main 11.1.3 | none | - | fail: keys sent before the shooting screen returned |
| r3u_dci_fail1 | S-I DCI 4K, first d2 (no VPG200 policy) | d2 | cfx | none | - | fail: card-speed caution dlt25 |
| r3u_dci2, r3u_dci3 | S-I DCI 4K, second d2 | d2 | cfx | none | - | fail: guest froze after load (con.log 2 lines) |
| r3u_dci4 | S-I DCI 4K, third d2 | d2 | cfx | none | - | fail: red REC on screen, 0 messages to 805700f9, no `mcsim cmd` |
| r3u_tc3 | TC/UB type 3 attempt | n2 | cfx | none | - | no clip (by design) |
| r3u_lt30x/y/z | FHD 119.88p 30 s REC with ltrace (diagnostic) | n1 | cfx | dur 1878, encoder 1916 | 192802036a1abba5fdd4e5c4e82d1a7c | fails the clip check as expected; not saved |

- Pass rows meet the same checks as Run 2. r3u_c2_hs420: ffmpeg decodes 203 frames (the known HEVC edit list).
  r3u_tc2's one `PCIe:STALL:dw_pcie_read` line (guest 293 s) is outside the clip check; the same line is in older
  runs.
- **SD.** S HD 4:2:2 and HS 4:2:0 record on c2. S-I HD on SD is blocked by dlg_rec_246_slot1: the emulated SD card is
  UHS-I (240 Mbps at most) and S-I needs more than 600 (check type 4, Milestone 14) [inference that this check fired
  here; no ltrace on it]. NTSC on SD with menu keys works when the run waits for `rep_shooting -> scr0132_0001` in
  con.log (`run_w.sh WAITPAT=`); a fixed SETTLE of 40 s was not enough.
- **TC/UB menu path:** MENU > Setup > 8 Display Option > TC/UB Disp. Setting (Duration, TC, U-Bit). Keys on n2:
  `M L L R D x7 R . E .`, then U (Duration) or D (U-Bit), `E . M .`. The overlay draws "0:00:03" for Duration and
  "00 00 00 00" for U-Bit. Type 3 was not reached: "TC/UB Disp. Switch" on the MOVIE button (our REC input is the
  MOVIE button, gpio17 -> code 0x1f0) only cycles TC -> U-Bit -> Duration.
- **S-I DCI 4K.** d2 = `r2c/bk_dci24_psoff.bin` (camera-written plus one edited byte, 0x91e02 = 0; 0xa60d2 = 01) with
  `PA2=",lset=35f04/b9005281/x1=640,keymap=70f8>1ab:66>71c9@2:718c>1f0"`, saved with snap_cfa_dci.sh. The camera
  boots straight into movie mode: dlg_set132_001 and dlg_set113_002 do not appear; shooting screen "Fixed 24.00fps,
  D-4K". The second save froze on load, probably because a queued av-cam completion was pending at save time
  [inference]; snap_cfa_dci.sh now waits (up to 240 s, then saves anyway) until the last mccomp line in cp.log is a
  delivery, and that check runs 8 s before savevm. On the third d2, REC shows red but libmpr never sends
  the encoder start. `snaps/d2` (1.9 GB) is kept.
- **FHD 119.88p stop.** The 5-site ltrace (r3u_lt30x) shows only 0xd8bcc (RecError) fires. At 0x12b88c x0 = 0x766
  (remaining time not 0, so not MediaFull); at 0x1209c8 N = 0x30c (so not ReachRecordableTime). r3u_lt30y/z show
  NotifyMovieRecError(0, 2) reached through the error callback at libmpr 0xfdd54, called from
  `XavcsMovieWriter::FillStreamBuffer` at 0x11f164 (lr - base = 0x11f168). So the writer itself reports error 2 after
  1878 frames. The branch into that error block is [not traced].

### Final status
Replaced by the Final status at the end of Milestone 14d below (round 4). The round-3 lists are in
`~/fx2-work/r4/STATUS.md.before_14d`.

## Milestone 14d: round 4 (2026-12-02/03)
Round 4 had five parts: text fixes, script fixes with cheap checks, and three run sets (A: full boots, B: recording
coverage, C: diagnostic traces). Only one emulator ran at a time. Each start was gated by `pgrep -f
qemu-system-aarch64` (twice, with a random 2-6 s wait) and a 1-min load average below 8. Nothing was committed, no
branch was switched, nothing was installed, and nothing in `firmware/` or in an older clip folder changed. Binaries:
cfx md5 055a7366..., main 11.1.3 md5 44745a1e...; plugin `libcp_responder_cur.dylib` md5 43267ed6... (not rebuilt) [closeout: rebuilt by hand with `mcaudfree`, now md5 9e70188a..., see "Round 4 closeout"].
New clip folders are `artifacts/qemu-fx2/clips/2026-12-02-r4-*`: 11 clips and 2 screenshot-only folders (13 clips after the closeout). The MP4
md5s below were re-read from the saved copies when this section was written. Images are still gray stand-ins.

"Pass" adds three checks to the Milestone 14b clip check: YAVG 512 (or 128), 0 SEGV/assert lines, and captureFps
equal to the plugin `mcfps=` rate. The header check must use the ES that con.log's `mcsim=` names. Each saved r4
clip folder (the 11, later 13, with an MP4) has `pass.txt` and `run.txt` (the exact command); the 2 screenshot folders have
`README.txt` and `keys.txt`. Scripts: `harness/r4/` (copies of `~/fx2-work/r4/`).

### Text fixes (round 4)
The round-3 review's text points were fixed in the sections above and in `notes/m14c_static.md` (backups
`~/fx2-work/r4/STATUS.md.before_r4`, `m14c_static.md.before_r4`; edit scripts `~/fx2-work/r4/edit_status.py`,
`edit_static.py`). Main items: all 19 Runs 2 and 5 Runs 3 clips are in the mode table; superseded 14b lines are
marked; APO numbers read 206.1 s to 739.0 s (533 s guest kernel time); audio counts are per rate from
`~/fx2-work/r3review/results.jsonl`; the Final status got a "BLOCKED" list and the script defects C2-C6.

### Script fixes and cheap checks (round 4)
Backups: `~/fx2-work/r4/backups/*.before_r4`. Test logs: `~/fx2-work/r4/c1_test.log` .. `c6_test.log`. The tests ran
the changed lines on existing logs, not in a boot, unless noted.
- **C1 (BACKUP_SRC):** the save scripts (snap_cfa.sh, snap_cfa_ok.sh, snap_shut.sh, snap_shut_bk.sh,
  r3/runs3/snap_cfa_dci.sh) resolve the path with `realpath` before the cd; a failed copy stops the save. `run.sh`
  stops when `BACKUP=` names a missing file. Not yet used in a real snapshot save.
- **C2:** snap_cfa_dci.sh refuses to save when a mccomp completion is still pending after 240 s, and checks again
  after `hmp stop`. Used in a real save in Runs C (d3): it refused, as it should. It does not catch the d2
  failure: `snaps/d2` passes the check (`~/fx2-work/r4/c2_test.log`) yet has run 0xf6 open.
- **C3:** apo_hold.sh waits for the first kernel time stamp after the load. Used in Runs A (r4_a1_hold): hold.log now
  has guest times and the hold ended on time.
- **C4:** m14_run.sh and run_w.sh write `header check ES: <ES> (plugin mcsim=<ES>)` and fail when they differ. Not in
  r2b/runb.sh or r2c/runc.sh.
- **C5:** r3/runs2/save.sh writes run.txt. **C6:** r3/runs3/check.sh also checks SEGV, YAVG and captureFps; all 27
  r3 runs still pass, three made-up bad cases fail.
- **C7-C10:** comments only (avcc_check.py, cp_responder.c line 82; source md5 now c55d17ae..., dylib unchanged);
  r3/save.sh prints `md5 MISMATCH`.
- **High-extension test:** a copy of the r3-tc-type0 MP4 with the 4 High-extension bytes removed (boxes shrunk to
  match) makes avcc_check.py exit 1 ("High extension missing"); the unchanged copy exits 0 (`avcc_highext_test.log`).
- **`tools/mcsim_es.py --help`:** exit 1, usage line, no file, no traceback (`mcsim_help.log`).
- **ES files:** the 7 reference ES files match `r3/mcsim_cmp.log`; the other 9 ES files used by r3 clips regenerate
  byte-identically (`es_md5_check.log`).
- **Clip provenance:** `notes/r3_clip_provenance.md`: 27 of 27 r3 clips consistent (md5, run, binary, ES). 26 used
  cfx, r3u_ns1_fh60 used main. r3s_pfh25_16 and r3s_nfh30_16 used `r3/runs2/fhd420_l40.bin` from queue4.sh, not
  the queue.sh line.
- **(q) framemd5 on all four 14b match clips** (`framemd5_match.log`): each clip's decoded framemd5 equals its ES's,
  and every MP4 sample equals its ES frame (236/236, 370/370, 354/354, 389/389). The 1-byte IDR difference is the
  start code: ffmpeg's Annex B conversion writes 3 bytes (000001), `es2annexb.py` writes 4. ffmpeg outputs one
  decoded frame fewer than the sample count in each clip [not traced].

### Runs A: full boots and Auto Power Off
Scripts: `harness/r4/` (fb4.sh, fb4b.sh, keyrun4.sh, pass.sh, save.sh, runsA/queue*.sh). `fb4.sh` = r2/fb.sh with
NOSINK=1 and MCCMD=0:1:3:4 fixed, plus options BK, BTOFF, ES, MCFPS, CFA, W1, W2, W3, MAX; `fb4b.sh` adds SETTLE
and BOOTPAT. `~/fx2-work/r4/bk_fw_apo_off.bin` = `firmware/Backup.bin` with byte 0x6686e = 01 (cmp: one byte;
md5 7add4a14...; not copied to the repo). All clips: `AVC140_3840_2160_H422P@L51`, ES `es_match/h422_l51.bin`.

| Run folder | What | Binary | dur = video = encoder | MP4 md5 | Result / folder `2026-12-02-r4-*` |
|---|---|---|---|---|---|
| r4_fb_main | `NOSINK=1 MCCMD=0:1:3:4 r2/fb.sh` (W3=120) | main | 95 | 2ad422daabe16a7ed431e0e1582435bd | pass, `fb-main-w3-120` |
| r4_fb_cfx_b | repeat of r3_fb_b (`@1:3`, W3=200) | cfx | 120 | 12382d92a25d4aa2fe63c94fc233285f | pass, `fb-cfx-repeat-mccomp13-w3-200` |
| r4_fb_cfx_a, a2, a3 | repeat of r3_fb_a (W3=120) | cfx | none | - | fail (dead C1 + oom; boot SEGV at 17 s; early REC + oom) |
| r4_fb_apo | `BK=r4/bk_fw_apo_off.bin W1=420 MAX=1200 r4/fb4.sh` | cfx | 113 | 10293325b0a6b40487bca861f3e7a9a3 | pass, 428 s idle in movie mode, `fb-cfx-apo-off-idle-428s` |
| r4_fb_apoctl | same, plain firmware Backup (control) | cfx | none | - | `scr0132_0001 -> scr0039_shutdown` ~195 s after C1 |
| r4_fb_cfa3 | `CFA=1 W1=100 BK=r4/bk_fw_apo_off.bin r4/fb4.sh` | cfx | 76 | b200334284446ab79b5409ab59d53391 | pass, CFexpress, `fb-cfx-cfexpress-apo-off` |
| r4_fb_cfa, cfa2 | CFexpress, plain firmware Backup, W1=20 / 100 | cfx | none | - | fail (cfa: early REC hang, then oom at guest 272.7 s; cfa2: Auto Power Off before REC) |
| r4_fb_ntsc5 | `BOOTPAT=SDR104_Low SETTLE=15 W1=100 BK=r2c/bk_ntsc_psoff.bin BTOFF=0 MCFPS=30000/1001 r4/fb4b.sh` | cfx | 131 | b5d03825ac518c443ba150b0357783bd | pass, NTSC SD 4K 29.97p 140M 4:2:2, `fb-cfx-ntsc-sd-4k-2997p-140m-422` |
| r4_fb_ntsc, 2, 3, 4 | NTSC, earlier timings | cfx | none | - | fail (dead C1 + oom x3; early REC hang) |
| r4_a1_hold | `r3/apo_hold.sh a1 r4_a1_hold 600` (snapshot, SD) | cfx | no REC | - | pass: 600.7 s guest time (207.79 s to 808.51 s), 0 shutdown lines |

- Main binary, W3=120: passes (n=1). mcsim cmd 0, 1, 3 and 4 were all handled by the plugin. 0 scr0039_shutdown
  lines.
- r3_fb_b is now 2 of 2; r3_fb_a is 1 of 4. Over rounds 3 and 4, r2/fb.sh on cfx passed 3 of 6 boots
  (r3_fb_a, r3_fb_b, r4_fb_cfx_b pass; r4_fb_cfx_a, a2, a3 fail); with `@0:1:3:4` W3=120 it is 1 of 4.
- The APO-off flag also stops Auto Power Off in a full boot (r4_fb_apo vs r4_fb_apoctl, n=1 each).
- The CFexpress pass changed two factors (card and APO-off Backup). CFexpress with the plain Backup has not passed.
- The NTSC Backup `r2c/bk_ntsc_psoff.bin` is camera-written (0x73bcc = 1, 0x91e02 = 0); its Bluetooth byte is
  already 0, so the run uses BTOFF=0.
- [inference] Pattern from these boots: the SD card is set up three times (6 `BUS MODE` lines, for example
  r4_fb_main); the second setup ends with `BUS MODE: SDR104_Low`, the third (SDR50) comes after C1. In 4 of the 5 dead-C1 boots (r4_fb_ntsc, ntsc2, ntsc4, r4c_fb_nosink; not
  r4_fb_cfx_a), that line was the last console line when C1 was pressed. REC pressed
  14-24 s after C1 hung after mcsim cmd 0 (cfa, ntsc3, cfx_a3). Waiting for SDR104_Low + 15 s before C1 and W1=100
  before REC worked once (ntsc5; two factors changed together, n=1; neither was tried alone). The cause is
  [not traced].

### Runs B: recording coverage
Scripts: `harness/r4/runsB/` (queue.sh, queue2.sh; `snap_rec2.sh` = r3/runs3/snap_menu_w.sh plus REC2=1, a second
clip in the same session; `run_b.sh`; `passc.sh` = the pass rules for clip C000$CLIP, AVC or HEVC; `savec.sh`).
Results table: `~/fx2-work/r4/runsB_table.md`; each run's command is in `~/fx2-work/<run>.cmd`. Each setting was
checked on menu_setting.png before saving.

| Run folder | Setting | Snap / binary | Frames | MP4 md5 | Result / folder `2026-12-02-r4-*` |
|---|---|---|---|---|---|
| r4b_tc | REC, stop, W3=120, REC again (stored 4K 29.97p 140M 4:2:2) | n2 / cfx | 169 | 7aeef157cb2df457d29b4d0e78ec8ec4 | C0001 pass, `tc-continuity-c0001`; no C0002 |
| r4b_tc2 | same, W3=300 | n2 / cfx | 139 | 2a5fa70e95d855f29a5d15e41b4822f1 | C0001 pass, `tc-continuity-c0001-retry-w3-300`; no C0002 |
| r4b_c2_4k50 | PAL SD XAVC S 4K 50p 150M 4:2:0 | c2 / cfx | 190 | fdd7fa92e2a797b9ab17cff0ce711cdb | pass, `sd-pal-4k-50p-150m-420` |
| r4b_c2_fh100 | PAL SD XAVC S HD 100p 100M 4:2:0 | c2 / cfx | 210 | 305439b887c7f5a6eec7efa0edccdd8e | pass, `sd-pal-fhd-100p-100m-420` |
| r4b_c2_hs100 | PAL SD XAVC HS 4K 50p 100M 4:2:2 | c2 / cfx | 191 | 1d5fb0354394447a3ecbe4f91cbd130c | pass, `sd-pal-hs-4k-50p-100m-422` (ffmpeg decodes 189, the known HEVC edit list) |
| r4b_ns1_hs60 | NTSC SD XAVC HS 4K 59.94p 200M 4:2:2 | ns1 / main | 293 | 472d1aaee350dde77bef81093ca59c5b | pass, `sd-ntsc-hs-4k-5994p-200m-422` (decodes 291) |
| r4b_c2_si4k | PAL SD XAVC S-I 4K, select only | c2 / cfx | - | - | blocked by `dlg_rec_246_slot1`; `sd-pal-si-4k-v90-dialog` (screenshots) |
| r4b_ndci | NTSC S-I DCI 4K, select and confirm the reboot | n2 / cfx | - | - | `dlg_set112_002 -> scr0039_shutdown`, then nothing; `ntsc-si-dci-4k-reboot-confirm` (screenshots) |

- **TC continuity:** the second REC was accepted by the UI (red REC, name C0002 on screen; cp.log has the key and
  the sequence 0x41 enqueue), but the recording code never started: no hit on 0x381ce68 or 0x3918304, and no cmd 0
  or 1 to av-cam. The card holds only C0001. Its M01 LtcChangeTable has one entry, `value="00000000"`. [inference]
  The firmware writes TC 00000000 because the TC generator runs on the companion CPU, which is not emulated, so a
  C0002 would not show real continuity either.
- **S-I 4K on SD:** the card-speed dialog opens at once, as in ms1 [inference: the same type 4 check; no ltrace]. [Settled in the Round 4 closeout, Task A: the same type-4 check, ltrace r4z_c2_si4k_rc.]
- **NTSC S-I DCI 4K reboot:** after the confirm, ~130 s with one console line, QEMU did not exit (it runs with
  `-no-reboot`, so a guest reset would end it), and the guest timers kept running. Same as the PAL runs c_sidci_p
  and c_dcibk. The Backup is loaded read-only, so the new mode would not be kept anyway.

### Runs C: diagnostic traces
Scripts: `harness/r4/runsC/` (`w.sh` prints objdump off/word pairs for ltrace; queue.sh, queue2.sh; fb.sh and
fbpool.sh with a settable MAX; `o_fhd_lt_c*.txt` ltrace lists; `runs_open.py <cp.log>` lists scheduler runs with no
end; `imm.py`, `imm2.py`, `encl.py` constant scan). No clip was saved; the card MP4 copies of r4c_fh120, r4c_fh120b,
r4c_f2si and r4c_fb_sink stay in their run folders (closeout: r4c_f2si and r4c_fb_sink were saved later, see "Round 4
closeout"). Addresses are objdump ones.

| Run folder | What | Snap / binary | Result |
|---|---|---|---|
| r4c_c2_sihd | S-I HD select on SD, ltrace on RateCheck | c2 / cfx | type 4 check fires: 600 > 240 |
| r4c_fh120, r4c_fh120b | FHD 119.88p, writer-loop probes | n1 / cfx | 1878 written, encoder 1916 (same MP4 md5 192802036a1abba5... as r3u_lt30x) |
| r4c_d2 | REC on d2 with scheduler and libmpr probes | d2 / cfx | red REC, sequence 0x41 never starts, no clip |
| r4c_f2si | control: S-I 4K REC on f2, same probes | f2 / cfx | full chain, 565 frames, 0 decode errors (verify.txt: dur = packets = encoder 565, 0 video / audio / JPG decode errors; closeout: passed, saved) |
| r4c_fb_sink | full boot, SD, sinkpass on, `@0:1:3:4`, W3=200 | cfx | no oom to guest 367 s (the boot then ended in Auto Power Off, `scr0039_shutdown`), 90 frames, avcC exit 0 (verify.txt: dur = packets = encoder 90, 0 video / audio / JPG decode errors; closeout: passed, saved) |
| r4c_fb_nosink | full boot, SD, no sinkpass, `@0:1:3:4` | cfx | oom at guest 218.9 s, uipc_stat read |
| save d3 | d2 recipe plus `mccomp ...@0:1:3:4` | cfx | refused by snap_cfa_dci.sh (completion pending after 242 s); folder deleted |

1. **FHD 119.88p stop: writer side traced; cause disproved in the closeout (see "Round 4 closeout", Task B).** In `XavcsMovieWriter::FillStreamBuffer` the writer waits for audio in 100 ms
   steps (usleep 0x117718); the limit `[x29+0xe0]` = 10000 ms (`11ebe8 x0=2710`). After 100 sleeps
   (10.16 s host time) it reaches the error block, and with the "margin warning" flag `[x29+0xa73]` = 0 it sends
   error 2 (`11f158 x0=0` -> `fdd54 x1=2` -> RecError 0xd8bcc). Video was ready and the out ring had space; the
   writer sat in the "audio not accumulated" branch (`11f51c x0=0` exactly 100 times). Audio stopped because the
   plugin had 40 video entries pending = `mcahead=40`, and `enc_tick` stops making video and audio at that cap
   (plugin source `enc_tick`; cp.log `mcsim frame` lines in r4c_fh120b show video wi - rp at 34-41 at every
   sample from frame 50 on, so the cap holds for most of the take).
   So the stand-in feed causes the stop [inference: a real audio encoder is not held back by the video backlog].
   Why at frame 1878 every time: [inference, not traced] libmpr's per-entry audio duration rounds down (udiv at
   0x11d1c4), so 400/401-sample entries lag the video until 40 entries no longer cover a pass. Plugin fix (not
   built): keep making audio when only the video cap blocks, or count frames, or raise the cap.
2. **S-I HD on SD: proven.** At ENTER, RateCheck runs for codec 0xa (AVC Intra HD); the log struct has check type 4
   and rate 0xf0 = 240; the compare with 600 (`1058bc x0=0x258 x1=0xf0`) returns 0; InhBit 0x4000 is set; then
   `dlg_rec_246_slot1` opens. A card must report about 600 Mbps or more
   [inference: one compare seen, 600 against 240 fails; whether exactly 600 passes is not known].
3. **d2 S-I DCI 4K: the split is in the appFw scheduler, before libmpr.** On f2 the order is `2a29a58` -> enqueue
   0x41 -> START 0x41 -> `381ce68` -> `3918304` -> libmpr RecStart `ddda0` -> ... -> END 0x41. On d2, `2a29a58` and
   the 0x41 enqueue fire, then nothing: no START, no libmpr probe. Sequences 0x41, 0xf6, 0x180 and 0x175 are group
   0 (4-byte entries per sequence id at appFw 0x4a05e40, read from appFw.so; the same
   table as Milestone 12, "Next blocker: sequence 0x41 never runs"). In the d2 save, run **0xf6** started on the
   group-0 worker more than 42 s (host time, to the last ltrace line) before savevm and never ended;
   in the f2, n1, n2 and c2 saves it ends 54-306 ms (host time) after it starts. [inference] So 0x41 waits behind 0xf6.
   [inference, not traced] 0xf6 starts at the encoder close: in f2si at the REC stop, just before the plugin's
   `mcsim cmd 4` and av-cam's `mid=8` ack; in the d2 save 2 log lines before the `mid=8` ack. d2 opened the
   encoder at boot.
   The same 0xf6 also starts after the REC stop in r4c_f2si (n=1) and stays open, which [inference] is why C0002 never
   started in Runs B. What 0xf6 waits for is [not traced]; a plugin fix is not clear, so nothing was rebuilt.
4. **Full-boot oom: sinkpass is not needed for it.** This round the boot without sinkpass hit the oom (r4c_fb_nosink,
   guest 218.9 s; also r4_fb_cfa, r4_fb_cfx_a, a3 and three NTSC boots in Runs A) and the boot with sinkpass did not
   (r4c_fb_sink: no oom to guest 367 s (the boot then ended in Auto Power Off, `scr0039_shutdown`)). Count over the run folders `r2_fb*`, `r3_fb*`, `r4_fb*`, `r4c_fb*` (grep of con.log for
   `uipc_stat_kernel.txt Created`): with sinkpass 3 of 5 boots, without 7 of 21. Some boots ended before ~220 s
   (APO shutdown, the 17 s SEGV), so these are lower bounds. Queue 0x910042 belongs to utimer.ko (the kernel time
   service, `utimer_get_syscnt` / `utimer_get_schedclock`, about 430 call sites); it is only the first queue that
   found the pool empty [inference]. [inference: utimer.ko builds 0x910042 in code (movz/movk) and registers it
   with `osal_reg_sync_msg_queue_cb`; scan `~/fx2-work/r4/runsC/imm_910042.txt`; osal ids can be dynamic, see
   Milestone 12]. In both oom dumps queue id 0x3E0 holds 7355 messages, of 7681 (r3_fb_sp) and 7679 (r4c_fb_nosink) in all (`msgs`); 0x3E0
   matches qid 0x5503e0, which appFw uses with `osal_valloc_msg_wait` at 16 sites [inference]. The two dumped oom boots
   (r3_fb_sp, r4c_fb_nosink) stop at screen `scr0087_0005` and never reach `scr0008_0003`; r4_fb_cfx_a and
   r2_fb_sd_fail2 do the same. Three other oom boots (r4_fb_cfa, r4_fb_cfx_a3, r2_fb_cfx_fail1) reached
   `scr0008_0003` and then hit the oom. The NTSC oom boots show neither screen. Good boots reach `scr0008_0003`.

### Round 4 closeout (2026-12-03)
Backups of every edited file were kept in the local work folder. One emulator ran at a time.

**Saved clips.** Both passed every round-4 pass rule (`~/fx2-work/r4/close/pass_r4c_fb_sink.txt`,
`pass_r4c_f2si.txt`) and were saved with `harness/r4/runsB/savec.sh`. The md5 of each folder's MP4 equals its
`verify.txt` (re-read for this section). savec.sh then deleted the two card copies.

| Folder (`artifacts/qemu-fx2/clips/`) | Run | What | Frames | MP4 md5 |
|---|---|---|---|---|
| `2026-12-02-r4-fb-cfx-sinkpass-mccomp0134-w3-200` | r4c_fb_sink | full boot, SD PAL 25p, XAVC S 4K 140M 4:2:2, sinkpass on, `@0:1:3:4`, W3=200, cfx | 90 = 90 = 90 | 99800a34c496f4c2e0fdc255217291a0 |
| `2026-12-02-r4-si-4k-f2-ltrace-control` | r4c_f2si | snapshot f2, XAVC S-I 4K with the Runs C probes, cfx | 565 = 565 = 565 | bde42c2ad21f3c50142962f7281274fd |

- r4c_fb_sink has no `mcfps=` in con.log or cp.log. captureFps was checked against 25/1, the r4/pass.sh default
  [assumption]; the M01 says 25.00p and MEDIAPRO says 25p.
- FHD 119.88p (r4c_fh120, r4c_fh120b, md5 192802036a1abba5...) fails the frames rule (1878 = 1878, encoder 1916) and
  was not saved. r3u_lt30x, which made the same MP4, was never saved either (`~/fx2-work/r3/final/runs_3.txt` line
  47). So the two card copies are the only copies; they were kept.

**Script fixes.** Backups in `~/fx2-work/r4/close/backups/fx2-work/` and `.../backups/harness/`. Each harness copy
is cmp-identical to its `~/fx2-work` copy (re-checked for this section).
- `r4/runsC/queue2.sh` line 14 keeps `rc=$?` right after the save; line 15 logs `exit $rc`. `bash -n` passes. No
  other r4 queue script logs `$?`.
- `avcc_check.py` line 121 stops with "need SPS and PPS first, FAIL" (exit 1, no traceback) when the ES has fewer
  than 2 NALs. Tested on a 1-NAL and an empty ES; both saved clips above still exit 0. `hvcc_check.py` reads
  `nals[1]` (line 84) and may crash the same way [not traced; not changed].

**Task A: S-I 4K on SD, RateCheck.** Run `~/fx2-work/r4z_c2_si4k_rc` (snapshot c2, cfx, plugin md5 43267ed6...,
command `~/fx2-work/r4/close/taskA.cmd`, `NOREC=1`, the same 10-point RateCheck ltrace as r4c_c2_sihd). ENTER opened
`dlg_rec_246_slot1` ("SDXC V90 ... CFexpress VPG200. Slot 1"; screenshots only in the run folder).
- RateCheck ran twice with the same values: codec x0 = 0x9 (S-I HD gave 0xa; [inference] 9 = AVC-Intra 4K, no codec
  table read); log struct word 2 = 0xf0 (rate 240), word 3 = 4 (check type 4); compare `1058bc x0=0x258 x1=0xf0`
  (600 against 240) returned 0; InhBit as with S-I HD (105854 word 4 = 0x00004000).
- The only path difference from S-I HD: probe 10507c hit (x0=2) and 105104 did not. Which function 10507c is in is
  [not traced].
- Result: S-I 4K on SD is refused by the same type-4 check as S-I HD (600 > 240). This replaces the earlier
  "same check" inference.

**Task B: FHD 119.88p with a new plugin option `mcaudfree=1`.**
- Plugin change (`plugins/cp_responder.c`; diff `~/fx2-work/r4/close/cp_responder_audfree.diff`, old source
  `~/fx2-work/r4/close/backups/cp_responder.c.r4`): option `mcaudfree=1` (default off; needs `mcsim=`). When only the
  `mcahead` video cap blocks, `enc_tick` still writes audio entries, paced by host time; a new counter `enc.afr`
  holds the audio entries made. With the option off, `afr` equals `frame` at every audio write, so output is the
  same as before [inference from the diff; no default-off run was made].
- Built by hand with the `plugins/build.sh` flags into `~/fx2-work/r4/close/` (`plugins/build/` not rebuilt). Now in
  place as `~/fx2-work/libcp_responder_cur.dylib`: md5 9e70188afc661c7872b8ebf7bc88789e. The old r4 dylib is
  `~/fx2-work/r4/close/libcp_responder_r4.dylib` (md5 43267ed6953c09fe7ced71606415fea0).
- Runs r4z_fh120_af and r4z_fh120_afb (n1, cfx, r4c_fh120 keys, `mcfps=120000/1001,mcaudfree=1`, W2=100,
  thread=multi speed mode; commands in `~/fx2-work/r4z_fh120_af*.cmd`; afb adds the r4c_fh120b probes): both wrote
  1878 frames, encoder stop after 1916, MP4 md5 192802036a1abba5fdd4e5c4e82d1a7c (the same as r4c_fh120), 0
  SEGV/assert. Not saved.
- The option worked: by frame 37 the cap blocked and audio-only entries had begun (audio counter 50 at frame 37).
  The audio counter (`enc.afr`, all audio entries, logged every 25th) reached at least 2575 against 1916 video
  frames, so at least about 659 audio-only entries. At frame 1875 there
  were 190 audio entries pending, about 697 at the end.
- The writer still sat in the "audio not accumulated" branch (`11f51c x0=0` before 49 of the 50 sleeps (`11ed38`); video ready,
  `11f2ec x0=1`; out ring had space). The error is now 0xb (`fdd54 x1=b`, return address libmpr +0x11b268) after about
  5 s, not error 2 after 10 s. [inference] 0xb comes from the audio ring nearly filling once video stalled.
- So the `mcahead` explanation in Runs C 1 is disproved as the cause, and so is the rounding-lag idea. What the
  check at 0x11f510-0x11f524 tests is [not traced]. Use `mcaudfree=1` for diagnosis only: it can fill the audio ring.
- The two card copies stay in the r4z_fh120_af* run folders (same md5 as above).

### Final status (round 4; replaces the Milestone 14c lists)
"Pass" = the full clip check of Milestone 14b (plus the round-4 checks where the run is from round 4). Each item
names its evidence.

**DONE**
- REC writes MP4 clips that pass the clip check, each in a saved clip folder (snapshot loads, thread=single unless
  marked):
  - CFexpress PAL (f2 / f3): XAVC S 4K 25p 140M 4:2:2, 100M and 60M 4:2:0; 50p 200M 4:2:2, 150M 4:2:0. XAVC S HD 100p
    100M and 60M 4:2:0; 50p 50M 4:2:2, 50M 4:2:0, 25M 4:2:0; 25p 50M 4:2:2, 50M 4:2:0, 16M 4:2:0 (r3s_pfh25_16). XAVC
    S-I 4K 50p and 25p; S-I HD 50p and 25p. XAVC HS 4K 50p, all five settings.
  - CFexpress NTSC (n1 / n2): XAVC S 4K 59.94p 200M 4:2:2 and 150M 4:2:0; 29.97p 140M 4:2:2, 100M and 60M 4:2:0;
    23.98p 100M 4:2:2, 100M and 60M 4:2:0. XAVC S HD 119.88p 100M and 60M 4:2:0 (takes up to 1833 frames / 15.29 s
    pass; ~16 s stops by itself, explained below); 59.94p 50M 4:2:2, 50M and 25M 4:2:0; 29.97p 50M 4:2:2, 50M and
    16M 4:2:0; 23.98p 50M 4:2:2 and 50M 4:2:0. XAVC HS 4K 59.94p 200M and 100M 4:2:2, 150M, 75M and 45M 4:2:0;
    23.98p 100M and 50M 4:2:2, 100M, 50M and 30M 4:2:0. XAVC S-I 4K 59.94p, 29.97p, 23.98p; S-I HD 59.94p, 29.97p,
    23.98p.
  - SD, PAL: XAVC S 4K 25p 140M 4:2:2 (c1, c2; both binaries); XAVC S 4K 50p 150M 4:2:0 (c2, r4b_c2_4k50); XAVC S
    HD 100p 100M 4:2:0 (c2, r4b_c2_fh100); XAVC S HD 50p 50M 4:2:2 (c2); XAVC HS 4K 50p 200M 4:2:2 (c1), 150M 4:2:0
    (c2) and 100M 4:2:2 (c2, r4b_c2_hs100).
  - SD, NTSC (ns1, main binary): XAVC S 4K 29.97p 140M 4:2:2; S HD 59.94p 50M 4:2:2; XAVC HS 4K 59.94p 200M 4:2:2
    (r4b_ns1_hs60).
  - Every setting on the Milestone 14b "not recorded" list is now recorded, except S-I DCI 4K (STILL OPEN) and NTSC
    HD 59.94p 16M, which the camera does not offer (menu screenshot).
- Full boot without a snapshot, no sinkpass, XAVC S 4K 140M 4:2:2, n=1 per row unless marked:
  - SD, PAL 25p: `NOSINK=1 MCCMD=0:1:3:4 W3=200 r2/fb.sh <tag> <QEMU tree>`: cfx (r2_fb_cfx_t3) and main (r2_fb_sd).
  - `NOSINK=1 MCCMD=0:1:3:4 W3=120 r2/fb.sh`: cfx 1 pass in 4 tries (r3_fb_a; r4_fb_cfx_a, a2, a3 failed).
  - Main binary with W3=120: pass (r4_fb_main, clip `2026-12-02-r4-fb-main-w3-120`, md5 2ad422da..., n=1).
  - `NOSINK=1 W3=200 r2/fb.sh` (default mccomp `@1:3`): cfx, 2 of 2 (r3_fb_b, r4_fb_cfx_b).
  - APO-off Backup with 428 s idle in movie mode before REC: cfx (r4_fb_apo).
  - CFexpress with the APO-off Backup: cfx (r4_fb_cfa3).
  - NTSC SD 29.97p, camera-written NTSC Backup, C1 15 s after `BUS MODE: SDR104_Low`, W1=100: cfx (r4_fb_ntsc5,
    after 4 failed tries; two factors (C1 timing and W1) changed together, n=1).
  - Always pass W3: fb.sh's default is W3=120 (`harness/r2/fb.sh:16`).
- Full boot with sinkpass, `@0:1:3:4`, W3=200, SD PAL 25p 140M 4:2:2: cfx pass, no oom to guest 367 s (the boot then ended in Auto Power Off, `scr0039_shutdown`) (r4c_fb_sink,
  clip `2026-12-02-r4-fb-cfx-sinkpass-mccomp0134-w3-200`, md5 99800a34..., n=1; the oom count is in STILL OPEN).
- avcC / hvcC header equals the stream's SPS for every clip folder from the match track on, including all 27 round-3
  and 13 round-4 clips (11 + 2 from the closeout); the five older folders that differ are superseded by matched clips
  (`~/fx2-work/r3/recheck_all.log`, round 3; r4 clips: each folder's `pass.txt`). The "High extension missing" branch now has a test (`r4/avcc_highext_test.log`).
- (q) framemd5: all four 14b match clips decode to the same frames as their ES; the 1-byte IDR difference is a 3- vs
  4-byte start code (`~/fx2-work/r4/framemd5_match.log`).
- Idle shutdown understood and avoided two ways. (1) Power Save Start Time = Off in snapshots f3 (r2_long: 1000 s
  idle hold, no shutdown), c2, ns1 (Off shown on a menu screenshot) and n2 (one Backup byte); c2, ns1 and n2 had no
  shutdown in runs of up to about 300 s after the load, but those runs had menu keys and REC, so they are not idle
  tests. (2) The APO-disable flag, Backup byte 0x6686e = 1: snapshot a1 idle 533 s (r3_a1_hold) and 600.7 s
  (r4_a1_hold) of guest time with no shutdown; full boot r4_fb_apo idle 428 s with no shutdown, while the control
  without the flag shut down ~195 s after C1 (n=1). The ~900 s osal pool exhaustion is avoided on snapshot loads by
  `sinkpass=9281074e` (r2_long).
- TC/UB display types 0 (Duration) and 2 (U-Bit), chosen in the camera's own menu, and type 1 (TC), the stored
  setting in every snapshot, reach the plugin overlay (cp.log `type=0/1/2`; clips r3-tc-type0, r3-tc-type2, m14). The
  U-Bit screenshot shows "00 00 00 00", so type 2 rests mainly on cp.log `type=2` [inference].
- S-I DCI 4K: the camera boots straight into 24.00p D-4K movie mode from a camera-written Backup with one edited byte
  (0x91e02 = 0) plus `keymap=66>71c9@2` (snapshot d2). That keymap@2 causes it is [inference, one save each, scripts
  differ]. REC still writes no clip (STILL OPEN). Runs C 3: sequence 0x41 is enqueued but never starts, and run 0xf6
  is still open from the save [inference: 0x41 waits behind 0xf6].
- S-I HD and S-I 4K on SD: RateCheck type 4 compares 600 with the card's 240 and refuses (ltrace: r4c_c2_sihd, codec
  0xa; r4z_c2_si4k_rc, codec 0x9, closeout Task A); a card needs about 600 Mbps or more [inference: one compare value
  seen].
- In the opt-in speed mode (thread=multi + `x-cnt-no-bql`, snapshot loads only): 4K 50p at 48.7-49.7 frames per host
  second (the plugin's 50 fps pace) in five ~90 s takes (sp1, sp11, x_sp50, r2b_sp50, r2b_sp50n); FHD 119.88p
  83.5-113 frames per host second in 8 of the 10 key-stopped takes that pass (sp4/5/6/8/9, x_sp120, r2b_lt15,
  r2b_lt17; the other two, sp7 and r2b_sp120, read 121.6 and 130.9 because the stop lands after the key).
- Plugin and script fixes 1-10 (fix 8 note only) and round-4 fixes C1-C10, plus the closeout fixes (queue2.sh `rc`, avcc_check.py 1-NAL stop); clip re-check of all 65 older folders,
  the mcsim / hvcc self-tests, ES md5 check and r3 clip provenance, with saved logs (above).

**BLOCKED: needs a new model or outside input** (none of these is shown impossible)
- Real image content: no sensor, ISP or hardware-encoder model (registers [not traced]), so every frame is a gray
  stand-in. A real FX2 stream could be fed through `mcsim=` [not tried; no real clip on disk].
- Real encoder SPS fields (VUI, entropy coder, POC type) and per-setting bitrates: the stand-in stream is the same
  at every bitrate. They need a real FX2 clip as input.
- The camera's own TC/UB overlay and real time code: the companion processor (cpapp-b, `cpapp-b.bin` on disk) draws
  the overlay on its own OSD plane and [inference] runs the TC generator; it is not emulated (a second machine
  model). The overlay on the screen captures in the clip folders is the plugin stand-in `cpwidget=`. The MP4s carry
  the `mcsim=` stand-in stream, and the M01 LTC table has one entry, 00000000 at the end frame (r4b_tc) [inference: 00000000 for the whole
  clip].
- A real thumbnail: the JPEG/resize engine is not modelled. The camera writes an EXIF-only file; the JPG in each clip
  is the plugin stand-in `mcthm=` (same flat-gray image every time). It shows the write path works, not the camera's
  thumbnail.
- Card acceptance beyond UHS-I: the emulated SD card reports 240 Mbps. XAVC S-I HD on SD is refused by RateCheck
  type 4 (proven by ltrace; it needs about 600 Mbps or more [inference: one compare seen, 600 against 240]); S-I 4K on SD is refused by the same type-4 check (ltrace, closeout
  Task A). A
  UHS-II SD card model is possible but not written (QEMU has none). Who fills the 240 Mbps field is [not traced].
- Only real-hardware ground truth (how a real camera or a real card behaves) cannot be shown in the emulator.

**STILL OPEN** (next step)
- **Scheduler run 0xf6 never ends** after an encoder close (d2 boot-time encoder; after the REC stop in r4c_f2si,
  n=1). [inference] It blocks S-I DCI 4K REC on d2 and a second REC in one session (no C0002 in r4b_tc,
  r4b_tc2). Next: find what 0xf6 waits for (START/END probes on a two-REC run; a d2 re-save with only `@0:1:3`).
  `snaps/d2` is kept.
- **NTSC S-I DCI 4K:** confirming the mode change goes to `scr0039_shutdown`, then nothing (no reset, QEMU stays up).
  Next: find what the firmware does after scr0039_shutdown to reboot, and which piece the emulator lacks [not traced].
- **FHD 119.88p over ~16 s:** the plugin change (`mcaudfree=1`) was built and run twice; the stop did not move (1878
  frames, error 0xb instead of 2), so the `mcahead` cause is disproved (closeout Task B). Next: find what the
  "audio accumulated" check at 0x11f510-0x11f524 tests [not traced]; one idea (not checked) is the per-pass audio
  ts/duration compare or the audio ES area.
- **Full-boot oom** (with or without sinkpass): the osal message pool runs out at guest 219-335 s (219-222 s in the 5
  dead-C1 boots); queue id 0x3E0
  (qid 0x5503e0 [inference]) holds 7355 messages; 0x910042 (utimer.ko) is only the victim. Next: find who receives
  0x5503e0 and stops freeing, and why some oom boots stick at `scr0087_0005` (r3_fb_sp, r4c_fb_nosink,
  r4_fb_cfx_a, r2_fb_sd_fail2). Full boots under thread=multi are still
  unsafe (Milestone 5 race, cause not found).
- **Full-boot timing:** C1 pressed right at the second SD setup (`BUS MODE: SDR104_Low`) gives a dead UI, and REC
  14-24 s after C1 hangs after mcsim cmd 0 [inference from 8 boots, not traced]. Next: try SDR104_Low + 15 s and a
  fixed W1 ~100 s on PAL SD (needs the APO-off Backup, or Auto Power Off may come first, r4_fb_cfa2). The fb.sh
  "movie ready" wait is not a safe REC trigger (3 of 6 cfx r2/fb.sh boots pass). CFexpress with the plain Backup has not
  passed. Every new full-boot recipe is n=1.
- **TC/UB type 3 (not displayed):** not reached. Next: find what sets the view's hidden state (DISP display modes
  are a candidate [inference]; no emulated DISP key).
- **Snapshot saves:** the first n2 save and the second d2 save were dead on load. snap_cfa_dci.sh now refuses to save
  with a pending completion (used once, d3). It does not catch a d2-type dead save: `snaps/d2` passes the check
  (`~/fx2-work/r4/c2_test.log`) yet has run 0xf6 open. Next: give snap_cfa.sh the same wait for a settled shooting screen.
  The C1 BACKUP_SRC fix is tested on logs only, not in a real save.
- **Script leftovers:** r3/runs2/check.sh has no PASS logic; hvcc_check.py may raise IndexError on an ES with one
  NAL (line 84, [not traced]; avcc_check.py and queue2.sh were fixed in the closeout); r2b/runb.sh and r2c/runc.sh lack the C4 header-ES line; fb4.sh and fb4b.sh are not merged.
- **APO flag:** a1 was saved during "Preparing Image Database File"; the kernel time after the load starts at about
  206-208 s while the VM clock at save was 107 s [not traced].
- **SD coverage:** only the SD settings in DONE are recorded; other offered SD settings are untried. S-I on SD is
  BLOCKED.
- **PL330 patch:** `int push_idx` declared after a statement (`patches/qemu-v11.1.3-pl330-mfifo-tag-count.patch:73`,
  fix 8, note only), not fixed.
- **PCIe:STALL** lines (r2_fb_cfx_t3 at 13.3 s, r3u_tc2 at 293 s) [not traced].
- **f3:** its source image is lost; f3 runs show no "Remove PCIe RC" line, yet keys work [not traced].
- **x_nfh60's lost REC stop** (did not recur); speed-mode safety; PL330 patch behaviour-neutral [assumption].
- **Audio / decode counts:** N of N+1 audio entries written; the 1024 + 577 regrouping at 59.94p; S-I HD 29.97p 1124
  audio packets for 702 frames; ffmpeg decodes one frame fewer than the MP4 sample count in the match clips
  [not traced].
- **Checker / old clips:** first-rec's ES is unknown and its JPG (also on the shutr1 / shutrsd cards) does not
  decode; 14 card MP4 copies in `~/fx2-work` stay because they have no verify.txt or matching artifact, plus 4
  card copies of the failing FHD 119.88p clip (r4c_fh120, r4c_fh120b, r4z_fh120_af, r4z_fh120_afb; md5
  192802036a1abba5...; no saved copy exists, r3u_lt30x was not saved). Delete or keep: the owner decides.
- **mccomp `@1:3`:** the guest time of av-cam's cmd 4 (only bounded: 120-200 s after the stop).
- **[not traced]:** which appFw caller sends 0x920114 with word1 0x920000; what opens dlg_set132_001 at boot; which
  sender (appFw 0x1ac89d4 or libObj grm) sends 0x8280074d to 0x9281074e, and what it carries; the TC regen table;
  the code that fills the HEVC edit-list media_time; why HS 4K is held at 50p in PAL; which 0x920204 sender fired at
  +35 s on f2; why av-cam sends cmd 0x2001 ~5 times a second; which command fails at SDR104; `dlg_rec_249_slot1`;
  why the early Bluetooth state change leads to the updater exit; MEDIAPRO `AVC100_` for every S-I HD setting; the 3
  other Backup bytes in r2_shut2's confirm step; RecAttribute+0x34 = intra flag [assumption].
