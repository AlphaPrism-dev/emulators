/*
 * Sony FX2 (ILME-FX2 / BIONZ XR / CXD90057) AArch64 Machine Model
 *
 * Milestone 1: boot the captured nflasha3 Linux 4.9.337-scel Image + initrd
 * to a serial console / BusyBox shell. All hardware facts below are taken
 * from the captured device tree blob
 *   firmware/.../0800_appli/setting/cxd90057.dtb  (model "CXD90057")
 * decoded in artifacts/analysis/fx2-soc-devicetree-findings.md and
 * emulators/qemu-fx2/DTB_DECODE.md -- never guessed. Only the minimum the
 * kernel needs to reach a console is modelled; every other SoC window is an
 * unimplemented-device stub so stray MMIO reads return 0 instead of aborting.
 *
 * From the dtb:
 *   - 4 x ARM Cortex-A35 (cpu@0..3, enable-method "spin-table")
 *   - RAM:  memory@400000000  reg=<0x4 0x0 0x2 0x0> -> base 0x4_0000_0000
 *   - GIC-400 (GICv2) interrupt-controller@f13a0000:
 *       GICD 0xf13a1000/0x1000  GICC 0xf13a2000/0x2000
 *       GICH 0xf13a4000/0x2000  GICV 0xf13a6000/0x2000
 *   - PL011 serial@f1000000 (reg 0xf1000000/0x1000), interrupts <0 0xda 4>
 *       -> SPI 218 -> GIC INTID 250
 *   - arch timer PPIs <1 0xd .. 1 0xa ..> = sec/ns-phys/virt/hyp
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/boards.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/intc/arm_gic.h"
#include "hw/intc/arm_gic_common.h"
#include "hw/char/pl011.h"
#include "hw/misc/unimp.h"
#include "hw/core/loader.h"
#include "qemu/log.h"
#include "migration/vmstate.h"
#include "qemu/timer.h"
#include "hw/sd/sdhci.h"
#include "hw/pci/pci.h"
#include "hw/pci/pci_host.h"
#include "hw/pci/pci_bus.h"
#include "hw/pci/msi.h"
#include "hw/sd/sd.h"
#include "system/blockdev.h"
#include "system/reset.h"
#include "system/block-backend-global-state.h"
#include "system/block-backend-io.h"
#include "system/address-spaces.h"
#include "system/system.h"
#include "target/arm/cpu.h"

#define FX2_RAM_BASE        0x400000000ULL
#define FX2_DTB_OFFSET      0x2000ULL     /* fixed DTB phys = RAM base + 0x2000 */
#define FX2_KEMCO_OFFSET    0x1000ULL     /* fixed "kemco" cmdline block = RAM base + 0x1000 */

#define FX2_GICD_BASE       0xf13a1000ULL
#define FX2_GICC_BASE       0xf13a2000ULL

#define FX2_UART0_BASE      0xf1000000ULL
#define FX2_UART0_SPI       218          /* interrupts <0 0xda 4> */

#define FX2_NUM_IRQS        256          /* external SPIs modelled (INTID 32..287) */
#define FX2_MAX_CPUS        4
/*
 * Generic-timer frequency: dtb /timer clock-frequency = 0x1e8480 (2 MHz) and
 * the kernel uses it ("arch_timer ... running at 2.00MHz"). QEMU's default
 * counter for this CPU is 62.5 MHz, which made guest time run ~31x faster
 * than real time (shell prompt at 1.1 s wall vs printk 31.7 s), skewing
 * every timeout. Make CNTFRQ and the counter match the dtb.
 */
#define FX2_CNTFRQ_HZ       2000000

/* arch-timer PPI INTIDs (PPI n -> INTID 16 + n), from the dtb timer node */
#define FX2_TIMER_S_PHYS    29           /* <1 0xd ..> secure EL1 phys  */
#define FX2_TIMER_NS_PHYS   30           /* <1 0xe ..> non-secure phys  */
#define FX2_TIMER_VIRT      27           /* <1 0xb ..> virtual          */
#define FX2_TIMER_HYP       26           /* <1 0xa ..> hypervisor       */

static struct arm_boot_info fx2_bootinfo;

/*
 * Crypt-eMMC inline engine, PA 0xf10e0000 (not in the dtb: the UDIF driver
 * crypt-emmc.ko hardcodes it; located from the unimplemented-access trace,
 * where the driver polls +0x4 and then dumps +0x00..+0x1c before BUG()).
 * Contract taken from the driver's own code (cryptEmmc_pio_write and the
 * hw-init path): status register +0x4 must read bit 20 = 1 (engine ready /
 * FIFO accepts data, checked first) and bit 18 = 1 (checked right after, in
 * the helper at .text+0x2e8: "tbz w0, #18 -> dump + BUG()"), and +0x1c low
 * byte must be <= 0x1f (FIFO level).
 * Minimal model: registers read back the last value written, and +0x4 always
 * reports bits 20 and 18 set. No crypto is performed; this only satisfies the
 * readiness handshake so the stock init can proceed. Accesses are logged
 * under -d unimp so the model stays visible.
 */
#define FX2_CRYPT_EMMC_BASE   0xf10e0000ULL

/*
 * eMMC host: Arasan SDHCI (dtb node /soc/emmc0, compatible "arasan,sdhci",
 * with no reg/interrupts there -- the UDIF driver emmc.ko hardcodes them).
 * Base located from the access trace: the driver reads Host Control +0x28,
 * writes Timeout Control +0x2e, reads Version +0xfe and Capabilities
 * +0x40/+0x44 at PA 0xf10d6000, i.e. a standard SDHCI register file; it
 * requires ADMA2 (arasan_sdhci.c:604 BUG()s otherwise). QEMU's SDHCI model
 * provides that; the card is QEMU's eMMC model backed by -drive if=sd.
 * FX2_EMMC_SPI < 0 leaves the IRQ unconnected (to be taken from the
 * kernel's UDIF table / GIC enable trace).
 */
#define FX2_EMMC_BASE         0xf10d6000ULL
#define FX2_EMMC_SPI          176
#define FX2_CRYPT_EMMC_READY  ((1u << 20) | (1u << 18))

/*
 * Machine-level state of the register models that are not QOM devices (crypt-emmc, SCU, the
 * deferred encrypted write, the eMMC handover timer), gathered so one VMState section
 * ("fx2-machine", registered in fx2_init) carries it across savevm/loadvm. Without it a
 * -loadvm kept the post-reset values: the handover timer, re-armed by the reset that
 * load_snapshot() runs before loading, fired right after resume, rewrote every GIC SPI target
 * to CPU0 and replayed CMD0..CMD7 on the eMMC under the running driver (L1 resume, 2026-12-01).
 */
static struct {
    uint32_t crypt[0x1000 / 4];
    uint32_t scu[0x1000 / 4];
    bool wr_armed;
    uint64_t wr_lba, wr_len, wr_fill;
    QEMUTimer *handover;
} fx2m;
/*
 * Two ARM PL330 DMA controllers (dtb /soc/mdma@F1056000 and @F1057000,
 * compatible "arm,pl330"; dma330.ko drives both via the kernel's UDIF table
 * regardless of the dtb "status"). Event IRQs: dtb SPI 0x50-0x57 and
 * 0x71-0x78; abort IRQs (UDIF table / GIC enable trace): INTID 144 and 177.
 * 8 channels each, so dma330 channel 15 = controller 1 channel 7, used by
 * emmc.ko's encrypted-read path (copy cmmc window -> destination). QEMU's
 * PL330 executes the driver's own microcode (templates patched by
 * make_peri_inst in phy_inst_area). Peripheral request lines stay idle
 * (= ready); no EL3 is modelled, so non-secure channels may use every
 * peripheral and event.
 */
/*
 * cmmc window as the crypt engine's data path. On an encrypted write emmc.ko
 * issues CMD25 with ADMA pointed at the window FIRST and only then fills the
 * window with PL330 channel 15 (trace7: CMD25 -> sdhci_adma_loop 0xf8000000
 * -> pl330 dmald src -> dmast 0xf8000000..). On hardware the SDHCI data phase
 * waits for the engine; QEMU's SDHCI runs ADMA synchronously at the command,
 * so the card received stale window contents (zeros, or the last read
 * cluster: that is what overwrote the vfat boot sectors on rw mount).
 * The window stays RAM for the SDHCI (its ADMA requires attrs.memory) and
 * the CPU; only the PL330s' bus view gets an overlapping I/O region on the
 * same buffer, so their writes are seen.
 * Model: an encrypted DMA write is armed when +0x020 is written with bit 1
 * (DMA; the 0x30-byte key PIO op uses 0x...0c) while +0x000 has bit 5 set
 * (0x10000031 write vs 0x10000011 read). Once guest writes cover window
 * [0, +0x024), those bytes are written to the card user area at LBA +0x030,
 * replacing the stale data the synchronous ADMA wrote there. No crypto.
 */
#define FX2_EMMC_BOOT_PART    (4 * MiB)
static uint8_t *fx2_cmmc_buf;
static BlockBackend *fx2_emmc_blk;

static void fx2_crypt_arm(void)
{
    uint32_t ctrl = fx2m.crypt[0x000 / 4], op = fx2m.crypt[0x020 / 4];

    fx2m.wr_armed = (ctrl & (1u << 5)) && (op & (1u << 1));
    fx2m.wr_lba = fx2m.crypt[0x030 / 4];
    fx2m.wr_len = MIN(fx2m.crypt[0x024 / 4], 64 * MiB);
    fx2m.wr_fill = 0;
}

static uint64_t fx2_cmmc_read(void *opaque, hwaddr off, unsigned size)
{
    return ldn_le_p(fx2_cmmc_buf + off, size);
}

static void fx2_cmmc_write(void *opaque, hwaddr off, uint64_t val,
                           unsigned size)
{
    stn_le_p(fx2_cmmc_buf + off, size, val);
    if (!fx2m.wr_armed || off >= fx2m.wr_len) {
        return;
    }
    fx2m.wr_fill += MIN(size, fx2m.wr_len - off);
    if (fx2m.wr_fill < fx2m.wr_len) {
        return;
    }
    fx2m.wr_armed = false;
    if (!fx2_emmc_blk ||
        blk_pwrite(fx2_emmc_blk, 2 * FX2_EMMC_BOOT_PART + fx2m.wr_lba * 512,
                   fx2m.wr_len, fx2_cmmc_buf, 0) < 0) {
        error_report("fx2.cmmc: encrypted write to LBA 0x%" PRIx64 " failed",
                     fx2m.wr_lba);
    }
}

static const MemoryRegionOps fx2_cmmc_ops = {
    .read = fx2_cmmc_read,
    .write = fx2_cmmc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

/*
 * 32-bit bus view for the PL330s. They are 32-bit masters and dma330/emmc
 * hand them the low 32 bits of DRAM addresses: e.g. DMAGO at 0x103b4c20 for
 * microcode in phy_inst_area at 0x4_103b4c20, destinations stored with a
 * 32-bit "str w0" after arch_va_to_phys, and make_peri_inst uses
 * arch_p32_to_p64. With plain system memory the first DMAGO fetched zeros
 * (DMAEND) and nothing moved. [inference from those three facts] the SoC
 * aliases 32-bit [0, 0xf0000000) to DRAM at 0x4_0000_0000 and keeps
 * [0xf0000000, 4 GiB) as the peripheral/SRAM space (cmmc window 0xf8000000).
 */
static MemoryRegion *fx2_dma32_view(void)
{
    static MemoryRegion *view;

    if (!view) {
        MemoryRegion *sysmem = get_system_memory();
        MemoryRegion *dram = g_new(MemoryRegion, 1);
        MemoryRegion *io = g_new(MemoryRegion, 1);
        MemoryRegion *cmmc = g_new(MemoryRegion, 1);

        view = g_new(MemoryRegion, 1);
        memory_region_init(view, NULL, "fx2.dma32", 4 * GiB);
        memory_region_init_alias(dram, NULL, "fx2.dma32-dram", sysmem,
                                 FX2_RAM_BASE, 0xf0000000ULL);
        memory_region_init_alias(io, NULL, "fx2.dma32-io", sysmem,
                                 0xf0000000ULL, 0x10000000ULL);
        memory_region_add_subregion(view, 0, dram);
        memory_region_add_subregion(view, 0xf0000000ULL, io);
        memory_region_init_io(cmmc, NULL, &fx2_cmmc_ops, NULL,
                              "fx2.dma32-cmmc", 64 * MiB);
        memory_region_add_subregion_overlap(view, 0xf8000000ULL, cmmc, 1);
    }
    return view;
}

static void fx2_create_pl330(hwaddr base, int abort_spi, int event_spi0,
                             DeviceState *gic)
{
    DeviceState *dev = qdev_new("pl330");
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    object_property_set_link(OBJECT(dev), "memory",
                             OBJECT(fx2_dma32_view()), &error_fatal);
    qdev_prop_set_uint32(dev, "num_chnls", 8);
    qdev_prop_set_uint8(dev, "num_events", 8);
    qdev_prop_set_uint8(dev, "num_periph_req", 32);
    qdev_prop_set_uint32(dev, "INS", 0xffffffff);
    qdev_prop_set_uint32(dev, "PNS", 0xffffffff);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, base);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, abort_spi));
    for (int i = 0; i < 8; i++) {
        sysbus_connect_irq(sbd, 1 + i, qdev_get_gpio_in(gic, event_spi0 + i));
    }
}

/*
 * Bootloader eMMC handover. The Sony bootloader reads the kernel from eMMC,
 * so it hands the card to Linux already initialised: in transfer state with
 * RCA 1. emmc.ko relies on that -- its very first command in "BKWDCMPT" mode
 * (taken when the bootloader's information table at tbl= is absent/invalid)
 * is CMD13 SEND_STATUS with RCA 0x0001 (seen in the sd* trace). Replay the
 * standard eMMC identification on every reset, after the card's own reset:
 * CMD0, CMD1 (sector mode, 1.7-3.6 V), CMD2, CMD3 (RCA 1), CMD7 (select).
 * The legacy reset hook runs before the card's power-on reset, so it only
 * arms a virtual-time timer; the sequence runs 1 ms later, once every device
 * reset has completed and long before the kernel touches the eMMC.
 */
static SDBus *fx2_emmc_bus;
static DeviceState *fx2_gic;

/*
 * Firmware GIC distributor setup. The Sony kernel never programs the SPI
 * target registers (GICD_ITARGETSR): a gic_dist_write trace shows only four
 * byte writes, for the per-CPU hwtimer IRQs 232-235; stock Linux 4.9 would
 * route every SPI to the boot CPU in gic_dist_init, and Sony removed that,
 * consistent with the GIC-400 being shared with the RTOS side and owned by
 * boot firmware. Without it, every SPI targets no CPU once there is more
 * than one CPU (gic_set_irq trace: "irq 208 ... target 0x0" and the eMMC
 * "irq_handler didn't work" warnings). Route all SPIs to CPU0, the default
 * Linux itself would use; Linux's own later affinity writes still apply.
 * State is set directly: the distributor write path needs a current CPU.
 */
static void fx2_gic_firmware_targets(void)
{
    GICState *gs = ARM_GIC_COMMON(fx2_gic);

    for (int irq = GIC_INTERNAL; irq < FX2_NUM_IRQS + GIC_INTERNAL; irq++) {
        gs->irq_target[irq] = 0x01;
    }
}

static void fx2_emmc_handover(void *opaque)
{
    static const struct { uint8_t cmd; uint32_t arg; } seq[] = {
        { 0, 0 }, { 1, 0x40ff8080 }, { 2, 0 }, { 3, 0x00010000 },
        { 7, 0x00010000 },
    };
    SDBus *bus = fx2_emmc_bus;
    uint8_t resp[16];

    fx2_gic_firmware_targets();
    if (!bus) {
        return;
    }
    for (size_t i = 0; i < ARRAY_SIZE(seq); i++) {
        SDRequest req = { .cmd = seq[i].cmd, .arg = seq[i].arg };
        sdbus_do_command(bus, &req, resp, sizeof(resp));
    }
}

static void fx2_emmc_handover_arm(void *opaque)
{
    timer_mod_ns(fx2m.handover,
                 qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
}

/*
 * The timer entry matters most: a snapshot taken after boot stores "not pending", so loading
 * it deletes the handover the pre-load reset just armed (see fx2m above).
 */
static const VMStateDescription vmstate_fx2_machine = {
    .name = "fx2-machine",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(crypt, typeof(fx2m), 0x1000 / 4),
        VMSTATE_UINT32_ARRAY(scu, typeof(fx2m), 0x1000 / 4),
        VMSTATE_BOOL(wr_armed, typeof(fx2m)),
        VMSTATE_UINT64(wr_lba, typeof(fx2m)),
        VMSTATE_UINT64(wr_len, typeof(fx2m)),
        VMSTATE_UINT64(wr_fill, typeof(fx2m)),
        VMSTATE_TIMER_PTR(handover, typeof(fx2m)),
        VMSTATE_END_OF_LIST()
    },
};


static uint64_t fx2_crypt_read(void *opaque, hwaddr off, unsigned size)
{
    uint32_t v = fx2m.crypt[off / 4];

    if (off == 0x4) {
        v |= FX2_CRYPT_EMMC_READY;
    }
    qemu_log_mask(LOG_UNIMP, "fx2.crypt-emmc: read  +0x%03" HWADDR_PRIx
                  " -> 0x%08x\n", off, v);
    return v;
}

static void fx2_crypt_write(void *opaque, hwaddr off, uint64_t val,
                            unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "fx2.crypt-emmc: write +0x%03" HWADDR_PRIx
                  " <- 0x%08" PRIx64 "\n", off, val);
    fx2m.crypt[off / 4] = val;
    if (off == 0x020) {
        fx2_crypt_arm();
    }
}

static const MemoryRegionOps fx2_crypt_ops = {
    .read = fx2_crypt_read,
    .write = fx2_crypt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static DeviceState *fx2_create_gic(MachineState *machine, ARMCPU **cpu)
{
    unsigned smp_cpus = machine->smp.cpus;
    DeviceState *gic;
    SysBusDevice *gicbus;
    int i;

    gic = qdev_new(TYPE_ARM_GIC);
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", smp_cpus);
    /* num-irq counts the 32 internal lines plus the external SPIs */
    qdev_prop_set_uint32(gic, "num-irq", FX2_NUM_IRQS + 32);
    qdev_prop_set_bit(gic, "has-security-extensions", false);
    qdev_prop_set_bit(gic, "has-virtualization-extensions", false);

    gicbus = SYS_BUS_DEVICE(gic);
    sysbus_realize_and_unref(gicbus, &error_fatal);
    sysbus_mmio_map(gicbus, 0, FX2_GICD_BASE);
    sysbus_mmio_map(gicbus, 1, FX2_GICC_BASE);

    for (i = 0; i < smp_cpus; i++) {
        DeviceState *cpudev = DEVICE(cpu[i]);
        int ppibase = FX2_NUM_IRQS + i * GIC_INTERNAL;

        /* CPU generic-timer outputs -> GIC PPI inputs */
        qdev_connect_gpio_out(cpudev, GTIMER_PHYS,
                              qdev_get_gpio_in(gic, ppibase + FX2_TIMER_NS_PHYS));
        qdev_connect_gpio_out(cpudev, GTIMER_VIRT,
                              qdev_get_gpio_in(gic, ppibase + FX2_TIMER_VIRT));
        qdev_connect_gpio_out(cpudev, GTIMER_HYP,
                              qdev_get_gpio_in(gic, ppibase + FX2_TIMER_HYP));
        qdev_connect_gpio_out(cpudev, GTIMER_SEC,
                              qdev_get_gpio_in(gic, ppibase + FX2_TIMER_S_PHYS));

        /* GIC outputs -> CPU IRQ/FIQ/VIRQ/VFIQ */
        sysbus_connect_irq(gicbus, i,
                           qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbus, i + smp_cpus,
                           qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
        sysbus_connect_irq(gicbus, i + 2 * smp_cpus,
                           qdev_get_gpio_in(cpudev, ARM_CPU_VIRQ));
        sysbus_connect_irq(gicbus, i + 3 * smp_cpus,
                           qdev_get_gpio_in(cpudev, ARM_CPU_VFIQ));
    }
    return gic;
}

/*
 * Secondary CPU boot (Sony spin-table). The kernel's "spin-table" cpu ops
 * ignore the dtb cpu-release-addr (<0 0>; the string is not even in vmlinux)
 * and use cpu_release_addr = __pa(Image + 0x60ee50), a u64 inside the image
 * that is 0 at load; cpu_prepare writes __pa(secondary_holding_pen) there and
 * issues SEV (decoded in artifacts/analysis/fx2-qemu-boot-path.md 2.5). CPUs
 * 1-3 therefore park in a WFE loop polling that mailbox, then branch to it at
 * the same EL as the primary (the pen runs el2_setup). Raspberry-Pi-style
 * stub, placed in the first RAM page that kemco.txt reserves (memrsv
 * 0x1000@0x400000000).
 */
#define FX2_KERNEL_LOAD       (FX2_RAM_BASE + 0x80000)          /* text_offset */
#define FX2_SMP_MAILBOX       (FX2_KERNEL_LOAD + 0x60ee50)      /* 0x4_0068_ee50 */
#define FX2_SMPBOOT_ADDR      (FX2_RAM_BASE + 0x800)

static void fx2_write_smpboot(ARMCPU *cpu, const struct arm_boot_info *info)
{
    static const ARMInsnFixup smpboot[] = {
        { 0xd29dca05 }, /*       movz x5, #0xee50              */
        { 0xf2a00d05 }, /*       movk x5, #0x0068, lsl #16     */
        { 0xf2c00085 }, /*       movk x5, #0x0004, lsl #32     */
        { 0xd503205f }, /* spin: wfe                           */
        { 0xf94000a4 }, /*       ldr  x4, [x5]                 */
        { 0xb4ffffc4 }, /*       cbz  x4, spin                 */
        { 0xd2800000 }, /*       mov  x0, #0                   */
        { 0xd2800001 }, /*       mov  x1, #0                   */
        { 0xd2800002 }, /*       mov  x2, #0                   */
        { 0xd2800003 }, /*       mov  x3, #0                   */
        { 0xd61f0080 }, /*       br   x4                       */
        { 0, FIXUP_TERMINATOR }
    };
    static const uint32_t fixupcontext[FIXUP_MAX] = { 0 };

    QEMU_BUILD_BUG_ON(FX2_SMP_MAILBOX != 0x40068ee50ULL);
    arm_write_bootloader("fx2_smpboot", &address_space_memory,
                         info->smp_loader_start, smpboot, fixupcontext);
}

static bool fx2_gpe_execute, fx2_sfifo_complete, fx2_gpe_draw, fx2_hwtimer_irq;
static bool fx2_gpe_sprite, fx2_adc_model, fx2_gpio17_model, fx2_pcie_n, fx2_pcie_m0, fx2_sd_slot;

#define FX2_BOOL_PROP(var)                                                    \
    static bool fx2_get_##var(Object *obj, Error **errp) { return var; }     \
    static void fx2_set_##var(Object *obj, bool v, Error **errp) { var = v; }
FX2_BOOL_PROP(fx2_gpe_execute)
FX2_BOOL_PROP(fx2_sfifo_complete)
FX2_BOOL_PROP(fx2_gpe_draw)
FX2_BOOL_PROP(fx2_gpe_sprite)
FX2_BOOL_PROP(fx2_hwtimer_irq)
FX2_BOOL_PROP(fx2_adc_model)
FX2_BOOL_PROP(fx2_gpio17_model)
FX2_BOOL_PROP(fx2_pcie_n)
FX2_BOOL_PROP(fx2_pcie_m0)
FX2_BOOL_PROP(fx2_sd_slot)

/*
 * GPE 2D engine: ported verbatim (renamed) from emulators/qemu-a6700/hw/arm/sony-a6700.c, the
 * same CXD90057 SoC. Contract re-checked against the FX2 libgpe.so (nflasha15 /lib, sha256
 * 80fc6236...; a different build from the a6700's f2d0ab0b...): pltInitMC 0x13f3c puts GPE0 at
 * 0xF3090000 and GPE1 at 0xF3190000; cglWaitCFifoAvailableMC 0x13ff0 re-reads +0x0 as the free
 * count (the FX2 boot spun there forever on the unimplemented iomem stub, 53.5M reads of
 * 0xF3090000); C-FIFO port +0x120 for FIFO 1 (0x13314/0x1334c); header 0x48000000 and
 * terminator 0xdecaface (cglWritePERegsMC 0xe710); PE sync bit 0x01000000 (cglPEUnitSyncMC
 * 0x11a28); S-FIFO sync 0xd000 (cslSendSPSyncMC 0x154b0) and bit 0x10000000 (0x12b90).
 * Function offsets quoted below are the a6700 build's. The IRQ numbering (SPI 22 + 2n + c) and
 * the LIRO forwarding are a6700 evidence, not yet re-verified on FX2 (its LIRO image does not
 * load yet: "Magic unmatched").
 */
/*
 * GPE 2D engine register blocks, from libgpe.so (nflasha15 /lib, sha256 f2d0ab0b...; E9206):
 * pltInitMC (0x13e38/0x13e74) puts GPE0 at 0xF3090000 and GPE1 at 0xF3190000 (im.elf maps
 * 0x20000; that is the guest mapping granularity, not the decode size). The C-FIFO data port
 * is +0x0 (FIFO 0) / +0x120 (FIFO 1) (put function 0x132ac), and cglWaitCFifoAvailableMC
 * (0x13f44) re-reads +0x0 as the free-entry count for both FIFOs. The S-FIFO port and its free
 * count are +0x60 (0x131bc, 0x140cc). Every other register stores and returns what was written.
 *
 * Command execution is opt-in (`-machine sony-fx2,gpe-execute=on`). The default keeps the
 * previous FIFO-only behaviour: words are queued, logged as not executed, and drained.
 *
 * With execution enabled, the C-FIFO word stream is parsed in the format cglWritePERegsMC
 * emits: header 0x48000000 | (pe_reg << 12) | count, then count data words, then the optional
 * 0xdecaface terminator. Data words are applied to a PE register file in order. cglInitPERegsMC
 * (0x129d0) writes its 72-entry table, then calls cglPEUnitSyncMC (0x11914), which enables
 * bit 0x01000000, writes PE[0] <- 1 and waits for that bit. The model completes the PE-unit
 * sync when that exact packet finishes and sets 0x01000000 for the FIFO's core. It is the only
 * register write that produces a status bit; no other command is claimed executed. The LIRO
 * handler (below) forwards (enable & status) to OSAL queue 0x820888, which is the completion
 * path the library consumes.
 *
 * The S-FIFO payload is still queued and logged but not executed. Its completion is a separate
 * opt-in (`-machine sony-fx2,sfifo-complete=on`): libgpe's cglWriteSPCReg1MC (0xec34),
 * cglWriteSPCRegsMC (0xed2c), cglInitSPCRegsMC (0x12a3c) and cglReadbackSPCDataMC (0x100d8)
 * enable status bit 0x10000000 through cglWaitIntrOnMC, write the S-FIFO sync word 0xd000
 * (cslSendSPSyncMC 0x153cc, optional 0xdecaface terminator), then block in IntrWaitBitCore
 * (0x15558) on OSAL queue 0x820888 until the GPE interrupt handler forwards that bit. With the
 * option enabled the model parses the S-FIFO word stream (0xb000 | reg << 16 | count - 1, count
 * data words, optional terminator; 0xd000 sync) and sets 0x10000000 for core 0 when the sync
 * word is drained. It does not apply the SP register writes.
 *
 * The window is one 4 KiB page: every observed register is below +0x124 (E9206 section 1).
 * The previous 0x20000 covered 0xF30A0000, which is the separate work-DMA fill engine that
 * av-cam's entry_pre programs (E9207 section 4); it must not be logged as GPE.
 */
#define FX2_GPE_SIZE       0x1000   /* observed registers end at +0x124, see below */
#define FX2_GPE_DEPTH      64       /* assumption: >= 60, the largest single wait (0x12f44) */
#define FX2_GPE_DRAIN_NS   1000     /* assumption: fixed drain latency, not a timing model */
#define FX2_GPE_PE_REGS    0x1000   /* 12-bit PE register field in the C-FIFO header */
#define FX2_GPE_SYNC_BIT   0x01000000u
#define FX2_GPE_SPC_SYNC_BIT 0x10000000u /* libgpe waits on it after the S-FIFO 0xd000 */
#define FX2_GPE_SFIFO_WRITE  0xB000u     /* SP register write, low nibble count - 1 */
#define FX2_GPE_SFIFO_SYNC   0xD000u     /* SP sync, completed with SPC_SYNC_BIT */
#define FX2_GPE_SFIFO_TERM   0xdecafaceu

typedef struct FX2GpeFifo {
    uint32_t word[FX2_GPE_DEPTH];
    uint32_t head, tail, count;
    bool in_packet;
    uint32_t header;
    uint32_t reg;
    uint32_t remaining;
    bool pending_sync;
} FX2GpeFifo;

typedef struct FX2Gpe {
    MemoryRegion mr;
    QEMUTimer *drain;
    unsigned id;
    bool execute;
    bool sfifo_complete;             /* opt-in: acknowledge the S-FIFO SP sync */
    uint32_t sfifo_remaining;        /* SP data words left in the current 0xb command */
    uint32_t cfill, sfill;           /* words accepted and not yet drained */
    uint32_t status[2];              /* per core; PE sync or (opt-in) S-FIFO SP sync sets a bit */
    qemu_irq irq[2];
    uint32_t r[FX2_GPE_SIZE / 4];
    uint32_t pe[FX2_GPE_PE_REGS];
    FX2GpeFifo cfifo[2];
    FX2GpeFifo sfifo;

    /* Opt-in CMF draw engine (E9213). The library builds 0xE000 register-set
     * sprites in a DRAM command buffer, writes an 8-byte entry into the CMF
     * ring and rings MMIO +0x78. Only the FillRect/BitBlit register set is
     * executed; every other sprite/opcode is logged and produces no status. */
    bool draw;
    uint64_t ram_size;
    uint32_t cmf_base;               /* +0x70: ring physical address (low DRAM alias) */
    uint32_t cmf_entries;            /* +0x74 + 1: ring entries, each 8 bytes */
    uint32_t cmf_tail;               /* next ring entry to consume */
    uint32_t cmf_pending;            /* +0x78 readback: entries not yet consumed */
    bool cmf_enabled;                /* +0x80 <- 1 after CMF::InitReg */
    uint64_t draw_count;
    uint64_t fill_count;
    uint64_t blit_count;
} FX2Gpe;

/*
 * Interrupt contract from the LIRO image av-cam.bin (nflasha3, sha256 d31bdf03...; E9207): the
 * handlers at 0xffffffc0012eb988 (core 0) / 0x...ebac8 (core 1) read enable +0x0C / +0x100 and
 * status +0x14 / +0x108, post (enable & status) to OSAL queues 0x820886/0x820888 (GPE1: 0x887/0x889),
 * and write the same bits to clear +0x10 / +0x104. They are registered as Linux IRQ 0x36..0x39
 * (table 0xbd8e08); this kernel numbers IRQs as GIC INTIDs (DT SPI 0xda -> "irq = 250"), so
 * GPE<n> core<c> drives SPI 22 + 2n + c. The line level is (status & enable) != 0.
 */
static void fx2_gpe_update(FX2Gpe *s)
{
    bool l0 = !!(s->status[0] & s->r[0x0C >> 2]);
    bool l1 = !!(s->status[1] & s->r[0x100 >> 2]);

    qemu_log_mask(LOG_UNIMP,
                  "fx2-gpe%u: irq core0=%u core1=%u status=%08x/%08x enable=%08x/%08x\n",
                  s->id, l0, l1, s->status[0], s->status[1],
                  s->r[0x0C >> 2], s->r[0x100 >> 2]);
    qemu_set_irq(s->irq[0], l0);
    qemu_set_irq(s->irq[1], l1);
}

static bool fx2_gpe_fifo_push(FX2GpeFifo *f, uint32_t v)
{
    if (f->count >= FX2_GPE_DEPTH) {
        return false;
    }
    f->word[f->tail] = v;
    f->tail = (f->tail + 1) % FX2_GPE_DEPTH;
    f->count++;
    return true;
}

static uint32_t fx2_gpe_fifo_pop(FX2GpeFifo *f)
{
    uint32_t v = f->word[f->head];

    f->head = (f->head + 1) % FX2_GPE_DEPTH;
    f->count--;
    return v;
}

static void fx2_gpe_complete_packet(FX2Gpe *s, FX2GpeFifo *f, unsigned core)
{
    if (f->pending_sync) {
        s->status[core] |= FX2_GPE_SYNC_BIT;
        qemu_log_mask(LOG_UNIMP,
                      "fx2-gpe%u: core %u PE-unit sync complete, status |= 0x%08x\n",
                      s->id, core, FX2_GPE_SYNC_BIT);
        fx2_gpe_update(s);
    }
    f->in_packet = false;
    f->header = 0;
    f->reg = 0;
    f->remaining = 0;
    f->pending_sync = false;
}

static void fx2_gpe_execute_word(FX2Gpe *s, FX2GpeFifo *f, unsigned core, uint32_t v)
{
    if (!f->in_packet) {
        if (v == FX2_GPE_SFIFO_TERM) {
            /* Optional separator: the count-driven parser already completed
             * the packet after its last data word (CglCFifoTermon can be
             * turned off by Gperm::Init's +0x18 <- 6). */
            return;
        }
        if ((v & 0xFF000000u) != 0x48000000u) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "fx2-gpe%u: core %u unexpected C-FIFO word 0x%08x, not a header\n",
                          s->id, core, v);
            return;
        }
        f->header = v;
        f->reg = (v >> 12) & 0xFFF;
        f->remaining = v & 0xFFF;
        f->pending_sync = false;
        f->in_packet = true;
        qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: core %u packet reg 0x%x count %u\n",
                      s->id, core, f->reg, f->remaining);
        if (f->remaining == 0) {
            fx2_gpe_complete_packet(s, f, core);
        }
        return;
    }
    if (f->remaining > 0) {
        if (v == 0xdecafaceu) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "fx2-gpe%u: core %u terminator before %u data words\n",
                          s->id, core, f->remaining);
            f->in_packet = false;
            f->pending_sync = false;
            return;
        }
        s->pe[f->reg] = v;
        qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: core %u PE[0x%x] <- 0x%08x\n",
                      s->id, core, f->reg, v);
        if (f->reg == 0 && v == 1) {
            f->pending_sync = true;
        }
        f->remaining--;
        if (f->remaining == 0) {
            /*
             * The terminator is optional: Gperm::Init writes +0x18 <- 6 and
             * the library then sends header+data without 0xdecaface. Complete
             * from the header count; a following terminator is ignored.
             */
            fx2_gpe_complete_packet(s, f, core);
        }
        return;
    }
    if (v == 0xdecafaceu) {
        fx2_gpe_complete_packet(s, f, core);
    } else if ((v & 0xFF000000u) == 0x48000000u) {
        fx2_gpe_complete_packet(s, f, core);
        fx2_gpe_execute_word(s, f, core, v);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: core %u expected terminator or header, got 0x%08x\n",
                      s->id, core, v);
        f->in_packet = false;
        f->pending_sync = false;
    }
}

/*
 * S-FIFO word stream, from the libgpe writers above: 0xb000 | (reg << 16) | (count - 1)
 * followed by count 32-bit data words, then the optional 0xdecaface terminator; 0xd000 is the
 * SP sync, also followed by the optional terminator. Other words are logged and dropped.
 * Returns true when the sync word was seen. Payload words are never applied to SPC state.
 */
static bool fx2_gpe_sfifo_word(FX2Gpe *s, uint32_t v)
{
    if (s->sfifo_remaining) {
        if (v == FX2_GPE_SFIFO_TERM) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "fx2-gpe%u: sfifo terminator before %u SP data words\n",
                          s->id, s->sfifo_remaining);
            s->sfifo_remaining = 0;
            return false;
        }
        qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: sfifo SP data 0x%08x (not executed)\n",
                      s->id, v);
        s->sfifo_remaining--;
        return false;
    }
    if (v == FX2_GPE_SFIFO_TERM) {
        qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: sfifo terminator\n", s->id);
        return false;
    }
    if ((v & 0xFFF0u) == FX2_GPE_SFIFO_WRITE) {
        unsigned reg = (v >> 16) & 0xF;
        unsigned count = (v & 0xF) + 1;

        qemu_log_mask(LOG_UNIMP,
                      "fx2-gpe%u: sfifo SP reg 0x%x count %u (not executed)\n",
                      s->id, reg, count);
        s->sfifo_remaining = count;
        return false;
    }
    if (v == FX2_GPE_SFIFO_SYNC) {
        qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: sfifo SP sync\n", s->id);
        return true;
    }
    qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: sfifo word 0x%08x (not executed)\n",
                  s->id, v);
    return false;
}

static void fx2_gpe_drain(void *opaque)
{
    FX2Gpe *s = opaque;
    bool spc_sync = false;
    unsigned core;

    for (core = 0; core < 2; core++) {
        FX2GpeFifo *f = &s->cfifo[core];

        while (f->count) {
            uint32_t v = fx2_gpe_fifo_pop(f);

            if (s->execute) {
                fx2_gpe_execute_word(s, f, core, v);
            } else {
                qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: cfifo%u word 0x%08x (not executed)\n",
                              s->id, core, v);
            }
        }
    }
    while (s->sfifo.count) {
        uint32_t v = fx2_gpe_fifo_pop(&s->sfifo);

        if (s->sfifo_complete) {
            spc_sync |= fx2_gpe_sfifo_word(s, v);
        } else {
            qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: sfifo word 0x%08x (not executed)\n",
                          s->id, v);
        }
    }
    if (spc_sync) {
        s->status[0] |= FX2_GPE_SPC_SYNC_BIT;
        qemu_log_mask(LOG_UNIMP,
                      "fx2-gpe%u: core 0 SP-sync complete, status |= 0x%08x\n",
                      s->id, FX2_GPE_SPC_SYNC_BIT);
        fx2_gpe_update(s);
    }
    s->cfill = s->cfifo[0].count + s->cfifo[1].count;
    s->sfill = s->sfifo.count;
    if (!s->execute && !s->sfifo_complete) {
        qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: drained, NOT executed, no completion\n",
                      s->id);
    }
}

static void fx2_gpe_push(FX2Gpe *s, FX2GpeFifo *f, uint32_t *fill,
                           const char *port, uint32_t v)
{
    if (!fx2_gpe_fifo_push(f, v)) {
        qemu_log_mask(LOG_GUEST_ERROR, "fx2-gpe%u: %s overflow, word 0x%08x dropped\n",
                      s->id, port, v);
        return;
    }
    (*fill)++;
    qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: %s word 0x%08x queued\n", s->id, port, v);
    if (!timer_pending(s->drain)) {
        timer_mod(s->drain, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + FX2_GPE_DRAIN_NS);
    }
}

/*
 * Opt-in CMF draw engine (E9213, gpe-draw=on).
 *
 * mpgpe::FillRect/BitBlit serialise 0xE000 register-set sprites into a DRAM
 * command buffer, write {n_words-1|0x40000000, cmd_phys>>2} into the CMF ring
 * and ring MMIO +0x78. The ring base (+0x70) and size (+0x74+1) are the values
 * the guest's own CMF::InitReg wrote; command, ring and surface addresses are
 * low DRAM aliases (guest physical + FX2_RAM_BASE). Only the FillRect and
 * BitBlit register set is executed. Every unknown sprite type, opcode, ring
 * state or out-of-range address is logged and produces NO completion bit.
 *
 * Completion uses status bit 0x01000000 (the PE-unit-sync bit) as the
 * least-surprising member of the armed 0x01111000 mask; this is an explicit
 * assumption, not a hardware measurement.
 */
static bool fx2_gpe_mem_rw(FX2Gpe *s, uint32_t pa, void *buf, size_t len, bool write)
{
    if (!len) {
        return true;
    }
    if ((uint64_t)pa + len > s->ram_size) {
        return false;
    }
    return address_space_rw(&address_space_memory, FX2_RAM_BASE + pa,
                            MEMTXATTRS_UNSPECIFIED, buf, len, write) == MEMTX_OK;
}

static bool fx2_gpe_span_ok(FX2Gpe *s, uint32_t pa, uint32_t w, uint32_t h,
                              uint32_t stride, unsigned bpp)
{
    uint64_t end;

    if (!w || !h || stride < w || bpp == 0) {
        return false;
    }
    end = (uint64_t)pa + (uint64_t)(h - 1) * stride * bpp + (uint64_t)w * bpp;
    return end <= s->ram_size;
}

static bool fx2_gpe_fill(FX2Gpe *s, unsigned bpp, uint32_t color,
                           uint32_t w, uint32_t h, uint32_t stride, uint32_t dst)
{
    size_t row_bytes = (size_t)w * bpp;
    uint8_t *row = g_malloc(row_bytes);
    uint32_t x, y;
    bool ok = true;

    for (x = 0; x < w; x++) {
        switch (bpp) {
        case 1:
            row[x] = color;
            break;
        case 2:
            ((uint16_t *)row)[x] = color;
            break;
        case 4:
            ((uint32_t *)row)[x] = color;
            break;
        default:
            ok = false;
            break;
        }
    }
    for (y = 0; ok && y < h; y++) {
        ok = fx2_gpe_mem_rw(s, dst + y * stride * bpp, row, row_bytes, true);
    }
    g_free(row);
    return ok;
}

static bool fx2_gpe_blit(FX2Gpe *s, unsigned sbpp, unsigned dbpp,
                           uint32_t w, uint32_t h, uint32_t src, uint32_t sstride,
                           uint32_t dst, uint32_t dstride)
{
    size_t srow_bytes = (size_t)w * sbpp;
    size_t drow_bytes = (size_t)w * dbpp;
    uint8_t *srow = g_malloc(srow_bytes);
    uint8_t *drow = g_malloc(drow_bytes);
    uint32_t x, y;
    bool ok = true;

    for (y = 0; ok && y < h; y++) {
        ok = fx2_gpe_mem_rw(s, src + y * sstride * sbpp, srow, srow_bytes, false);
        if (!ok) {
            break;
        }
        for (x = 0; x < w; x++) {
            if (sbpp == 4 && dbpp == 4) {
                memcpy(drow + 4 * x, srow + 4 * x, 4);
            } else if (sbpp == 2 && dbpp == 2) {
                memcpy(drow + 2 * x, srow + 2 * x, 2);
            } else if (sbpp == 4 && dbpp == 2) {
                uint32_t v;
                uint16_t d;

                memcpy(&v, srow + 4 * x, 4);
                d = ((v >> 24) & 0xF) << 12 | ((v >> 16) & 0xF) << 8 |
                    ((v >> 8) & 0xF) << 4 | (v & 0xF);
                memcpy(drow + 2 * x, &d, 2);
            } else if (sbpp == 2 && dbpp == 4) {
                uint16_t v;
                uint32_t d;

                memcpy(&v, srow + 2 * x, 2);
                d = (((v >> 12) & 0xF) * 0x11) << 24 |
                    (((v >> 8) & 0xF) * 0x11) << 16 |
                    (((v >> 4) & 0xF) * 0x11) << 8 |
                    ((v & 0xF) * 0x11);
                memcpy(drow + 4 * x, &d, 4);
            } else {
                ok = false;
                break;
            }
        }
        if (ok) {
            ok = fx2_gpe_mem_rw(s, dst + y * dstride * dbpp, drow, drow_bytes, true);
        }
    }
    g_free(srow);
    g_free(drow);
    return ok;
}

/*
 * RGBA4444 source-over with an 8-bit constant alpha: colour = src * As + dst * (1 - As),
 * alpha = As + Ad * (1 - As). See the sprite comment below for where this comes from.
 */
static uint16_t fx2_gpe_blend4444(uint16_t src, uint16_t dst, unsigned ca)
{
    unsigned a = ((src & 0xF) * ca + 127) / 255, da = dst & 0xF;
    unsigned o = a + (da * (15 - a) + 7) / 15;

    for (int sh = 4; sh < 16; sh += 4) {
        unsigned sc = (src >> sh) & 0xF, dc = (dst >> sh) & 0xF;

        o |= ((sc * a + dc * (15 - a) + 7) / 15) << sh;
    }
    return o;
}

static bool fx2_gpe_draw_execute(FX2Gpe *s)
{
    uint32_t op = s->pe[0xB10] & 0xFF;
    uint32_t wh = s->pe[0xB13];
    uint32_t pads = s->pe[0xB14];
    uint32_t w = (wh & 0xFFFF) + 1;
    uint32_t h = (wh >> 16) + 1;
    uint32_t dst = s->pe[0xB12];
    uint32_t src = s->pe[0xB11];
    uint32_t color = s->pe[0xB07];
    uint32_t dstride = (pads >> 16) + w;
    uint32_t sstride = (pads & 0xFFFF) + w;
    bool ok = false;
    const char *kind = "?";

    /*
     * mpgpe::FillRect writes PE[0xB01] = 0 only for mode 0 with alpha 0xFF.
     * Every other value (0xE1 with a translucent constant, 0xE3, modes 1/2)
     * selects a blend/ROP path whose semantics are not decoded.  Executing
     * those as an opaque fill would report success with wrong pixels.
     */
    if (op == 0xE3 && (s->pe[0xB01] == 1 || s->pe[0xB01] == 3) &&
        s->pe[0xB02] == 0x05040501 && fx2_gpe_span_ok(s, dst, w, h, dstride, 2)) {
        /*
         * Blended 16 bpp fill, from mpgpe::FillRect mode 1 (libgpe +0xc2e0): 0xB01 = 1, or
         * 3 with a constant alpha in 0xB06; 0xB02 = 0x05040501 is the same function the
         * sprite path uses, so the same assumption about its meaning applies.
         */
        unsigned ca = s->pe[0xB01] == 3 ? s->pe[0xB06] & 0xFF : 0xFF;
        g_autofree uint16_t *row = g_new(uint16_t, w);

        for (uint32_t y = 0; y < h; y++) {
            fx2_gpe_mem_rw(s, dst + y * dstride * 2, row, w * 2, false);
            for (uint32_t x = 0; x < w; x++) {
                row[x] = fx2_gpe_blend4444(color, row[x], ca);
            }
            fx2_gpe_mem_rw(s, dst + y * dstride * 2, row, w * 2, true);
        }
        s->draw_count++;
        s->fill_count++;
        return true;
    }
    if ((op == 0xE0 || op == 0xE1 || op == 0xE2 || op == 0xE3) &&
        s->pe[0xB01] != 0) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: fill op 0x%02x with blend/alpha "
                      "0xB01=0x%x not modelled, no completion\n",
                      s->id, op, s->pe[0xB01]);
        return false;
    }

    switch (op) {
    case 0xE1:
        kind = "fill16";
        ok = fx2_gpe_span_ok(s, dst, w, h, dstride, 2) &&
             fx2_gpe_fill(s, 2, color, w, h, dstride, dst);
        break;
    case 0xE0:
        kind = "fill32";
        ok = fx2_gpe_span_ok(s, dst, w, h, dstride, 4) &&
             fx2_gpe_fill(s, 4, color, w, h, dstride, dst);
        break;
    case 0xE2:
        kind = "fill8";
        ok = fx2_gpe_span_ok(s, dst, w, h, dstride, 1) &&
             fx2_gpe_fill(s, 1, color & 0xFF, w, h, dstride, dst);
        break;
    case 0x01:
    case 0x00:
        /*
         * 16 bpp on the FX2 (2026-12-01; was 32 bpp, ported from qemu-a6700): the UI uses op
         * 0x01 for 6x6 copies between format 0x14 (16 bpp) bitmaps, and at 32 bpp each copy
         * wrote ~(h-1)*stride*2 bytes past the destination into grm_ma's heap, which made
         * mspace_malloc fault at REC in ~half the boots (chunk size overwritten with texels
         * 0xfff0fff0). That the op itself carries no pixel size is an assumption.
         */
        kind = "blit16(op01)";
        ok = fx2_gpe_span_ok(s, dst, w, h, dstride, 2) &&
             fx2_gpe_span_ok(s, src, w, h, sstride, 2) &&
             fx2_gpe_blit(s, 2, 2, w, h, src, sstride, dst, dstride);
        break;
    case 0x03:
        kind = "blit16";
        ok = fx2_gpe_span_ok(s, dst, w, h, dstride, 2) &&
             fx2_gpe_span_ok(s, src, w, h, sstride, 2) &&
             fx2_gpe_blit(s, 2, 2, w, h, src, sstride, dst, dstride);
        break;
    case 0x08:
        kind = "blit32to16";
        ok = fx2_gpe_span_ok(s, dst, w, h, dstride, 2) &&
             fx2_gpe_span_ok(s, src, w, h, sstride, 4) &&
             fx2_gpe_blit(s, 4, 2, w, h, src, sstride, dst, dstride);
        break;
    case 0x18:
        kind = "blit16to32";
        ok = fx2_gpe_span_ok(s, dst, w, h, dstride, 4) &&
             fx2_gpe_span_ok(s, src, w, h, sstride, 2) &&
             fx2_gpe_blit(s, 2, 4, w, h, src, sstride, dst, dstride);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: draw op 0x%02x not modelled, no completion\n",
                      s->id, op);
        return false;
    }
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: draw op 0x%02x %ux%u src=0x%08x dst=0x%08x "
                      "sstride=%u dstride=%u out of DRAM, no completion\n",
                      s->id, op, w, h, src, dst, sstride, dstride);
        return false;
    }
    s->draw_count++;
    if (op == 0xE0 || op == 0xE1 || op == 0xE2 || op == 0xE3) {
        s->fill_count++;
    } else {
        s->blit_count++;
    }
    if (s->draw_count <= 16 || (s->draw_count % 256) == 0) {
        qemu_log("fx2-gpe%u: draw #%llu %s op=0x%02x %ux%u src=0x%08x "
                 "dst=0x%08x sstride=%u dstride=%u\n",
                 s->id, (unsigned long long)s->draw_count, kind, op, w, h,
                 src, dst, sstride, dstride);
    }
    return true;
}

/*
 * Opt-in textured-rectangle sprite (gpe-sprite=on).
 *
 * Measured on the FX2 UI (uxengine icons): a CMF command sets PE[0x20] = destination
 * surface, PE[0x21] = dst stride << 16 | format, SP registers 3 and 4 (sprite type 0xB)
 * = the same rectangle as corners (scissor), SP register 1 = 0x1fff1fff, then a type 0x1
 * sprite {0x00001010, y << 16 | x, (h-1) << 16 | (w-1), 0}; PE[0x461] = 1, PE[0x462] = texture
 * address, PE[0x463] = texture stride in pixels, PE[0x464] = texture format,
 * PE[0x470] = 0x101, PE[0x730..0x742] = 0. For the first icon the texture is the
 * 8800 bytes LDEC wrote (stride 80 x 55 rows x 2 bytes), so format 0x14 is 16 bpp.
 * Pixel format 0x14 is RGBA4444 with alpha in the low nibble. Evidence: the icon textures
 * hold 0xfff0 around the glyphs, 0xdddf / 0x000f in them and 0x0008 shadows (measured,
 * FX2_GPE_DUMP texture dumps); libgpe packs a 4-byte colour as b0>>4<<12 | b1>>4<<8 |
 * b2&0xf0 | b3>>4 (+0xb8f8); the CXD90045 OSD planes are the same format (E0298).
 * Blend, from mpgpe::BitBlit (libgpe +0xbbb4..+0xbc2c, +0xbd98..+0xbe44): with the blend
 * flag it writes PE[0x710] = 1, PE[0x770] = 0x05040501 and PE[0x760] = 1, or 3 plus the
 * constant alpha in PE[0x774] when that is not 0xff; without the flag and with alpha 0xff
 * only PE[0x760] = 0 (taken as a plain copy); without the flag and another alpha it
 * writes 0x760 = 1, 0x770 = 0x09080901, 0x772/0x773 = alpha (not modelled, not seen yet).
 * ASSUMPTIONS (not decoded from the hardware): the texture maps 1:1 from its
 * origin; 0x05040501 means colour = src * As + dst * (1 - As), alpha = As + Ad * (1 - As)
 * (factor codes 4 = src alpha, 5 = 1 - src alpha, 1 = one); the constant alpha scales As.
 * Any other blend setup is logged and not drawn.
 * Texture format 0x21 is 8 bits per pixel (the fill of the same format parameter is the
 * 8-bit op 0xE2). Seen only for text, with PE[0x740] = 0xE and PE[0x741] = 0xddddddff
 * (the byte-reversed colour parameter, libgpe +0xbb80). ASSUMPTION: the byte is coverage
 * (alpha) and PE[0x741] is the colour 0xRRGGBBAA; format 0x14 needs PE[0x740] = 0.
 * SP register 1 (`v_mask << 16 | u_mask`, libgpe +0xbc68: texture size - 1 when it is a
 * power of two, else 0x1fff) wraps the texture coordinates: seen as 0x1fff001f for a 2-row
 * texture repeated across a 458-pixel rectangle. Header 0x00001000 differs from 0x00001010
 * in bit 4, copied from a flag of the sprite parameters (cslMakeSimpleSprite +0x14440);
 * ASSUMPTION: that bit does not change sampling. Columns past the destination width are
 * dropped (a menu list is drawn from x = 82 to 721 on the 640-wide surface).
 * The last sprite word is the texture origin v << 16 | u (cslMakeSimpleSprite, +0x14440).
 * A type 0x2 sprite (cslMakeZoomSprite, +0x146d4) stretches: after the same three words
 * come (sh-1) << 16 | (sw-1), 0, dv, u offset, v offset, du, 0, all 21.11 fixed point:
 * source u = (offset + x * du) >> 11. ASSUMPTION: nearest-neighbour sampling, clamped to
 * the source rectangle (the filter the hardware applies is not decoded).
 */
static uint32_t fx2_gpe_dump_dst;

static void fx2_gpe_sprite_draw(FX2Gpe *s, uint32_t tl, uint32_t br, uint32_t uv,
                                const uint32_t *zoom, uint32_t wrap)
{
    uint32_t x0 = tl & 0xFFFF, y0 = tl >> 16, x1 = br & 0xFFFF, y1 = br >> 16;
    uint32_t dst = s->pe[0x20], dstride = s->pe[0x21] >> 16, dfmt = s->pe[0x21] & 0xFF;
    uint32_t src = s->pe[0x462], sstride = s->pe[0x463], sfmt = s->pe[0x464] & 0xFF;
    uint32_t w = x1 - x0 + 1, h = y1 - y0 + 1, x, y;
    uint32_t u0 = uv & 0x1FFF, v0 = (uv >> 16) & 0x1FFF;
    /* source rectangle: the destination size unless a zoom sprite gives its own */
    unsigned sbpp = sfmt == 0x21 ? 1 : 2;
    uint32_t sw = zoom ? (zoom[0] & 0x1FFF) + 1 : w, sh = zoom ? ((zoom[0] >> 16) & 0x1FFF) + 1 : h;
    /* SP register 1: texture coordinate masks (v << 16 | u); 0x1fff = no wrap */
    uint32_t um = wrap & 0x1FFF, vm = (wrap >> 16) & 0x1FFF;
    uint32_t tw = um < 0x1FFF ? um + 1 : u0 + sw, th = vm < 0x1FFF ? vm + 1 : v0 + sh;
    /* columns past the destination width are dropped (clip to the surface) */
    uint32_t wv = x0 < dstride ? MIN(x1, dstride - 1) - x0 + 1 : 0;
    g_autofree uint16_t *srow = NULL, *drow = NULL, *trow = NULL;
    static unsigned count;
    const char *dump = getenv("FX2_GPE_DUMP");
    unsigned mode = s->pe[0x760];
    bool blend = mode != 0;
    unsigned ca = mode == 3 ? s->pe[0x774] & 0xFF : 0xFF;

    if (blend && (!(s->pe[0x710] & 1) || s->pe[0x770] != 0x05040501 || (mode != 1 && mode != 3))) {
        qemu_log_mask(LOG_GUEST_ERROR, "fx2-gpe%u: sprite blend 0x770=0x%x 0x760=0x%x "
                      "not modelled\n", s->id, s->pe[0x770], s->pe[0x760]);
        return;
    }

    if (x1 < x0 || y1 < y0 || dfmt != 0x14 || sstride < tw ||
        !((sfmt == 0x14 && s->pe[0x740] == 0) || (sfmt == 0x21 && s->pe[0x740] == 0xE)) ||
        !wv || !fx2_gpe_span_ok(s, src, sstride, th, sstride, sbpp) ||
        !fx2_gpe_span_ok(s, dst, dstride, y1 + 1, dstride, 2)) {
        qemu_log_mask(LOG_GUEST_ERROR, "fx2-gpe%u: sprite (%u,%u)-(%u,%u) dfmt=0x%x "
                      "sfmt=0x%x sstride=%u 0x740=0x%x not modelled\n", s->id, x0, y0, x1, y1,
                      dfmt, sfmt, sstride, s->pe[0x740]);
        return;
    }
    srow = g_new(uint16_t, MAX(w, sw));
    drow = g_new(uint16_t, w);
    trow = g_new(uint16_t, MAX(sw, tw));
    if (dump && count < 64) {             /* debug aid: raw texture, rows of w pixels */
        g_autofree char *name = g_strdup_printf("%s.tex%02u_%ux%u", dump, count + 1, sw, sh);
        FILE *f = fopen(name, "wb");

        for (y = 0; f && y < sh; y++) {
            fx2_gpe_mem_rw(s, src + ((v0 + y) * sstride + u0) * sbpp, trow, sw * sbpp, false);
            fwrite(trow, sbpp, sw, f);
        }
        if (f) {
            fclose(f);
        }
    }
    for (y = 0; y < h; y++) {
        uint32_t da = dst + ((y0 + y) * dstride + x0) * 2;

        uint32_t sy = zoom ? MIN((zoom[4] + y * zoom[2]) >> 11, sh - 1) : y;

        fx2_gpe_mem_rw(s, src + (((v0 + sy) & vm) * sstride) * sbpp, trow, tw * sbpp, false);
        for (x = 0; x < wv; x++) {
            uint32_t sx = ((zoom ? MIN((zoom[3] + x * zoom[5]) >> 11, sw - 1) : x) + u0) & um;

            if (sbpp == 2) {
                srow[x] = trow[sx];
            } else {    /* 8-bit coverage times the constant colour 0xRRGGBBAA in PE[0x741] */
                uint32_t c = s->pe[0x741];
                unsigned a = (((uint8_t *)trow)[sx] * (c & 0xFF) + 127) / 255;

                srow[x] = ((c >> 28) & 0xF) << 12 | ((c >> 20) & 0xF) << 8 |
                          ((c >> 12) & 0xF) << 4 | ((a + 8) / 17);
            }
        }
        fx2_gpe_mem_rw(s, da, drow, wv * 2, false);
        for (x = 0; blend && x < wv; x++) {
            drow[x] = fx2_gpe_blend4444(srow[x], drow[x], ca);
        }
        if (!blend) {
            memcpy(drow, srow, wv * 2);
        }
        fx2_gpe_mem_rw(s, da, drow, wv * 2, true);
    }
    count++;
    if (count <= 8 || count % 64 == 0) {
        qemu_log("fx2-gpe%u: sprite #%u %ux%u at (%u,%u) tex=0x%08x+(%u,%u) %ux%u "
                 "dst=0x%08x blend=%u alpha=0x%x\n", s->id, count, w, h, x0, y0, src,
                 u0, v0, sw, sh, dst, blend, ca);
    }
    if (dstride == 640) {
        fx2_gpe_dump_dst = dst;
    }
}

/* debug aid (FX2_GPE_DUMP=<file>): the raw 640x480 surface the last command drew sprites on */
static void fx2_gpe_dump_surface(FX2Gpe *s)
{
    const char *dump = getenv("FX2_GPE_DUMP");
    size_t len = 640 * 480 * 2;
    g_autofree uint8_t *buf = g_malloc(len);

    if (dump && fx2_gpe_dump_dst && fx2_gpe_mem_rw(s, fx2_gpe_dump_dst, buf, len, false)) {
        g_file_set_contents(dump, (const char *)buf, len, NULL);
    }
    fx2_gpe_dump_dst = 0;
}

static void fx2_gpe_cmf_doorbell(FX2Gpe *s)
{
    uint32_t sp_tl = 0, sp_br = 0, sp_wrap = 0x1FFF1FFF;
    bool sp_rect = false, breg = false, notify;

    uint32_t d0, d1, n, pa, i, entry;
    uint32_t *words;

    if (!s->draw) {
        return;
    }
    if (!s->cmf_enabled || !s->cmf_base || !s->cmf_entries) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: CMF doorbell with ring base=0x%08x entries=%u "
                      "enabled=%u, no completion\n",
                      s->id, s->cmf_base, s->cmf_entries, s->cmf_enabled);
        return;
    }
    entry = s->cmf_tail;
    if (!fx2_gpe_mem_rw(s, s->cmf_base + entry * 8, &d0, 4, false) ||
        !fx2_gpe_mem_rw(s, s->cmf_base + entry * 8 + 4, &d1, 4, false)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: CMF ring entry %u out of DRAM, no completion\n",
                      s->id, entry);
        return;
    }
    /*
     * One doorbell consumes one ring entry whether or not the command is
     * modelled.  Advance before validating: returning early with the tail
     * unchanged would make every later doorbell decode this slot again, so
     * the model would never catch up with the producer (and after the ring
     * wraps a completion could be attributed to a different draw).
     */
    s->cmf_tail = (s->cmf_tail + 1) % s->cmf_entries;
    s->cmf_pending = 0;
    if (!(d0 & 0x40000000)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: CMF ring entry %u not valid (0x%08x), no completion\n",
                      s->id, entry, d0);
        return;
    }
    n = (d0 & 0x3FFFFFFF) + 1;
    pa = (d1 & 0x3FFFFFFF) << 2;
    if (n > 4096) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: CMF command %u words too large, no completion\n",
                      s->id, n);
        return;
    }
    words = g_new(uint32_t, n);
    if (!fx2_gpe_mem_rw(s, pa, words, (size_t)n * 4, false)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "fx2-gpe%u: CMF command 0x%08x + %u words out of DRAM, "
                      "no completion\n", s->id, pa, n);
        g_free(words);
        return;
    }

    if (qemu_loglevel_mask(LOG_UNIMP)) {    /* diagnostics: the whole command */
        GString *h = g_string_new(NULL);

        for (i = 0; i < n && i < 128; i++) {
            if (words[i] != FX2_GPE_SFIFO_TERM) {
                g_string_append_printf(h, " %08x", words[i]);
            }
        }
        qemu_log("fx2-gpe%u: cmf %u words:%s\n", s->id, n, h->str);
        g_string_free(h, true);
    }
    i = 0;
    while (i < n) {
        uint32_t w0 = words[i];
        unsigned type = (w0 >> 12) & 0xF;
        unsigned count = (w0 & 7) + 1;
        unsigned k;

        if (type == 0xB && fx2_gpe_sprite && i + 2 * count <= n) {
            for (k = 0; k < count; k++) {
                uint32_t reg = (words[i + 2 * k] >> 16) & 0xFFFF;

                if (reg == 1) {
                    sp_wrap = words[i + 2 * k + 1];
                } else if (reg == 3) {
                    sp_tl = words[i + 2 * k + 1];
                } else if (reg == 4) {
                    sp_br = words[i + 2 * k + 1];
                    sp_rect = true;
                }
            }
            i += 2 * count;
            if (i < n && words[i] == FX2_GPE_SFIFO_TERM) {
                i++;
            }
            continue;
        }
        /* type 0x1 (header 0x00001010): rectangle {y << 16 | x, (h-1) << 16 | (w-1), uv} */
        if (type == 0x1 && fx2_gpe_sprite && (w0 == 0x00001010 || w0 == 0x00001000) &&
            i + 4 <= n) {
            uint32_t pos = words[i + 1], size = words[i + 2], uv = words[i + 3];

            if (s->pe[0x461] == 1) {
                fx2_gpe_sprite_draw(s, pos, pos + size, uv, NULL, sp_wrap);
            } else {
                qemu_log_mask(LOG_GUEST_ERROR, "fx2-gpe%u: rectangle uv=0x%x tex-enable=%u "
                              "not modelled\n", s->id, uv, s->pe[0x461]);
            }
            i += 4;
            if (i < n && words[i] == FX2_GPE_SFIFO_TERM) {
                i++;
            }
            continue;
        }
        /* type 0x2 (header 0x00002010): stretched rectangle, 11 words */
        if (type == 0x2 && fx2_gpe_sprite && w0 == 0x00002010 && i + 11 <= n &&
            s->pe[0x461] == 1 && words[i + 5] == 0 && words[i + 10] == 0) {
            fx2_gpe_sprite_draw(s, words[i + 1], words[i + 1] + words[i + 2], words[i + 3],
                                &words[i + 4], sp_wrap);
            i += 11;
            if (i < n && words[i] == FX2_GPE_SFIFO_TERM) {
                i++;
            }
            continue;
        }
        if (type != 0xE) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "fx2-gpe%u: sprite type 0x%x at word %u not modelled, "
                          "no completion\n", s->id, type, i);
            {   /* dump the command so the unmodelled sprite can be read off the log */
                GString *h = g_string_new(NULL);

                for (k = 0; k < n && k < 96; k++) {
                    g_string_append_printf(h, " %08x", words[k]);
                }
                qemu_log_mask(LOG_GUEST_ERROR, "fx2-gpe%u: command (%u words):%s\n",
                              s->id, n, h->str);
                g_string_free(h, true);
            }
            s->pe[0] = 0;
            g_free(words);
            return;
        }
        if (i + 2 * count > n) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "fx2-gpe%u: sprite at word %u overruns command, "
                          "no completion\n", s->id, i);
            s->pe[0] = 0;
            g_free(words);
            return;
        }
        for (k = 0; k < count; k++) {
            uint32_t reg = (words[i + 2 * k] >> 16) & 0xFFFF;
            uint32_t val = words[i + 2 * k + 1];

            if (reg >= FX2_GPE_PE_REGS) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "fx2-gpe%u: PE register 0x%x out of range, "
                              "no completion\n", s->id, reg);
                s->pe[0] = 0;
                g_free(words);
                return;
            }
            s->pe[reg] = val;
            breg |= reg >= 0xB10 && reg <= 0xB14;
        }
        i += 2 * count;
        if (i < n && words[i] == FX2_GPE_SFIFO_TERM) {
            i++;
        }
    }
    g_free(words);

    (void)sp_tl;
    (void)sp_br;
    (void)sp_rect;
    /*
     * PE[0] is the completion request, not a start strobe: mpgpe::FillRect / BitBlit end
     * every command with PE[0] = 1, or 0 for an asynchronous call without a callback
     * (libgpe +0xb7cc, +0xbd3c). The draw itself always runs. The PE-unit fill/blit runs
     * only when this command wrote its registers (0xB10..0xB14), so a sprite command does
     * not repeat the previous fill.
     */
    fx2_gpe_dump_surface(s);
    notify = s->pe[0] & 1;
    s->pe[0] = 0;
    if ((!breg || fx2_gpe_draw_execute(s)) && notify) {
        s->status[0] |= FX2_GPE_SYNC_BIT;
        fx2_gpe_update(s);
    }
}

static uint64_t fx2_gpe_read(void *opaque, hwaddr off, unsigned size)
{
    FX2Gpe *s = opaque;

    switch (off) {
    case 0x0:   /* not logged: the library polls it */
        return FX2_GPE_DEPTH - s->cfill;
    case 0x60:
        return FX2_GPE_DEPTH - s->sfill;
    case 0x78:
        /* CMF::GetCMCount: entries the engine has not consumed yet. */
        return s->cmf_pending;
    case 0x14:
    case 0x108:
        qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: read  +0x%x -> 0x%x (status)\n", s->id,
                      (unsigned)off, s->status[off == 0x108]);
        return s->status[off == 0x108];
    }
    qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: read  +0x%x -> 0x%x\n", s->id, (unsigned)off,
                  s->r[off >> 2]);
    return s->r[off >> 2];
}

static void fx2_gpe_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    FX2Gpe *s = opaque;

    switch (off) {
    case 0x0:
        fx2_gpe_push(s, &s->cfifo[0], &s->cfill, "cfifo0", val);
        return;
    case 0x120:
        fx2_gpe_push(s, &s->cfifo[1], &s->cfill, "cfifo1", val);
        return;
    case 0x60:
        fx2_gpe_push(s, &s->sfifo, &s->sfill, "sfifo", val);
        return;
    case 0x70:
        s->r[off >> 2] = val;
        s->cmf_base = val;
        qemu_log("fx2-gpe%u: CMF ring base <- 0x%08x\n", s->id, s->cmf_base);
        return;
    case 0x74:
        s->r[off >> 2] = val;
        s->cmf_entries = ((uint32_t)val & 0xFFFF) + 1;
        if (s->cmf_entries > 4096) {
            s->cmf_entries = 4096;
        }
        qemu_log("fx2-gpe%u: CMF ring entries <- %u\n", s->id, s->cmf_entries);
        return;
    case 0x78:
        if (!s->draw) {
            qemu_log_mask(LOG_UNIMP,
                          "fx2-gpe%u: CMF doorbell 0x%x ignored (gpe-draw=off)\n",
                          s->id, (uint32_t)val);
            return;
        }
        qemu_log("fx2-gpe%u: CMF doorbell <- 0x%x\n", s->id, (uint32_t)val);
        s->cmf_pending++;
        fx2_gpe_cmf_doorbell(s);
        return;
    case 0x80:
        s->r[off >> 2] = val;
        s->cmf_enabled = !!(val & 1);
        if (s->cmf_enabled) {
            s->cmf_tail = 0;
            s->cmf_pending = 0;
        }
        qemu_log("fx2-gpe%u: CMF enable <- 0x%x\n", s->id, (uint32_t)val);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "fx2-gpe%u: write +0x%x <- 0x%x\n", s->id, (unsigned)off,
                  (uint32_t)val);
    switch (off) {
    case 0x10:
    case 0x104:
        s->status[off == 0x104] &= ~(uint32_t)val;
        break;
    case 0x14:
    case 0x108:
        return;                      /* status is read-only in the handlers' use */
    }
    s->r[off >> 2] = val;
    fx2_gpe_update(s);
}

static const MemoryRegionOps fx2_gpe_ops = {
    .read = fx2_gpe_read,
    .write = fx2_gpe_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const VMStateDescription vmstate_fx2_gpe_fifo = {
    .name = "fx2-gpe-fifo",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(word, FX2GpeFifo, FX2_GPE_DEPTH),
        VMSTATE_UINT32(head, FX2GpeFifo),
        VMSTATE_UINT32(tail, FX2GpeFifo),
        VMSTATE_UINT32(count, FX2GpeFifo),
        VMSTATE_BOOL(in_packet, FX2GpeFifo),
        VMSTATE_UINT32(header, FX2GpeFifo),
        VMSTATE_UINT32(reg, FX2GpeFifo),
        VMSTATE_UINT32(remaining, FX2GpeFifo),
        VMSTATE_BOOL(pending_sync, FX2GpeFifo),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_fx2_gpe = {
    .name = "fx2-gpe",
    .version_id = 3,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_BOOL(execute, FX2Gpe),
        VMSTATE_BOOL_V(sfifo_complete, FX2Gpe, 2),
        VMSTATE_UINT32_V(sfifo_remaining, FX2Gpe, 2),
        VMSTATE_UINT32(cfill, FX2Gpe),
        VMSTATE_UINT32(sfill, FX2Gpe),
        VMSTATE_UINT32_ARRAY(status, FX2Gpe, 2),
        VMSTATE_UINT32_ARRAY(r, FX2Gpe, FX2_GPE_SIZE / 4),
        VMSTATE_UINT32_ARRAY(pe, FX2Gpe, FX2_GPE_PE_REGS),
        VMSTATE_STRUCT_ARRAY(cfifo, FX2Gpe, 2, 1, vmstate_fx2_gpe_fifo, FX2GpeFifo),
        VMSTATE_STRUCT(sfifo, FX2Gpe, 1, vmstate_fx2_gpe_fifo, FX2GpeFifo),
        VMSTATE_TIMER_PTR(drain, FX2Gpe),
        VMSTATE_BOOL_V(draw, FX2Gpe, 3),
        VMSTATE_UINT64_V(ram_size, FX2Gpe, 3),
        VMSTATE_UINT32_V(cmf_base, FX2Gpe, 3),
        VMSTATE_UINT32_V(cmf_entries, FX2Gpe, 3),
        VMSTATE_UINT32_V(cmf_tail, FX2Gpe, 3),
        VMSTATE_UINT32_V(cmf_pending, FX2Gpe, 3),
        VMSTATE_BOOL_V(cmf_enabled, FX2Gpe, 3),
        VMSTATE_UINT64_V(draw_count, FX2Gpe, 3),
        VMSTATE_UINT64_V(fill_count, FX2Gpe, 3),
        VMSTATE_UINT64_V(blit_count, FX2Gpe, 3),
        VMSTATE_END_OF_LIST()
    },
};

/*
 * LDEC: hardware LZ77 decoder used by the UI engine (libObj Lz77Decoder -> /dev/ldec).
 *
 * Contract from ldec.ko (nflasha15 /usr/kmod) and one traced job:
 *   registers at PA 0xf1055000 (kernel UDIF device table entry "ldec", IRQ INTID 224):
 *     +0x04 soft reset (1 = hold, 0 = run)      +0x0c number of records (blocks)
 *     +0x10 destination physical address (32-bit, DRAM offset)
 *     +0x28 IRQ enable (0x7b)   +0x2c <- 4      +0x24 <- 1 stop
 *     +0x34 IRQ status: 1 = done, 4 = error (driver returns -5), other = -13
 *     +0x30 IRQ status clear (the handler writes the value it read)
 *   input: ldec.ko pushes the compressed bytes with dma330_mem_transfer_async to the
 *   64 KiB window at PA 0xfc000000 (offset keeps advancing and wraps), so the device
 *   takes its input in write order.
 * Stream format (same Sony LZ77 as fwtool/lz77 and src/a6400/execution/lz77.py; traced
 * job: 1345 bytes, 3 records -> 8800 bytes): each record is a block of at most 4096
 * output bytes. Block 0x0f = stored {0x0f, pad, u16 len, data}; block 0xf0 = flag bytes
 * (LSB first; flag byte 0 = 8 literals; bit set = 2-byte match {len_idx:4 | dist_hi:4,
 * dist_lo}, distance 0 ends the block; lengths 3..16, 32, 64).
 * Completion raises status 1 as soon as the last record is decoded; real timing unknown.
 */
#define FX2_LDEC_BASE       0xf1055000ULL
#define FX2_LDEC_WIN_BASE   0xfc000000ULL
#define FX2_LDEC_WIN_SIZE   0x10000
#define FX2_LDEC_SPI        (224 - 32)
#define FX2_LDEC_BLOCK      4096

typedef struct FX2Ldec {
    MemoryRegion regs_mr, win_mr;
    qemu_irq irq;
    uint32_t regs[0x40 / 4];
    uint32_t status, records_done;
    uint64_t ram_size, out_off;
    GByteArray *in;      /* input not yet consumed by a complete block */
    bool running;
    uint32_t in_len;     /* VMState only: in->len and in->data while saving/loading */
    uint8_t *in_buf;
} FX2Ldec;

static void fx2_ldec_irq(FX2Ldec *s)
{
    qemu_set_irq(s->irq, (s->status & s->regs[0x28 / 4]) != 0);
}

/* 0 = block decoded (*used input bytes, *n output bytes), 1 = need more input, -1 = bad */
static int fx2_ldec_block(const uint8_t *d, size_t len, size_t *used, uint8_t *out, size_t *n)
{
    static const uint8_t lengths[16] = { 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 32, 64 };
    size_t p = 1, o = 0;

    if (len < 1) {
        return 1;
    }
    if (d[0] == 0x0f) {
        size_t c;

        if (len < 4) {
            return 1;
        }
        c = d[2] | d[3] << 8;
        if (c > FX2_LDEC_BLOCK) {
            return -1;
        }
        if (len < 4 + c) {
            return 1;
        }
        memcpy(out, d + 4, c);
        *used = 4 + c;
        *n = c;
        return 0;
    }
    if (d[0] != 0xf0) {
        return -1;
    }
    for (;;) {
        uint8_t flags;

        if (p >= len) {
            return 1;
        }
        flags = d[p++];
        for (int bit = 0; bit < 8; bit++) {
            if (flags >> bit & 1) {
                size_t dist, l;

                if (p + 2 > len) {
                    return 1;
                }
                dist = (d[p] & 15) << 8 | d[p + 1];
                l = lengths[d[p] >> 4];
                p += 2;
                if (dist == 0) {
                    *used = p;
                    *n = o;
                    return 0;
                }
                if (dist > o || o + l > FX2_LDEC_BLOCK) {
                    return -1;
                }
                for (size_t i = 0; i < l; i++, o++) {
                    out[o] = out[o - dist];
                }
            } else {
                if (p >= len) {
                    return 1;
                }
                if (o >= FX2_LDEC_BLOCK) {
                    return -1;
                }
                out[o++] = d[p++];
            }
        }
    }
}

static void fx2_ldec_pump(FX2Ldec *s)
{
    uint8_t out[FX2_LDEC_BLOCK];
    uint32_t records = s->regs[0x0c / 4];

    while (s->running && s->records_done < records) {
        size_t used = 0, n = 0;
        int r = fx2_ldec_block(s->in->data, s->in->len, &used, out, &n);
        uint64_t pa = (uint64_t)s->regs[0x10 / 4] + s->out_off;

        if (r == 1) {
            return;
        }
        if (r == 0 && (pa + n > s->ram_size ||
                       address_space_write(&address_space_memory, FX2_RAM_BASE + pa,
                                           MEMTXATTRS_UNSPECIFIED, out, n) != MEMTX_OK)) {
            r = -1;
        }
        if (r < 0) {
            qemu_log_mask(LOG_GUEST_ERROR, "fx2-ldec: bad stream or destination (record %u, "
                          "dst 0x%" PRIx64 ", first byte 0x%02x)\n", s->records_done, pa,
                          s->in->len ? s->in->data[0] : 0);
            s->running = false;
            s->status |= 4;
            fx2_ldec_irq(s);
            return;
        }
        g_byte_array_remove_range(s->in, 0, used);
        s->out_off += n;
        s->records_done++;
    }
    if (s->running && records && s->records_done == records) {
        qemu_log_mask(LOG_UNIMP, "fx2-ldec: job done, %u records -> %" PRIu64 " bytes at "
                      "0x%x\n", records, s->out_off, s->regs[0x10 / 4]);
        s->running = false;
        s->status |= 1;
        fx2_ldec_irq(s);
    }
}

static uint64_t fx2_ldec_read(void *opaque, hwaddr off, unsigned size)
{
    FX2Ldec *s = opaque;

    return off == 0x34 ? s->status : off < 0x40 ? s->regs[off / 4] : 0;
}

static void fx2_ldec_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    FX2Ldec *s = opaque;

    if (off >= 0x40) {
        return;
    }
    s->regs[off / 4] = val;
    switch (off) {
    case 0x04:
        if (val & 1) {                    /* reset: drop the job and its input */
            s->running = false;
            g_byte_array_set_size(s->in, 0);
        } else {                          /* run with the records/destination just set */
            s->records_done = 0;
            s->out_off = 0;
            s->running = true;
            fx2_ldec_pump(s);
        }
        break;
    case 0x24:
        s->running = false;
        break;
    case 0x30:
        s->status &= ~val;
        break;
    }
    fx2_ldec_irq(s);
}

static const MemoryRegionOps fx2_ldec_ops = {
    .read = fx2_ldec_read,
    .write = fx2_ldec_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t fx2_ldec_win_read(void *opaque, hwaddr off, unsigned size)
{
    return 0;
}

static void fx2_ldec_win_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    FX2Ldec *s = opaque;
    uint8_t b[8];

    for (unsigned i = 0; i < size; i++) {
        b[i] = val >> (8 * i);
    }
    g_byte_array_append(s->in, b, size);
    fx2_ldec_pump(s);
}

static const MemoryRegionOps fx2_ldec_win_ops = {
    .read = fx2_ldec_win_read,
    .write = fx2_ldec_win_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static int fx2_ldec_pre_save(void *opaque)
{
    FX2Ldec *s = opaque;

    s->in_len = s->in->len;
    s->in_buf = s->in->data;
    return 0;
}

static void fx2_ldec_post_save(void *opaque)
{
    ((FX2Ldec *)opaque)->in_buf = NULL;
}

static int fx2_ldec_post_load(void *opaque, int version_id)
{
    FX2Ldec *s = opaque;

    g_byte_array_set_size(s->in, 0);
    if (s->in_buf) {    /* the loader allocates in_buf only for a non-empty buffer */
        g_byte_array_append(s->in, s->in_buf, s->in_len);
        g_free(s->in_buf);
        s->in_buf = NULL;
    }
    return 0;
}

/* leftover input stays in s->in after a job until the guest resets the unit, so it is saved */
static const VMStateDescription vmstate_fx2_ldec = {
    .name = "fx2-ldec",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = fx2_ldec_pre_save,
    .post_save = fx2_ldec_post_save,
    .post_load = fx2_ldec_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, FX2Ldec, 0x40 / 4),
        VMSTATE_UINT32(status, FX2Ldec),
        VMSTATE_UINT32(records_done, FX2Ldec),
        VMSTATE_UINT64(out_off, FX2Ldec),
        VMSTATE_BOOL(running, FX2Ldec),
        VMSTATE_UINT32(in_len, FX2Ldec),
        VMSTATE_VBUFFER_ALLOC_UINT32(in_buf, FX2Ldec, 0, NULL, in_len),
        VMSTATE_END_OF_LIST()
    },
};

static void fx2_create_ldec(MemoryRegion *sysmem, DeviceState *gic, uint64_t ram_size)
{
    FX2Ldec *s = g_new0(FX2Ldec, 1);

    s->ram_size = ram_size;
    s->in = g_byte_array_new();
    s->irq = qdev_get_gpio_in(gic, FX2_LDEC_SPI);
    memory_region_init_io(&s->regs_mr, NULL, &fx2_ldec_ops, s, "fx2-ldec", 0x1000);
    memory_region_add_subregion_overlap(sysmem, FX2_LDEC_BASE, &s->regs_mr, 1);
    memory_region_init_io(&s->win_mr, NULL, &fx2_ldec_win_ops, s, "fx2-ldec-win",
                          FX2_LDEC_WIN_SIZE);
    memory_region_add_subregion_overlap(sysmem, FX2_LDEC_WIN_BASE, &s->win_mr, 1);
    vmstate_register(NULL, 0, &vmstate_fx2_ldec, s);
}

static void fx2_create_gpe(MemoryRegion *sysmem, DeviceState *gic, unsigned id,
                             hwaddr base, bool execute, bool sfifo_complete,
                             bool draw, uint64_t ram_size)
{
    FX2Gpe *s = g_new0(FX2Gpe, 1);

    s->id = id;
    s->execute = execute;
    s->sfifo_complete = sfifo_complete;
    s->draw = draw;
    s->ram_size = ram_size;
    s->irq[0] = qdev_get_gpio_in(gic, 22 + 2 * id);
    s->irq[1] = qdev_get_gpio_in(gic, 23 + 2 * id);
    s->drain = timer_new_ns(QEMU_CLOCK_VIRTUAL, fx2_gpe_drain, s);
    memory_region_init_io(&s->mr, NULL, &fx2_gpe_ops, s, "fx2-gpe", FX2_GPE_SIZE);
    memory_region_add_subregion_overlap(sysmem, base, &s->mr, 1);
    vmstate_register(NULL, (int)(base >> 12), &vmstate_fx2_gpe, s);
}

/*
 * SCU (clock/reset/PLL control) at 0xF1388000. Layout from Sony's GPL kernel source for this
 * SoC (drivers/udif/mach-cxd900xx regs-scu.h, as recorded in emulators/qemu-a6700): 16-byte
 * groups {DATA +0x0, SET +0x4, CLR +0x8}; PLL(ch) = +0x100 + ch*4; CLKSEL(ch) = +0x200 +
 * ch*16; RESET(ch) = +0x300 + ch*16. Observed on FX2: LIRO entry_pre (av-cam.bin from the
 * update, routine at +0x2d8c0) writes PLL1 (+0x104) directly, ORs bits 28 then 27 into PLL0
 * (+0x100) and spins until a read of PLL0 shows bit 27 (av-cam +0x2d978; gdbstub sample and
 * gva2gpa of x24 = 0xF1388100). With the unimplemented stub it read 0 forever, LIRO was
 * suspended ~300 s later and its kernel thread then jumped into the unloaded module.
 * Model: the PLL words are plain registers (not SET/CLR groups, since PLL1 sits at +0x104);
 * a requested PLL (bit 27) also reports lock in bit 24, the bit the a6700 av-cam polls.
 * Readiness only: no clock rate is modelled.
 */
#define FX2_SCU_BASE 0xF1388000ULL
static bool fx2_sd_inserted[2]; /* sd-slot model, below: card on mmc channel 0 / 1 */

static uint64_t fx2_scu_read(void *opaque, hwaddr off, unsigned size)
{
    uint32_t v = fx2m.scu[off >> 2];

    if (off >= 0x100 && off < 0x120 && (v & BIT(27))) {
        v |= BIT(24);
    }
    if (off == 0xf44) {
        static unsigned n;

        if (fx2_sd_slot) {
            /* card detect is active low (see fx2_create_sd_slot): channel 0 = bit 24, 1 = bit 26 */
            v |= BIT(24) | BIT(26);
            if (fx2_sd_inserted[0]) {
                v &= ~BIT(24);
            }
            if (fx2_sd_inserted[1]) {
                v &= ~BIT(26);
            }
        }
        if (n++ < 8) {
            qemu_log_mask(LOG_UNIMP, "fx2.scu: media detect read +0xf44 = 0x%08x\n", v);
        }
    }
    return v;
}

static void fx2_scu_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    uint32_t v = val;

    qemu_log_mask(LOG_UNIMP, "fx2.scu: write +0x%03" HWADDR_PRIx " <- 0x%08x\n", off, v);
    if (off >= 0x100 && off < 0x120) {
        fx2m.scu[off >> 2] = v;
        return;
    }
    switch (off & 0xc) {
    case 0x0:
        fx2m.scu[off >> 2] = v;
        break;
    case 0x4:
        fx2m.scu[(off & ~0xfULL) >> 2] |= v;
        break;
    case 0x8:
        fx2m.scu[(off & ~0xfULL) >> 2] &= ~v;
        break;
    default:
        fx2m.scu[off >> 2] = v;
        break;
    }
}

static const MemoryRegionOps fx2_scu_ops = {
    .read = fx2_scu_read,
    .write = fx2_scu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * PBL timer: ported verbatim (renamed) from emulators/qemu-a6700/hw/arm/sony-a6700.c. The FX2
 * kernel is the same 4.9.337-scel hwtimer code: after LIRO started, CPU0 spun in
 * hwtimer_read_clock_cpu at the same address 0xffffff8008320410 (gdbstub sample, called from
 * utimer.ko +0x1f90), reading base+0xC of 0xF1042000 on the unimplemented stub, which starved
 * the threaded eMMC IRQ handler on CPU0 (all SPIs target CPU0) and timed the eMMC out.
 */
/*
 * PBL timer (32-bit register view). Evidence:
 *  - The kernel writes ctrl 0x1032 to 0xF1043000..0xF1045000 and 0xF1042000 at boot, and
 *    later 0x20000000/0x2710 to +0x8 with ctrl 0x1132 (E9207, unimp log).
 *  - A monitor PC sample during the E9207 stall shows the kernel function at
 *    0xffffff8008320410 reading a per-CPU base from the table at 0xffffff8008686d00 and then
 *    ldr w0, [base + 0xC]; CPU0's base is 0xfffffffff1042000, so the spin is a kernel counter
 *    poll, not av-cam 0x12f5c90.
 *  - av-cam's pbl_timer HAL (0x12f5c38..0x12f6d6c) uses the same 0xF1042000 + ch*0x1000
 *    window: ctrl +0x0, flags +0x4, compare/reload +0x8, counter +0xC, capture +0x14.
 *  - The kernel's own platform data (vmlinux.bin file offset 0x640a00) names four devices
 *    hwtimer0..3, base 0xF1042000..0xF1045000, IRQ 232..235; /proc/interrupts reports them as
 *    "GIC-0 232..235 Level". The exported driver functions are hwtimer_on (0x0831fbe0),
 *    hwtimer_intr (0x0831fc10), hwtimer_sync_timers (0x0831fd00) and hwtimer_mod_timer
 *    (0x0831fde0), all in the identity-matched vmlinux.bin from nflasha3.
 *
 * Model: a free-running up counter at 4 MHz >> (ctrl & 3), the CXD4115 family rate (E0037/
 * E0040, emulators/qemu-a6400/.../cxd4115_timer.c). 0x1132 selects 1 MHz, which matches the
 * guest's 0x2710 (10,000 = 10 ms) and 0xF4240 (1,000,000 = 1 s) thresholds. Writes to +0x4
 * are the clear register: bit 0 clears the compare-match flag, bit 4 resets the counter (the
 * guest writes 0x11 from hwtimer_sync_timers and 1 from hwtimer_intr). Writes to +0x8 store
 * the compare value. The +0x14 capture value is not modelled.
 *
 * The compare match / interrupt contract is opt-in (`-machine sony-fx2,hwtimer-irq=on`)
 * because it adds events to the default baseline:
 *  - hwtimer_on writes compare = expire, then ctrl = 0x1132 (START|0x100|0x20|0x10|IRQ|1 MHz).
 *    hwtimer_intr afterwards writes ctrl = 0x1032, i.e. the same value without 0x100. Bit 8
 *    is the one-shot compare arm: setting it arms the comparator, a match clears the arm and
 *    a 0x1032 write neither arms nor cancels (observed race: an ISR 0x1032 write arriving
 *    after a woken thread re-armed must not lose that wakeup; H's contract cross-check
 *    confirms 0x100 as the arm bit). A match is (counter - cmp) reaching 0 in 32-bit wrap
 *    arithmetic, which is how hwtimer_mod_timer computes expiry (0x0831fe38..0x0831ff30).
 *    On a match the counter keeps running (never reset; timestamps must stay monotonic). The
 *    match sets flag bit 0 in +0x4 and raises a level IRQ while the flag is set and ctrl
 *    bit 1 (IRQ enable) is set. hwtimer_intr clears the flag with a +0x4 write of 1.
 *  - Channels 0..3 drive GIC INTIDs 232..235 (SPI inputs 200..203). The other 12 channels
 *    keep counters but have no modelled IRQ, matching /proc/interrupts.
 * Counter reads are not logged: they are polled in tight loops. The counters are reset by
 * machine reset; VMState keeps their phase across savevm/loadvm.
 */
#define FX2_TIMER_BASE      0xF1042000ULL
#define FX2_TIMER_SIZE      0x10000
#define FX2_TIMER_NCH       16
#define FX2_TIMER_BASE_HZ   4000000U
#define FX2_TIMER_CTRL_START   (1u << 12)
#define FX2_TIMER_CTRL_COMPARE (1u << 8)
#define FX2_TIMER_CTRL_IRQ     (1u << 1)
#define FX2_TIMER_CLR_PENDING  (1u << 0)
#define FX2_TIMER_CLR_COUNT    (1u << 4)
#define FX2_TIMER_NCH_IRQ      4
#define FX2_TIMER_SPI0         200   /* GIC INTID 232 = SPI 200 */

#define TYPE_FX2_TIMER "fx2-timer"
OBJECT_DECLARE_SIMPLE_TYPE(FX2TimerState, FX2_TIMER)

typedef struct FX2TimerChan {
    struct FX2TimerState *s;
    uint32_t ctrl;
    uint32_t cmp;
    uint32_t base_count;
    int64_t base_ns;
    bool running;
    bool pending;                /* compare-match flag, +0x4 read */
    bool armed;                  /* a compare write is waiting for the counter */
    QEMUTimer *match;            /* armed to the counter reaching cmp */
    qemu_irq irq;
} FX2TimerChan;

struct FX2TimerState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    FX2TimerChan ch[FX2_TIMER_NCH];
    bool compare_irq;            /* opt-in machine property */
};

static uint32_t fx2_timer_counter(FX2TimerChan *ch)
{
    int64_t now;
    uint32_t hz;
    uint64_t ticks;

    if (!ch->running) {
        return ch->base_count;
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    if (now <= ch->base_ns) {
        return ch->base_count;
    }
    hz = FX2_TIMER_BASE_HZ >> (ch->ctrl & 3);
    ticks = muldiv64(now - ch->base_ns, hz, NANOSECONDS_PER_SECOND);
    return ch->base_count + (uint32_t)ticks;
}

static void fx2_timer_update_irq(FX2TimerChan *ch)
{
    bool level;

    if (!ch->s->compare_irq) {
        return;
    }
    level = ch->pending && (ch->ctrl & FX2_TIMER_CTRL_IRQ);
    qemu_set_irq(ch->irq, level);
}

static void fx2_timer_match(void *opaque)
{
    FX2TimerChan *ch = opaque;

    ch->pending = true;
    ch->armed = false;
    qemu_log_mask(LOG_UNIMP, "fx2-timer%u: compare match cmp=0x%x count=0x%x\n",
                  (unsigned)(ch - ch->s->ch), ch->cmp, fx2_timer_counter(ch));
    fx2_timer_update_irq(ch);
}

static void fx2_timer_rearm(FX2TimerChan *ch)
{
    uint32_t now_cnt, delta;
    uint32_t hz;
    uint64_t ns;

    if (!ch->s->compare_irq) {
        return;
    }
    if (!ch->running || !(ch->ctrl & FX2_TIMER_CTRL_IRQ) || !ch->armed) {
        timer_del(ch->match);
        return;
    }
    now_cnt = fx2_timer_counter(ch);
    delta = ch->cmp - now_cnt;
    if (delta == 0 || delta >= 0x80000000u) {
        /* The compare point is at or behind the counter: the match is due now. */
        ns = 1;
    } else {
        hz = FX2_TIMER_BASE_HZ >> (ch->ctrl & 3);
        ns = muldiv64(delta, NANOSECONDS_PER_SECOND, hz);
    }
    timer_mod(ch->match, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static uint64_t fx2_timer_read(void *opaque, hwaddr off, unsigned size)
{
    FX2TimerState *s = opaque;
    unsigned n = off >> 12;
    hwaddr reg = off & 0xFFF;
    FX2TimerChan *ch;

    if (n >= FX2_TIMER_NCH) {
        qemu_log_mask(LOG_GUEST_ERROR, "fx2-timer: read +0x%" HWADDR_PRIx " out of range\n",
                      off);
        return 0;
    }
    ch = &s->ch[n];
    switch (reg) {
    case 0x0:
        return ch->ctrl;
    case 0x4:
        return ch->pending ? FX2_TIMER_CLR_PENDING : 0;
    case 0x8:
        return ch->cmp;
    case 0xC:
        return fx2_timer_counter(ch);
    case 0x14:
        qemu_log_mask(LOG_UNIMP, "fx2-timer%u: capture +0x14 read, not modelled\n", n);
        return 0;
    default:
        qemu_log_mask(LOG_UNIMP, "fx2-timer%u: read  +0x%x -> 0\n", n, (unsigned)reg);
        return 0;
    }
}

static void fx2_timer_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    FX2TimerState *s = opaque;
    unsigned n = off >> 12;
    hwaddr reg = off & 0xFFF;
    FX2TimerChan *ch;
    uint32_t v = (uint32_t)val;

    if (n >= FX2_TIMER_NCH) {
        qemu_log_mask(LOG_GUEST_ERROR, "fx2-timer: write +0x%" HWADDR_PRIx
                      " <- 0x%x out of range\n", off, v);
        return;
    }
    ch = &s->ch[n];
    switch (reg) {
    case 0x0:
        ch->base_count = fx2_timer_counter(ch);
        ch->ctrl = v;
        ch->base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        ch->running = !!(v & FX2_TIMER_CTRL_START);
        if (v & FX2_TIMER_CTRL_COMPARE) {
            ch->armed = true;   /* bit 8 is the one-shot compare arm */
        }
        qemu_log_mask(LOG_UNIMP, "fx2-timer%u: ctrl <- 0x%x (count 0x%x, %u Hz, %s)\n",
                      n, v, ch->base_count, FX2_TIMER_BASE_HZ >> (v & 3),
                      ch->running ? "running" : "stopped");
        fx2_timer_update_irq(ch);
        fx2_timer_rearm(ch);
        break;
    case 0x4:
        if (s->compare_irq) {
            if (v & FX2_TIMER_CLR_PENDING) {
                ch->pending = false;
            }
            if (v & FX2_TIMER_CLR_COUNT) {
                ch->base_count = 0;
                ch->base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            }
            qemu_log_mask(LOG_UNIMP, "fx2-timer%u: clear <- 0x%x (pending=%u)\n",
                          n, v, ch->pending);
            fx2_timer_update_irq(ch);
            fx2_timer_rearm(ch);
        } else {
            qemu_log_mask(LOG_UNIMP, "fx2-timer%u: flags <- 0x%x (W1C, no source)\n", n, v);
        }
        break;
    case 0x8:
        ch->cmp = v;
        if (s->compare_irq) {
            qemu_log_mask(LOG_UNIMP, "fx2-timer%u: compare <- 0x%x (armed)\n", n, v);
            fx2_timer_rearm(ch);
        } else {
            qemu_log_mask(LOG_UNIMP, "fx2-timer%u: compare <- 0x%x (no reload/irq)\n", n, v);
        }
        break;
    case 0xC:
        qemu_log_mask(LOG_UNIMP, "fx2-timer%u: counter write 0x%x ignored (read-only)\n",
                      n, v);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "fx2-timer%u: write +0x%x <- 0x%x ignored\n", n,
                      (unsigned)reg, v);
        break;
    }
}

static const MemoryRegionOps fx2_timer_ops = {
    .read = fx2_timer_read,
    .write = fx2_timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void fx2_timer_reset(DeviceState *dev)
{
    FX2TimerState *s = FX2_TIMER(dev);
    unsigned i;

    for (i = 0; i < FX2_TIMER_NCH; i++) {
        FX2TimerChan *ch = &s->ch[i];

        timer_del(ch->match);
        ch->ctrl = 0;
        ch->cmp = 0;
        ch->base_count = 0;
        ch->base_ns = 0;
        ch->running = false;
        ch->pending = false;
        ch->armed = false;
        fx2_timer_update_irq(ch);
    }
}

static void fx2_timer_init(Object *obj)
{
    FX2TimerState *s = FX2_TIMER(obj);
    unsigned i;

    memory_region_init_io(&s->iomem, obj, &fx2_timer_ops, s, TYPE_FX2_TIMER,
                          FX2_TIMER_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (i = 0; i < FX2_TIMER_NCH; i++) {
        FX2TimerChan *ch = &s->ch[i];

        ch->s = s;
        ch->match = timer_new_ns(QEMU_CLOCK_VIRTUAL, fx2_timer_match, ch);
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &ch->irq);
    }
}

static const VMStateDescription vmstate_fx2_timer_chan = {
    .name = "fx2-timer-chan",
    .version_id = 3,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, FX2TimerChan),
        VMSTATE_UINT32(cmp, FX2TimerChan),
        VMSTATE_UINT32(base_count, FX2TimerChan),
        VMSTATE_INT64(base_ns, FX2TimerChan),
        VMSTATE_BOOL(running, FX2TimerChan),
        VMSTATE_BOOL_V(pending, FX2TimerChan, 2),
        VMSTATE_TIMER_PTR_V(match, FX2TimerChan, 2),
        VMSTATE_BOOL_V(armed, FX2TimerChan, 3),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_fx2_timer = {
    .name = "fx2-timer",
    .version_id = 3,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, FX2TimerState, FX2_TIMER_NCH, 1,
                             vmstate_fx2_timer_chan, FX2TimerChan),
        VMSTATE_END_OF_LIST()
    }
};

static const Property fx2_timer_props[] = {
    DEFINE_PROP_BOOL("compare-irq", FX2TimerState, compare_irq, false),
};

static void fx2_timer_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony fx2 PBL timer (counter; optional compare match and IRQ)";
    dc->vmsd = &vmstate_fx2_timer;
    device_class_set_props(dc, fx2_timer_props);
    device_class_set_legacy_reset(dc, fx2_timer_reset);
}

static const TypeInfo fx2_timer_type = {
    .name = TYPE_FX2_TIMER,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(FX2TimerState),
    .instance_init = fx2_timer_init,
    .class_init = fx2_timer_class_init,
};

static void fx2_timer_register(void)
{
    type_register_static(&fx2_timer_type);
}

type_init(fx2_timer_register);

static void fx2_create_timer(DeviceState *gic, bool compare_irq)
{
    DeviceState *dev = qdev_new(TYPE_FX2_TIMER);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    unsigned i;

    qdev_prop_set_bit(dev, "compare-irq", compare_irq);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map_overlap(sbd, 0, FX2_TIMER_BASE, 1);
    for (i = 0; i < FX2_TIMER_NCH_IRQ; i++) {
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(gic, FX2_TIMER_SPI0 + i));
    }
}

/*
 * Opt-in key-ladder ADC (`-machine sony-fx2,adc-model=on`), ported from qemu-a6700
 * (PBL ADC, same CXD90057 family; register meanings from the a6700 av-cam decompilation,
 * E9212: +0x00 port mask, +0x04 bit 0 start, +0x0C bit 0 done / bit 4 clear, +0x10 bit 0
 * busy, twelve 16-bit results at +0x14 + 4 * port, two units 0x1000 apart).
 * Measured on the FX2: av-cam.bin makes the same 16-bit accesses at 0xF1040000 and
 * 0xF1041000 (+0x48=0, +0x4C=1, +0x44=1, +0x0C=0x10, +0x0C=0x100, +0x50=2, +0x00=1,
 * +0x08=1, +0x04=1) and then waits; /proc/interrupts lists "GIC-0 264/265 Level
 * liro-264/liro-265" with count 0. input.ko polls the key ladders through av-cam (sync
 * message {0xfff1, unit} to queue 0x00720018 "liro_adc") and /proc/udm/input shows every
 * port as 0xFFFF, av-cam's value before its first completed scan.
 * ASSUMPTIONS: the FX2 av-cam uses the a6700 register meanings (only the access pattern
 * and the interrupt lines were checked here); a conversion completes after 1 us; a
 * released ladder reads 0x3FF (10-bit full scale; the top band of the FX2 key table in
 * /proc/udm/input ends at 0x304).
 * The input voltage of each port is the machine property adcU-portP (QOM, read/write at
 * run time: `qom-set /machine adc0-port0 0x207`), latched into the result at start.
 */
#define FX2_ADC_BASE   0xF1040000ULL
#define FX2_ADC_NUNIT  2
#define FX2_ADC_NPORT  12
#define FX2_ADC_SPI0   232          /* GIC INTID 264 */

typedef struct FX2AdcUnit {
    uint16_t r[0x800];
    uint16_t result[FX2_ADC_NPORT], line[FX2_ADC_NPORT];
    bool busy, done;
    QEMUTimer *complete;
    qemu_irq irq;
    unsigned id;
    uint64_t scans;
} FX2AdcUnit;

typedef struct FX2Adc {
    MemoryRegion mr;
    FX2AdcUnit unit[FX2_ADC_NUNIT];
} FX2Adc;

static void fx2_adc_complete(void *opaque)
{
    FX2AdcUnit *u = opaque;

    u->busy = false;
    u->done = true;
    if (u->scans++ < 4) {
        qemu_log("fx2-adc%u: scan complete, mask 0x%x, port 0 = 0x%x\n", u->id, u->r[0],
                 u->result[0]);
    }
    qemu_set_irq(u->irq, 1);
}

static uint64_t fx2_adc_read(void *opaque, hwaddr off, unsigned size)
{
    FX2Adc *s = opaque;
    FX2AdcUnit *u = &s->unit[off >> 12];
    hwaddr reg = off & 0xFFE;
    uint16_t v = u->r[reg >> 1];

    if (reg >= 0x14 && reg < 0x14 + 4 * FX2_ADC_NPORT) {
        return (reg - 0x14) & 2 ? 0 : u->result[(reg - 0x14) / 4];
    }
    if (reg == 0x0C) {
        v = (v & ~1) | u->done;
    } else if (reg == 0x10) {
        v = (v & ~1) | u->busy;
    }
    return v;
}

static void fx2_adc_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    FX2Adc *s = opaque;
    FX2AdcUnit *u = &s->unit[off >> 12];
    hwaddr reg = off & 0xFFE;

    if (reg >= 0x14 && reg < 0x14 + 4 * FX2_ADC_NPORT) {
        qemu_log_mask(LOG_GUEST_ERROR, "fx2-adc%u: result +0x%x is read-only\n", u->id,
                      (unsigned)reg);
        return;
    }
    u->r[reg >> 1] = val;
    if (reg == 0x04 && (val & 1)) {
        for (unsigned p = 0; p < FX2_ADC_NPORT; p++) {
            if (u->r[0] & (1u << p)) {
                u->result[p] = u->line[p];
            }
        }
        u->busy = true;
        timer_mod(u->complete, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000);
    } else if (reg == 0x0C && (val & 0x10)) {
        u->done = false;
        qemu_set_irq(u->irq, 0);
    }
}

static const MemoryRegionOps fx2_adc_ops = {
    .read = fx2_adc_read,
    .write = fx2_adc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 2 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

/* line[] is a QOM input (machine property adc<u>-port<p>) and scans a debug counter: not saved */
static const VMStateDescription vmstate_fx2_adc_unit = {
    .name = "fx2-adc-unit",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(r, FX2AdcUnit, 0x800),
        VMSTATE_UINT16_ARRAY(result, FX2AdcUnit, FX2_ADC_NPORT),
        VMSTATE_BOOL(busy, FX2AdcUnit),
        VMSTATE_BOOL(done, FX2AdcUnit),
        VMSTATE_TIMER_PTR(complete, FX2AdcUnit),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_fx2_adc = {
    .name = "fx2-adc",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(unit, FX2Adc, FX2_ADC_NUNIT, 1, vmstate_fx2_adc_unit, FX2AdcUnit),
        VMSTATE_END_OF_LIST()
    },
};

static void fx2_create_adc(MachineState *machine, MemoryRegion *sysmem, DeviceState *gic)
{
    FX2Adc *s = g_new0(FX2Adc, 1);

    for (unsigned i = 0; i < FX2_ADC_NUNIT; i++) {
        FX2AdcUnit *u = &s->unit[i];

        u->id = i;
        u->irq = qdev_get_gpio_in(gic, FX2_ADC_SPI0 + i);
        u->complete = timer_new_ns(QEMU_CLOCK_VIRTUAL, fx2_adc_complete, u);
        for (unsigned p = 0; p < FX2_ADC_NPORT; p++) {
            g_autofree char *name = g_strdup_printf("adc%u-port%u", i, p);

            u->line[p] = u->result[p] = 0x3FF;
            object_property_add_uint16_ptr(OBJECT(machine), name, &u->line[p],
                                           OBJ_PROP_FLAG_READWRITE);
        }
    }
    memory_region_init_io(&s->mr, NULL, &fx2_adc_ops, s, "fx2-adc", 0x1000 * FX2_ADC_NUNIT);
    memory_region_add_subregion_overlap(sysmem, FX2_ADC_BASE, &s->mr, 1);
    vmstate_register(NULL, 0, &vmstate_fx2_adc, s);
}

/*
 * Opt-in GPIO port 0x11 input register (`-machine sony-fx2,gpio17-model=on`).
 * Measured: input.ko polls its three GPIO keys (key table: port 0x11 bits 14, 18, 21,
 * active low, codes 0x704b, 0x66, 0x718c) with gpio_get_data_bit, which reads 0xF102E010
 * about 27,000 times per boot. That is RDATA (+0x10) of port 17 in the Sony GPL
 * regs-gpio.h layout qemu-a6700 uses (0xF101D000 + 0x1000 * port). On the catch-all stub
 * it reads 0, so all three keys are held down from power-on.
 * This model replaces only that register: it reads the machine property gpio17-in (QOM,
 * read/write at run time). Reset value 0x00344000 = the three key lines high (released)
 * and bit 20 high: mcmn_drv's media target 0xb0 (the CFexpress card detect of slot 0x103,
 * port 17 bit 20 from Backup ids 0xF90853/0xF90854) is active low (FUN_001113b0 maps a set
 * bit to 0 = "no media"); at 0 the camera saw a CFexpress card, brought up pcie_m0 in a
 * loop ("phy link never came up") and showed MOUNT_ERR_EXTMEDIA_SLOT1 (2026-12-01).
 * Every other line stays 0 as before, because its polarity is not known. Direction,
 * function and interrupt registers of the port are not modelled.
 */
#define FX2_GPIO17_RDATA 0xF102E010ULL

static uint64_t fx2_gpio17_read(void *opaque, hwaddr off, unsigned size)
{
    return *(uint32_t *)opaque;
}

static void fx2_gpio17_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR, "fx2-gpio17: write to RDATA ignored\n");
}

static const MemoryRegionOps fx2_gpio17_ops = {
    .read = fx2_gpio17_read,
    .write = fx2_gpio17_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void fx2_create_gpio17(MachineState *machine, MemoryRegion *sysmem)
{
    static uint32_t in = 0x00344000;
    MemoryRegion *mr = g_new0(MemoryRegion, 1);

    object_property_add_uint32_ptr(OBJECT(machine), "gpio17-in", &in, OBJ_PROP_FLAG_READWRITE);
    memory_region_init_io(mr, NULL, &fx2_gpio17_ops, &in, "fx2-gpio17-rdata", 4);
    memory_region_add_subregion_overlap(sysmem, FX2_GPIO17_RDATA, mr, 1);
}


/*
 * Opt-in model of PCIe controller pcie_n (`-machine sony-fx2,pcie-n=on`), with no endpoint:
 * one can be added with `-device <type>,bus=pcie-n,addr=0`.
 *
 * pcie_n (dtb /soc/pcie_n, "snps,dw-pcie", domain 4) is brought up by user space at ~91 s and
 * removed at ~107 s when nothing answers. The camera's Backup.bin sets the mmc_drv bus connect
 * types (0xD900FA/0xD90102/0xD9010A, read in the guest with `bk.elf r`) to 0, so on the FX2 the
 * SD slots are not PCI devices (mmc_pci_init configures BayHub 0x8750/0x8751/0x8520 slots only
 * for types 2/3 or 1). pcie_n is not the CFexpress Type A slot either: that is pcie_m0 (mcmn
 * target 0xb0 -> channel index 1, kernel pcie_ch_name[1] = "pcie_m0"), modelled by the same
 * code below with `pcie-m0=on`. What sits on pcie_n in the camera is not known.
 * Without a model, every pcie_n register read 0: the root port had vendor 0 and Linux found
 * no bus. Modelled (DBI 0xf6400000/0x380000, config window 0xc0000000/0x20000, MEM
 * 0xc2000000..0xc7ffffff identity, INTA..D -> SPI 0xae):
 *  - DBI 0x000..0xfff: the root port's own config space, stored as written (Linux and Sony's
 *    glue program class, bus numbers, windows); BAR0/BAR1/ROM read 0 (no RC BARs).
 *    Initial ids 16c3:abcd (Synopsys) and class 0x0604 header type 1 are assumptions.
 *  - 0x72c (PCIE_PHY_DEBUG_R1) reads 0x10 = link up (dw_pcie_link_up, vmlinux 0xffffff80082c6768).
 *  - PHY register 0xf11201b8 (phy_reg 0xf1100000 + 0x201b8) reads 0x2: bit 1 is what Sony's
 *    dw_plat_pcie_linkup (vmlinux 0xffffff80082c9330) returns; at 0 it polled 32 times and
 *    bus 1 was never scanned. Only this word is modelled; the rest of phy_reg stays a stub.
 *  - DBI 0x104 is write-1-to-clear and reads 0. Sony's dw_pcie_rd_conf (vmlinux
 *    0xffffff80082c76a8) writes 0xffffffff there before each endpoint access and treats a
 *    non-zero read-back afterwards (0x24a6f8) as an error (value 0xffffffff); stored as RAM,
 *    only the first vendor-id read got through.
 *  - iATU viewport 0x900..0x91c (8 regions); a config-window access is routed through the
 *    enabled CFG0/CFG1 region that covers it: target bits 31:24 = bus, 23:16 = devfn.
 *  - One endpoint slot: bus = the root port's secondary bus, devfn 0.
 *  - Endpoint DMA uses system memory with no translation. The inbound iATU is not modelled;
 *    pcie_n's dtb node has `cxd90057,pci32`, so the driver may program one (pcie_m0 has not).
 * Measured with QEMU's sdhci-pci under BayHub ids as a test endpoint (since removed): Linux
 * enumerated 0004:01:00.0, assigned BAR0/BAR1 and called mmc_drv's probe ("Not found a
 * corresponding slot", as the connect types predict).
 */
/* Per-controller constants; every value is from the dtb (/soc/pcie_n, /soc/pcie_m0). */
typedef struct FX2PcieParams {
    const char *name;          /* QEMU region and log prefix */
    const char *bus;           /* -device ...,bus=<bus> */
    const char *path;          /* root bus path = "<linux,pci-domain>:00" */
    hwaddr dbi, dbi_size;      /* reg "ctrlreg" */
    hwaddr cfg, cfg_size;      /* reg "config" */
    hwaddr phy_link;           /* phy_reg + 0x201b8, Sony's dw_plat_pcie_linkup bit 1 */
    int spi;
    bool msi;                  /* DesignWare MSI controller in the DBI (see fx2_pcie_msi_*) */
} FX2PcieParams;

static const FX2PcieParams fx2_pcie_n_params = {
    "fx2-pcie-n", "pcie-n", "0004:00", 0xF6400000ULL, 0x380000, 0xC0000000ULL, 0x20000,
    0xF11201B8ULL, 0xae, false,
};

/*
 * pcie_m0 = the CFexpress Type A slot (notes/cfexpress-plan.md): DBI 0xf6800000/0x380000,
 * config 0xc8010000/0x20000, MEM 0xc8030000 + 0x3fe0000 and prefetch 0xcc010000 + 0x3fe0000
 * (identity, BARs land in system memory), phy_reg 0xf1140000 -> link word 0xf11601b8, SPI 0xa8
 * level-high, linux,pci-domain 1. No inbound iATU (no `cxd90057,pci32`).
 */
static const FX2PcieParams fx2_pcie_m0_params = {
    "fx2-pcie-m0", "pcie-m0", "0001:00", 0xF6800000ULL, 0x380000, 0xC8010000ULL, 0x20000,
    0xF11601B8ULL, 0xa8, true,
};

#define TYPE_FX2_PCIE       "fx2-pcie"

/* DesignWare MSI controller registers in the DBI (stock layout; 0x828/0x82c assumed) */
#define FX2_PCIE_MSI_ADDR_LO 0x820
#define FX2_PCIE_MSI_ADDR_HI 0x824
#define FX2_PCIE_MSI_ENABLE  0x828
#define FX2_PCIE_MSI_MASK    0x82c
#define FX2_PCIE_MSI_STATUS  0x830

typedef struct FX2PcieState {
    PCIHostState parent_obj;
    const FX2PcieParams *p;
    MemoryRegion dbi, cfg, io, msi_trap;
    uint8_t own[0x1000];
    uint32_t viewport;
    uint32_t atu[8][7];        /* ctrl1 ctrl2 lbase ubase limit ltarget utarget */
    qemu_irq irq;
    int level[4];
    uint32_t msi_status;
    bool msi_warned;
} FX2PcieState;

OBJECT_DECLARE_SIMPLE_TYPE(FX2PcieState, FX2_PCIE)

static uint64_t fx2_le_get(const uint8_t *p, unsigned size)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

static void fx2_le_put(uint8_t *p, uint64_t v, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        p[i] = v >> (8 * i);
    }
}

/* the SPI is shared by INTA..D and the MSI controller (one dtb interrupt per controller) */
static void fx2_pcie_update_irq(FX2PcieState *s)
{
    uint32_t mask = fx2_le_get(&s->own[FX2_PCIE_MSI_MASK], 4);

    qemu_set_irq(s->irq, s->level[0] | s->level[1] | s->level[2] | s->level[3] |
                 !!(s->msi_status & ~mask));
}

/*
 * MSI trap: Sony's msi_init writes the physical address of a DRAM page to 0x820/0x824
 * (vmlinux 0x2479b0); the endpoint's MSI write (data = vector) to that address sets the
 * vector's status bit. 0x830 is write-1-to-clear as on DesignWare; measured (run e3): per
 * interrupt the guest writes 0x830 = 1 (irq chip ack) and reads it (dw_handle_msi_irq).
 */
static void fx2_pcie_msi_trap_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    FX2PcieState *s = opaque;
    uint32_t bit = 1u << (val & 31);
    uint32_t enable = fx2_le_get(&s->own[FX2_PCIE_MSI_ENABLE], 4);

    if (val >= 32) {
        /* vectors 32+ belong to controllers 1..7 (0x828 + 12 * (N / 32)), not modelled */
        qemu_log_mask(LOG_GUEST_ERROR, "%s: msi data 0x%" PRIx64 " >= 32 dropped\n",
                      s->p->name, val);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "%s: msi write data 0x%" PRIx64 " (enable 0x%x mask 0x%x)\n",
                  s->p->name, val, enable, (uint32_t)fx2_le_get(&s->own[FX2_PCIE_MSI_MASK], 4));
    if (!(enable & bit) && !s->msi_warned) {
        s->msi_warned = true;
        qemu_log_mask(LOG_GUEST_ERROR, "%s: msi vector %u with enable (0x828) bit clear\n",
                      s->p->name, (unsigned)(val & 31));
    }
    s->msi_status |= bit & enable;
    fx2_pcie_update_irq(s);
}

static uint64_t fx2_pcie_msi_trap_read(void *opaque, hwaddr off, unsigned size)
{
    return 0;
}

static const MemoryRegionOps fx2_pcie_msi_trap_ops = {
    .read = fx2_pcie_msi_trap_read,
    .write = fx2_pcie_msi_trap_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void fx2_pcie_msi_remap(FX2PcieState *s)
{
    uint64_t base = fx2_le_get(&s->own[FX2_PCIE_MSI_ADDR_LO], 4) |
                    fx2_le_get(&s->own[FX2_PCIE_MSI_ADDR_HI], 4) << 32;

    uint32_t enable = fx2_le_get(&s->own[FX2_PCIE_MSI_ENABLE], 4);

    /*
     * The page stays ordinary guest RAM to the CPU: the trap is only mapped while a vector
     * is enabled. Measured: msi_init sets the address with enable 0 on every probe, and after
     * dw_plat_pcie_remove the page is freed and reused, so an always-on trap ate CPU writes.
     */
    memory_region_set_address(&s->msi_trap, base);
    memory_region_set_enabled(&s->msi_trap, base != 0 && enable != 0);
}

static uint64_t fx2_pcie_dbi_read(void *opaque, hwaddr off, unsigned size)
{
    FX2PcieState *s = opaque;

    if (off == 0x72c) {
        return 0x10;
    }
    if (off == 0x900) {
        return s->viewport;
    }
    if (off >= 0x904 && off < 0x920 && size == 4) {
        return s->atu[s->viewport & 7][(off - 0x904) / 4];
    }
    if ((off >= 0x10 && off < 0x18) || (off >= 0x38 && off < 0x3c)) {
        return 0;
    }
    if (s->p->msi && off == FX2_PCIE_MSI_STATUS && size == 4) {
        if (s->msi_status) {
            qemu_log_mask(LOG_UNIMP, "%s: msi status read 0x%x\n", s->p->name, s->msi_status);
        }
        return s->msi_status;
    }
    if (off + size <= sizeof(s->own)) {
        return fx2_le_get(&s->own[off], size);
    }
    qemu_log_mask(LOG_UNIMP, "%s: dbi read 0x%" HWADDR_PRIx "\n", s->p->name, off);
    return 0;
}

static void fx2_pcie_dbi_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    FX2PcieState *s = opaque;

    if (off == 0x900) {
        s->viewport = val;
    } else if (off >= 0x104 && off < 0x108) {
        /* error status, write-1-to-clear: nothing is ever latched, so it stays 0 */
    } else if (off >= 0x904 && off < 0x920 && size == 4) {
        s->atu[s->viewport & 7][(off - 0x904) / 4] = val;
    } else if (s->p->msi && off == FX2_PCIE_MSI_STATUS && size == 4) {
        /* write-1-to-clear; the irq chip ack writes it once per interrupt (measured, run e3) */
        qemu_log_mask(LOG_UNIMP, "%s: msi status write 0x%" PRIx64 "\n", s->p->name, val);
        s->msi_status &= ~val;
        fx2_pcie_update_irq(s);
    } else if (off + size <= sizeof(s->own)) {
        fx2_le_put(&s->own[off], val, size);
        if (s->p->msi && off >= FX2_PCIE_MSI_ADDR_LO && off < FX2_PCIE_MSI_MASK + 4) {
            qemu_log_mask(LOG_UNIMP, "%s: msi reg 0x%" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                          s->p->name, off, val);
            fx2_pcie_msi_remap(s);
            fx2_pcie_update_irq(s);
        }
    } else {
        qemu_log_mask(LOG_UNIMP, "%s: dbi write 0x%" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                      s->p->name, off, val);
    }
}

static const MemoryRegionOps fx2_pcie_dbi_ops = {
    .read = fx2_pcie_dbi_read,
    .write = fx2_pcie_dbi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* Endpoint and register offset for a config-window access, or NULL. */
static PCIDevice *fx2_pcie_cfg_target(FX2PcieState *s, hwaddr off, uint32_t *reg)
{
    hwaddr cpu = s->p->cfg + off;

    for (int i = 0; i < 8; i++) {
        uint32_t *r = s->atu[i];
        uint64_t base = r[2] | (uint64_t)r[3] << 32;
        uint64_t limit = r[4] | (uint64_t)r[3] << 32;
        unsigned type = r[0] & 0x1f;

        if ((r[1] & (1u << 31)) && (type == 4 || type == 5) && cpu >= base && cpu <= limit) {
            unsigned bus = r[5] >> 24, devfn = (r[5] >> 16) & 0xff;

            *reg = cpu - base;
            if (bus == s->own[PCI_SECONDARY_BUS] && devfn == 0) {
                return pci_find_device(s->parent_obj.bus, 0, 0);
            }
            qemu_log_mask(LOG_GUEST_ERROR, "%s: config bus %u devfn 0x%x reg 0x%x: no"
                          " device (secondary bus %u)\n", s->p->name, bus, devfn, *reg,
                          s->own[PCI_SECONDARY_BUS]);
            return NULL;
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "%s: config access 0x%" HWADDR_PRIx
                  " with no CFG iATU region\n", s->p->name, off);
    return NULL;
}

static uint64_t fx2_pcie_cfg_read(void *opaque, hwaddr off, unsigned size)
{
    uint32_t reg;
    PCIDevice *d = fx2_pcie_cfg_target(opaque, off, &reg);

    if (!d) {
        return size == 4 ? 0xffffffffu : (1u << (8 * size)) - 1;
    }
    return pci_host_config_read_common(d, reg, pci_config_size(d), size);
}

static void fx2_pcie_cfg_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    uint32_t reg;
    PCIDevice *d = fx2_pcie_cfg_target(opaque, off, &reg);

    if (d) {
        pci_host_config_write_common(d, reg, pci_config_size(d), val, size);
    }
}

static const MemoryRegionOps fx2_pcie_cfg_ops = {
    .read = fx2_pcie_cfg_read,
    .write = fx2_pcie_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void fx2_pcie_set_irq(void *opaque, int pin, int level)
{
    FX2PcieState *s = opaque;

    s->level[pin] = level;
    fx2_pcie_update_irq(s);
}

static int fx2_pcie_map_irq(PCIDevice *d, int pin)
{
    return pin; /* one slot behind the root port: swizzle(0, pin) = pin */
}

/* a bus path keeps the endpoint's vmstate id apart from the eMMC SDHCI ("sdhci") */
static const char *fx2_pcie_root_bus_path(PCIHostState *h, PCIBus *rootbus)
{
    return FX2_PCIE(h)->p->path;
}

/* the trap region's address/enable are derived from own[0x820..0x82b], not saved */
static int fx2_pcie_post_load(void *opaque, int version_id)
{
    fx2_pcie_msi_remap(opaque);
    return 0;
}

/*
 * Whole RC state for savevm/loadvm. The PHY link word (always 0x2), DBI 0x72c and the MSI
 * trap mapping are constant or recomputed; the SPI line itself is restored by the GIC's
 * VMState. Instance ids follow creation order (pcie_n before pcie_m0 in fx2_init).
 */
static const VMStateDescription vmstate_fx2_pcie = {
    .name = "fx2-pcie",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = fx2_pcie_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(own, FX2PcieState, 0x1000),
        VMSTATE_UINT32(viewport, FX2PcieState),
        VMSTATE_UINT32_2DARRAY(atu, FX2PcieState, 8, 7),
        VMSTATE_INT32_ARRAY(level, FX2PcieState, 4),
        VMSTATE_UINT32(msi_status, FX2PcieState),
        VMSTATE_BOOL(msi_warned, FX2PcieState),
        VMSTATE_END_OF_LIST()
    }
};

static void fx2_pcie_class_init(ObjectClass *oc, const void *data)
{
    PCI_HOST_BRIDGE_CLASS(oc)->root_bus_path = fx2_pcie_root_bus_path;
    DEVICE_CLASS(oc)->vmsd = &vmstate_fx2_pcie;
}

static uint64_t fx2_pcie_phy_link_read(void *opaque, hwaddr off, unsigned size)
{
    return 0x2;
}

static void fx2_pcie_phy_link_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
}

static const MemoryRegionOps fx2_pcie_phy_link_ops = {
    .read = fx2_pcie_phy_link_read,
    .write = fx2_pcie_phy_link_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
};

static const TypeInfo fx2_pcie_type = {
    .name = TYPE_FX2_PCIE,
    .parent = TYPE_PCI_HOST_BRIDGE,
    .instance_size = sizeof(FX2PcieState),
    .class_init = fx2_pcie_class_init,
};

static void fx2_pcie_register(void)
{
    type_register_static(&fx2_pcie_type);
}
type_init(fx2_pcie_register);

static void fx2_create_pcie(MemoryRegion *sysmem, DeviceState *gic, const FX2PcieParams *p)
{
    DeviceState *host = qdev_new(TYPE_FX2_PCIE);
    FX2PcieState *s = FX2_PCIE(host);
    PCIBus *bus;
    g_autofree char *dbi = g_strdup_printf("%s-dbi", p->name);
    g_autofree char *cfg = g_strdup_printf("%s-cfg", p->name);
    g_autofree char *phy = g_strdup_printf("%s-phy-link", p->name);
    g_autofree char *io = g_strdup_printf("%s-io", p->name);

    s->p = p;
    s->own[PCI_VENDOR_ID] = 0xc3;
    s->own[PCI_VENDOR_ID + 1] = 0x16;
    s->own[PCI_DEVICE_ID] = 0xcd;
    s->own[PCI_DEVICE_ID + 1] = 0xab;
    s->own[PCI_CLASS_DEVICE] = 0x04;
    s->own[PCI_CLASS_DEVICE + 1] = 0x06;
    s->own[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_BRIDGE;
    s->irq = qdev_get_gpio_in(gic, p->spi);
    memory_region_init_io(&s->dbi, OBJECT(host), &fx2_pcie_dbi_ops, s, dbi, p->dbi_size);
    memory_region_add_subregion_overlap(sysmem, p->dbi, &s->dbi, 1);
    memory_region_init_io(&s->cfg, OBJECT(host), &fx2_pcie_cfg_ops, s, cfg, p->cfg_size);
    memory_region_add_subregion_overlap(sysmem, p->cfg, &s->cfg, 1);
    {
        MemoryRegion *link = g_new0(MemoryRegion, 1);

        memory_region_init_io(link, OBJECT(host), &fx2_pcie_phy_link_ops, s, phy, 4);
        memory_region_add_subregion_overlap(sysmem, p->phy_link, link, 1);
    }
    if (p->msi) {
        g_autofree char *trap = g_strdup_printf("%s-msi-trap", p->name);

        /* above RAM; endpoint DMA goes to system memory (no IOMMU, no inbound iATU) */
        memory_region_init_io(&s->msi_trap, OBJECT(host), &fx2_pcie_msi_trap_ops, s, trap, 4);
        memory_region_set_enabled(&s->msi_trap, false);
        memory_region_add_subregion_overlap(sysmem, 0, &s->msi_trap, 10);
        /* the RC now really delivers MSI (GICv2 without v2m left this false) */
        msi_nonbroken = true;
    }
    memory_region_init(&s->io, OBJECT(host), io, 0x10000);
    /* BARs land in system memory at their bus address (outbound iATU is identity) */
    bus = pci_root_bus_new(host, p->bus, sysmem, &s->io, 0, TYPE_PCI_BUS);
    s->parent_obj.bus = bus;
    pci_bus_irqs(bus, fx2_pcie_set_irq, s, 4);
    pci_bus_map_irqs(bus, fx2_pcie_map_irq);
    /*
     * Realize after the bus exists, so the bus is realized with the host: an unrealized bus
     * never registers pcibus_machine_done, the endpoint's bus-master address space stays
     * empty and every endpoint DMA fails (measured: nvme "pci_nvme_err_addr_read" on the
     * admin queue with BME set).
     */
    sysbus_realize_and_unref(SYS_BUS_DEVICE(host), &error_fatal);
}


/*
 * Opt-in SD slots (`-machine sony-fx2,sd-slot=on`): mmc channel 0 with card
 * `-drive if=sd,index=1`, channel 1 with card `-drive if=sd,index=2`.
 * Which channel is the camera's "slot 1" (2026-12-01, static + measured): mcmn's physical
 * slot 0x102 = {MMC0 (target 0x20)}, slot 0x103 = {MMC1 (0x21) + CFexpress (0xb0)}, and the
 * mount that fails with MCMN_E_NOMEDIA when only channel 0 has a card is "/nondev/rm3" =
 * slot 0x103, raised as MOUNT_ERR_EXTMEDIA_SLOT1: the camera's slot 1 is channel 1 (the
 * CFexpress/SD combo slot) [the rm3 = UI slot 1 link is inferred from that caution].
 *  - Host: the kernel's static UDIF table lists three "mmc" channels: 0xf10d2000/0x2000 ->
 *    INTID 0xd4, 0xf10d4000 -> 0xd6, 0xf10d8000 -> 0xd2 (artifacts/analysis/
 *    fx2-qemu-driver-regmaps.md). mmc_drv's host layer reads standard SDHCI registers
 *    (mmc_hw_read_present_dat_state: Present State at 0x24). Modelled: QEMU's SDHCI (spec v3,
 *    64-bit DMA like the eMMC host) on channels 0 and 1; channel 2 stays a stub.
 *  - Card detect: mcmn_drv's mcmnd_insmedia_arch_getinsll (0x110fc0) reads target 0x20
 *    (slot 1) as SCU register 0xf1388f44 bit 24, target 0x21 (slot 2) as bit 26, not inverted
 *    (FUN_00110e08 case 1 returns the bit as read). The line is active low: FUN_00111310 maps
 *    a set bit to 0 (the "no media" code) and a clear bit to 3, the code
 *    mcmnd_mediapwr_prepoweroncheck powers a slot for. Slot 1 = target 0x20 because Backup id
 *    0xD9013E (media type of rmcfg record 1, target 0x20) is 2 and id 0xD9013F (target 0x21) is
 *    3 (read with `bk.elf r`); the static record table is mcmn_drv .rodata 0x116400. With
 *    sd-slot=on the SCU model returns bits 24 and 26 set (both slots empty) and clears bit 24
 *    when a card is attached. (Until 2026-12-01 the model set bit 24 for a card, i.e. it
 *    reported slot 1 empty.)
 */
static const hwaddr fx2_sd_base[2] = { 0xF10D2000ULL, 0xF10D4000ULL };
static const int fx2_sd_spi[2] = { 0xd4 - 32, 0xd6 - 32 };

static void fx2_create_sd_slot(DeviceState *gic, int ch)
{
    DeviceState *sdhci = qdev_new(TYPE_SYSBUS_SDHCI);
    DriveInfo *di = drive_get(IF_SD, 0, 1 + ch);

    qdev_prop_set_uint8(sdhci, "sd-spec-version", 3);
    qdev_prop_set_uint64(sdhci, "capareg", 0x057834b4ULL | (1ULL << 28));
    /* mmc_drv's 64-bit ADMA2 descriptors: assumed on the eMMC host's 16-byte stride (same SoC) */
    qdev_prop_set_bit(sdhci, "adma2-desc-128bit", true);
    /* UHS-I host: HOSTCTL2 1.8 V enable, UHS mode select and tuning become writable
     * (mmc_drv reads the 1.8 V bit back, mmc_hw_chk_18v_signaling_enable 0x129bd8) */
    qdev_prop_set_uint8(sdhci, "uhs", UHS_I);
    /*
     * DMA view: system memory plus the 32-bit DRAM alias of fx2_dma32_view below 0xf0000000.
     * mmc_drv's descriptor table is fetched at a 64-bit address, but the first data buffer
     * (ACMD51, 8 bytes) is the 32-bit 0x0cc5b4a0; on plain system memory that write failed
     * ("Set ADMA error flag"). Nothing else is mapped below 0xf0000000.
     */
    {
        MemoryRegion *view = g_new(MemoryRegion, 1);
        MemoryRegion *sys = g_new(MemoryRegion, 1);
        MemoryRegion *low = g_new(MemoryRegion, 1);

        memory_region_init(view, NULL, "fx2.sd0-dma", UINT64_MAX);
        memory_region_init_alias(sys, NULL, "fx2.sd0-dma-sys", get_system_memory(), 0,
                                 UINT64_MAX);
        memory_region_init_alias(low, NULL, "fx2.sd0-dma-low", fx2_dma32_view(), 0,
                                 0xf0000000ULL);
        memory_region_add_subregion(view, 0, sys);
        memory_region_add_subregion_overlap(view, 0, low, 1);
        object_property_set_link(OBJECT(sdhci), "dma", OBJECT(view), &error_fatal);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sdhci), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(sdhci), 0, fx2_sd_base[ch], 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(sdhci), 0, qdev_get_gpio_in(gic, fx2_sd_spi[ch]));
    if (di) {
        DeviceState *card = qdev_new(TYPE_SD_CARD);

        qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di), &error_fatal);
        /*
         * Emulated card spec (patch qemu-v11.1.3-sd-ssr-speed.patch): report a Class 10 / U3 /
         * V30 card in the SD Status register, which mmc_drv reads (mmc_mmcp_get_ssr, ACMD13).
         * QEMU's default all-zero SSR (class 0) made REC raise
         * XAVC_TRANSFER_RATE_DISABLE_UNDER_100MBPS_MEDIA_SLOT1_MSG. Which of the three fields the
         * camera tests is not traced; all three describe one common real card.
         */
        qdev_prop_set_uint8(card, "ssr-speed-class", 4);   /* 4 = Class 10 */
        qdev_prop_set_uint8(card, "ssr-uhs-grade", 3);     /* U3 */
        qdev_prop_set_uint8(card, "ssr-video-class", 30);  /* V30 */
        /*
         * UHS-I card (patch qemu-v11.1.3-sd-uhs-i.patch): S18A, CMD11, SDR50/SDR104 in CMD6,
         * CMD23 in SCR. mcmn only rates an SD card above 80 Mbps (U3 -> 240) when mmc_drv
         * reports a UHS-I bus (card+0x38 = 2, set when the 1.8 V switch completes in
         * mmc_mmcp_detect_uhs 0x124e38); libmpr's type-2 rate check for the current movie
         * format needs > 120 (STATUS.md Milestone 12, "Clock fixed ..."). Needs a card image
         * > 2 GiB (SDHC/SDXC).
         */
        qdev_prop_set_bit(card, "uhs-i", true);
        qdev_realize_and_unref(card, qdev_get_child_bus(sdhci, "sd-bus"), &error_fatal);
        fx2_sd_inserted[ch] = true;
    }
}

static void fx2_reset_secondary(ARMCPU *cpu, const struct arm_boot_info *info)
{
    cpu_set_pc(CPU(cpu), info->smp_loader_start);
}

static void fx2_init(MachineState *machine)
{
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *ram = g_new(MemoryRegion, 1);
    ARMCPU *cpu[FX2_MAX_CPUS];
    DeviceState *gic;
    int n;

    if (machine->smp.cpus > FX2_MAX_CPUS) {
        error_report("sony-fx2: at most %d CPUs", FX2_MAX_CPUS);
        exit(1);
    }

    for (n = 0; n < machine->smp.cpus; n++) {
        Object *cpuobj = object_new(machine->cpu_type);
        /* Boot at EL2 (EL3 not modelled): the stock kernel is launched by
         * Sony firmware below the Linux entry EL. */
        if (object_property_find(cpuobj, "has_el3")) {
            object_property_set_bool(cpuobj, "has_el3", false, NULL);
        }
        /*
         * Enter the kernel at EL1. Started at EL2, Linux selects the GIC's split
         * EOI/deactivate mode ("GIC: Using split EOI/Deactivate mode"), but the vendor
         * LIRO interrupt path (INTID 54 "liro-54", the GPE) ends its handler with a plain
         * EOIR write and never writes DIR: the interrupt stayed active and the next GPE
         * completion (SP-sync) was never delivered. Traced with gic_cpu_write: EOIR 0x36
         * twice, no write at 0x1000.
         */
        if (object_property_find(cpuobj, "has_el2")) {
            object_property_set_bool(cpuobj, "has_el2", false, NULL);
        }
        object_property_set_uint(cpuobj, "cntfrq", FX2_CNTFRQ_HZ, &error_fatal);
        qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);
        cpu[n] = ARM_CPU(cpuobj);
    }

    /* Guest RAM at the real physical base (-m sets the size). */
    memory_region_init_ram(ram, NULL, "fx2.ram", machine->ram_size, &error_fatal);
    memory_region_add_subregion(sysmem, FX2_RAM_BASE, ram);

    gic = fx2_create_gic(machine, cpu);
    fx2_gic = gic;
    /* post-reset firmware handover: GIC SPI targets, then eMMC identification */
    fx2m.handover = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                           fx2_emmc_handover, NULL);
    qemu_register_reset(fx2_emmc_handover_arm, NULL);
    vmstate_register(NULL, 0, &vmstate_fx2_machine, &fx2m);

    /* PL011 console (serial0 / ttyAMA0) at the dtb address, SPI 218. */
    pl011_create(FX2_UART0_BASE,
                 qdev_get_gpio_in(gic, FX2_UART0_SPI), serial_hd(0));

    /*
     * Stub the SoC MMIO apertures named in the dtb so early driver pokes
     * read back 0 rather than aborting before the console is up.
     */
    create_unimplemented_device("fx2.iomem",  0xf0000000ULL, 0x10000000ULL);
    fx2_create_timer(gic, fx2_hwtimer_irq);
    if (fx2_adc_model) {
        fx2_create_adc(machine, sysmem, gic);
    }
    if (fx2_gpio17_model) {
        fx2_create_gpio17(machine, sysmem);
    }
    {
        MemoryRegion *scu = g_new(MemoryRegion, 1);
        memory_region_init_io(scu, NULL, &fx2_scu_ops, NULL, "fx2.scu", 0x1000);
        memory_region_add_subregion_overlap(sysmem, FX2_SCU_BASE, scu, 1);
    }
    fx2_create_gpe(sysmem, gic, 0, 0xF3090000, fx2_gpe_execute, fx2_sfifo_complete,
                   fx2_gpe_draw, machine->ram_size);
    fx2_create_gpe(sysmem, gic, 1, 0xF3190000, fx2_gpe_execute, fx2_sfifo_complete,
                   fx2_gpe_draw, machine->ram_size);

    {
        DeviceState *sdhci = qdev_new(TYPE_SYSBUS_SDHCI);
        DriveInfo *di = drive_get(IF_SD, 0, 0);

        qdev_prop_set_uint8(sdhci, "sd-spec-version", 3);
        /*
         * QEMU's default capabilities plus 64-bit system bus (bit 28) and
         * embedded 8-bit bus (bit 18). All FX2 DRAM is above 4 GiB
         * (0x4_0000_0000), so emmc.ko's ADMA2 descriptors live there; with
         * 32-bit DMA only, the first EXT_CSD read failed with an ADMA error
         * (descriptor address 0x4_1db20800 truncated). eMMC is 8-bit.
         */
        qdev_prop_set_uint64(sdhci, "capareg",
                             0x057834b4ULL | (1ULL << 28) | (1ULL << 18));
        /*
         * emmc.ko lays 64-bit ADMA2 descriptors out on a 16-byte stride
         * (attr/len, addr_lo, addr_hi, reserved): with QEMU's 12-byte stride
         * the first multi-descriptor read (CMD18 0xdfe5c, 26 sectors) decoded
         * descriptor 1 as addr=0xf800100010000021 len=0 (sdhci_adma trace).
         * Needs patches/qemu-v11.1.3-sdhci-adma2-desc128.patch.
         */
        qdev_prop_set_bit(sdhci, "adma2-desc-128bit", true);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sdhci), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(sdhci), 0, FX2_EMMC_BASE);
        if (FX2_EMMC_SPI >= 0) {
            sysbus_connect_irq(SYS_BUS_DEVICE(sdhci), 0,
                               qdev_get_gpio_in(gic, FX2_EMMC_SPI));
        }
        if (di) {
            DeviceState *card = qdev_new(TYPE_EMMC);
            /*
             * Factory eMMC configuration: emmc.ko's fixup_part_conf() rejects
             * PARTITION_CONFIG (EXT_CSD[179]) = 0 and issues CMD6 SWITCH
             * 0x03b30800, i.e. it expects 0x08 (boot from boot partition 1).
             * Boot partitions are given 4 MiB each [assumption: size not yet
             * verified against the camera's EXT_CSD BOOT_SIZE_MULT].
             */
            qdev_prop_set_uint8(card, "boot-config", 0x08);
            qdev_prop_set_uint64(card, "boot-partition-size", FX2_EMMC_BOOT_PART);
            fx2_emmc_blk = blk_by_legacy_dinfo(di);
            qdev_prop_set_drive_err(card, "drive", fx2_emmc_blk, &error_fatal);
            qdev_realize_and_unref(card,
                                   qdev_get_child_bus(sdhci, "sd-bus"),
                                   &error_fatal);
            fx2_emmc_bus = SD_BUS(qdev_get_child_bus(sdhci, "sd-bus"));
        }
    }

    if (fx2_pcie_n) {
        fx2_create_pcie(sysmem, gic, &fx2_pcie_n_params);
    }
    if (fx2_pcie_m0) {
        fx2_create_pcie(sysmem, gic, &fx2_pcie_m0_params);
    }
    if (fx2_sd_slot) {
        /* after the eMMC SDHCI, which has no device path and must take vmstate id "sdhci" first */
        fx2_create_sd_slot(gic, 0);
        fx2_create_sd_slot(gic, 1);
    }
    fx2_create_pl330(0xf1056000ULL, 144 - 32, 0x50, gic);
    fx2_create_pl330(0xf1057000ULL, 177 - 32, 0x71, gic);

    /*
     * cmmc (crypt-emmc) buffer window, PA 0xf8000000, 64 MiB: the size comes
     * from the kernel's static UDIF device table (entry "cmmc": reg
     * 0xf10e0000/0x1000, buf 0xf8000000/0x4000000; decoded in
     * artifacts/analysis/fx2-qemu-driver-regmaps.md). emmc.ko points ADMA
     * transfers and descriptor data at it, so writes must stick: with the
     * unimplemented stub here the next descriptor fetch read zeros and the
     * read failed with an ADMA error. Backing store with the deferred
     * encrypted-write path of fx2_cmmc_write (no crypto here).
     */
    {
        MemoryRegion *cmmc = g_new(MemoryRegion, 1);
        memory_region_init_ram(cmmc, NULL, "fx2.cmmc-buf", 64 * MiB, &error_fatal);
        fx2_cmmc_buf = memory_region_get_ram_ptr(cmmc);
        memory_region_add_subregion(sysmem, 0xf8000000ULL, cmmc);
    }

    {
        MemoryRegion *crypt = g_new(MemoryRegion, 1);
        memory_region_init_io(crypt, NULL, &fx2_crypt_ops, NULL,
                              "fx2.crypt-emmc", 0x1000);
        memory_region_add_subregion(sysmem, FX2_CRYPT_EMMC_BASE, crypt);
    }
    /*
     * eSRAM window 0xfe000000 (16 MiB; arch_phys_to_noncache maps [0xFE000000, 0xFF000000)):
     * plain RAM since 2026-12-01 (was an unimplemented stub, so writes were lost). libmpr's
     * capidtbl writes and reads back a ~0x4014-byte table at the address in its 0x9004015e
     * reply, which the plugin sets to 0xfe600000. That the region is RAM on the SoC is taken
     * from its name and the kernel's uncached mapping of it [inference].
     */
    {
        MemoryRegion *esram = g_new(MemoryRegion, 1);
        memory_region_init_ram(esram, NULL, "fx2.esram", 16 * MiB, &error_fatal);
        memory_region_add_subregion_overlap(sysmem, 0xfe000000ULL, esram, 1);
    }
    fx2_create_ldec(sysmem, gic, machine->ram_size);

    fx2_bootinfo.ram_size = machine->ram_size;
    fx2_bootinfo.loader_start = FX2_RAM_BASE;
    fx2_bootinfo.board_id = -1;      /* DT boot */
    /*
     * The Sony boot contract: this kernel ignores the x0 DTB pointer the
     * bootloader passes and reads the DTB from a FIXED physical address,
     * RAM base + 0x2000 (verified: setup_machine_fdt() -> fixmap_remap_fdt()
     * reads dt_phys = loader_start | 0x2000). QEMU's own loader places the DTB
     * high in RAM, which the kernel never looks at, so it hung. We therefore
     * suppress QEMU's DTB autoload and write the (fixed-up) DTB ourselves at
     * exactly RAM base + 0x2000, in the reserved gap below the kernel image.
     * (Full evidence in STATUS.md.)
     */
    fx2_bootinfo.skip_dtb_autoload = true;
    fx2_bootinfo.smp_loader_start = FX2_SMPBOOT_ADDR;
    fx2_bootinfo.write_secondary_boot = fx2_write_smpboot;
    fx2_bootinfo.secondary_cpu_reset_hook = fx2_reset_secondary;

    /*
     * Sony boot contract, cmdline half: the bootloader copies
     * /setting/kemco.txt to RAM base + 0x1000 as a "kemco ..." parameter
     * block, and setup_arch() uses it instead of the DTB bootargs ("invalid
     * cmdline override @ 0x400001000" when absent). Its memrsv=...:uc entries
     * register the uncached DRAM carve-outs that drivers such as dma330 need
     * (arch_phys_to_noncache). The block content is -append (run.sh builds it
     * from the real kemco.txt); it must end before the DTB at +0x2000.
     */
    {
        const char *append = machine->kernel_cmdline ? machine->kernel_cmdline : "";
        char *params = g_str_has_prefix(append, "kemco") ? g_strdup(append)
                                                        : g_strdup_printf("kemco %s", append);
        if (strlen(params) + 1 > FX2_DTB_OFFSET - FX2_KEMCO_OFFSET) {
            error_report("sony-fx2: kemco block too long (%zu bytes)", strlen(params));
            exit(1);
        }
        rom_add_blob_fixed("sony_fx2.kemco", params, strlen(params) + 1,
                           FX2_RAM_BASE + FX2_KEMCO_OFFSET);
        g_free(params);
    }
    arm_load_kernel(cpu[0], machine, &fx2_bootinfo);
    if (arm_load_dtb(FX2_RAM_BASE + FX2_DTB_OFFSET, &fx2_bootinfo,
                     FX2_RAM_BASE + 0x80000, &address_space_memory,
                     machine, cpu[0]) < 0) {
        error_report("sony-fx2: failed to load DTB at the fixed Sony address");
        exit(1);
    }
}

static void fx2_machine_init(MachineClass *mc)
{
    ObjectClass *oc = OBJECT_CLASS(mc);

    object_class_property_add_bool(oc, "gpe-execute", fx2_get_fx2_gpe_execute,
                                   fx2_set_fx2_gpe_execute);
    object_class_property_set_description(oc, "gpe-execute",
        "Parse GPE C-FIFO packets and complete the PE-unit sync (opt-in)");
    object_class_property_add_bool(oc, "sfifo-complete", fx2_get_fx2_sfifo_complete,
                                   fx2_set_fx2_sfifo_complete);
    object_class_property_set_description(oc, "sfifo-complete",
        "Acknowledge the GPE S-FIFO SP sync (opt-in)");
    object_class_property_add_bool(oc, "gpe-draw", fx2_get_fx2_gpe_draw, fx2_set_fx2_gpe_draw);
    object_class_property_add_bool(oc, "gpe-sprite", fx2_get_fx2_gpe_sprite,
                                   fx2_set_fx2_gpe_sprite);
    object_class_property_set_description(oc, "gpe-sprite",
        "Draw GPE textured-rectangle sprites as a 1:1 ARGB4444 source-over copy (opt-in, assumption)");
    object_class_property_add_bool(oc, "gpio17-model", fx2_get_fx2_gpio17_model,
                                   fx2_set_fx2_gpio17_model);
    object_class_property_set_description(oc, "gpio17-model",
        "GPIO port 0x11 input register 0xF102E010 reads the gpio17-in property (GPIO keys)");
    object_class_property_add_bool(oc, "pcie-n", fx2_get_fx2_pcie_n, fx2_set_fx2_pcie_n);
    object_class_property_set_description(oc, "pcie-n",
        "PCIe controller pcie_n root complex, bus 'pcie-n' with no endpoint (opt-in)");
    object_class_property_add_bool(oc, "pcie-m0", fx2_get_fx2_pcie_m0, fx2_set_fx2_pcie_m0);
    object_class_property_set_description(oc, "pcie-m0",
        "PCIe controller pcie_m0 (CFexpress Type A slot) root complex with MSI, bus 'pcie-m0'"
        " (endpoint: -device nvme,bus=pcie-m0,addr=0,x-msi-only=on,...; opt-in)");
    object_class_property_add_bool(oc, "sd-slot", fx2_get_fx2_sd_slot, fx2_set_fx2_sd_slot);
    object_class_property_set_description(oc, "sd-slot",
        "SD slot 1: SDHCI at 0xf10d2000 + card detect (card = -drive if=sd,index=1; opt-in)");
    object_class_property_add_bool(oc, "adc-model", fx2_get_fx2_adc_model,
                                   fx2_set_fx2_adc_model);
    object_class_property_set_description(oc, "adc-model",
        "Model the key-ladder ADC at 0xF1040000 (ports are the adcU-portP properties)");
    object_class_property_add_bool(oc, "hwtimer-irq", fx2_get_fx2_hwtimer_irq,
                                   fx2_set_fx2_hwtimer_irq);
    object_class_property_set_description(oc, "hwtimer-irq",
        "Model the PBL timer compare match and hwtimer0..3 IRQs 232..235 (opt-in)");
    object_class_property_set_description(oc, "gpe-draw",
        "Execute GPE CMF FillRect/BitBlit commands (opt-in)");
    mc->desc = "Sony FX2 (CXD90057 / BIONZ XR, 4x Cortex-A35)";
    mc->init = fx2_init;
    mc->max_cpus = FX2_MAX_CPUS;
    mc->default_cpus = FX2_MAX_CPUS; /* 4 x Cortex-A35, Sony spin-table */
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a35");
    mc->default_ram_size = 4 * GiB;   /* kemco.txt: mem=4G */
    mc->ignore_memory_transaction_failures = false;
}

/*
 * This QEMU filters the arm/aarch64 machine list by interface; a plain
 * DEFINE_MACHINE() registers the type but hides it from -M help. The FX2
 * SoC is AArch64-only, so use the aarch64 variant.
 */
DEFINE_MACHINE_AARCH64("sony-fx2", fx2_machine_init)
