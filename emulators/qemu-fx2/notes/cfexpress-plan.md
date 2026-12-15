# CFexpress Type A on sony-fx2: QEMU implementation plan

Date: 2026-12-01. Status: plan only. Nothing here has been built or run yet.
Sources: the verified findings of the CFexpress static analysis (three passes), sony_fx2.c,
STATUS.md, and the QEMU 11.1.3 tree at ~/sony-fx2-qemu-11.1.3.
Tags: [V] = verified in code, dtb or a measurement. [I] = inference.

## 0. Summary

- The CFexpress slot is **pcie_m0**, not pcie_n. mcmn target 0xb0 maps to channel index 1,
  and kernel `pcie_ch_name[1] = "pcie_m0"` [V].
  The sony_fx2.c comment above `FX2_PCIEN_DBI` ("the candidate endpoint here is the CFexpress
  Type A slot") is wrong and should be fixed. So is "inbound iATU is never enabled":
  pcie_n has `cxd90057,pci32` [V].
- **Plan:**
  1. Reuse the existing `FX2PcieState` model (fx2-pcie-n) with pcie_m0 constants.
  2. Add a DesignWare MSI trap to that model.
  3. Add a small patch so QEMU's nvme can offer plain MSI.

  Do not use QEMU's `hw/pci-host/designware.c` (see 1.1).
- **Interrupts are the one hard blocker** [V]:
  - Sony's `dw_msi_setup_irq` rejects MSI-X with -EINVAL (vmlinux 0x247408).
  - The dtb's pcie_m0 `interrupt-map` routes only child pin 0, so INTx gives `pdev->irq = 0`.
  - QEMU's nvme has MSI-X only.
  - The machine uses a GICv2 with no v2m, so `msi_nonbroken` is false. `msix_init` therefore
    returns -ENOTSUP and the nvme device ends up **pin-only**.
    Source: hw/pci/msix.c:332 and hw/nvme/ctrl.c:9179 ("do not error out").
- No model change is needed for detection. The GPIO, Front message and mcmn path already
  reached pcie_m0 bring-up once by accident [V]. STATUS.md ~862: a phantom CFexpress card
  (gpio17 bit 20 = 0) made the camera bring up pcie_m0, which then looped on "phy link never
  came up".

## 1. Devices to add to sony_fx2.c

### 1.1 Why not QEMU's designware.c

`hw/pci-host/designware.c` exists in 11.1.3 (CONFIG_PCI_EXPRESS_DESIGNWARE), but it is the
i.MX6/7 host and does not fit here:
- Its root port is a `PCIDevice` whose config space is the DBI.
- It detects link-up only through DBI 0x72c, while Sony uses PHY+0x201b8.
- It has no W1C quirk at DBI 0x104, and Sony's `err_stat` needs one.
- Its MSI status 0x830 is W1C (XOR), but Sony's `dw_handle_msi_irq` never writes 0x830 [V],
  so the IRQ would never drop.
- It is only built for the i.MX boards.

`fx2-pcie-n` already handles all the Sony quirks and enumerated a test endpoint
(`0004:01:00.0`, STATUS.md ~752). Take **only the MSI-trap pattern** from designware.c,
lines 94-125 (`designware_pcie_root_msi_write` and `update_msi_mapping`).

### 1.2 Make FX2PcieState per-instance (small refactor)

Today the constants are baked into the code. Move them into the state:

| field | pcie_n (today) | pcie_m0 (new) | source |
|---|---|---|---|
| DBI base/size | 0xF6400000 / 0x380000 | **0xF6800000 / 0x380000** | dtb /soc/pcie_m0 reg "ctrlreg" [V] |
| config window | 0xC0000000 / 0x20000 | **0xC8010000 / 0x20000** | dtb reg "config" [V] |
| MEM (identity) | 0xc2000000.. | **0xC8030000 + 0x3FE0000** (0x82000000), prefetch **0xCC010000 + 0x3FE0000** (0xc2000000) | dtb ranges [V] |
| PHY link word | 0xF11201B8 | **0xF11601B8** = phy_reg 0xF1140000 + 0x201b8, reads 0x2 | dtb phy_reg; vmlinux 0x249330 `(rd(phy+0x201b8)>>1)&1` [V] |
| SPI | 0xae | **0xa8** (level-high) | dtb interrupts <0 0xa8 4> [V] |
| bus name | "pcie-n" | **"pcie-m0"** | |
| root_bus_path | "0004:00" | **"0001:00"** | dtb linux,pci-domain 1 [V] |

Changes:
- `fx2_pcie_cfg_target()` uses `s->cfg_base` in place of `FX2_PCIEN_CFG`.
- `fx2_pcie_root_bus_path()` returns `s->path`.
- `fx2_create_pcie_n()` becomes `fx2_create_pcie(sysmem, gic, &params)`.
- Add the machine property **`pcie-m0=on`** next to `pcie-n` (FX2_BOOL_PROP plus
  class_property_add_bool).
- Keep pcie_n working exactly as it does now.
- No change is needed for the region overlap: DBI and phy_reg sit inside `fx2.iomem`
  (unimplemented 0xF0000000/0x10000000, sony_fx2.c:2790), and the model's regions overlay it
  at priority 1 as pcie_n already does.

Root-complex quirks are already right for m0 (same driver, vmlinux `dw_plat_pcie_probe`) [V]:
- 0x72c reads 0x10.
- 0x104 reads 0 and is W1C.
- Viewport 0x900 and the 8 regions.
- CFG0/CFG1 route to devfn 0 of the secondary bus.
- RC BARs and ROM read 0.

### 1.3 MSI controller (new, m0 only; it is harmless on n)

These offsets are in the DBI. The stock DW layout matches the vmlinux code for 0x820, 0x824
and 0x830 [V]. 0x828 and 0x82c are the stock layout [I].

- **0x820/0x824 (addr lo/hi):** store them in `own[]` as now. After each write, compute
  `base = lo | hi<<32` and run `memory_region_set_address(&s->msi_trap, base)` and
  `memory_region_set_enabled(&s->msi_trap, base != 0)`.
  Sony's `msi_init` writes the physical address of a `__get_free_pages` page here
  (vmlinux 0x2479b0) [V]. It is in DRAM (`FX2_RAM_BASE` 0x4_0000_0000), so hi != 0 and the
  endpoint must use 64-bit MSI.
- **The trap:** a 4-byte io region, `memory_region_add_subregion_overlap(sysmem, 0, trap, 10)`,
  disabled at start. Priority 10 puts it above RAM. Endpoint DMA goes to
  `address_space_memory`, because the pci bus has no IOMMU and m0 has no inbound ATU (no
  `cxd90057,pci32`) [V].
  On write: `status |= BIT(val & 31) & enable(0x828)`. If `status & ~mask(0x82c)`, raise
  SPI 0xa8.
- **0x830 (status):** a read returns `status`, then **clears it and lowers SPI 0xa8**
  (clear on read). A write is also W1C, in case `dw_msi_irq_chip`'s ack writes it. That is
  open: 0xffffff80086a8328 is not decoded.
  Sony's handler reads PHY+0x2026c, calls clear_Interrupt0/1, then reads only 0x830 and
  never writes it (vmlinux 0x247880) [V].
- Log a guest error once when an MSI write arrives while its enable bit is 0. Then it is
  clear right away whether 0x828 is really the enable register.
- In `fx2_create_pcie` for m0, set **`msi_nonbroken = true;`** (hw/pci/msi.h). Without it,
  `msi_init` in the endpoint fails with -ENOTSUP (hw/pci/msi.c:202). This is justified
  because the RC now really delivers MSI.

INTx: leave `pci_bus_irqs` → SPI 0xa8 in place. It does no harm, but it never reaches
Linux, because the dtb maps no pins 1..4 for m0 [V].

### 1.4 Endpoint: stock `-device nvme` plus one QEMU patch

New file `patches/qemu-v11.1.3-nvme-msi.patch`. `setup-qemu.sh` already applies every
`patches/*.patch` idempotently. The patch has four parts, about 25 lines in hw/nvme/ctrl.c:

1. Property `DEFINE_PROP_BOOL("x-msi-only", NvmeCtrl, params.msi_only, false)` and the
   field in `NvmeParams` (hw/nvme/nvme.h).
2. In `nvme_init_pci` (around line 9147): if `msi_only`, skip MSI-X. Register BAR0 as in the
   `msix_exclusive_bar` branch (iomem only, `bar_size = nvme_mbar_size(n->num_queues, 0,
   NULL, NULL)`), then call `msi_init(pci_dev, 0, 1, true, false, errp)`. That gives
   1 vector, a 64-bit address and no per-vector mask. With one vector Linux uses one I/O
   queue that shares vector 0 with admin, and Sony's multi-MSI path
   (`dw_msi_setup_irqs`) is never used.
3. In `nvme_irq_assert` (line 680): after the `msix_enabled` branch, add
   `else if (msi_enabled(pci)) { msi_notify(pci, cq->vector); }`.
   In `nvme_irq_deassert` and `nvme_irq_check`: return early when `msi_enabled(pci)`.
4. Nothing else. Linux 4.9 tries MSI-X first. With no MSI-X capability that fails, and it
   falls back to MSI [I, stock 4.9 `pci_alloc_irq_vectors`; nvme.ko's own fallback was not
   disassembled].

Why stock nvme is good enough otherwise [V]:
- nvme.ko and nvme-core.ko are stock 4.9 and bind class 010802. Nothing checks the
  VID/DID.
- Stock QEMU fills Identify 0xC00/0xC77 with zeros. The "CFexpress" signature there only
  changes the type code (0x8700 vs 0x8701) and is not needed to mount.
- SSVID != 0x104d, so no power-state Set Features is sent.
- One namespace from `drive=` gives the Active NS list {1}, which is what user space
  requires.
- The device is PCIe-only (INTERFACE_PCIE_DEVICE) and plugs into the model's TYPE_PCI_BUS
  with 4 KiB of config space, so /proc/bus/pci shows at least 0x100 bytes.

Command line:
```
-machine sony-fx2,...,pcie-m0=on,gpio17-model=on,sd-slot=on
-drive if=none,id=cfa,format=raw,file=cfa.img
-device nvme,bus=pcie-m0,addr=0,serial=FX2CFA0001,drive=cfa,x-msi-only=on
```
`cfa.img`: a sparse 80 GiB image (a real Type A size), MBR + exFAT, made on the Mac the same
way as the SD `card.img`.

## 2. PHY and ATU stubs

- **PHY (phy_reg 0xF1140000/0x40000):** only the word **0xF11601B8 = 0x2** is needed
  (link up). That is enough for `dw_pcie_valid_device` to scan bus 1 and for
  `wait_for_link` to pass [V]. The rest stays in `fx2.iomem` (reads 0, writes ignored), and
  each of those registers is harmless at 0 [V]:
  - SRAM ready poll PHY+0x200ac bit 2: it times out after 200 tries, prints
    "PHY SRAM timeout" and skips the SRAM load. This is not fatal.
  - The fatal ready poll PHY+0x2038c needs `(v&3)==0`, so 0 passes.
  - PHY+0x2026c is read by the MSI handler; 0 means no INTx bits.

  Optional, only to quiet the log: make PHY+0x200ac read 0x4. The SRAM image is built into
  the kernel and equals pcie_phy_fw.bin, so it does not need to be modelled [V].
- **ATU:** the outbound viewport is already modelled (CFG0/CFG1 routing; MEM is identity
  because `pci_root_bus_new` uses sysmem). No inbound ATU on m0 [V].
- **Clocks and resets** (clocks <2 0x43..0x47, 0x1d, 0x1e>, resets <3 0x28..0x2b, 0x76,
  0x77>): no change planned. Any non-zero return makes the probe return -1 before the IRQ
  request [V]. Earlier phantom runs reached `wait_for_link`, which suggests they all return
  0 [I].

## 3. GPIO and Front message changes

- **Detect:** gpio17 model RDATA 0xF102E010, bit 20 active low [V] (mcmn 0x110fc0 /
  0x110e08 / 0x1113b0; Backup 0xF90853 = 17, 0xF90854 = 20, read in the guest).
  Card present with keys released = **0x00244000**. The reset value stays 0x00344000 (empty).
  - Set it at run time: `tools/fx2_key.py qmp.sock gpio17-in 0x244000`, with no hold time
    so it stays set. Do this before the Front message fires (the injection at ~21 s), or
    right after boot. `gpio17-in` is created during machine init, so it cannot be set on
    the `-machine` line.
  - Shortcut, if needed: a `cfa-present` machine bool that picks the reset value.
- **SD off for the first test:** `sd-slot=on` with no `-drive if=sd,index=1`. Then
  SCU +0xf44 bit 26 (target 0x21) reads high (empty). CFexpress has priority in slot 0x103
  anyway: a result of 7 means the SD line is never read [V, 0x111450 case 6].
- **Front message:** keep it unchanged: `inject=902808ad:90280964>8028017c@02000004000002`
  (EnFlag 4 = RM3, rm3 = 2 present). The slot type comes from the mcmn GPIO check, not
  from the Front bytes [I, PLAUSIBLE]. If there is no mount, the fallback is EnFlag 5 with
  rm1 = 2: `@02000005020002`. Keep the second inject rule (`+91170319>80020002/...`)
  as in current runs.
- **CFexpress power** (Backup 0xF90A01/0xF90A02, `gpio_set_mode_bit` modes 9/0x11): no model
  change. If the port is 17, those writes land on gpio17 registers other than RDATA, which
  the stub ignores.

## 4. Test sequence (stop at the first failing step)

1. **Build.** Add the nvme patch, refactor the overlay, run `setup-qemu.sh`, rebuild.
   Check in the HMP monitor:
   - `info mtree`: DBI at 0xf6800000, cfg at 0xc8010000, link word at 0xf11601b8, the
     `msi-trap` region disabled.
   - `info qtree`: nvme on bus pcie-m0.
   - `info pci`: nvme has an MSI capability (64-bit, 1 vector) and no MSI-X.
2. **pcie-n regression.** Boot with `pcie-n=on` as before. Expect the same result as
   STATUS.md ~752.
3. **RC only.** Boot with `pcie-m0=on`, gpio17-in 0x244000, and no nvme. Expect:
   - in dmesg, `dw_plat_pcie` probes pcie_m0 after the hot-add, with **no** "phy link never
     came up";
   - root bus `0001:00` is scanned, and config reads to bus 1 return 0xffffffff;
   - the guest-error log stays free of "no CFG iATU region".

   Then `cat /proc/interrupts` should list `dw_plat_pcie_msi`. Log the DBI 0x820/0x824
   writes; expect an address in DRAM (0x4_xxxx_xxxx).
4. **Endpoint enumeration.** Add nvme. Expect:
   - `0001:01:00.0` [1b36:0010] class 010802;
   - BAR0 inside 0xc8030000..0xcc00ffff;
   - `nvme 0001:01:00.0` probed by nvme.ko.

   Use `-trace 'pci_nvme_irq*' -trace 'pci_nvme_admin*'`. The first admin command
   (Identify) needs a working MSI. If it times out, look at the trap (enable bit, 0x830
   clear-on-read).
5. **Block device.** Expect `/dev/nvme0n1` and `/sys/class/nvme/nvme0` under
   `/0001:01:00.0/nvme/`, and the dw_plat_pcie_msi count rising.
6. **User-space mount.** Expect, in order:
   - mcmn `checkinsertedmedia(0x103)` returns 7;
   - hot-add cmd 0xb with target 0xb0;
   - libInfraMediaCommon passes the class check (0x3b088) and the link check (0x3b7d4);
   - nvme init, then `msdMount` → `/nondev/rm3`.

   UI: no `MOUNT_ERR_EXTMEDIA_SLOT1...`. Afterwards, mount a copy of cfa.img read-only on
   the Mac and look for `PRIVATE/DATABASE/DATABASE.BIN` and `PRIVATE/M4ROOT`, as with SD.
7. **Both cards.** Add the SD drive back. Expect CFexpress to win in slot 0x103 (7, SD not
   read) [V].

Diagnostics stay on in every run (`-d guest_errors,unimp`, the nvme traces, and a QEMU log
line for each MSI trap write and 0x830 read).

## 5. Main unknowns (and what decides each)

1. **The link speed/width check** (libInfraMediaCommon 0x3b7d4, error 0x80000005 at line
   0xb74). It compares the endpoint's link status with min(host, …). The host side comes
   from rootdev+0x88/0x89, and where that is read is not decoded.
   - QEMU nvme reports 2.5 GT/s x1.
   - The RC model's own config has no PCIe capability.

   If step 6 fails here, add a PCIe capability to the m0 RC `own[]` (cap pointer 0x34 → 0x40,
   status cap-list bit, LNKCAP and LNKSTA). The dtb says num-lanes 2. Either match the
   endpoint (x1, Gen1) or raise the endpoint via a link-property patch.
2. **pcie_aspm_set_domain_policy on a root port with no PCIe capability.**
   mcmnd_pcie_arch_aspm_change_policy maps its errors to MCMN errors. It might fail the
   hot-add [I]. The same fix as unknown 1 applies.
3. **MSI enable and mask registers.** 0x828 and 0x82c come from the stock layout [I], and
   it is unknown whether `dw_msi_irq_chip` ack/mask writes 0x830 or 0x82c. The trap log
   answers both on the first run.
4. **Handover.** If `reset_control_status(rst_pwrup)` (reset 0x28) returns 0, the probe takes
   the handover path (no LTSSM, no wait_for_link). Enumeration still works, because
   valid_device needs only the PHY bit. Which SCU register that is remains open.
5. **The nvme.ko fallback.** That MSI-X fails cleanly and falls back to single MSI is stock
   4.9 behaviour, not disassembled. If nvme.ko gives up instead, plan B is a dtb copy for
   QEMU only. In it, give pcie_m0's child `interrupt-controller` a phandle and map pins 1..4
   to it, as pcie_n does with phandle 8. Then model INTx status in PHY+0x2026c bits 23..26
   in the RC. The clear semantics of clear_Interrupt0/1 are not decoded.
6. **Sony-specific nvme-core paths.** User space writes
   `/sys/module/nvme_core/parameters/dsm_seq_req_enabled` and the per-disk
   `dsm_seq_req_enabled`, which this nvme-core lacks. It also uses batch_write sysfs. It is
   unknown whether a failed write aborts `mcmn_drv_nvme_init` or the mount.
7. **vmlinux pcie_read32/pcie_write32/pcie_read64** (used by nvme.ko). Their link or
   presence checks are not decompiled. If they gate on PHY state beyond 0x201b8, nvme
   register access returns junk.
8. **Backup 0xD90182/0xD90184** are inferred to be 3 from the measured check order. Reading
   them with `bk.elf r` would confirm.
9. **exFAT on CFexpress.** It goes through the same user-space MSD layer as SD [I], and
   vmlinux has no exfat. If the mount fails after nvme0n1 appears, compare with the SD
   mount path.

## 6. Doc fixes to make along the way

- sony_fx2.c: the pcie_n comment (the CFexpress candidate claim; "inbound iATU is never
  enabled").
- STATUS.md ~759: pcie_n is not the CFexpress slot; it is pcie_m0, domain 1.
