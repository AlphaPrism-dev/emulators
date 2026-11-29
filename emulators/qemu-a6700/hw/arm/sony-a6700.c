/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Sony ILCE-6700 (BIONZ XR, CXD90057) first-boot machine - research scaffold.
 *
 * Every address below comes from the camera's own device tree (cxd90057.dtb read from
 * /setting, evidence E9201): DRAM at 0x4_0000_0000, GIC-400 (GICv2) at 0xF13A1000,
 * five PL011 UARTs from 0xF1000000, generic timer at 2 MHz. The SoC register blocks
 * (SCU, clocks, resets, DMA, USB, PCIe, ...) are NOT modelled: the whole 0xF0000000 and
 * 0xFE000000 windows are unimplemented devices that read as zero and log each access
 * (-d unimp), so the first register contract the kernel needs can be discovered.
 * The kernel image starts at EL3 (it programs VBAR_EL3/SCR_EL3 itself), hence
 * secure_boot. This file is not a verified model of the SoC.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/units.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "hw/boards.h"
#include "hw/irq.h"
#include "hw/loader.h"
#include "system/device_tree.h"
#include <libfdt.h>
#include "hw/char/pl011.h"
#include "hw/intc/arm_gic.h"
#include "hw/intc/arm_gic_common.h"
#include "hw/misc/unimp.h"
#include "hw/qdev-properties.h"
#include "hw/sysbus.h"
#include "migration/vmstate.h"
#include "hw/sd/sd.h"
#include "hw/sd/sdhci.h"
#include "system/runstate.h"
#include "exec/address-spaces.h"
#include "system/system.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "target/arm/cpu.h"
#include "target/arm/gtimer.h"

#define A6700_RAM_BASE      0x400000000ULL
#define A6700_GIC_DIST      0xF13A1000ULL
#define A6700_GIC_CPU       0xF13A2000ULL
#define A6700_UART0         0xF1000000ULL
#define A6700_UART_STRIDE   0x1000ULL
#define A6700_NUM_UARTS     5
#define A6700_NUM_SPI       448
#define A6700_NUM_IRQS      (A6700_NUM_SPI + 32)   /* GIC num-irq: SPIs + 32 internal */
#define A6700_UART_SPI0     0xDA         /* DT: <0 0xda 4> for serial@f1000000 */

/* DT timer interrupts: <1 13>, <1 14>, <1 11>, <1 10> -> PPI numbers. */
#define PPI_TIMER_S_EL1     13
#define PPI_TIMER_NS_EL1    14
#define PPI_TIMER_VIRT      11
#define PPI_TIMER_NS_EL2    10

#define A6700_KERNEL_OFFSET 0x80000ULL      /* text_offset of the arm64 Image header */
#define A6700_INITRD_OFFSET 0x10000000ULL
#define A6700_DTB_OFFSET    0x2000ULL           /* the image's own EL3 stub hands the kernel RAM_BASE+0x2000 */
/*
 * The DT has cpu-release-addr = 0 (the camera's boot loader patches it). The Image's own EL3
 * stub parks every CPU with MPIDR.Aff0 != 0 in a wfe loop polling the zero-initialised word at
 * image offset 0x60ee50 (found by disassembly) and then enters secondary_holding_pen, so that
 * word is the release address.
 */
#define A6700_CPU_RELEASE_ADDR (A6700_RAM_BASE + A6700_KERNEL_OFFSET + 0x60ee50ULL)

/*
 * The image enters at EL3, which arm_load_kernel() refuses for AArch64. A tiny reset
 * trampoline at address 0 (the CPU reset vector, RVBAR = 0) therefore sets x0 = DTB and
 * jumps to the Image, with the CPU left in its reset exception level (EL3).
 */
static void a6700_load_boot(MachineState *machine)
{
    hwaddr kernel = A6700_RAM_BASE + A6700_KERNEL_OFFSET;
    hwaddr initrd = A6700_RAM_BASE + A6700_INITRD_OFFSET;
    hwaddr dtb = A6700_RAM_BASE + A6700_DTB_OFFSET;
    int64_t size;
    uint32_t code[16] = { 0 };
    uint64_t *literals = (uint64_t *)&code[8];

    if (!machine->kernel_filename) {
        error_report("sony-a6700: -kernel is required");
        exit(1);
    }
    size = load_image_targphys(machine->kernel_filename, kernel,
                               machine->ram_size - A6700_KERNEL_OFFSET);
    if (size < 0) {
        error_report("sony-a6700: cannot load kernel %s", machine->kernel_filename);
        exit(1);
    }
    if (machine->dtb) {
        int fdt_size;
        void *fdt = load_device_tree(machine->dtb, &fdt_size);

        if (!fdt) {
            error_report("sony-a6700: cannot load device tree %s", machine->dtb);
            exit(1);
        }
        qemu_fdt_setprop_sized_cells(fdt, "/memory@400000000", "reg", 2,
                                     A6700_RAM_BASE, 2, machine->ram_size);
        for (unsigned n = 1; n < 4; n++) {
            char *cpu = g_strdup_printf("/cpus/cpu@%u", n);

            qemu_fdt_setprop_u64(fdt, cpu, "cpu-release-addr", A6700_CPU_RELEASE_ADDR);
            g_free(cpu);
        }
        if (machine->kernel_cmdline) {
            qemu_fdt_setprop_string(fdt, "/chosen", "bootargs", machine->kernel_cmdline);
        }
        if (machine->initrd_filename) {
            int64_t isize = load_image_targphys(machine->initrd_filename, initrd,
                                                machine->ram_size - A6700_INITRD_OFFSET);

            if (isize < 0) {
                error_report("sony-a6700: cannot load initrd");
                exit(1);
            }
            qemu_fdt_setprop_u64(fdt, "/chosen", "linux,initrd-start", initrd);
            qemu_fdt_setprop_u64(fdt, "/chosen", "linux,initrd-end", initrd + isize);
        }
        fdt_size = fdt_totalsize(fdt);   /* the property edits above may have grown it */
        rom_add_blob_fixed_as("a6700.dtb", fdt, fdt_size, dtb, &address_space_memory);
    }
    {
        MemoryRegion *bootrom = g_new(MemoryRegion, 1);

        memory_region_init_rom(bootrom, NULL, "a6700.bootrom", 0x1000, &error_fatal);
        memory_region_add_subregion(get_system_memory(), 0, bootrom);
    }
    code[0] = 0x58000100;   /* ldr x0, [pc, #0x20]  -> DTB address   */
    code[1] = 0x58000121;   /* ldr x1, [pc, #0x24]  -> kernel entry  */
    code[2] = 0xaa1f03e2;   /* mov x2, xzr                           */
    code[3] = 0xaa1f03e3;   /* mov x3, xzr                           */
    code[4] = 0xd61f0020;   /* br  x1                                */
    literals[0] = dtb;
    literals[1] = kernel;
    rom_add_blob_fixed_as("a6700.reset", code, sizeof(code), 0, &address_space_memory);
}


/* arm,pl330 DMA controllers from the device tree: mdma@F1056000 (disabled in the DT, SPI 0x50..)
 * and mdma@F1057000 (enabled, SPI 0x71..0x78). The first interrupt is wired to the abort line and
 * every event line; the real event-to-SPI split of the SoC is not known yet. */
static void a6700_create_pl330(MemoryRegion *dma, DeviceState *gic, hwaddr base, unsigned spi0)
{
    DeviceState *dev = qdev_new("pl330");
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    unsigned i;

    qdev_prop_set_uint32(dev, "num_chnls", 8);
    qdev_prop_set_uint8(dev, "num_periph_req", 32);
    qdev_prop_set_uint8(dev, "num_events", 8);
    qdev_prop_set_uint8(dev, "data_width", 64);
    /*
     * The Linux driver starts channels non-secure (DMAGO ns bit) and its microcode waits for
     * peripheral 0 (DMAWFP) and signals event 7 (DMASEV); QEMU faults both unless the
     * controller's non-secure peripheral/interrupt masks allow them (E9202 4d). Assumption:
     * the camera's boot code leaves every peripheral and event non-secure.
     */
    qdev_prop_set_uint32(dev, "PNS", 0xFFFFFFFF);
    qdev_prop_set_uint32(dev, "INS", 0xFFFFFFFF);
    qdev_prop_set_uint8(dev, "mgr_ns_at_rst", 1);
    object_property_set_link(OBJECT(dev), "memory", OBJECT(dma), &error_abort);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, base);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, spi0));
    for (i = 0; i < 8; i++) {
        sysbus_connect_irq(sbd, i + 1, qdev_get_gpio_in(gic, spi0 + i));
    }
}


/*
 * Small stateful register blocks, from Sony's GPL kernel source for this body
 * (drivers/udif/mach-cxd900xx/include/mach/platform.h, regs-scu.h, regs-ddrc.h and the
 * dwc3/pcie PHY drivers):
 *  - SCU at 0xF1388000: 16-byte groups of {DATA +0x0, SET +0x4, CLR +0x8}; CLKEN(ch)=+ch*16,
 *    PLL(ch)=+0x100+ch*4, CLKSEL(ch)=+0x200+ch*16, RESET(ch)=+0x300+ch*16.
 *  - DDRC(0..3) at 0xF105A000 + 0x1000*n: INTSTAT is DDR_CTL(275) = +0x44C; the mode-register
 *    write (bit 26) and low-power-command (bit 5) completions are reported as done.
 *  - USB PHY CFGR0 at 0xF1080020 (assumed base, see dwc3 cxd-phy.c): bit 18 SRAM_INIT_DONE.
 * Everything else in the SoC windows stays an unimplemented device.
 */
#define A6700_CRYPT_EMMC_BASE 0xF10E0000 /* observed: crypt-emmc.ko register accesses */
#define A6700_CRYPT_WINDOW_BASE 0xF8000000ULL
#define A6700_CRYPT_WINDOW_SIZE (64 * MiB)

typedef struct A6700CryptWindow {
    MemoryRegion mr;
    uint8_t *buf;
    uint32_t size;
    bool armed_write;         /* CTRL +0x0 bit 0 set and bit 5 (write direction) set */
    uint64_t filled;          /* highest byte end written by any master since arming */
    uint32_t need;            /* LENGTH +0x24 of the current operation (diagnostic) */
} A6700CryptWindow;

typedef struct A6700Regs {
    MemoryRegion mr;
    hwaddr base;
    bool setclr;
    uint32_t *r;
    A6700CryptWindow *crypt_window; /* non-NULL only for A6700_CRYPT_EMMC_BASE */
} A6700Regs;

/*
 * Opt-in model of the crypt-eMMC staging window (`crypt-window-wait`).
 *
 * On the camera the window at 0xF8000000 is a flow-controlled FIFO: emmc.ko
 * writes the SDHCI command register before it starts the DMA330 move that fills
 * the window, and the card-bound ADMA read stalls until the data arrives. Here
 * the same bytes are stored in a plain buffer, but writes are counted so the
 * SDHCI can defer a card-bound descriptor until the producer has filled the
 * requested range. The default machine keeps the previous RAM-backed window and
 * does not wire the callback, so its behaviour is unchanged.
 */
static void a6700_crypt_window_arm(A6700CryptWindow *s, uint32_t ctrl)
{
    s->armed_write = (ctrl & BIT(0)) && (ctrl & BIT(5));
    s->filled = 0;
}

static bool a6700_crypt_window_contains(void *opaque, uint64_t addr,
                                        uint32_t len)
{
    A6700CryptWindow *s = opaque;
    uint64_t off;

    if (addr < A6700_CRYPT_WINDOW_BASE) {
        return false;
    }
    off = addr - A6700_CRYPT_WINDOW_BASE;
    return off < s->size && len <= s->size - off;
}

static bool a6700_crypt_window_ready(void *opaque, uint64_t addr, uint32_t len)
{
    A6700CryptWindow *s = opaque;
    uint64_t off;

    if (!s->armed_write) {
        return true;
    }
    if (addr < A6700_CRYPT_WINDOW_BASE ||
        addr - A6700_CRYPT_WINDOW_BASE >= s->size) {
        return true;
    }
    off = addr - A6700_CRYPT_WINDOW_BASE;
    if (len > s->size - off) {
        return false;
    }
    return s->filled >= off + len;
}

static uint64_t a6700_crypt_window_read(void *opaque, hwaddr off, unsigned size)
{
    A6700CryptWindow *s = opaque;
    uint64_t v = 0;

    if (off + size > s->size) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-crypt-window: read beyond window +0x%" HWADDR_PRIx
                      " size %u\n", off, size);
        return 0;
    }
    switch (size) {
    case 1:
        v = ldub_p(s->buf + off);
        break;
    case 2:
        v = lduw_le_p(s->buf + off);
        break;
    case 4:
        v = ldl_le_p(s->buf + off);
        break;
    case 8:
        v = ldq_le_p(s->buf + off);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-crypt-window: unsupported read size %u\n", size);
        break;
    }
    return v;
}

static void a6700_crypt_window_write(void *opaque, hwaddr off, uint64_t val,
                                     unsigned size)
{
    A6700CryptWindow *s = opaque;

    if (off + size > s->size) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-crypt-window: write beyond window +0x%" HWADDR_PRIx
                      " size %u\n", off, size);
        return;
    }
    switch (size) {
    case 1:
        stb_p(s->buf + off, val);
        break;
    case 2:
        stw_le_p(s->buf + off, val);
        break;
    case 4:
        stl_le_p(s->buf + off, val);
        break;
    case 8:
        stq_le_p(s->buf + off, val);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-crypt-window: unsupported write size %u\n", size);
        return;
    }
    if (s->armed_write && off + size > s->filled) {
        s->filled = off + size;
    }
}

static const MemoryRegionOps a6700_crypt_window_ops = {
    .read = a6700_crypt_window_read,
    .write = a6700_crypt_window_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static int a6700_crypt_window_pre_load(void *opaque)
{
    A6700CryptWindow *s = opaque;

    g_free(s->buf);
    s->buf = NULL;
    return 0;
}

static int a6700_crypt_window_post_load(void *opaque, int version_id)
{
    A6700CryptWindow *s = opaque;

    if (s->size != A6700_CRYPT_WINDOW_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-crypt-window: unexpected migrated size %u\n",
                      s->size);
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_a6700_crypt_window = {
    .name = "a6700-crypt-window",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = a6700_crypt_window_pre_load,
    .post_load = a6700_crypt_window_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(size, A6700CryptWindow),
        VMSTATE_VBUFFER_ALLOC_UINT32(buf, A6700CryptWindow, 0, NULL, size),
        VMSTATE_BOOL(armed_write, A6700CryptWindow),
        VMSTATE_UINT64(filled, A6700CryptWindow),
        VMSTATE_UINT32(need, A6700CryptWindow),
        VMSTATE_END_OF_LIST()
    }
};

static A6700CryptWindow *a6700_create_crypt_window(MemoryRegion *sysmem)
{
    A6700CryptWindow *s = g_new0(A6700CryptWindow, 1);

    s->size = A6700_CRYPT_WINDOW_SIZE;
    s->buf = g_malloc0(s->size);
    memory_region_init_io(&s->mr, NULL, &a6700_crypt_window_ops, s,
                          "a6700.crypt-window", s->size);
    memory_region_add_subregion(sysmem, A6700_CRYPT_WINDOW_BASE, &s->mr);
    vmstate_register(NULL, (int)(A6700_CRYPT_WINDOW_BASE >> 12),
                     &vmstate_a6700_crypt_window, s);
    return s;
}

static uint32_t a6700_regs_word(A6700Regs *s, hwaddr off)
{
    uint32_t v = s->r[off >> 2];
    hwaddr abs = s->base + off;

    if (abs >= 0xF105A000 && abs < 0xF105E000 && (abs & 0xFFF) == 0x44C) {
        v |= BIT(26) | BIT(5);
    }
    if (abs == 0xF1080020) {
        v |= BIT(18);
    }
    if (abs == A6700_CRYPT_EMMC_BASE + 4) {
        /*
         * crypt-emmc.ko status: it requires bits 18 and 20 set after programming the
         * key block and bit 0 (busy) clear. Ready bits only; no AES-XTS is performed.
         */
        v = (v & ~BIT(0)) | BIT(18) | BIT(20);
    }
    if (abs >= 0xF1388100 && abs < 0xF1388120 && (v & BIT(27))) {
        /*
         * SCU PLL0..PLL7: av-cam 0x...12a2330 sets bit 27 of 0xF1388100 and polls bit 24.
         * No PLL/VCO is modelled, so a requested PLL reports lock on the next read. This is
         * a readiness contract only; it says nothing about the produced clock rate.
         */
        qemu_log_mask(LOG_UNIMP, "a6700-scu: PLL +0x%x requested, reporting lock (bit 24)\n",
                      (unsigned)(abs - 0xF1388000));
        v |= BIT(24);
    }
    return v;
}

static uint64_t a6700_regs_read(void *opaque, hwaddr off, unsigned size)
{
    A6700Regs *s = opaque;
    uint32_t v = a6700_regs_word(s, off & ~3ULL);

    if (s->base == A6700_CRYPT_EMMC_BASE) {
        qemu_log_mask(LOG_UNIMP, "a6700-crypt-emmc: read  +0x%x -> 0x%x\n", (unsigned)off, v);
    }

    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a6700_regs_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700Regs *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = (uint32_t)val;

    if (s->base == A6700_CRYPT_EMMC_BASE) {
        qemu_log_mask(LOG_UNIMP, "a6700-crypt-emmc: write +0x%x <- 0x%x\n", (unsigned)off, v);
    }

    /*
     * [O] The pcie_i at the end of the DBI block is a write-1-to-clear error
     * status. dw_plat_pcie_err_clr (vmlinux 0xffffff80082ca6d0) writes
     * 0xFFFFFFFF to 0x104 before every config access below the root bus, and
     * dw_plat_pcie_err_stat (0xffffff80082ca6f8) reads it back, logs and
     * returns -1 while it is non-zero; dw_pcie_rd_conf (0xffffff80082c76a8,
     * 0x7838-0x7850) then reports 0xffffffff for the read. Storing the clear
     * value verbatim would make every bus-1 config read look like a failed
     * transfer. No error source is modelled, so the latch always reads 0.
     */
    if (s->base == 0xF7000000ULL && (off & ~3ULL) == 0x104) {
        unsigned shift = (off & 3) * 8;
        uint32_t bits = (uint32_t)val << shift;

        if (size < 4) {
            bits &= MAKE_64BIT_MASK(0, size * 8) << shift;
        }
        s->r[off >> 2] &= ~bits;
        return;
    }

    if (size != 4) {
        unsigned shift = (off & 3) * 8;
        uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;

        v = (s->r[word >> 2] & ~mask) | (((uint32_t)val << shift) & mask);
    }
    if (s->setclr) {
        switch (word & 0xC) {
        case 0x4:
            s->r[(word & ~0xFULL) >> 2] |= v;
            break;
        case 0x8:
            s->r[(word & ~0xFULL) >> 2] &= ~v;
            break;
        case 0x0:
            s->r[word >> 2] = v;
            break;
        default:
            return;
        }
    } else {
        s->r[word >> 2] = v;
    }
    if (s->crypt_window) {
        if (word == 0x00) {
            a6700_crypt_window_arm(s->crypt_window, s->r[0]);
        } else if (word == 0x24) {
            s->crypt_window->need = s->r[word >> 2];
        }
    }
}

static const MemoryRegionOps a6700_regs_ops = {
    .read = a6700_regs_read,
    .write = a6700_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static A6700Regs *a6700_create_regs(MemoryRegion *sysmem, const char *name,
                                    hwaddr base, hwaddr size, bool setclr)
{
    A6700Regs *s = g_new0(A6700Regs, 1);

    s->base = base;
    s->setclr = setclr;
    s->r = g_new0(uint32_t, size / 4);
    memory_region_init_io(&s->mr, NULL, &a6700_regs_ops, s, name, size);
    memory_region_add_subregion_overlap(sysmem, base, &s->mr, 1);
    return s;
}

/*
 * GPE 2D engine register blocks, from libgpe.so (nflasha15 /lib, sha256 f2d0ab0b...; E9206):
 * pltInitMC (0x13e38/0x13e74) puts GPE0 at 0xF3090000 and GPE1 at 0xF3190000 (im.elf maps
 * 0x20000; that is the guest mapping granularity, not the decode size). The C-FIFO data port
 * is +0x0 (FIFO 0) / +0x120 (FIFO 1) (put function 0x132ac), and cglWaitCFifoAvailableMC
 * (0x13f44) re-reads +0x0 as the free-entry count for both FIFOs. The S-FIFO port and its free
 * count are +0x60 (0x131bc, 0x140cc). Every other register stores and returns what was written.
 *
 * Command execution is opt-in (`-machine sony-a6700,gpe-execute=on`). The default keeps the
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
 * opt-in (`-machine sony-a6700,sfifo-complete=on`): libgpe's cglWriteSPCReg1MC (0xec34),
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
#define A6700_GPE_SIZE       0x1000   /* observed registers end at +0x124, see below */
#define A6700_GPE_DEPTH      64       /* assumption: >= 60, the largest single wait (0x12f44) */
#define A6700_GPE_DRAIN_NS   1000     /* assumption: fixed drain latency, not a timing model */
#define A6700_GPE_PE_REGS    0x1000   /* 12-bit PE register field in the C-FIFO header */
#define A6700_GPE_SYNC_BIT   0x01000000u
#define A6700_GPE_SPC_SYNC_BIT 0x10000000u /* libgpe waits on it after the S-FIFO 0xd000 */
#define A6700_GPE_SFIFO_WRITE  0xB000u     /* SP register write, low nibble count - 1 */
#define A6700_GPE_SFIFO_SYNC   0xD000u     /* SP sync, completed with SPC_SYNC_BIT */
#define A6700_GPE_SFIFO_TERM   0xdecafaceu

typedef struct A6700GpeFifo {
    uint32_t word[A6700_GPE_DEPTH];
    uint32_t head, tail, count;
    bool in_packet;
    uint32_t header;
    uint32_t reg;
    uint32_t remaining;
    bool pending_sync;
} A6700GpeFifo;

typedef struct A6700Gpe {
    MemoryRegion mr;
    QEMUTimer *drain;
    unsigned id;
    bool execute;
    bool sfifo_complete;             /* opt-in: acknowledge the S-FIFO SP sync */
    uint32_t sfifo_remaining;        /* SP data words left in the current 0xb command */
    uint32_t cfill, sfill;           /* words accepted and not yet drained */
    uint32_t status[2];              /* per core; PE sync or (opt-in) S-FIFO SP sync sets a bit */
    qemu_irq irq[2];
    uint32_t r[A6700_GPE_SIZE / 4];
    uint32_t pe[A6700_GPE_PE_REGS];
    A6700GpeFifo cfifo[2];
    A6700GpeFifo sfifo;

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
} A6700Gpe;

/*
 * Interrupt contract from the LIRO image av-cam.bin (nflasha3, sha256 d31bdf03...; E9207): the
 * handlers at 0xffffffc0012eb988 (core 0) / 0x...ebac8 (core 1) read enable +0x0C / +0x100 and
 * status +0x14 / +0x108, post (enable & status) to OSAL queues 0x820886/0x820888 (GPE1: 0x887/0x889),
 * and write the same bits to clear +0x10 / +0x104. They are registered as Linux IRQ 0x36..0x39
 * (table 0xbd8e08); this kernel numbers IRQs as GIC INTIDs (DT SPI 0xda -> "irq = 250"), so
 * GPE<n> core<c> drives SPI 22 + 2n + c. The line level is (status & enable) != 0.
 */
static void a6700_gpe_update(A6700Gpe *s)
{
    bool l0 = !!(s->status[0] & s->r[0x0C >> 2]);
    bool l1 = !!(s->status[1] & s->r[0x100 >> 2]);

    qemu_log_mask(LOG_UNIMP,
                  "a6700-gpe%u: irq core0=%u core1=%u status=%08x/%08x enable=%08x/%08x\n",
                  s->id, l0, l1, s->status[0], s->status[1],
                  s->r[0x0C >> 2], s->r[0x100 >> 2]);
    qemu_set_irq(s->irq[0], l0);
    qemu_set_irq(s->irq[1], l1);
}

static bool a6700_gpe_fifo_push(A6700GpeFifo *f, uint32_t v)
{
    if (f->count >= A6700_GPE_DEPTH) {
        return false;
    }
    f->word[f->tail] = v;
    f->tail = (f->tail + 1) % A6700_GPE_DEPTH;
    f->count++;
    return true;
}

static uint32_t a6700_gpe_fifo_pop(A6700GpeFifo *f)
{
    uint32_t v = f->word[f->head];

    f->head = (f->head + 1) % A6700_GPE_DEPTH;
    f->count--;
    return v;
}

static void a6700_gpe_complete_packet(A6700Gpe *s, A6700GpeFifo *f, unsigned core)
{
    if (f->pending_sync) {
        s->status[core] |= A6700_GPE_SYNC_BIT;
        qemu_log_mask(LOG_UNIMP,
                      "a6700-gpe%u: core %u PE-unit sync complete, status |= 0x%08x\n",
                      s->id, core, A6700_GPE_SYNC_BIT);
        a6700_gpe_update(s);
    }
    f->in_packet = false;
    f->header = 0;
    f->reg = 0;
    f->remaining = 0;
    f->pending_sync = false;
}

static void a6700_gpe_execute_word(A6700Gpe *s, A6700GpeFifo *f, unsigned core, uint32_t v)
{
    if (!f->in_packet) {
        if (v == A6700_GPE_SFIFO_TERM) {
            /* Optional separator: the count-driven parser already completed
             * the packet after its last data word (CglCFifoTermon can be
             * turned off by Gperm::Init's +0x18 <- 6). */
            return;
        }
        if ((v & 0xFF000000u) != 0x48000000u) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "a6700-gpe%u: core %u unexpected C-FIFO word 0x%08x, not a header\n",
                          s->id, core, v);
            return;
        }
        f->header = v;
        f->reg = (v >> 12) & 0xFFF;
        f->remaining = v & 0xFFF;
        f->pending_sync = false;
        f->in_packet = true;
        qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: core %u packet reg 0x%x count %u\n",
                      s->id, core, f->reg, f->remaining);
        if (f->remaining == 0) {
            a6700_gpe_complete_packet(s, f, core);
        }
        return;
    }
    if (f->remaining > 0) {
        if (v == 0xdecafaceu) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "a6700-gpe%u: core %u terminator before %u data words\n",
                          s->id, core, f->remaining);
            f->in_packet = false;
            f->pending_sync = false;
            return;
        }
        s->pe[f->reg] = v;
        qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: core %u PE[0x%x] <- 0x%08x\n",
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
            a6700_gpe_complete_packet(s, f, core);
        }
        return;
    }
    if (v == 0xdecafaceu) {
        a6700_gpe_complete_packet(s, f, core);
    } else if ((v & 0xFF000000u) == 0x48000000u) {
        a6700_gpe_complete_packet(s, f, core);
        a6700_gpe_execute_word(s, f, core, v);
    } else {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-gpe%u: core %u expected terminator or header, got 0x%08x\n",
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
static bool a6700_gpe_sfifo_word(A6700Gpe *s, uint32_t v)
{
    if (s->sfifo_remaining) {
        if (v == A6700_GPE_SFIFO_TERM) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "a6700-gpe%u: sfifo terminator before %u SP data words\n",
                          s->id, s->sfifo_remaining);
            s->sfifo_remaining = 0;
            return false;
        }
        qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: sfifo SP data 0x%08x (not executed)\n",
                      s->id, v);
        s->sfifo_remaining--;
        return false;
    }
    if (v == A6700_GPE_SFIFO_TERM) {
        qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: sfifo terminator\n", s->id);
        return false;
    }
    if ((v & 0xFFF0u) == A6700_GPE_SFIFO_WRITE) {
        unsigned reg = (v >> 16) & 0xF;
        unsigned count = (v & 0xF) + 1;

        qemu_log_mask(LOG_UNIMP,
                      "a6700-gpe%u: sfifo SP reg 0x%x count %u (not executed)\n",
                      s->id, reg, count);
        s->sfifo_remaining = count;
        return false;
    }
    if (v == A6700_GPE_SFIFO_SYNC) {
        qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: sfifo SP sync\n", s->id);
        return true;
    }
    qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: sfifo word 0x%08x (not executed)\n",
                  s->id, v);
    return false;
}

static void a6700_gpe_drain(void *opaque)
{
    A6700Gpe *s = opaque;
    bool spc_sync = false;
    unsigned core;

    for (core = 0; core < 2; core++) {
        A6700GpeFifo *f = &s->cfifo[core];

        while (f->count) {
            uint32_t v = a6700_gpe_fifo_pop(f);

            if (s->execute) {
                a6700_gpe_execute_word(s, f, core, v);
            } else {
                qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: cfifo%u word 0x%08x (not executed)\n",
                              s->id, core, v);
            }
        }
    }
    while (s->sfifo.count) {
        uint32_t v = a6700_gpe_fifo_pop(&s->sfifo);

        if (s->sfifo_complete) {
            spc_sync |= a6700_gpe_sfifo_word(s, v);
        } else {
            qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: sfifo word 0x%08x (not executed)\n",
                          s->id, v);
        }
    }
    if (spc_sync) {
        s->status[0] |= A6700_GPE_SPC_SYNC_BIT;
        qemu_log_mask(LOG_UNIMP,
                      "a6700-gpe%u: core 0 SP-sync complete, status |= 0x%08x\n",
                      s->id, A6700_GPE_SPC_SYNC_BIT);
        a6700_gpe_update(s);
    }
    s->cfill = s->cfifo[0].count + s->cfifo[1].count;
    s->sfill = s->sfifo.count;
    if (!s->execute && !s->sfifo_complete) {
        qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: drained, NOT executed, no completion\n",
                      s->id);
    }
}

static void a6700_gpe_push(A6700Gpe *s, A6700GpeFifo *f, uint32_t *fill,
                           const char *port, uint32_t v)
{
    if (!a6700_gpe_fifo_push(f, v)) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-gpe%u: %s overflow, word 0x%08x dropped\n",
                      s->id, port, v);
        return;
    }
    (*fill)++;
    qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: %s word 0x%08x queued\n", s->id, port, v);
    if (!timer_pending(s->drain)) {
        timer_mod(s->drain, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + A6700_GPE_DRAIN_NS);
    }
}

/*
 * Opt-in CMF draw engine (E9213, gpe-draw=on).
 *
 * mpgpe::FillRect/BitBlit serialise 0xE000 register-set sprites into a DRAM
 * command buffer, write {n_words-1|0x40000000, cmd_phys>>2} into the CMF ring
 * and ring MMIO +0x78. The ring base (+0x70) and size (+0x74+1) are the values
 * the guest's own CMF::InitReg wrote; command, ring and surface addresses are
 * low DRAM aliases (guest physical + A6700_RAM_BASE). Only the FillRect and
 * BitBlit register set is executed. Every unknown sprite type, opcode, ring
 * state or out-of-range address is logged and produces NO completion bit.
 *
 * Completion uses status bit 0x01000000 (the PE-unit-sync bit) as the
 * least-surprising member of the armed 0x01111000 mask; this is an explicit
 * assumption, not a hardware measurement.
 */
static bool a6700_gpe_mem_rw(A6700Gpe *s, uint32_t pa, void *buf, size_t len, bool write)
{
    if (!len) {
        return true;
    }
    if ((uint64_t)pa + len > s->ram_size) {
        return false;
    }
    return address_space_rw(&address_space_memory, A6700_RAM_BASE + pa,
                            MEMTXATTRS_UNSPECIFIED, buf, len, write) == MEMTX_OK;
}

static bool a6700_gpe_span_ok(A6700Gpe *s, uint32_t pa, uint32_t w, uint32_t h,
                              uint32_t stride, unsigned bpp)
{
    uint64_t end;

    if (!w || !h || stride < w || bpp == 0) {
        return false;
    }
    end = (uint64_t)pa + (uint64_t)(h - 1) * stride * bpp + (uint64_t)w * bpp;
    return end <= s->ram_size;
}

static bool a6700_gpe_fill(A6700Gpe *s, unsigned bpp, uint32_t color,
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
        ok = a6700_gpe_mem_rw(s, dst + y * stride * bpp, row, row_bytes, true);
    }
    g_free(row);
    return ok;
}

static bool a6700_gpe_blit(A6700Gpe *s, unsigned sbpp, unsigned dbpp,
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
        ok = a6700_gpe_mem_rw(s, src + y * sstride * sbpp, srow, srow_bytes, false);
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
            ok = a6700_gpe_mem_rw(s, dst + y * dstride * dbpp, drow, drow_bytes, true);
        }
    }
    g_free(srow);
    g_free(drow);
    return ok;
}

static void a6700_gpe_draw_execute(A6700Gpe *s)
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
    if ((op == 0xE0 || op == 0xE1 || op == 0xE2 || op == 0xE3) &&
        s->pe[0xB01] != 0) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-gpe%u: fill op 0x%02x with blend/alpha "
                      "0xB01=0x%x not modelled, no completion\n",
                      s->id, op, s->pe[0xB01]);
        return;
    }

    switch (op) {
    case 0xE1:
        kind = "fill16";
        ok = a6700_gpe_span_ok(s, dst, w, h, dstride, 2) &&
             a6700_gpe_fill(s, 2, color, w, h, dstride, dst);
        break;
    case 0xE0:
        kind = "fill32";
        ok = a6700_gpe_span_ok(s, dst, w, h, dstride, 4) &&
             a6700_gpe_fill(s, 4, color, w, h, dstride, dst);
        break;
    case 0xE2:
        kind = "fill8";
        ok = a6700_gpe_span_ok(s, dst, w, h, dstride, 1) &&
             a6700_gpe_fill(s, 1, color & 0xFF, w, h, dstride, dst);
        break;
    case 0x01:
    case 0x00:
        kind = "blit32";
        ok = a6700_gpe_span_ok(s, dst, w, h, dstride, 4) &&
             a6700_gpe_span_ok(s, src, w, h, sstride, 4) &&
             a6700_gpe_blit(s, 4, 4, w, h, src, sstride, dst, dstride);
        break;
    case 0x03:
        kind = "blit16";
        ok = a6700_gpe_span_ok(s, dst, w, h, dstride, 2) &&
             a6700_gpe_span_ok(s, src, w, h, sstride, 2) &&
             a6700_gpe_blit(s, 2, 2, w, h, src, sstride, dst, dstride);
        break;
    case 0x08:
        kind = "blit32to16";
        ok = a6700_gpe_span_ok(s, dst, w, h, dstride, 2) &&
             a6700_gpe_span_ok(s, src, w, h, sstride, 4) &&
             a6700_gpe_blit(s, 4, 2, w, h, src, sstride, dst, dstride);
        break;
    case 0x18:
        kind = "blit16to32";
        ok = a6700_gpe_span_ok(s, dst, w, h, dstride, 4) &&
             a6700_gpe_span_ok(s, src, w, h, sstride, 2) &&
             a6700_gpe_blit(s, 2, 4, w, h, src, sstride, dst, dstride);
        break;
    default:
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-gpe%u: draw op 0x%02x not modelled, no completion\n",
                      s->id, op);
        return;
    }
    if (!ok) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-gpe%u: draw op 0x%02x %ux%u src=0x%08x dst=0x%08x "
                      "sstride=%u dstride=%u out of DRAM, no completion\n",
                      s->id, op, w, h, src, dst, sstride, dstride);
        return;
    }
    s->draw_count++;
    if (op == 0xE0 || op == 0xE1 || op == 0xE2 || op == 0xE3) {
        s->fill_count++;
    } else {
        s->blit_count++;
    }
    if (s->draw_count <= 16 || (s->draw_count % 256) == 0) {
        qemu_log("a6700-gpe%u: draw #%llu %s op=0x%02x %ux%u src=0x%08x "
                 "dst=0x%08x sstride=%u dstride=%u\n",
                 s->id, (unsigned long long)s->draw_count, kind, op, w, h,
                 src, dst, sstride, dstride);
    }
    s->status[0] |= A6700_GPE_SYNC_BIT;
    a6700_gpe_update(s);
}

static void a6700_gpe_cmf_doorbell(A6700Gpe *s)
{
    uint32_t d0, d1, n, pa, i, entry;
    uint32_t *words;

    if (!s->draw) {
        return;
    }
    if (!s->cmf_enabled || !s->cmf_base || !s->cmf_entries) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-gpe%u: CMF doorbell with ring base=0x%08x entries=%u "
                      "enabled=%u, no completion\n",
                      s->id, s->cmf_base, s->cmf_entries, s->cmf_enabled);
        return;
    }
    entry = s->cmf_tail;
    if (!a6700_gpe_mem_rw(s, s->cmf_base + entry * 8, &d0, 4, false) ||
        !a6700_gpe_mem_rw(s, s->cmf_base + entry * 8 + 4, &d1, 4, false)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-gpe%u: CMF ring entry %u out of DRAM, no completion\n",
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
                      "a6700-gpe%u: CMF ring entry %u not valid (0x%08x), no completion\n",
                      s->id, entry, d0);
        return;
    }
    n = (d0 & 0x3FFFFFFF) + 1;
    pa = (d1 & 0x3FFFFFFF) << 2;
    if (n > 4096) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-gpe%u: CMF command %u words too large, no completion\n",
                      s->id, n);
        return;
    }
    words = g_new(uint32_t, n);
    if (!a6700_gpe_mem_rw(s, pa, words, (size_t)n * 4, false)) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "a6700-gpe%u: CMF command 0x%08x + %u words out of DRAM, "
                      "no completion\n", s->id, pa, n);
        g_free(words);
        return;
    }

    i = 0;
    while (i < n) {
        uint32_t w0 = words[i];
        unsigned type = (w0 >> 12) & 0xF;
        unsigned count = (w0 & 7) + 1;
        unsigned k;

        if (type != 0xE) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "a6700-gpe%u: sprite type 0x%x at word %u not modelled, "
                          "no completion\n", s->id, type, i);
            s->pe[0] = 0;
            g_free(words);
            return;
        }
        if (i + 2 * count > n) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "a6700-gpe%u: sprite at word %u overruns command, "
                          "no completion\n", s->id, i);
            s->pe[0] = 0;
            g_free(words);
            return;
        }
        for (k = 0; k < count; k++) {
            uint32_t reg = (words[i + 2 * k] >> 16) & 0xFFFF;
            uint32_t val = words[i + 2 * k + 1];

            if (reg >= A6700_GPE_PE_REGS) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "a6700-gpe%u: PE register 0x%x out of range, "
                              "no completion\n", s->id, reg);
                s->pe[0] = 0;
                g_free(words);
                return;
            }
            s->pe[reg] = val;
        }
        i += 2 * count;
        if (i < n && words[i] == A6700_GPE_SFIFO_TERM) {
            i++;
        }
    }
    g_free(words);

    /* PE[0] <- 1 is a one-shot start strobe: consume it so a later
     * register-only command cannot re-run this draw set. */
    if (s->pe[0] & 1) {
        s->pe[0] = 0;
        a6700_gpe_draw_execute(s);
    } else {
        qemu_log_mask(LOG_UNIMP,
                      "a6700-gpe%u: CMF command has PE[0]=0 (async), not executed\n",
                      s->id);
    }
}

static uint64_t a6700_gpe_read(void *opaque, hwaddr off, unsigned size)
{
    A6700Gpe *s = opaque;

    switch (off) {
    case 0x0:   /* not logged: the library polls it */
        return A6700_GPE_DEPTH - s->cfill;
    case 0x60:
        return A6700_GPE_DEPTH - s->sfill;
    case 0x78:
        /* CMF::GetCMCount: entries the engine has not consumed yet. */
        return s->cmf_pending;
    case 0x14:
    case 0x108:
        qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: read  +0x%x -> 0x%x (status)\n", s->id,
                      (unsigned)off, s->status[off == 0x108]);
        return s->status[off == 0x108];
    }
    qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: read  +0x%x -> 0x%x\n", s->id, (unsigned)off,
                  s->r[off >> 2]);
    return s->r[off >> 2];
}

static void a6700_gpe_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700Gpe *s = opaque;

    switch (off) {
    case 0x0:
        a6700_gpe_push(s, &s->cfifo[0], &s->cfill, "cfifo0", val);
        return;
    case 0x120:
        a6700_gpe_push(s, &s->cfifo[1], &s->cfill, "cfifo1", val);
        return;
    case 0x60:
        a6700_gpe_push(s, &s->sfifo, &s->sfill, "sfifo", val);
        return;
    case 0x70:
        s->r[off >> 2] = val;
        s->cmf_base = val;
        qemu_log("a6700-gpe%u: CMF ring base <- 0x%08x\n", s->id, s->cmf_base);
        return;
    case 0x74:
        s->r[off >> 2] = val;
        s->cmf_entries = ((uint32_t)val & 0xFFFF) + 1;
        if (s->cmf_entries > 4096) {
            s->cmf_entries = 4096;
        }
        qemu_log("a6700-gpe%u: CMF ring entries <- %u\n", s->id, s->cmf_entries);
        return;
    case 0x78:
        if (!s->draw) {
            qemu_log_mask(LOG_UNIMP,
                          "a6700-gpe%u: CMF doorbell 0x%x ignored (gpe-draw=off)\n",
                          s->id, (uint32_t)val);
            return;
        }
        qemu_log("a6700-gpe%u: CMF doorbell <- 0x%x\n", s->id, (uint32_t)val);
        s->cmf_pending++;
        a6700_gpe_cmf_doorbell(s);
        return;
    case 0x80:
        s->r[off >> 2] = val;
        s->cmf_enabled = !!(val & 1);
        if (s->cmf_enabled) {
            s->cmf_tail = 0;
            s->cmf_pending = 0;
        }
        qemu_log("a6700-gpe%u: CMF enable <- 0x%x\n", s->id, (uint32_t)val);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "a6700-gpe%u: write +0x%x <- 0x%x\n", s->id, (unsigned)off,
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
    a6700_gpe_update(s);
}

static const MemoryRegionOps a6700_gpe_ops = {
    .read = a6700_gpe_read,
    .write = a6700_gpe_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const VMStateDescription vmstate_a6700_gpe_fifo = {
    .name = "a6700-gpe-fifo",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_UINT32_ARRAY(word, A6700GpeFifo, A6700_GPE_DEPTH),
        VMSTATE_UINT32(head, A6700GpeFifo),
        VMSTATE_UINT32(tail, A6700GpeFifo),
        VMSTATE_UINT32(count, A6700GpeFifo),
        VMSTATE_BOOL(in_packet, A6700GpeFifo),
        VMSTATE_UINT32(header, A6700GpeFifo),
        VMSTATE_UINT32(reg, A6700GpeFifo),
        VMSTATE_UINT32(remaining, A6700GpeFifo),
        VMSTATE_BOOL(pending_sync, A6700GpeFifo),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_a6700_gpe = {
    .name = "a6700-gpe",
    .version_id = 3,
    .minimum_version_id = 1,
    .fields = (VMStateField[]) {
        VMSTATE_BOOL(execute, A6700Gpe),
        VMSTATE_BOOL_V(sfifo_complete, A6700Gpe, 2),
        VMSTATE_UINT32_V(sfifo_remaining, A6700Gpe, 2),
        VMSTATE_UINT32(cfill, A6700Gpe),
        VMSTATE_UINT32(sfill, A6700Gpe),
        VMSTATE_UINT32_ARRAY(status, A6700Gpe, 2),
        VMSTATE_UINT32_ARRAY(r, A6700Gpe, A6700_GPE_SIZE / 4),
        VMSTATE_UINT32_ARRAY(pe, A6700Gpe, A6700_GPE_PE_REGS),
        VMSTATE_STRUCT_ARRAY(cfifo, A6700Gpe, 2, 1, vmstate_a6700_gpe_fifo, A6700GpeFifo),
        VMSTATE_STRUCT(sfifo, A6700Gpe, 1, vmstate_a6700_gpe_fifo, A6700GpeFifo),
        VMSTATE_TIMER_PTR(drain, A6700Gpe),
        VMSTATE_BOOL_V(draw, A6700Gpe, 3),
        VMSTATE_UINT64_V(ram_size, A6700Gpe, 3),
        VMSTATE_UINT32_V(cmf_base, A6700Gpe, 3),
        VMSTATE_UINT32_V(cmf_entries, A6700Gpe, 3),
        VMSTATE_UINT32_V(cmf_tail, A6700Gpe, 3),
        VMSTATE_UINT32_V(cmf_pending, A6700Gpe, 3),
        VMSTATE_BOOL_V(cmf_enabled, A6700Gpe, 3),
        VMSTATE_UINT64_V(draw_count, A6700Gpe, 3),
        VMSTATE_UINT64_V(fill_count, A6700Gpe, 3),
        VMSTATE_UINT64_V(blit_count, A6700Gpe, 3),
        VMSTATE_END_OF_LIST()
    },
};

static void a6700_create_gpe(MemoryRegion *sysmem, DeviceState *gic, unsigned id,
                             hwaddr base, bool execute, bool sfifo_complete,
                             bool draw, uint64_t ram_size)
{
    A6700Gpe *s = g_new0(A6700Gpe, 1);

    s->id = id;
    s->execute = execute;
    s->sfifo_complete = sfifo_complete;
    s->draw = draw;
    s->ram_size = ram_size;
    s->irq[0] = qdev_get_gpio_in(gic, 22 + 2 * id);
    s->irq[1] = qdev_get_gpio_in(gic, 23 + 2 * id);
    s->drain = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_gpe_drain, s);
    memory_region_init_io(&s->mr, NULL, &a6700_gpe_ops, s, "a6700-gpe", A6700_GPE_SIZE);
    memory_region_add_subregion_overlap(sysmem, base, &s->mr, 1);
    vmstate_register(NULL, (int)(base >> 12), &vmstate_a6700_gpe, s);
}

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
 * The compare match / interrupt contract is opt-in (`-machine sony-a6700,hwtimer-irq=on`)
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
#define A6700_TIMER_BASE      0xF1042000ULL
#define A6700_TIMER_SIZE      0x10000
#define A6700_TIMER_NCH       16
#define A6700_TIMER_BASE_HZ   4000000U
#define A6700_TIMER_CTRL_START   (1u << 12)
#define A6700_TIMER_CTRL_COMPARE (1u << 8)
#define A6700_TIMER_CTRL_IRQ     (1u << 1)
#define A6700_TIMER_CLR_PENDING  (1u << 0)
#define A6700_TIMER_CLR_COUNT    (1u << 4)
#define A6700_TIMER_NCH_IRQ      4
#define A6700_TIMER_SPI0         200   /* GIC INTID 232 = SPI 200 */

#define TYPE_A6700_TIMER "a6700-timer"
OBJECT_DECLARE_SIMPLE_TYPE(A6700TimerState, A6700_TIMER)

typedef struct A6700TimerChan {
    struct A6700TimerState *s;
    uint32_t ctrl;
    uint32_t cmp;
    uint32_t base_count;
    int64_t base_ns;
    bool running;
    bool pending;                /* compare-match flag, +0x4 read */
    bool armed;                  /* a compare write is waiting for the counter */
    QEMUTimer *match;            /* armed to the counter reaching cmp */
    qemu_irq irq;
} A6700TimerChan;

struct A6700TimerState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    A6700TimerChan ch[A6700_TIMER_NCH];
    bool compare_irq;            /* opt-in machine property */
};

static uint32_t a6700_timer_counter(A6700TimerChan *ch)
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
    hz = A6700_TIMER_BASE_HZ >> (ch->ctrl & 3);
    ticks = muldiv64(now - ch->base_ns, hz, NANOSECONDS_PER_SECOND);
    return ch->base_count + (uint32_t)ticks;
}

static void a6700_timer_update_irq(A6700TimerChan *ch)
{
    bool level;

    if (!ch->s->compare_irq) {
        return;
    }
    level = ch->pending && (ch->ctrl & A6700_TIMER_CTRL_IRQ);
    qemu_set_irq(ch->irq, level);
}

static void a6700_timer_match(void *opaque)
{
    A6700TimerChan *ch = opaque;

    ch->pending = true;
    ch->armed = false;
    qemu_log_mask(LOG_UNIMP, "a6700-timer%u: compare match cmp=0x%x count=0x%x\n",
                  (unsigned)(ch - ch->s->ch), ch->cmp, a6700_timer_counter(ch));
    a6700_timer_update_irq(ch);
}

static void a6700_timer_rearm(A6700TimerChan *ch)
{
    uint32_t now_cnt, delta;
    uint32_t hz;
    uint64_t ns;

    if (!ch->s->compare_irq) {
        return;
    }
    if (!ch->running || !(ch->ctrl & A6700_TIMER_CTRL_IRQ) || !ch->armed) {
        timer_del(ch->match);
        return;
    }
    now_cnt = a6700_timer_counter(ch);
    delta = ch->cmp - now_cnt;
    if (delta == 0 || delta >= 0x80000000u) {
        /* The compare point is at or behind the counter: the match is due now. */
        ns = 1;
    } else {
        hz = A6700_TIMER_BASE_HZ >> (ch->ctrl & 3);
        ns = muldiv64(delta, NANOSECONDS_PER_SECOND, hz);
    }
    timer_mod(ch->match, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ns);
}

static uint64_t a6700_timer_read(void *opaque, hwaddr off, unsigned size)
{
    A6700TimerState *s = opaque;
    unsigned n = off >> 12;
    hwaddr reg = off & 0xFFF;
    A6700TimerChan *ch;

    if (n >= A6700_TIMER_NCH) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-timer: read +0x%" HWADDR_PRIx " out of range\n",
                      off);
        return 0;
    }
    ch = &s->ch[n];
    switch (reg) {
    case 0x0:
        return ch->ctrl;
    case 0x4:
        return ch->pending ? A6700_TIMER_CLR_PENDING : 0;
    case 0x8:
        return ch->cmp;
    case 0xC:
        return a6700_timer_counter(ch);
    case 0x14:
        qemu_log_mask(LOG_UNIMP, "a6700-timer%u: capture +0x14 read, not modelled\n", n);
        return 0;
    default:
        qemu_log_mask(LOG_UNIMP, "a6700-timer%u: read  +0x%x -> 0\n", n, (unsigned)reg);
        return 0;
    }
}

static void a6700_timer_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700TimerState *s = opaque;
    unsigned n = off >> 12;
    hwaddr reg = off & 0xFFF;
    A6700TimerChan *ch;
    uint32_t v = (uint32_t)val;

    if (n >= A6700_TIMER_NCH) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-timer: write +0x%" HWADDR_PRIx
                      " <- 0x%x out of range\n", off, v);
        return;
    }
    ch = &s->ch[n];
    switch (reg) {
    case 0x0:
        ch->base_count = a6700_timer_counter(ch);
        ch->ctrl = v;
        ch->base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        ch->running = !!(v & A6700_TIMER_CTRL_START);
        if (v & A6700_TIMER_CTRL_COMPARE) {
            ch->armed = true;   /* bit 8 is the one-shot compare arm */
        }
        qemu_log_mask(LOG_UNIMP, "a6700-timer%u: ctrl <- 0x%x (count 0x%x, %u Hz, %s)\n",
                      n, v, ch->base_count, A6700_TIMER_BASE_HZ >> (v & 3),
                      ch->running ? "running" : "stopped");
        a6700_timer_update_irq(ch);
        a6700_timer_rearm(ch);
        break;
    case 0x4:
        if (s->compare_irq) {
            if (v & A6700_TIMER_CLR_PENDING) {
                ch->pending = false;
            }
            if (v & A6700_TIMER_CLR_COUNT) {
                ch->base_count = 0;
                ch->base_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            }
            qemu_log_mask(LOG_UNIMP, "a6700-timer%u: clear <- 0x%x (pending=%u)\n",
                          n, v, ch->pending);
            a6700_timer_update_irq(ch);
            a6700_timer_rearm(ch);
        } else {
            qemu_log_mask(LOG_UNIMP, "a6700-timer%u: flags <- 0x%x (W1C, no source)\n", n, v);
        }
        break;
    case 0x8:
        ch->cmp = v;
        if (s->compare_irq) {
            qemu_log_mask(LOG_UNIMP, "a6700-timer%u: compare <- 0x%x (armed)\n", n, v);
            a6700_timer_rearm(ch);
        } else {
            qemu_log_mask(LOG_UNIMP, "a6700-timer%u: compare <- 0x%x (no reload/irq)\n", n, v);
        }
        break;
    case 0xC:
        qemu_log_mask(LOG_UNIMP, "a6700-timer%u: counter write 0x%x ignored (read-only)\n",
                      n, v);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "a6700-timer%u: write +0x%x <- 0x%x ignored\n", n,
                      (unsigned)reg, v);
        break;
    }
}

static const MemoryRegionOps a6700_timer_ops = {
    .read = a6700_timer_read,
    .write = a6700_timer_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void a6700_timer_reset(DeviceState *dev)
{
    A6700TimerState *s = A6700_TIMER(dev);
    unsigned i;

    for (i = 0; i < A6700_TIMER_NCH; i++) {
        A6700TimerChan *ch = &s->ch[i];

        timer_del(ch->match);
        ch->ctrl = 0;
        ch->cmp = 0;
        ch->base_count = 0;
        ch->base_ns = 0;
        ch->running = false;
        ch->pending = false;
        ch->armed = false;
        a6700_timer_update_irq(ch);
    }
}

static void a6700_timer_init(Object *obj)
{
    A6700TimerState *s = A6700_TIMER(obj);
    unsigned i;

    memory_region_init_io(&s->iomem, obj, &a6700_timer_ops, s, TYPE_A6700_TIMER,
                          A6700_TIMER_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (i = 0; i < A6700_TIMER_NCH; i++) {
        A6700TimerChan *ch = &s->ch[i];

        ch->s = s;
        ch->match = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_timer_match, ch);
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &ch->irq);
    }
}

static const VMStateDescription vmstate_a6700_timer_chan = {
    .name = "a6700-timer-chan",
    .version_id = 3,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(ctrl, A6700TimerChan),
        VMSTATE_UINT32(cmp, A6700TimerChan),
        VMSTATE_UINT32(base_count, A6700TimerChan),
        VMSTATE_INT64(base_ns, A6700TimerChan),
        VMSTATE_BOOL(running, A6700TimerChan),
        VMSTATE_BOOL_V(pending, A6700TimerChan, 2),
        VMSTATE_TIMER_PTR_V(match, A6700TimerChan, 2),
        VMSTATE_BOOL_V(armed, A6700TimerChan, 3),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_a6700_timer = {
    .name = "a6700-timer",
    .version_id = 3,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, A6700TimerState, A6700_TIMER_NCH, 1,
                             vmstate_a6700_timer_chan, A6700TimerChan),
        VMSTATE_END_OF_LIST()
    }
};

static const Property a6700_timer_props[] = {
    DEFINE_PROP_BOOL("compare-irq", A6700TimerState, compare_irq, false),
};

static void a6700_timer_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony a6700 PBL timer (counter; optional compare match and IRQ)";
    dc->vmsd = &vmstate_a6700_timer;
    device_class_set_props(dc, a6700_timer_props);
    device_class_set_legacy_reset(dc, a6700_timer_reset);
}

static const TypeInfo a6700_timer_type = {
    .name = TYPE_A6700_TIMER,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700TimerState),
    .instance_init = a6700_timer_init,
    .class_init = a6700_timer_class_init,
};

static void a6700_timer_register(void)
{
    type_register_static(&a6700_timer_type);
}

type_init(a6700_timer_register);

static void a6700_create_timer(DeviceState *gic, bool compare_irq)
{
    DeviceState *dev = qdev_new(TYPE_A6700_TIMER);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    unsigned i;

    qdev_prop_set_bit(dev, "compare-irq", compare_irq);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map_overlap(sbd, 0, A6700_TIMER_BASE, 1);
    for (i = 0; i < A6700_TIMER_NCH_IRQ; i++) {
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(gic, A6700_TIMER_SPI0 + i));
    }
}

/*
 * PBL ADC block at 0xF1040000 (av-cam LIRO "adc" service; the working label
 * "DMA330" was wrong: the real PL330s are at 0xF1056000/0xF1057000).
 *
 * Evidence (av-cam-a6700-v2.elf, all functions decompiled in Ghidra):
 *  - av-cam's name->function table at 0xffffffc001bfe820 publishes
 *    pbl_adc_open/close/set_mode/set_repeat/set_func/set_clkctl/set_ch/start/
 *    get_data/check (0x12edd38..0x12edfa4) under the service name "adc".
 *  - FUN_12edaf8..FUN_12edd04 are 16-bit read-modify-write accessors at
 *    0xF1040000 + ch*0x1000 + {0x00,0x04,0x08,0x0C,0x44,0x48,0x4C,0x50}.
 *  - FUN_12edc64(ch) reads +0x10 bit 0 and treats it as busy: FUN_12ef9f4 and
 *    FUN_12efb24 poll it up to ten times with a 10 ms OSAL sleep before programming.
 *  - FUN_12edc34(ch) writes +0x04 |= 1 to start; FUN_12ef5b0(0) then waits for
 *    DAT_12bc0b80[ch], which the callbacks FUN_12efe40/FUN_12efe50 set.
 *  - FUN_12edcb8(ch) reads +0x0C bit 0 (done); FUN_12edcd4(ch) clears it with
 *    +0x0C |= 0x10.  av-cam's interrupt table (0xffffffc001bd8e08, 58 entries)
 *    installs the handlers 0xffffffc0012efdf4 / 0xffffffc0012efe38 for interrupt
 *    IDs 0x108/0x109 (264/265); /proc/interrupts reports "GIC-0 264/265 Level
 *    liro-264/liro-265".  Each handler checks +0x0C bit 0, clears it, then calls
 *    the registered callback (0x12efe40/0x12efe50).  pbl_adc_start (0x12edf24)
 *    enables exactly those two IDs.
 *  - The 26 observed accesses in the E9209 run are exactly the FUN_12ef5b0(0)
 *    sequence: +0x48=0, +0x4C=1, +0x44=1, +0x0C=0x10, +0x0C=0x100, +0x50=2,
 *    +0x00=1, +0x08=1, +0x04=1.  No source/destination/length register is
 *    written; the block is an ADC, not a memory mover.
 *  - The channel window ends at 0xF1042000, where hwtimer0 begins.  The first
 *    implementation used a 0x10000 decode and shadowed the timer page: the guest
 *    then took a synchronous external abort on 0xfffffffff1042000 at 0.758 s.
 *
 * The ADC is not required to reach act_tsk(3): the ADC open only changes -7 to 0,
 * and task 1 continues unconditionally.  This model is therefore opt-in and
 * secondary (`-machine sony-a6700,adc-complete=on`): a 16-bit register file per
 * channel.  A write of +0x04 bit 0 starts the channel: busy (+0x10 bit 0) reads 1,
 * and after A6700_ADC_LATENCY_NS of virtual time the channel sets done
 * (+0x0C bit 0), clears busy and raises the level IRQ.  A write of +0x0C bit 4
 * clears done and lowers the IRQ.  Channels 0/1 drive GIC INTIDs 264/265 (inputs
 * 232/233).  The completion latency is not modelled; the 1 us delay is an
 * assumption, not an observation.
 *
 * Results: av-cam's scan callback copies the twelve 16-bit results at
 * +0x14 + 4*port into its cache after each completion, so a device that leaves
 * them at zero presents every ladder as pressed.  This model latches
 * "adc-released" into the result of every port enabled by +0x00 on START, and
 * the result registers read that latch (writes are ignored).  The default
 * 0x3FF is the derived 10-bit full-scale released value, not a value copied
 * from the a6400.  The a6700 BK4 key table (Backup.bin backup id 0x01120000,
 * property 0 at file offset 0x74284: 0x2C-byte header, 64-byte records from
 * 0x742B0) has its first five records at 0/0x5B -> 0x1AC, 0x5C/0x111 -> 0x003,
 * 0x112/0x1B7 -> 0x015, 0x1B8/0x257 -> 0x030 and 0x258/0x304 -> 0x1AF (refs
 * 0x11/0x12).  That matches the a7c /proc/udm/input port-F ladder and proves a
 * 10-bit scale whose top band is 0x304; released is above it, so 0x3FF is the
 * full-scale value.  Only those five records are decoded, and the record has no
 * port field; this is not the whole table.  av-cam's 0xFFFF cache init is a
 * software sentinel before the first scan, not the device's released result.
 * Override with -machine adc-released=<value> if the remaining table changes
 * this.
 */
#define A6700_ADC_BASE        0xF1040000ULL
#define A6700_ADC_SIZE        0x2000   /* channels 0/1; the PBL timer starts at 0xF1042000 */
#define A6700_ADC_NCH         2
#define A6700_ADC_REGS        0x1000
#define A6700_ADC_NPORT       12
#define A6700_ADC_RESULT0     0x14      /* +0x14 + 4*port, 16-bit result */
#define A6700_ADC_RELEASED    0x3FF     /* derived 10-bit full scale; BK4 top band 0x304 */
#define A6700_ADC_NCH_IRQ     2
#define A6700_ADC_INTID0      264
#define A6700_ADC_GIC_INPUT0  (A6700_ADC_INTID0 - 32)
#define A6700_ADC_LATENCY_NS  1000
#define A6700_ADC_START       (1u << 0)   /* +0x04 */
#define A6700_ADC_DONE        (1u << 0)   /* +0x0C */
#define A6700_ADC_CLEAR       (1u << 4)   /* +0x0C */
#define A6700_ADC_BUSY        (1u << 0)   /* +0x10 */

#define TYPE_A6700_ADC "a6700-pbl-adc"
OBJECT_DECLARE_SIMPLE_TYPE(A6700AdcState, A6700_ADC)

typedef struct A6700AdcChan {
    struct A6700AdcState *s;
    uint16_t r[A6700_ADC_REGS / 2];
    bool busy;
    bool done;
    QEMUTimer *complete;
    qemu_irq irq;
} A6700AdcChan;

struct A6700AdcState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    A6700AdcChan ch[A6700_ADC_NCH];
    uint16_t result[A6700_ADC_NCH][A6700_ADC_NPORT];
    uint16_t released;
};

/* Result slot and the bit within it; +0x14, +0x18, ... +0x40. */
static bool a6700_adc_is_result(hwaddr reg, unsigned *port, bool *upper)
{
    hwaddr off = reg - A6700_ADC_RESULT0;

    if (reg < A6700_ADC_RESULT0 ||
        reg >= A6700_ADC_RESULT0 + 4 * A6700_ADC_NPORT) {
        return false;
    }
    *port = off / 4;
    *upper = (off & 3) == 2;
    return true;
}

static void a6700_adc_update_irq(A6700AdcChan *ch)
{
    qemu_set_irq(ch->irq, ch->done);
}

static void a6700_adc_complete(void *opaque)
{
    A6700AdcChan *ch = opaque;

    ch->busy = false;
    ch->done = true;
    qemu_log_mask(LOG_UNIMP, "a6700-pbl-adc%u: complete, done=1, irq raised\n",
                  (unsigned)(ch - ch->s->ch));
    a6700_adc_update_irq(ch);
}

static uint64_t a6700_adc_read(void *opaque, hwaddr off, unsigned size)
{
    A6700AdcState *s = opaque;
    unsigned n = off >> 12;
    hwaddr reg = off & 0xFFF;
    A6700AdcChan *ch;
    unsigned port;
    bool upper;
    uint16_t v;

    if (n >= A6700_ADC_NCH || size != 2 || (reg & 1) ||
        reg >= A6700_ADC_REGS) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-pbl-adc: read +0x%" HWADDR_PRIx
                      " size %u out of range\n", off, size);
        return 0;
    }
    if (a6700_adc_is_result(reg, &port, &upper)) {
        uint16_t result = upper ? 0 : s->result[n][port];

        qemu_log_mask(LOG_UNIMP, "a6700-pbl-adc%u: result %u -> 0x%04x\n",
                      n, port, result);
        return result;
    }
    ch = &s->ch[n];
    v = ch->r[reg >> 1];
    switch (reg) {
    case 0x0C:
        v = (v & ~A6700_ADC_DONE) | (ch->done ? A6700_ADC_DONE : 0);
        break;
    case 0x10:
        v = (v & ~A6700_ADC_BUSY) | (ch->busy ? A6700_ADC_BUSY : 0);
        break;
    }
    return v;
}

static void a6700_adc_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700AdcState *s = opaque;
    unsigned n = off >> 12;
    hwaddr reg = off & 0xFFF;
    A6700AdcChan *ch;
    unsigned port;
    bool upper;
    uint16_t v = (uint16_t)val;

    if (n >= A6700_ADC_NCH || size != 2 || (reg & 1) ||
        reg >= A6700_ADC_REGS) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-pbl-adc: write +0x%" HWADDR_PRIx
                      " size %u out of range\n", off, size);
        return;
    }
    if (a6700_adc_is_result(reg, &port, &upper)) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-pbl-adc%u: result +0x%x is "
                      "read-only (0x%x ignored)\n", n, (unsigned)reg, v);
        return;
    }
    ch = &s->ch[n];
    qemu_log_mask(LOG_UNIMP, "a6700-pbl-adc%u: write +0x%x <- 0x%x\n", n,
                  (unsigned)reg, v);
    switch (reg) {
    case 0x04:
        ch->r[reg >> 1] = v;
        if (v & A6700_ADC_START) {
            unsigned p;
            uint16_t mask = ch->r[0];   /* +0x00: ports converted by this scan */

            for (p = 0; p < A6700_ADC_NPORT; p++) {
                if (mask & (1u << p)) {
                    s->result[n][p] = s->released;
                }
            }
            ch->busy = true;
            qemu_log_mask(LOG_UNIMP, "a6700-pbl-adc%u: start, busy=1\n", n);
            timer_mod(ch->complete,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + A6700_ADC_LATENCY_NS);
        }
        break;
    case 0x0C:
        if (v & A6700_ADC_CLEAR) {
            ch->done = false;
        }
        ch->r[reg >> 1] = v & ~A6700_ADC_DONE;   /* done is read-only */
        a6700_adc_update_irq(ch);
        break;
    case 0x10:
        ch->r[reg >> 1] = v & ~A6700_ADC_BUSY;   /* busy is read-only */
        break;
    default:
        ch->r[reg >> 1] = v;
        break;
    }
}

/*
 * av-cam accesses every result with a 16-bit load at +0x14 + 4*port
 * (input-path-static.md section 2.1: ldrh [base + unit<<12 + port*4 + 0x14]).
 * Each result is the low half of its own 32-bit slot, so one 32-bit word never
 * carries two ports.  The region therefore accepts 16-bit accesses only: a
 * 4-byte access is rejected instead of combining two ports.  A 32-bit read of
 * one result slot would be result[port] | 0 << 16.
 */
static const MemoryRegionOps a6700_adc_ops = {
    .read = a6700_adc_read,
    .write = a6700_adc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 2 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static void a6700_adc_reset(DeviceState *dev)
{
    A6700AdcState *s = A6700_ADC(dev);
    unsigned i, p;

    for (i = 0; i < A6700_ADC_NCH; i++) {
        A6700AdcChan *ch = &s->ch[i];

        timer_del(ch->complete);
        memset(ch->r, 0, sizeof(ch->r));
        ch->busy = false;
        ch->done = false;
        for (p = 0; p < A6700_ADC_NPORT; p++) {
            s->result[i][p] = s->released;
        }
        a6700_adc_update_irq(ch);
    }
}

static void a6700_adc_init(Object *obj)
{
    A6700AdcState *s = A6700_ADC(obj);
    unsigned i;

    memory_region_init_io(&s->iomem, obj, &a6700_adc_ops, s, TYPE_A6700_ADC,
                          A6700_ADC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (i = 0; i < A6700_ADC_NCH; i++) {
        A6700AdcChan *ch = &s->ch[i];

        ch->s = s;
        ch->complete = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_adc_complete, ch);
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &ch->irq);
    }
}

static const VMStateDescription vmstate_a6700_adc_chan = {
    .name = "a6700-pbl-adc-chan",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16_ARRAY(r, A6700AdcChan, A6700_ADC_REGS / 2),
        VMSTATE_BOOL(busy, A6700AdcChan),
        VMSTATE_BOOL(done, A6700AdcChan),
        VMSTATE_TIMER_PTR(complete, A6700AdcChan),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_a6700_adc = {
    .name = "a6700-pbl-adc",
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(ch, A6700AdcState, A6700_ADC_NCH, 1,
                             vmstate_a6700_adc_chan, A6700AdcChan),
        VMSTATE_UINT16_2DARRAY_V(result, A6700AdcState, A6700_ADC_NCH,
                                 A6700_ADC_NPORT, 2),
        VMSTATE_UINT16_V(released, A6700AdcState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static const Property a6700_adc_props[] = {
    DEFINE_PROP_UINT16("adc-released", A6700AdcState, released,
                       A6700_ADC_RELEASED),
};

static void a6700_adc_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony a6700 PBL ADC register block (channel completion, opt-in)";
    dc->vmsd = &vmstate_a6700_adc;
    device_class_set_props(dc, a6700_adc_props);
    device_class_set_legacy_reset(dc, a6700_adc_reset);
}

static const TypeInfo a6700_adc_type = {
    .name = TYPE_A6700_ADC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700AdcState),
    .instance_init = a6700_adc_init,
    .class_init = a6700_adc_class_init,
};

static void a6700_adc_register(void)
{
    type_register_static(&a6700_adc_type);
}

type_init(a6700_adc_register);

static void a6700_create_adc(MemoryRegion *sysmem, DeviceState *gic,
                             uint16_t released)
{
    DeviceState *dev = qdev_new(TYPE_A6700_ADC);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    unsigned i;

    qdev_prop_set_uint16(dev, "adc-released", released);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map_overlap(sbd, 0, A6700_ADC_BASE, 2);
    for (i = 0; i < A6700_ADC_NCH_IRQ; i++) {
        sysbus_connect_irq(sbd, i, qdev_get_gpio_in(gic, A6700_ADC_GIC_INPUT0 + i));
    }
}

/*
 * 0xF3402000 SYSV timing sub-block, opt-in (`-machine sony-a6700,sysv-clock=on`).
 *
 * [O] The av-cam register table at 0xffffffc0013868e8 lists 0xF3402000/0x26c. Its
 *     INTID 69 handler (0xffffffc0011b6280) writes +0x00 bit 8 (W1C status), sets
 *     +0x08 bit 8 (source IRQ enable), reads +0x108/+0x094/+0x028/+0x010 through
 *     FUN_12a28ac, and calls dis_int(0x45) (GICD_ICENABLER2 bit 5). Task 2
 *     (0xffffffc0011b5b60) calls clr_pic(0x45) and ena_int(0x45)
 *     (GICD_ISENABLER2 bit 5), so INTID 69 = SPI 37 is the only source.
 * [O] +0x108/+0x10c (64-bit counter) are read at all 11 literal access sites in
 *     av-cam and written at none; +0x03c is written by FUN_12a2540 as
 *     sign/magnitude plus flag bits. The period unit and the real frame rate are
 *     unknown.
 * [I] The counter free-runs once the generator is started; the exact start
 *     condition (+0x84 strobe, +0x70 bit 31, +0x110) is not proven.
 * [A] This model free-runs while sysv-clock=on (it is not gated by +0x70 bit 31,
 *     +0x84, or +0x110), advances the counter by 1 and the phase by 1 per tick,
 *     wraps the phase at 0xA9 (the handler logs INT_SYSV_DELAY above 0xA8), and
 *     toggles +0x028 bit 0 on every tick. The 16,666,667 ns default tick is a
 *     placeholder, not a verified a6700 rate and not a claim that the camera runs
 *     at 60 Hz; override it with sysv-tick-ns=<u64>.
 * Not modelled: the 0xF3400000 clock/reset block, 0xF3410000 (no occurrence in
 * av-cam, vmlinux or the DTB), GPIO port 17, FUSB gpioint, USB, display scanout,
 * and INTID 70 (+0x34 is plain storage).
 */
#define A6700_SYSV_BASE        0xF3402000ULL
#define A6700_SYSV_SIZE        0x1000
#define A6700_SYSV_REGS        (A6700_SYSV_SIZE / 4)
#define A6700_SYSV_INTID       69
#define A6700_SYSV_GIC_INPUT   (A6700_SYSV_INTID - 32)
#define A6700_SYSV_TICK_NS_DEFAULT 16666667ULL   /* [A] placeholder, not a6700 rate */
#define A6700_SYSV_STATUS_BIT  (1u << 8)         /* +0x00, W1C */
#define A6700_SYSV_ENABLE_BIT  (1u << 8)         /* +0x08 */
#define A6700_SYSV_FIELD_BIT   (1u << 0)         /* +0x28 */
#define A6700_SYSV_PHASE_LAST  0xA8

#define TYPE_A6700_SYSV "a6700-sysv"
OBJECT_DECLARE_SIMPLE_TYPE(A6700SysvState, A6700_SYSV)

struct A6700SysvState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    QEMUTimer *tick;
    qemu_irq irq;
    uint64_t tick_ns;
    uint64_t counter;
    uint16_t phase;
    uint32_t status;
    uint32_t enable;
    uint32_t regs[A6700_SYSV_REGS];
};

static void a6700_sysv_update_irq(A6700SysvState *s)
{
    qemu_set_irq(s->irq,
                 (s->status & A6700_SYSV_STATUS_BIT) &&
                 (s->enable & A6700_SYSV_ENABLE_BIT));
}

static void a6700_sysv_arm(A6700SysvState *s)
{
    if (s->tick_ns) {
        timer_mod(s->tick,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + s->tick_ns);
    }
}

static void a6700_sysv_tick(void *opaque)
{
    A6700SysvState *s = opaque;

    s->counter++;
    s->phase++;
    if (s->phase > A6700_SYSV_PHASE_LAST) {
        s->phase = 0;
    }
    s->regs[0x028 / 4] ^= A6700_SYSV_FIELD_BIT;
    s->status |= A6700_SYSV_STATUS_BIT;
    a6700_sysv_update_irq(s);
    a6700_sysv_arm(s);
}

static uint64_t a6700_sysv_read(void *opaque, hwaddr off, unsigned size)
{
    A6700SysvState *s = opaque;

    if ((off & 3) || off >= A6700_SYSV_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-sysv: read +0x%" HWADDR_PRIx
                      " size %u out of range\n", off, size);
        return 0;
    }
    switch (off) {
    case 0x000:
        return s->status;
    case 0x008:
        return s->enable;
    case 0x094:
        return s->phase;
    case 0x108:
        return (uint32_t)s->counter;
    case 0x10c:
        return (uint32_t)(s->counter >> 32);
    default:
        return s->regs[off >> 2];
    }
}

static void a6700_sysv_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700SysvState *s = opaque;
    uint32_t v = (uint32_t)val;

    if ((off & 3) || off >= A6700_SYSV_SIZE) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-sysv: write +0x%" HWADDR_PRIx
                      " size %u out of range\n", off, size);
        return;
    }
    switch (off) {
    case 0x000:
        /* Bit 8 is W1C; every other bit is plain storage. */
        if (v & A6700_SYSV_STATUS_BIT) {
            s->status &= ~A6700_SYSV_STATUS_BIT;
        }
        s->status = (s->status & A6700_SYSV_STATUS_BIT) |
                    (v & ~A6700_SYSV_STATUS_BIT);
        a6700_sysv_update_irq(s);
        break;
    case 0x008:
        s->enable = v;
        a6700_sysv_update_irq(s);
        break;
    case 0x03c:
        s->regs[off >> 2] = v;
        qemu_log_mask(LOG_UNIMP, "a6700-sysv: period +0x3c <- 0x%08x "
                      "(unit unknown, storage only)\n", v);
        break;
    case 0x084:
        s->regs[off >> 2] = v;
        qemu_log_mask(LOG_UNIMP, "a6700-sysv: start strobe +0x84 <- 0x%08x "
                      "(logged, no completion)\n", v);
        break;
    case 0x094:
    case 0x108:
    case 0x10c:
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-sysv: write to read-only "
                      "+0x%" HWADDR_PRIx " <- 0x%" PRIx64 " ignored\n",
                      off, val);
        break;
    default:
        s->regs[off >> 2] = v;
        break;
    }
}

static const MemoryRegionOps a6700_sysv_ops = {
    .read = a6700_sysv_read,
    .write = a6700_sysv_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void a6700_sysv_reset(DeviceState *dev)
{
    A6700SysvState *s = A6700_SYSV(dev);

    timer_del(s->tick);
    s->counter = 0;
    s->phase = 0;
    s->status = 0;
    /*
     * Contract derived from the observer-free diagnostic, not a hardware
     * measurement: the guest makes zero +0x008 writes before the first
     * interrupt; resetting enable to 0x100 delivers exactly one liro-69, after
     * which the guest writes +0x000=0x100 and +0x008=0x100 and disables the
     * line (handler 69 ends dis_int(0x45)); the count stays 1 with no storm.
     */
    s->enable = A6700_SYSV_ENABLE_BIT;
    memset(s->regs, 0, sizeof(s->regs));
    a6700_sysv_update_irq(s);
    a6700_sysv_arm(s);
}

static void a6700_sysv_realize(DeviceState *dev, Error **errp)
{
    a6700_sysv_arm(A6700_SYSV(dev));
}

static void a6700_sysv_init(Object *obj)
{
    A6700SysvState *s = A6700_SYSV(obj);

    memory_region_init_io(&s->iomem, obj, &a6700_sysv_ops, s,
                          TYPE_A6700_SYSV, A6700_SYSV_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_sysv_tick, s);
}

static int a6700_sysv_post_load(void *opaque, int version_id)
{
    a6700_sysv_update_irq(opaque);
    return 0;
}

static const VMStateDescription vmstate_a6700_sysv = {
    .name = TYPE_A6700_SYSV,
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = a6700_sysv_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT64(counter, A6700SysvState),
        VMSTATE_UINT16(phase, A6700SysvState),
        VMSTATE_UINT32(status, A6700SysvState),
        VMSTATE_UINT32(enable, A6700SysvState),
        VMSTATE_UINT32_ARRAY(regs, A6700SysvState, A6700_SYSV_REGS),
        VMSTATE_TIMER_PTR(tick, A6700SysvState),
        VMSTATE_END_OF_LIST()
    }
};

static const Property a6700_sysv_properties[] = {
    DEFINE_PROP_UINT64("tick-ns", A6700SysvState, tick_ns,
                       A6700_SYSV_TICK_NS_DEFAULT),
};

static void a6700_sysv_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony a6700 0xF3402000 SYSV frame-clock block (opt-in)";
    dc->vmsd = &vmstate_a6700_sysv;
    dc->realize = a6700_sysv_realize;
    device_class_set_props(dc, a6700_sysv_properties);
    device_class_set_legacy_reset(dc, a6700_sysv_reset);
}

static const TypeInfo a6700_sysv_type = {
    .name = TYPE_A6700_SYSV,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700SysvState),
    .instance_init = a6700_sysv_init,
    .class_init = a6700_sysv_class_init,
};

static void a6700_sysv_register(void)
{
    type_register_static(&a6700_sysv_type);
}

type_init(a6700_sysv_register);

static void a6700_create_sysv(DeviceState *gic, uint64_t tick_ns)
{
    DeviceState *dev = qdev_new(TYPE_A6700_SYSV);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    qdev_prop_set_uint64(dev, "tick-ns", tick_ns);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map_overlap(sbd, 0, A6700_SYSV_BASE, 1);
    sysbus_connect_irq(sbd, 0, qdev_get_gpio_in(gic, A6700_SYSV_GIC_INPUT));
}

/*
 * GPIO block at 0xF101D000 + 0x1000*port, 19 ports (0..18), 32 bits per port.
 *
 * Evidence: the Sony GPL kernel for this body publishes the map in
 * mach-cxd900xx/include/mach/platform.h (CXD900XX_GPIO(x) = 0xF101D000 +
 * 0x1000*x, GPIO_INT = 17, GPIO_SYS = 18), include/mach/udif/platform.h
 * (UDIF_NR_GPIO = 19) and the register offsets in regs-gpio.h (DIR +0x00,
 * SET +0x04, CLR +0x08, RDATA +0x10, INEN +0x20, FUNC +0x30, WDATA +0x40).
 * The same tree's gpio.c defines the GPIO_INT interrupt map: bits 0..23 ->
 * IRQ_GPIO_BASE 88 + bit, bit 24 -> 219, bit 25 -> 218.  The E9210 runtime
 * receipt (run-hwt-adc/unimp.log, a6700-soc offsets) configures ports 0, 13, 17
 * and 18 only through these offsets, and reads port 17 +0x10 493 times; that
 * matches this map.
 *
 * The same 0xF102E000 page is registered twice by the GPL platform: as
 * gpio_p17 (platform.c:104-127) and as the FUSB CH0 channel named "usbgpio"
 * (platform.c:341-352).  The kernel's embedded UDIF channel table has both
 * descriptors for PA 0xF102E000, size 0x1000, VA 0xfffffffff102e000.  The
 * observed FUSB VBUS path uses gpio_get_data_bit(17, 11/12), i.e. the GPIO
 * RDATA at +0x10, not a separate FUSB register bank.  The FUSB "gpioint" base
 * logged at boot is 0xF1030000, one page past this model, so the model ends
 * exactly where that block begins.  Only the documented GPIO offsets are
 * decoded here; every other offset reads zero and ignores writes, matching the
 * a6700-soc catch-all instead of fabricating a value for an unknown alias.
 *
 * Model: a 32-bit latch per port for DIR, INEN, FUNC and WDATA.  RDATA is the
 * WDATA latch on pins whose DIR bit is set (output) and the external qdev line
 * on pins whose DIR bit is clear (input).  SET/CLR are write-only aliases that
 * OR/AND the corresponding latch.  INEN and FUNC are captured but do not gate
 * RDATA or the interrupt path: the headers name the fields, not their exact
 * enable conditions, and no a6700 observation distinguishes the variants.
 *
 * Port 17 (GPIO_INT) drives 26 level IRQ lines from pin_in: bits 0..23 to GIC
 * inputs 56..79 (INTIDs 88..111), bit 24 to input 187 (INTID 219), bit 25 to
 * input 186 (INTID 218).  The key table is not decoded, so no line has a key
 * polarity or a reset level: all external inputs reset low.  With
 * gpio-model=on and no reset-high list, every active-low input therefore reads
 * as pressed.  That is an explicit default, not a decoded "no key" state.
 * reset-high is an operator-supplied list of line levels (port.pin entries
 * separated by a comma, colon or semicolon), derived from the decoded key table;
 * it is not a key table and the model invents none.  A hardware interrupt
 * latch/ack is not modelled.
 */
#define A6700_GPIO_BASE       0xF101D000ULL
#define A6700_GPIO_NPORT      19
#define A6700_GPIO_STRIDE     0x1000
#define A6700_GPIO_NPIN       32
#define A6700_GPIO_INT_PORT   17
#define A6700_GPIO_NIRQ       26

#define TYPE_A6700_GPIO "a6700-gpio"
OBJECT_DECLARE_SIMPLE_TYPE(A6700GpioState, A6700_GPIO)

struct A6700GpioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    uint32_t dir[A6700_GPIO_NPORT];
    uint32_t ien[A6700_GPIO_NPORT];
    uint32_t func[A6700_GPIO_NPORT];
    uint32_t out[A6700_GPIO_NPORT];
    uint32_t ext[A6700_GPIO_NPORT];
    qemu_irq irq[A6700_GPIO_NIRQ];
    qemu_irq out_line[A6700_GPIO_NPORT * A6700_GPIO_NPIN];
    char *reset_high;
    uint32_t ext_reset[A6700_GPIO_NPORT];
    bool rdata_logged[A6700_GPIO_NPORT];
    bool doorbell_logged;
};

static uint32_t a6700_gpio_pin_in(A6700GpioState *s, unsigned p)
{
    return (s->out[p] & s->dir[p]) | (s->ext[p] & ~s->dir[p]);
}

static uint32_t *a6700_gpio_bank(A6700GpioState *s, unsigned p, hwaddr o)
{
    switch (o) {
    case 0x00: case 0x04: case 0x08: return &s->dir[p];
    case 0x20: case 0x24: case 0x28: return &s->ien[p];
    case 0x30: case 0x34: case 0x38: return &s->func[p];
    case 0x40: case 0x44: case 0x48: return &s->out[p];
    default:   return NULL;
    }
}

static void a6700_gpio_update_irq(A6700GpioState *s)
{
    uint32_t v = a6700_gpio_pin_in(s, A6700_GPIO_INT_PORT);
    unsigned i;

    for (i = 0; i < 24; i++) {
        qemu_set_irq(s->irq[i], (v >> i) & 1);
    }
    qemu_set_irq(s->irq[24], (v >> 24) & 1);
    qemu_set_irq(s->irq[25], (v >> 25) & 1);
}

/* Report output latch changes on the named "out" lines, then refresh port 17. */
static void a6700_gpio_update(A6700GpioState *s, unsigned p, uint32_t out_before)
{
    uint32_t now = s->out[p];
    uint32_t changed = out_before ^ now;
    unsigned b;

    for (b = 0; changed; b++, changed >>= 1) {
        if (changed & 1) {
            qemu_set_irq(s->out_line[p * A6700_GPIO_NPIN + b],
                         (now >> b) & 1);
        }
    }
    a6700_gpio_update_irq(s);
}

static uint64_t a6700_gpio_read(void *opaque, hwaddr off, unsigned size)
{
    A6700GpioState *s = opaque;
    unsigned p = off / A6700_GPIO_STRIDE;
    hwaddr o = off % A6700_GPIO_STRIDE;
    uint32_t *bank;

    if (p >= A6700_GPIO_NPORT) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-gpio: read +0x%" HWADDR_PRIx
                      " size %u out of range\n", off, size);
        return 0;
    }
    if (o == 0x10) {           /* RDATA */
        uint32_t v = a6700_gpio_pin_in(s, p);

        /*
         * Port 17 alone is polled tens of thousands of times per boot.  Log
         * only the first sample per port per reset; the poll traffic is normal
         * modelled access, not an unimplemented access.
         */
        if (!s->rdata_logged[p]) {
            s->rdata_logged[p] = true;
            qemu_log_mask(LOG_UNIMP, "a6700-gpio%u: first RDATA -> 0x%08x\n",
                          p, v);
        }
        return v;
    }
    bank = a6700_gpio_bank(s, p, o);
    if (bank && (o & 0xf) == 0) {
        return *bank;
    }
    /*
     * Only the documented GPIO offsets are decoded.  Any other offset in the
     * page may belong to the FUSB "usbgpio" alias or an unknown GPIO register:
     * read zero like the a6700-soc catch-all instead of fabricating state.
     */
    return 0;
}

static void a6700_gpio_write(void *opaque, hwaddr off, uint64_t val,
                             unsigned size)
{
    A6700GpioState *s = opaque;
    unsigned p = off / A6700_GPIO_STRIDE;
    hwaddr o = off % A6700_GPIO_STRIDE;
    uint32_t v = (uint32_t)val;
    uint32_t out_before = p < A6700_GPIO_NPORT ? s->out[p] : 0;
    uint32_t *bank;

    if (p >= A6700_GPIO_NPORT) {
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-gpio: write +0x%" HWADDR_PRIx
                      " size %u out of range\n", off, size);
        return;
    }
    if (o == 0x10) {           /* RDATA is read-only */
        qemu_log_mask(LOG_GUEST_ERROR, "a6700-gpio%u: RDATA write 0x%x "
                      "ignored\n", p, v);
        return;
    }
    bank = a6700_gpio_bank(s, p, o);
    if (bank) {
        switch (o & 0xf) {
        case 0x0: *bank = v; break;
        case 0x4: *bank |= v; break;
        case 0x8: *bank &= ~v; break;
        }
        /*
         * [O] pcie-if's doorbell is the P18.9 / P18.8 toggle through the out
         * latch: SET 0xF1030044 or CLR 0xF1030048 with mask 1<<9 (channel 0) or
         * 1<<8 (channel 1) - pcieif-ring-protocol.md §2, table .rodata+0x138
         * (port 0x12, pins 9 and 8). Log only the first toggle so a send
         * attempt is visible without following every message. No GPIO
         * semantics change: the latch is updated above as before.
         */
        if (p == 18 && (o == 0x44 || o == 0x48) && !s->doorbell_logged) {
            unsigned bit = (v & BIT(9)) ? 9 : (v & BIT(8)) ? 8 : 32;

            if (bit != 32) {
                s->doorbell_logged = true;
                qemu_log_mask(LOG_UNIMP, "a6700-gpio18: first P18.%u doorbell "
                              "toggle (pcie-if send attempt)\n", bit);
            }
        }
        a6700_gpio_update(s, p, out_before);
        return;
    }
    /*
     * Ignore non-GPIO offsets: the same page is the FUSB "usbgpio" alias, and
     * an unknown register must not be latched or read back as if it were GPIO.
     */
}

static const MemoryRegionOps a6700_gpio_ops = {
    .read = a6700_gpio_read,
    .write = a6700_gpio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void a6700_gpio_set_ext(void *opaque, int line, int level)
{
    A6700GpioState *s = opaque;
    unsigned p = line / A6700_GPIO_NPIN;
    unsigned b = line % A6700_GPIO_NPIN;

    s->ext[p] = (s->ext[p] & ~(1u << b)) | ((uint32_t)!!level << b);
    a6700_gpio_update(s, p, s->out[p]);
}

static void a6700_gpio_reset(DeviceState *dev)
{
    A6700GpioState *s = A6700_GPIO(dev);
    unsigned i;

    memset(s->dir, 0, sizeof(s->dir));
    memset(s->ien, 0, sizeof(s->ien));
    memset(s->func, 0, sizeof(s->func));
    memset(s->out, 0, sizeof(s->out));
    memset(s->rdata_logged, 0, sizeof(s->rdata_logged));
    s->doorbell_logged = false;
    memcpy(s->ext, s->ext_reset, sizeof(s->ext));
    for (i = 0; i < A6700_GPIO_NPORT * A6700_GPIO_NPIN; i++) {
        qemu_set_irq(s->out_line[i], 0);
    }
    a6700_gpio_update_irq(s);
}

static void a6700_gpio_realize(DeviceState *dev, Error **errp)
{
    A6700GpioState *s = A6700_GPIO(dev);
    const char *p = s->reset_high;

    memset(s->ext_reset, 0, sizeof(s->ext_reset));
    while (p && *p) {
        char *end;
        long port = strtol(p, &end, 10);
        long pin;

        if (*end != '.') {
            error_setg(errp, "reset-high: expected port.pin at '%s'", p);
            return;
        }
        pin = strtol(end + 1, &end, 10);
        if (port < 0 || port >= A6700_GPIO_NPORT || pin < 0 || pin > 31) {
            error_setg(errp, "reset-high: %ld.%ld out of range", port, pin);
            return;
        }
        s->ext_reset[port] |= 1u << pin;
        p = *end == ',' || *end == ':' || *end == ';' ? end + 1 : end;
    }
}

static void a6700_gpio_init(Object *obj)
{
    A6700GpioState *s = A6700_GPIO(obj);
    unsigned i;

    memory_region_init_io(&s->iomem, obj, &a6700_gpio_ops, s, TYPE_A6700_GPIO,
                          A6700_GPIO_NPORT * A6700_GPIO_STRIDE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    for (i = 0; i < A6700_GPIO_NIRQ; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    qdev_init_gpio_in(DEVICE(obj), a6700_gpio_set_ext,
                      A6700_GPIO_NPORT * A6700_GPIO_NPIN);
    qdev_init_gpio_out_named(DEVICE(obj), s->out_line, "out",
                             A6700_GPIO_NPORT * A6700_GPIO_NPIN);
}

static const VMStateDescription vmstate_a6700_gpio = {
    .name = "a6700-gpio",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(dir, A6700GpioState, A6700_GPIO_NPORT),
        VMSTATE_UINT32_ARRAY(ien, A6700GpioState, A6700_GPIO_NPORT),
        VMSTATE_UINT32_ARRAY(func, A6700GpioState, A6700_GPIO_NPORT),
        VMSTATE_UINT32_ARRAY(out, A6700GpioState, A6700_GPIO_NPORT),
        VMSTATE_UINT32_ARRAY(ext, A6700GpioState, A6700_GPIO_NPORT),
        VMSTATE_END_OF_LIST()
    }
};

static const Property a6700_gpio_props[] = {
    DEFINE_PROP_STRING("reset-high", A6700GpioState, reset_high),
};

static void a6700_gpio_class_init(ObjectClass *klass, void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->desc = "Sony a6700 GPIO block (19 ports, opt-in)";
    dc->realize = a6700_gpio_realize;
    dc->vmsd = &vmstate_a6700_gpio;
    device_class_set_props(dc, a6700_gpio_props);
    device_class_set_legacy_reset(dc, a6700_gpio_reset);
}

static const TypeInfo a6700_gpio_type = {
    .name = TYPE_A6700_GPIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700GpioState),
    .instance_init = a6700_gpio_init,
    .class_init = a6700_gpio_class_init,
};

static void a6700_gpio_register(void)
{
    type_register_static(&a6700_gpio_type);
}

type_init(a6700_gpio_register);

static unsigned a6700_gpio_gic_input(unsigned n)
{
    if (n < 24) {
        return (88 + n) - 32;       /* IRQ_GPIO(n) */
    }
    if (n == 24) {
        return 219 - 32;            /* IRQ_GPIO24 */
    }
    return 218 - 32;                /* IRQ_GPIO25 */
}

static DeviceState *a6700_create_gpio(MemoryRegion *sysmem, DeviceState *gic,
                                      const char *reset_high)
{
    DeviceState *dev = qdev_new(TYPE_A6700_GPIO);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);
    unsigned i;

    if (reset_high) {
        qdev_prop_set_string(dev, "reset-high", reset_high);
    }
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map_overlap(sbd, 0, A6700_GPIO_BASE, 1);
    for (i = 0; i < A6700_GPIO_NIRQ; i++) {
        sysbus_connect_irq(sbd, i,
                           qdev_get_gpio_in(gic, a6700_gpio_gic_input(i)));
    }
    return dev;
}

/*
 * emmc.ko (driver v191118p3) starts with CMD13 and its device structure records
 * rca = 1, ocr = 0x40000000: it expects the card to be left in transfer state by the
 * boot loader. Reproduce that hand-off (CMD0, CMD1, CMD2, CMD3 rca=1, CMD7 select).
 */
static void a6700_emmc_cmd(SDBus *bus, uint8_t cmd, uint32_t arg)
{
    SDRequest req = { .cmd = cmd, .arg = arg, .crc = 0 };
    uint8_t resp[16];

    sdbus_do_command(bus, &req, resp);
}

static void a6700_emmc_preinit(SDBus *bus)
{
    a6700_emmc_cmd(bus, 0, 0);
    a6700_emmc_cmd(bus, 1, 0x40FF8080);
    a6700_emmc_cmd(bus, 1, 0x40FF8080);
    a6700_emmc_cmd(bus, 2, 0);
    a6700_emmc_cmd(bus, 3, 1 << 16);
    a6700_emmc_cmd(bus, 7, 1 << 16);
}

static void a6700_emmc_vm_state(void *opaque, bool running, RunState state)
{
    static bool done;

    if (running && !done) {
        done = true;
        a6700_emmc_preinit(opaque);
    }
}

/*
 * The camera's kernel never writes the GIC ITARGETSR of SPIs (the bootloader leaves them routed
 * to CPU0), but QEMU's multi-CPU GIC resets them to 0, so SPIs such as the eMMC SDHCI never
 * reach any CPU (observed: "gic_set_irq irq 208 ... target 0x0"). Route all SPIs to CPU0 once the
 * machine starts (after the device reset).
 */
static void a6700_gic_spi_targets(void *opaque, bool running, RunState state)
{
    GICState *s = opaque;
    unsigned i;

    if (!running) {
        return;
    }
    for (i = GIC_INTERNAL; i < A6700_NUM_IRQS; i++) {
        s->irq_target[i] = 1;
    }
}

typedef struct SonyA6700MachineState {
    MachineState parent_obj;
    bool gpe_execute;
    bool sfifo_complete;
    bool gpe_draw;
    bool hwtimer_irq;
    bool adc_complete;
    bool sysv_clock;
    uint64_t sysv_tick_ns;
    uint16_t adc_released;
    bool gpio_model;
    char *gpio_reset_high;
    bool crypt_window_wait;
    bool cp_stub;
    bool pcie_ep;
    bool pciedma;
} SonyA6700MachineState;

/*
 * Opt-in, fail-closed, read-only stub of the co-processor side of the pcie-if
 * message transport (E9213 follow-up).  The four rings live in AP DRAM at
 * 0x403F80000 + ch*0x40000 + mode*0x20000 (pcie-if.ko 0x7c8 and
 * 0x1fd0-0x1fd8: page = (0x201FC + 2*ch + mode) << 17); each 128 KiB page
 * carries two 7392-byte windows.  This stub does only what has been decoded:
 *
 *  - pulses GPIO P17.4 shortly after start so pcie-if's INTID 92 handler
 *    runs pcieif_snd_init_done ("PCIeIF Trigger from other chip");
 *  - polls the four ring pages (ch 0/1 x mode 0/1; async page 0x403F80000 is
 *    the one pcieif_send_thread publishes to) and, when the observed
 *    (flag +0x3CE8, head +0x2000, tail +0x2004) triple of a page changes,
 *    decodes the request at slot(head) (queue core 0x428/0x5b0: head is the
 *    consumer index, tail the producer index; analysis/cp-stub-desc-decode.md)
 *    and logs it, with a read-only summary of the pending entries.
 *
 * It never answers.  The reply path (head advance, send ack in the low
 * window, reply entry at slot(tail), +0x1CE4/+0x3CE8 words, doorbell) was
 * removed: it rested on the pciedma model copying the AP's own descriptors
 * back into its own ring page, which is a loopback artifact, and it wrote
 * AP-owned words.  The reply path awaits the peer-copy transport model
 * (analysis/cp-peer-copy-design.md).  After the handshake the stub writes
 * nothing to guest memory.  The default machine has no stub and is unchanged.
 */
#define A6700_CP_NPAGES     4

typedef struct A6700CpPage {
    bool seen;              /* a triple was observed at least once */
    uint32_t flag;          /* last observed +0x3CE8 */
    uint32_t head;          /* last observed +0x2000 */
    uint32_t tail;          /* last observed +0x2004 */
    uint32_t dec_head;      /* (head, tail) of the last decoded request */
    uint32_t dec_tail;
    bool decoded;
    unsigned changes;       /* triple changes, for bounded logging */
} A6700CpPage;

typedef struct A6700CpStub {
    QEMUTimer *timer;
    qemu_irq p17_4;
    AddressSpace *as;
    uint64_t start_ns;
    bool handshake_pulsed;
    bool dumped;            /* one-time raw dump of the first request desc */
    A6700CpPage pg[A6700_CP_NPAGES];
    unsigned undecoded_state;   /* attention without a decodable ring state */
    unsigned refused;           /* decoded requests the stub does not answer */
} A6700CpStub;

#define A6700_CP_RING0_PA   0x403F80000ULL
#define A6700_CP_MODE_STEP  0x20000ULL    /* [O] pcie-if.ko 0x7c8, 0x1fd0 */
#define A6700_CP_CH_STEP    0x40000ULL    /* [O] pcie-if.ko 0x7c8, 0x1fd8 */
/*
 * Slot 0 of the high window sits at page+0x2020 = window(0x2000) + off(0)
 * where off(i) already contains the +0x20 base (queue_get_direct: slot =
 * window + 0x20*(((i+1 & 7) - 1) + ((i+1) >> 3)*32 + 1); measured: the first
 * send's descriptor DMA landed at 0x403f82020 with idx=1).  The old value
 * 0x2020 double-added the base and read one slot-entry too high.
 */
#define A6700_CP_HEAD       0x2000
#define A6700_CP_TAIL       0x2004
#define A6700_CP_SLOTS      0x2000
#define A6700_CP_DONE       0x3CE8
#define A6700_CP_UFP_QID    0x912503D0U
#define A6700_CP_UFP_CMD    4U

static uint32_t a6700_cp_off(unsigned i)
{
    return 0x20 + 32 * ((((i + 1) & 7) - 1) + (((i + 1) >> 3) * 32));
}

static void a6700_cp_read(AddressSpace *as, uint64_t pa, void *buf, size_t len)
{
    address_space_rw(as, pa, MEMTXATTRS_UNSPECIFIED, buf, len, false);
}

/*
 * [I] Read-only diagnostic for a refused queue: the decoded {dst,len,src} of
 * the pending entries (head..tail-1, bounded to 16), so the log shows which
 * sends are waiting behind the entry the stub refused.  Reads only.
 */
static void a6700_cp_log_pending(A6700CpStub *s, uint64_t page,
                                 uint32_t head, uint32_t tail)
{
    uint32_t n = (tail + 62 - head) % 62;
    uint32_t i;

    if (n > 16) {
        n = 16;
    }
    for (i = 0; i < n; i++) {
        uint8_t d[32];
        uint32_t idx = (head + i) % 62;
        uint32_t dlen, ddst, dsrc;

        a6700_cp_read(s->as, page + A6700_CP_SLOTS + a6700_cp_off(idx),
                      d, sizeof(d));
        memcpy(&dlen, d + 0x08, 4);
        memcpy(&ddst, d + 0x0c, 4);
        memcpy(&dsrc, d + 0x10, 4);
        error_printf("a6700-cp: pending slot %u (idx %u) PA 0x%" PRIx64
                     ": dst=0x%08x len=%u src=0x%08x\n",
                     i, idx,
                     page + A6700_CP_SLOTS + a6700_cp_off(idx),
                     ddst, dlen, dsrc);
    }
}

/* Observe one page; reads only.  Logs when its (flag, head, tail) changed. */
static void a6700_cp_observe(A6700CpStub *s, unsigned ch, unsigned mode)
{
    A6700CpPage *p = &s->pg[ch * 2 + mode];
    uint64_t page = A6700_CP_RING0_PA + ch * A6700_CP_CH_STEP +
                    mode * A6700_CP_MODE_STEP;
    uint32_t flag, head, tail, len, dst, src;
    uint8_t desc[32];
    uint64_t pa;

    a6700_cp_read(s->as, page + A6700_CP_DONE, &flag, 4);
    a6700_cp_read(s->as, page + A6700_CP_HEAD, &head, 4);
    a6700_cp_read(s->as, page + A6700_CP_TAIL, &tail, 4);
    if (!p->seen && !flag && !head && !tail) {
        return;     /* untouched page: nothing to report */
    }
    if (p->seen && flag == p->flag && head == p->head && tail == p->tail) {
        return;     /* edge-detect: no change since the last look */
    }
    p->seen = true;
    p->flag = flag;
    p->head = head;
    p->tail = tail;
    p->changes++;
    if (p->changes <= 64 || p->changes % 100 == 0) {
        error_printf("a6700-cp: ch %u mode %u PA 0x%" PRIx64
                     " flag=%u head=%u tail=%u (change %u)\n",
                     ch, mode, page, flag, head, tail, p->changes);
    }

    if (head >= 62 || tail >= 62 || (flag && head == tail)) {
        /*
         * [O] Fail closed: attention without a consumable entry, or an index
         * outside 0..61, is not a decoded ring state.
         */
        s->undecoded_state++;
        if (s->undecoded_state == 1 || s->undecoded_state % 100 == 0) {
            error_printf("a6700-cp: undecoded ring state ch %u mode %u"
                         " flag=%u head=%u tail=%u (count %u); no reply\n",
                         ch, mode, flag, head, tail, s->undecoded_state);
        }
        return;
    }
    if (head == tail) {
        return;     /* empty ring, no attention */
    }
    if (p->decoded && p->dec_head == head && p->dec_tail == tail) {
        return;     /* flag-only change for an entry already decoded */
    }
    p->decoded = true;
    p->dec_head = head;
    p->dec_tail = tail;

    /*
     * [O] The queue core (pcie-if.ko 0x428/0x5b0) peeks at slot(head).  The
     * old read of slot(tail) took the next free slot (dst=0 len=0, E9214 §7).
     */
    pa = page + A6700_CP_SLOTS + a6700_cp_off(head);
    a6700_cp_read(s->as, pa, desc, sizeof(desc));
    if (!s->dumped) {
        unsigned b;

        s->dumped = true;
        error_printf("a6700-cp: first request slot PA 0x%" PRIx64
                     " (head=%u tail=%u) raw:", pa, head, tail);
        for (b = 0; b < sizeof(desc); b++) {
            error_printf(" %02x", desc[b]);
        }
        error_printf("\n");
    }
    memcpy(&pa, desc + 0x00, 8);
    memcpy(&len, desc + 0x08, 4);
    memcpy(&dst, desc + 0x0c, 4);
    memcpy(&src, desc + 0x10, 4);

    s->refused++;
    if (dst == A6700_CP_UFP_QID && len == 8 && pa >= 0x400000000ULL &&
        pa < 0x500000000ULL) {
        uint32_t cmd;

        a6700_cp_read(s->as, pa, &cmd, 4);
        if (cmd == A6700_CP_UFP_CMD) {
            error_printf("a6700-cp: cmd-4 request ch %u mode %u (head=%u"
                         " tail=%u src=0x%08x) recognised; reply path awaits"
                         " the peer-copy model, no reply (refused %u)\n",
                         ch, mode, head, tail, src, s->refused);
            return;
        }
    }
    /*
     * [O] Fail closed and stay visible, bounded: the first refusal, each
     * doubling of the count and every 100th one after it.  The pending
     * summary shows what waits behind the refused entry.
     */
    if (s->refused == 1 || s->refused % 100 == 0 ||
        (s->refused & (s->refused - 1)) == 0) {
        error_printf("a6700-cp: unmodelled request dst=0x%08x len=%u "
                     "(ch %u mode %u head=%u tail=%u, refused %u); no reply\n",
                     dst, len, ch, mode, head, tail, s->refused);
        a6700_cp_log_pending(s, page, head, tail);
    }
}

static void a6700_cp_stub_tick(void *opaque)
{
    A6700CpStub *s = opaque;
    uint64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t rel = now - s->start_ns;
    unsigned ch, mode;

    /*
     * The module init samples P17.4 once (4.59 s; the first window starts after pcie-if has registered INTID 92)
     * and its INTID 92 handler also runs pcieif_snd_init_done.  Hold the line
     * high over two short windows rather than for one instant: a zero-length
     * level pulse is not observable by either path.
     */
    if (!s->handshake_pulsed) {
        if (rel >= 5050000000ULL && rel < 5250000000ULL) {
            qemu_set_irq(s->p17_4, 1);
        } else if (rel >= 5250000000ULL && rel < 5450000000ULL) {
            qemu_set_irq(s->p17_4, 0);
        } else if (rel >= 6000000000ULL && rel < 6200000000ULL) {
            qemu_set_irq(s->p17_4, 1);
        } else if (rel >= 6200000000ULL) {
            qemu_set_irq(s->p17_4, 0);
            s->handshake_pulsed = true;
            error_printf("a6700-cp: handshake windows done (P17.4 low)\n");
        }
    }

    for (ch = 0; ch < 2; ch++) {
        for (mode = 0; mode < 2; mode++) {
            a6700_cp_observe(s, ch, mode);
        }
    }
    timer_mod(s->timer, now + (s->handshake_pulsed ? 5 : 1) * 1000000ULL);
}

/*
 * Opt-in PCIe endpoint behind pcie_i (pcie-ep=on).
 *
 * The CP message transport needs one PCI function: pci_ep_cp.ko binds
 * 1556:1100 and its probe calls pcidma_connect(0,1), the only located arming
 * path for channel 0 (pciedma-contract.md §2/§8). That probe is
 * pci_enable_device + pcidma_connect, with no ioremap, and the module's id
 * table masks class and subsystem ids (pci_ep_cp.ko .rodata: 1556, 1100,
 * 0xffffffff, 0xffffffff), so no BAR and no capability beyond the id is used.
 *
 * Two windows, transplanted from the a7c/a7m3 machines
 * (artifacts/a6700-boot/analysis/a7c-pcie-port-reuse.md §3):
 *
 *  - 0xF7000000: DBI/ctrl storage, byte-merge A6700Regs like the rest of the
 *    machine. The guest hand-over writes vendor/device 0x104d:0x911d, class
 *    0x0604, bus numbers 0/1/0xff, command 0x107 and all eight iATU viewports
 *    itself (run-gpio-1/unimp.log:12871-12981); with storage those words read
 *    back, and the CTRL_2 read-back at +0x908 that produces
 *    "outbound iATU is not being enabled" (run-applog-13/uart0.log:189)
 *    returns the enable bit the guest wrote. Only words the guest never writes
 *    are preloaded, below. One word is not plain storage: +0x104 is the
 *    write-1-to-clear error status that dw_plat_pcie_err_clr/err_stat use to
 *    fail a config access (see a6700_regs_write).
 *  - 0xDFFC0000: config window, one static type-0 endpoint at 0000:01:00.0
 *    with no BAR. Every other offset reads zero and ignores writes.
 *  - 0xF11E0000: one PHY page that reports link up, the bit dw_pcie_valid_config
 *    needs before it allows any access below the root bus (see below).
 *
 * No INTA line and no hot-plug slot: enumeration and the probe need no
 * interrupt, and the completion path is the DMA engine's INTID 198.
 */
#define A6700_PCIE_I_DBI_BASE    0xF7000000ULL  /* DT pcie_i ctrlreg [O] */
#define A6700_PCIE_I_DBI_SIZE    0x1000        /* observed registers end at +0x92C [O] */
#define A6700_PCIE_I_CFG_BASE    0xDFFC0000ULL   /* DT pcie_i "config" [O] */
#define A6700_PCIE_I_CFG_SIZE    0x00020000     /* DT size, cfg0 + cfg1 halves [O] */
#define A6700_PCIE_I_CFG_HALF    0x00010000     /* cfg1_base = cfg0_base + half [O] */
/* iATU outbound window, region 1, as dw_pcie_prog_outbound_atu writes it [O]. */
#define A6700_PCIE_I_ATU_VIEWPORT 0x900   /* [O] 0x5fd4: region index */
#define A6700_PCIE_I_ATU_TYPE     0x904   /* [O] 0x606c: 4 = cfg0, 5 = cfg1 */
#define A6700_PCIE_I_ATU_ENABLE   0x908   /* [O] 0x6084: bit 31 enables */
#define A6700_PCIE_I_ATU_BASE_LO  0x90C   /* [O] 0x5fec: cfgX_base low */
#define A6700_PCIE_I_ATU_BASE_HI  0x910   /* [O] 0x6004: cfgX_base high */
#define A6700_PCIE_I_ATU_TARGET   0x918   /* [O] 0x603c: bus<<24|dev<<19|fn<<16 */
#define A6700_PCIE_I_ATU_TARGET_HI 0x91C  /* [O] 0x6050: upper target */

/*
 * Endpoint config space, dwords 0x00..0x3C (pciedma-contract.md §8,
 * a7c-pcie-port-reuse.md §3 item 4). [O] vendor/device from pci_ep_cp.ko's id
 * table and .rodata. [U] the class word: the a7c report has no value, the id
 * table masks class and the probe never reads the field, so it stays 0 instead
 * of a fabricated class. [I] the report's PCIe cap at 0x34 and INTA at 0x3C
 * overlap (a 0x34-aligned PCIe cap would own 0x34..0x47); neither driver walks
 * past the cap id, so the layout follows the report word for word.
 */
static const uint32_t a6700_pcie_ep_cfg[16] = {
    0x11001556,     /* 0x00 vendor 0x1556, device 0x1100 [O pci_ep_cp.ko] */
    0x00100000,     /* 0x04 command 0, status: capabilities list [O report] */
    0x00000000,     /* 0x08 class code/revision [U] */
    0x00000000,     /* 0x0C header type 0x00 (type-0 endpoint), BIST 0 */
    0x00000000,     /* 0x10 BAR0  \                                    */
    0x00000000,     /* 0x14 BAR1   | no BAR is claimed: the probe never   */
    0x00000000,     /* 0x18 BAR2   | ioremaps one and pci_enable_resources  */
    0x00000000,     /* 0x1C BAR3   | then has nothing to enable           */
    0x00000000,     /* 0x20 BAR4   |                                       */
    0x00000000,     /* 0x24 BAR5  /                                       */
    0x00000000,     /* 0x28 cardbus CIS pointer */
    0x00000000,     /* 0x2C subsystem vendor/device ids [O masked by the id table] */
    0x00000000,     /* 0x30 expansion ROM base */
    0x00020010,     /* 0x34 PCIe cap: id 0x10, next 0, version 2, endpoint [O report] */
    0x00000000,     /* 0x38 device capabilities */
    0x00000100,     /* 0x3C INTA: interrupt line 0, pin 1 [O report item 4] */
};

typedef struct A6700PcieEp {
    MemoryRegion mr;
    A6700Regs *dbi;     /* DBI storage, for the iATU window shadow */
    uint32_t unowned;   /* config accesses that are not 0000:01:00.0 */
} A6700PcieEp;

/*
 * Does the config window address 0000:01:00.0?
 *
 * [O] The guest's config accesses are not ECAM. dw_pcie_rd_conf
 * (vmlinux 0xffffff80082c76a8) and dw_pcie_wr_conf (0xffffff80082c7518) put
 * the bus in the iATU target instead of the CPU address, so the only window
 * offset is `where`:
 *
 *  0x76e8  bl   dw_pcie_valid_device.isra.2   link-up gate, dev 0 only
 *  0x7724  b.eq bus->number == pci->root_bus_nr -> dw_pcie_rd_own_conf
 *                                             (DBI, never this window)
 *  0x7730  bl   dw_plat_check_prsnt           0 -> 0xffffffff, no access
 *  0x7784  ubfiz w21, w21, #19, #5            dev  = (devfn >> 3) & 0x1f
 *  0x778c  ubfiz w4, w22, #16, #3             fn   = devfn & 7
 *  0x779c  orr  w4, w4, w0, lsl #24           bus  = bus->number
 *  0x77b8  and  x4, x4, #0xffff0000           target = bus<<24|dev<<19|fn<<16
 *  0x7858  (parent == root bus) type 4, cpu_addr = cfg0_base, size = cfg0_size
 *  0x77a8  (deeper bus)         type 5, cpu_addr = cfg1_base, size = cfg1_size
 *  0x77c4  bl   dw_pcie_prog_outbound_atu     index = 1
 *  0x77d0  add  x0, x19, w24, sxtw            read  = cfgX_va + where
 *  0x77dc  bl   dw_pcie_read                  size = the access size
 *
 * dw_pcie_prog_outbound_atu (0xffffff80082c5f78) writes the DBI ATU window
 * around the viewport register, exactly as A6700Regs stores it:
 *  0x5fd4         0x900 <- index 1 (outbound)       [VIEWPORT]
 *  0x5fec         0x90C <- lower_32(cpu_addr)       [LOWER_BASE]
 *  0x6004         0x910 <- upper_32(cpu_addr)       [UPPER_BASE]
 *  0x6020         0x914 <- cpu_addr + size - 1      [LIMIT]
 *  0x603c         0x918 <- lower_32(pci_addr)       [LOWER_TARGET]
 *  0x6050         0x91C <- upper_32(pci_addr)       [UPPER_TARGET]
 *  0x606c         0x904 <- type 4 (cfg0) / 5 (cfg1) [CR1]
 *  0x6084         0x908 <- 0x80000000               [CR2, enable]
 *  0x608c..0x60b4 5x read of 0x908, bit 31 = accepted
 * The other ATU block (0x60e0: 0x300000 + index*0x200) is only used when
 * pci->iatu_unroll_enabled is set, which dw_pcie_setup_rc derives from
 * DBI+0x900 reading 0xffffffff (0x8570-0x8580); the storage here reads 0,
 * so the DBI window above is what the guest programs.
 *
 * dw_pcie_host_init splits the DT "config" reg (0xDFFC0000+0x20000) in half:
 * cfg0_base 0xDFFC0000 and cfg1_base 0xDFFD0000 (0x7ad0-0x7b20).
 *
 * So a window access belongs to 0000:01:00.0 only while the ATU really holds
 * an outbound cfg transfer for bus 1, dev 0, fn 0 through the matching half.
 * Anything else, including a stale region-0 MEM window, keeps reading 0.
 */
static bool a6700_pcie_ep_owns(A6700PcieEp *s, hwaddr off)
{
    uint32_t viewport, type, ctrl2, base_lo, base_hi, tgt_lo, tgt_hi;
    hwaddr where;

    if (!s->dbi) {
        return false;
    }
    viewport = a6700_regs_word(s->dbi, A6700_PCIE_I_ATU_VIEWPORT);
    type     = a6700_regs_word(s->dbi, A6700_PCIE_I_ATU_TYPE);
    ctrl2    = a6700_regs_word(s->dbi, A6700_PCIE_I_ATU_ENABLE);
    base_lo  = a6700_regs_word(s->dbi, A6700_PCIE_I_ATU_BASE_LO);
    base_hi  = a6700_regs_word(s->dbi, A6700_PCIE_I_ATU_BASE_HI);
    tgt_lo   = a6700_regs_word(s->dbi, A6700_PCIE_I_ATU_TARGET);
    tgt_hi   = a6700_regs_word(s->dbi, A6700_PCIE_I_ATU_TARGET_HI);

    /* [O] 0x900 = PCIE_ATU_REGION_OUTBOUND | 1, 0x908 bit 31 = enabled. */
    if (viewport != 1 || !(ctrl2 & BIT(31))) {
        return false;
    }
    /* [O] 0x918 = bus<<24 | dev<<19 | fn<<16 must name bus 1, dev 0, fn 0. */
    if (tgt_lo != 0x01000000 || tgt_hi != 0) {
        return false;
    }
    /* [O] type 4 pairs with cfg0_base, type 5 with cfg1_base. */
    if (type == 4) {
        if (base_lo != (uint32_t)A6700_PCIE_I_CFG_BASE || base_hi != 0) {
            return false;
        }
        where = off;
    } else if (type == 5) {
        if (base_lo != (uint32_t)(A6700_PCIE_I_CFG_BASE +
                                  A6700_PCIE_I_CFG_HALF) || base_hi != 0) {
            return false;
        }
        if (off < A6700_PCIE_I_CFG_HALF) {
            return false;
        }
        where = off - A6700_PCIE_I_CFG_HALF;
    } else {
        return false;
    }
    /* [O] `where` is the 0..0xFFF config dword offset inside one function. */
    return where < 0x1000;
}

static uint64_t a6700_pcie_cfg_read(void *opaque, hwaddr off, unsigned size)
{
    A6700PcieEp *s = opaque;
    hwaddr reg = off & 0xFFF;
    uint32_t v = 0;

    if (a6700_pcie_ep_owns(s, off)) {
        /* Words above the 0x40-byte type-0 header are unimplemented: read 0. */
        if (reg < 0x40) {
            v = a6700_pcie_ep_cfg[reg >> 2];
        }
    } else {
        /*
         * [O] Fail closed and stay visible: log the first access that the ATU
         * does not attribute to 0000:01:00.0, then every 1000th, so a scan
         * that keeps probing empty slots cannot hide behind one line.
         */
        s->unowned++;
        if (s->unowned == 1 || s->unowned % 1000 == 0) {
            error_printf("a6700-pcie-ep: config read +0x%x is no modelled "
                         "device (count %u); reads 0\n",
                         (unsigned)off, s->unowned);
        }
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a6700_pcie_cfg_write(void *opaque, hwaddr off, uint64_t val,
                                 unsigned size)
{
    A6700PcieEp *s = opaque;

    /*
     * The header is static: no command, BAR or capability write changes it,
     * which is exactly what "no BAR" means for this endpoint.
     */
    (void)val;
    (void)size;
    if (!a6700_pcie_ep_owns(s, off)) {
        s->unowned++;
        if (s->unowned == 1 || s->unowned % 1000 == 0) {
            error_printf("a6700-pcie-ep: config write +0x%x is no modelled "
                         "device (count %u); ignored\n",
                         (unsigned)off, s->unowned);
        }
    }
}

static const MemoryRegionOps a6700_pcie_cfg_ops = {
    .read = a6700_pcie_cfg_read,
    .write = a6700_pcie_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * The PCIe PHY page behind the driver's link-up callback. Sony's
 * dw_plat_pcie_linkup reads PHY+0x201B8 and returns bit 1
 * (vmlinux 0xffffff80082c9330: readl through the PHY base at pci+0x160, then
 * ubfx #1); the same PHY base is what the boot's 0xF11E0xxx accesses go to.
 * dw_pcie_valid_config refuses every bus other than the root bus while
 * dw_pcie_link_up is false (vmlinux 0xffffff80082c74b0), so without this bit
 * the endpoint on bus 1 can never be read.
 *
 * This page changes exactly one dword compared with the a6700-soc catch-all:
 * every other PHY offset still reads zero and every write is still dropped, so
 * no other PHY behaviour is claimed. Link-up alone says nothing about training,
 * width or speed.
 */
#define A6700_PCIE_I_PHY_BASE    0xF11E0000ULL  /* PHY 0xF11C0000 + 0x20000 [O] */
#define A6700_PCIE_I_PHY_SIZE    0x1000
#define A6700_PCIE_I_PHY_LINKUP  0x1B8     /* PHY+0x201B8, bit 1 = link up [O] */

static uint64_t a6700_pcie_phy_read(void *opaque, hwaddr off, unsigned size)
{
    uint32_t v = (off & ~3ULL) == A6700_PCIE_I_PHY_LINKUP ? BIT(1) : 0;

    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a6700_pcie_phy_write(void *opaque, hwaddr off, uint64_t val,
                                 unsigned size)
{
    /* No PHY write is modelled; the catch-all drop is kept. */
}

static const MemoryRegionOps a6700_pcie_phy_ops = {
    .read = a6700_pcie_phy_read,
    .write = a6700_pcie_phy_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void a6700_create_pcie_ep(MemoryRegion *sysmem)
{
    A6700PcieEp *s = g_new0(A6700PcieEp, 1);
    A6700Regs *dbi = a6700_create_regs(sysmem, "a6700-pcie-i-dbi",
                                       A6700_PCIE_I_DBI_BASE,
                                       A6700_PCIE_I_DBI_SIZE, false);

    /*
     * Preload only what the guest never writes. The guest itself writes
     * vendor/device, class, revision, bus numbers, command and the iATU
     * viewports through this window (a7c-pcie-port-reuse.md §2), so those
     * words keep their storage semantics.
     */
    dbi->r[0x0C / 4] = 0x00010000;      /* header type 1: PCI-PCI bridge [O a7c:1412] */
    dbi->r[0x34 / 4] = 0x70;            /* capabilities pointer [O a7c:1413] */
    dbi->r[0x70 / 4] = 0x01420010;      /* PCIe cap v2, root port [O a7c:1423] */
    dbi->r[0x74 / 4] = 0x00008000;      /* device cap: role-based err report [O a7c:1434] */
    dbi->r[0x7C / 4] = 0x00100011;      /* link cap: 2.5 GT/s x1, DLL report [O a7c:1435] */
    dbi->r[0x80 / 4] = 0x20110000;      /* link status: x1 2.5 GT/s, DLL active [O a7c:1436] */
    /*
     * Link-up gates bus-1 config: dw_pcie_valid_config refuses every bus other
     * than the root bus while the link is down (vmlinux 0xffffff80082c74b0 ->
     * dw_pcie_link_up). The a7c machines force the equivalent bit on read
     * (sony_a7c.c:1548); here the DBI word the guest never writes is preloaded
     * for the generic dw_pcie_link_up fallback (PHY debug R1, bit 4:
     * (val & 0x20000010) == 0x10, vmlinux 0xffffff80082c6788), and the PHY page
     * carries the bit Sony's dw_plat_pcie_linkup reads [O].
     */
    dbi->r[0x72C / 4] = 0x10;           /* PHY debug R1 bit 4: link up [O] */

    s->dbi = dbi;
    memory_region_init_io(&s->mr, NULL, &a6700_pcie_cfg_ops, s,
                          "a6700-pcie-i-cfg", A6700_PCIE_I_CFG_SIZE);
    memory_region_add_subregion_overlap(sysmem, A6700_PCIE_I_CFG_BASE,
                                        &s->mr, 1);
    {
        MemoryRegion *phy = g_new(MemoryRegion, 1);

        memory_region_init_io(phy, NULL, &a6700_pcie_phy_ops, NULL,
                              "a6700-pcie-i-phy", A6700_PCIE_I_PHY_SIZE);
        memory_region_add_subregion_overlap(sysmem, A6700_PCIE_I_PHY_BASE,
                                            phy, 1);
    }
    error_printf("a6700-pcie-ep: 1556:1100 at 0000:01:00.0 (no BAR, no IRQ)\n");
}

/*
 * Opt-in pcidma channel-0 engine (pciedma=on, requires pcie-ep=on).
 *
 * Register contract from pciedma-contract.md §4/§5/§8. Only the bank A/B issue
 * registers 0x010/0x030 start work: they are the last writes of dma_start
 * (kick[q], slot fields, issue = q), so the slot is complete when they land.
 * The engine copies synchronously in the write handler; its only consumer today
 * is pcie-if's send path, which then waits for the DMA callback.
 *
 * Fail closed: a segment outside guest DRAM, an unknown command or an unknown
 * segment kind copies nothing and raises the error bit 16+q instead of bit q, so
 * the driver sees status -1 rather than a fabricated success; an issue value
 * that is not a queue index is only logged and programs nothing. Undecoded
 * offsets are logged once and ignored.
 */
#define A6700_PCIEDMA_BASE       0xF7380000ULL  /* pcie_dmacs ch0 +0x1248 [O] */
#define A6700_PCIEDMA_SIZE       0x1000        /* one channel block, contract §8 [O] */
#define A6700_PCIEDMA_INTID      198            /* DT pcie_i <0 0xa6 4> [O] */
#define A6700_PCIEDMA_GIC_INPUT  (A6700_PCIEDMA_INTID - 32)

#define A6700_PCIEDMA_ENABLE_A   0x00C   /* IRQ enable latch, bank A [O] */
#define A6700_PCIEDMA_ENABLE_B   0x02C   /* IRQ enable latch, bank B [O] */
#define A6700_PCIEDMA_ISSUE_A    0x010   /* issue/select = queue index [O] */
#define A6700_PCIEDMA_ISSUE_B    0x030   /* same, bank B [O] */
#define A6700_PCIEDMA_STATUS_A   0x04C   /* latched done 0..7 / error 16..23 [O] */
#define A6700_PCIEDMA_STATUS_B   0x0A0   /* same, bank B [O] */
#define A6700_PCIEDMA_ACK_A      0x058   /* per-bit W1C ack [O] */
#define A6700_PCIEDMA_ACK_B      0x0AC   /* same, bank B [O] */
#define A6700_PCIEDMA_KICK_A     0x128   /* +4q, written first, no effect [O] */
#define A6700_PCIEDMA_KICK_B     0x168   /* +4q, bank B [O] */
#define A6700_PCIEDMA_ARM_A      0x090   /* host_cb writes 0x00FF0000 [O] */
#define A6700_PCIEDMA_ARM_B      0x0C4   /* host_cb writes 0x00FF0000, bank B [O] */
#define A6700_PCIEDMA_DROP_A     0x054   /* intr0 writes 0xffffffff [O] */
#define A6700_PCIEDMA_DROP_B     0x0A8   /* same, bank B [O] */
#define A6700_PCIEDMA_SLOT_A(q)  (0x200 + 0x200 * (q))   /* slot RAM, bank A [O] */
#define A6700_PCIEDMA_SLOT_B(q)  (0x300 + 0x200 * (q))   /* slot RAM, bank B [O] */
#define A6700_PCIEDMA_SLOT_WORDS (0x24 / 4)  /* command slot, 0x24 bytes [O] */
#define A6700_PCIEDMA_CMD_COPY   0x008   /* slot +0x00: plain copy [O] */
#define A6700_PCIEDMA_CMD_LIST   0x300   /* slot +0x00: run command list [O] */
#define A6700_PCIEDMA_KIND_COPY  1       /* list entry +0x00 [O] */
#define A6700_PCIEDMA_KIND_CONST 9       /* const/flag publish, driver writes it
                                          * after the segment loop (analyzed
                                          * 0x104128 mov w1,#9; str w1,[x5]);
                                          * the live list dump shows entry 2
                                          * {kind 9, len 4, ring+0x1CE0 ->
                                          * ring+0x3CE8}, the request-publish
                                          * copy of pcieif-ring-protocol.md
                                          * section 2 [O] */
#define A6700_PCIEDMA_KIND_END   6       /* list terminator [O] */
#define A6700_PCIEDMA_LIST_MAX   4       /* 0x60 bytes / 0x18 [O contract §8] */
#define A6700_PCIEDMA_LIST_ENTRY 0x18    /* kind, len, src lo/hi, dst lo/hi [O] */
/*
 * [O] pcie-if rejects payload lengths above 0x100000 (pcieif-ring-protocol.md
 * §3); the same bound keeps a bogus descriptor from spinning a synchronous
 * copy far past the ring payloads this engine serves today.
 */
#define A6700_PCIEDMA_MAX_COPY   0x100000

typedef struct A6700Pciedma {
    MemoryRegion mr;
    qemu_irq irq;
    uint32_t *r;            /* register and slot RAM, 0x1000 bytes */
    uint32_t status[2];     /* latched 0x04C (bank A) / 0x0A0 (bank B) */
    uint64_t ram_base;
    uint64_t ram_size;
    bool bad_logged;        /* first refused command */
    bool copy_logged;       /* first successful segment copy */
    uint32_t undecoded;     /* writes outside the decoded register map */
    /*
     * Diagnostic counters (no semantics): a retry loop around a refused or
     * successful command is a primary stall signature, so the first few
     * occurrences of every event class are logged instead of only the first.
     */
    uint32_t bad_count;
    uint32_t issue_count;
    uint32_t write_count;
    bool enable_logged[2];
} A6700Pciedma;

static bool a6700_pciedma_in_ram(A6700Pciedma *s, uint64_t pa, uint32_t len)
{
    return pa >= s->ram_base && len <= s->ram_size &&
           pa - s->ram_base <= s->ram_size - len;
}

static uint32_t a6700_pciedma_ld32(uint64_t pa)
{
    uint8_t b[4];

    address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                     b, sizeof(b), false);
    return (uint32_t)b[0] | ((uint32_t)b[1] << 8) |
           ((uint32_t)b[2] << 16) | ((uint32_t)b[3] << 24);
}

static uint64_t a6700_pciedma_ld64(uint64_t pa)
{
    return a6700_pciedma_ld32(pa) | ((uint64_t)a6700_pciedma_ld32(pa + 4) << 32);
}

static uint32_t a6700_pciedma_word(A6700Pciedma *s, hwaddr off)
{
    return off + 4 <= A6700_PCIEDMA_SIZE ? s->r[off >> 2] : 0;
}

/*
 * 64-bit read from the model's own register/slot file.  ld32/ld64 above read
 * GUEST DRAM by physical address (the command list); the slot fields live in
 * the register file and must be read here instead - reading them with ld64
 * produced list/src/dst = 0 from guest PA 0x21C and silently failed every
 * transfer (measured run-cp-ep-8 + run-arg-12).
 */
static uint64_t a6700_pciedma_reg64(A6700Pciedma *s, hwaddr off)
{
    return ((uint64_t)a6700_pciedma_word(s, off + 4) << 32) |
           a6700_pciedma_word(s, off);
}

static void a6700_pciedma_copy(uint64_t src, uint64_t dst, uint32_t len)
{
    uint8_t buf[512];
    uint32_t done = 0;

    while (done < len) {
        uint32_t n = MIN(len - done, (uint32_t)sizeof(buf));

        address_space_rw(&address_space_memory, src + done,
                         MEMTXATTRS_UNSPECIFIED, buf, n, false);
        address_space_rw(&address_space_memory, dst + done,
                         MEMTXATTRS_UNSPECIFIED, buf, n, true);
        done += n;
    }
}

static void a6700_pciedma_update_irq(A6700Pciedma *s)
{
    uint32_t pend = (s->status[0] & s->r[A6700_PCIEDMA_ENABLE_A >> 2]) |
                    (s->status[1] & s->r[A6700_PCIEDMA_ENABLE_B >> 2]);

    qemu_set_irq(s->irq, pend != 0);
}

static void a6700_pciedma_bad(A6700Pciedma *s, const char *what, uint64_t a,
                              uint64_t b, uint32_t len)
{
    s->bad_count++;
    if (s->bad_count <= 16 || s->bad_count % 1000 == 0) {
        error_printf("a6700-pciedma: %s (src=0x%" PRIx64 " dst=0x%" PRIx64
                     " len=0x%x, count %u); error bit set, no copy\n",
                     what, a, b, len, s->bad_count);
    }
}

/* Returns true when the segment was copied, false when it was rejected. */
static bool a6700_pciedma_segment(A6700Pciedma *s, unsigned q, uint32_t kind,
                                  uint32_t len, uint64_t src, uint64_t dst)
{
    if (kind != A6700_PCIEDMA_KIND_COPY && kind != A6700_PCIEDMA_KIND_CONST) {
        a6700_pciedma_bad(s, "unknown segment kind", src, dst, len);
        return false;
    }
    if (len > A6700_PCIEDMA_MAX_COPY || !a6700_pciedma_in_ram(s, src, len) ||
        !a6700_pciedma_in_ram(s, dst, len)) {
        a6700_pciedma_bad(s, "segment outside guest DRAM", src, dst, len);
        return false;
    }
    a6700_pciedma_copy(src, dst, len);
    /*
     * [O] Positive gate marker: the first segment the transport really moved
     * says the ring DMA path is live, which the refusal lines cannot show.
     */
    if (!s->copy_logged) {
        s->copy_logged = true;
        error_printf("a6700-pciedma: first copy q=%u len=%u src=%" PRIx64
                     " dst=%" PRIx64 "\n", q, len, src, dst);
    }
    return true;
}

static void a6700_pciedma_issue(A6700Pciedma *s, unsigned bank, uint32_t q)
{
    hwaddr base;
    uint32_t cmd;
    bool ok = true;

    if (q > 7) {
        /* [O] contract §4: the issue value is the queue index 0..7. */
        if (!s->bad_logged) {
            s->bad_logged = true;
            error_printf("a6700-pciedma: issue value 0x%x is not a queue index; "
                         "nothing programmed\n", q);
        }
        return;
    }
    base = bank ? A6700_PCIEDMA_SLOT_B(q) : A6700_PCIEDMA_SLOT_A(q);
    if (base + A6700_PCIEDMA_SLOT_WORDS * 4 > A6700_PCIEDMA_SIZE) {
        /* Slot RAM beyond the modelled 0x1000 window is not decoded. */
        a6700_pciedma_bad(s, "slot outside the modelled register window",
                          base, 0, 0);
        s->status[bank] |= BIT(16 + q);
        a6700_pciedma_update_irq(s);
        return;
    }
    /* [O] contract §4: the completion handler owns and clears bit 3. */
    cmd = a6700_pciedma_word(s, base) & ~BIT(3);
    if (cmd == A6700_PCIEDMA_CMD_COPY) {
        uint32_t len = a6700_pciedma_word(s, base + 0x08);
        uint64_t src = a6700_pciedma_reg64(s, base + 0x0C);
        uint64_t dst = a6700_pciedma_reg64(s, base + 0x14);

        ok = a6700_pciedma_segment(s, q, A6700_PCIEDMA_KIND_COPY, len, src, dst);
    } else if (cmd == A6700_PCIEDMA_CMD_LIST) {
        uint64_t list = a6700_pciedma_reg64(s, base + 0x1C);
        unsigned i;

        if (!a6700_pciedma_in_ram(s, list, A6700_PCIEDMA_LIST_ENTRY *
                                  A6700_PCIEDMA_LIST_MAX)) {
            /*
             * [I] Diagnostic (bounded): the full slot as the model sees it at
             * the trigger, plus the last writes that reached the device, so a
             * trigger-order mismatch is visible in one model.log line.
             */
            if (s->bad_count <= 16 || s->bad_count % 1000 == 0) {
                error_printf("a6700-pciedma: slot q=%u cmd=0x%x list=0x%"
                             PRIx64 " len=0x%x src=0x%" PRIx64
                             " dst=0x%" PRIx64 "\n", q, cmd, list,
                             a6700_pciedma_word(s, base + 0x08),
                             a6700_pciedma_reg64(s, base + 0x0C),
                             a6700_pciedma_reg64(s, base + 0x14));
            }
            a6700_pciedma_bad(s, "command list outside guest DRAM",
                              list, 0, 0);
            ok = false;
        } else {
            /*
             * [I] Diagnostic (once): the raw command-list bytes, so the
             * entry layout the guest actually wrote is decodable from
             * model.log without another probe run.
             */
            if (!s->copy_logged && s->issue_count <= 16) {
                unsigned b;
                char hexdump[96 / 2 * 5 + 1];

                for (b = 0; b < 96 / 4; b++) {
                    snprintf(hexdump + b * 5, 6, "%04x ",
                             a6700_pciedma_ld32(list + b * 4));
                }
                error_printf("a6700-pciedma: list at 0x%" PRIx64 ": %s\n",
                             list, hexdump);
            }
            for (i = 0; i < A6700_PCIEDMA_LIST_MAX; i++) {
                uint64_t e = list + (uint64_t)i * A6700_PCIEDMA_LIST_ENTRY;
                uint32_t kind = a6700_pciedma_ld32(e);
                uint32_t len = a6700_pciedma_ld32(e + 0x04);
                uint64_t src = a6700_pciedma_ld64(e + 0x08);
                uint64_t dst = a6700_pciedma_ld64(e + 0x10);

                if (kind == A6700_PCIEDMA_KIND_END) {
                    break;
                }
                if (!a6700_pciedma_segment(s, q, kind, len, src, dst)) {
                    ok = false;
                    break;
                }
            }
        }
    } else {
        a6700_pciedma_bad(s, "unknown slot command", 0, 0, cmd);
        ok = false;
    }
    s->status[bank] |= ok ? BIT(q) : BIT(16 + q);
    a6700_pciedma_update_irq(s);
}

static uint64_t a6700_pciedma_read(void *opaque, hwaddr off, unsigned size)
{
    A6700Pciedma *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = 0;

    if (word == A6700_PCIEDMA_STATUS_A) {
        v = s->status[0];
    } else if (word == A6700_PCIEDMA_STATUS_B) {
        v = s->status[1];
    } else if (word == A6700_PCIEDMA_ENABLE_A || word == A6700_PCIEDMA_ENABLE_B ||
               word == A6700_PCIEDMA_ISSUE_A || word == A6700_PCIEDMA_ISSUE_B ||
               word == A6700_PCIEDMA_ARM_A || word == A6700_PCIEDMA_ARM_B ||
               (word >= A6700_PCIEDMA_SLOT_A(0) && word < A6700_PCIEDMA_SIZE)) {
        v = a6700_pciedma_word(s, word);
    }
    /* Everything else, including the 0x05C/0x0B4/0x0B8 error detail, reads 0. */
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a6700_pciedma_write(void *opaque, hwaddr off, uint64_t val,
                                unsigned size)
{
    A6700Pciedma *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v;

    /*
     * [I] Diagnostic (bounded): the first 48 writes with offset and value,
     * so the guest's program choreography around the issue write is visible
     * in model.log and a trigger-order mismatch is provable.
     */
    s->write_count++;
    if (s->write_count <= 48) {
        error_printf("a6700-pciedma: write +0x%03x <- 0x%08x (n=%u)\n",
                     (unsigned)word, (uint32_t)val, s->write_count);
    }

    if (size != 4) {
        unsigned shift = (off & 3) * 8;
        uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;

        v = (a6700_pciedma_word(s, word) & ~mask) |
            (((uint32_t)val << shift) & mask);
    } else {
        v = (uint32_t)val;
    }

    if (word == A6700_PCIEDMA_ENABLE_A || word == A6700_PCIEDMA_ENABLE_B) {
        unsigned bank = word == A6700_PCIEDMA_ENABLE_B;

        s->r[word >> 2] = v;
        if (!s->enable_logged[bank]) {
            s->enable_logged[bank] = true;
            error_printf("a6700-pciedma: IRQ enable bank %c <- 0x%x "
                         "(completions can now raise INTID 198)\n",
                         bank ? 'B' : 'A', v);
        }
        a6700_pciedma_update_irq(s);
    } else if (word == A6700_PCIEDMA_ISSUE_A ||
               word == A6700_PCIEDMA_ISSUE_B) {
        s->r[word >> 2] = v;
        s->issue_count++;
        if (s->issue_count <= 16 || s->issue_count % 1000 == 0) {
            error_printf("a6700-pciedma: issue bank %c <- q=%u (count %u)\n",
                         word == A6700_PCIEDMA_ISSUE_B ? 'B' : 'A',
                         (unsigned)(v & 0xff), s->issue_count);
        }
        a6700_pciedma_issue(s, word == A6700_PCIEDMA_ISSUE_B, v);
    } else if (word == A6700_PCIEDMA_ACK_A) {
        s->status[0] &= ~v;
        a6700_pciedma_update_irq(s);
    } else if (word == A6700_PCIEDMA_ACK_B) {
        s->status[1] &= ~v;
        a6700_pciedma_update_irq(s);
    } else if (word == A6700_PCIEDMA_STATUS_A || word == A6700_PCIEDMA_STATUS_B) {
        /* status is read-only */
    } else if (word == A6700_PCIEDMA_DROP_A || word == A6700_PCIEDMA_DROP_B) {
        /*
         * [O] pcidma_intr0 writes 0xFFFFFFFF here before waking the thread and
         * pcidma_intr writes 0 at the end; the latch in 0x04C/0x0A0 must survive
         * both, or the threaded handler returns without calling the callback.
         */
    } else if (word == A6700_PCIEDMA_ARM_A || word == A6700_PCIEDMA_ARM_B) {
        s->r[word >> 2] = v;
    } else if ((word >= A6700_PCIEDMA_KICK_A && word < A6700_PCIEDMA_KICK_A + 32) ||
               (word >= A6700_PCIEDMA_KICK_B && word < A6700_PCIEDMA_KICK_B + 32)) {
        /* per-queue kick: stored nowhere, the issue write is the only trigger */
    } else if (word >= A6700_PCIEDMA_SLOT_A(0) && word < A6700_PCIEDMA_SIZE) {
        s->r[word >> 2] = v;
    } else {
        /*
         * [O] Fail closed and stay visible: the first undecoded write and every
         * 1000th after it, so a register the engine keeps poking is not hidden
         * by a single line.
         */
        s->undecoded++;
        if (s->undecoded == 1 || s->undecoded % 1000 == 0) {
            error_printf("a6700-pciedma: undecoded write +0x%x <- 0x%x ignored "
                         "(count %u)\n", (unsigned)word, v, s->undecoded);
        }
    }
}

static const MemoryRegionOps a6700_pciedma_ops = {
    .read = a6700_pciedma_read,
    .write = a6700_pciedma_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void a6700_create_pciedma(MemoryRegion *sysmem, DeviceState *gic,
                                 uint64_t ram_size)
{
    A6700Pciedma *s = g_new0(A6700Pciedma, 1);

    s->r = g_new0(uint32_t, A6700_PCIEDMA_SIZE / 4);
    s->ram_base = A6700_RAM_BASE;
    s->ram_size = ram_size;
    s->irq = qdev_get_gpio_in(gic, A6700_PCIEDMA_GIC_INPUT);
    memory_region_init_io(&s->mr, NULL, &a6700_pciedma_ops, s,
                          "a6700-pciedma", A6700_PCIEDMA_SIZE);
    memory_region_add_subregion_overlap(sysmem, A6700_PCIEDMA_BASE, &s->mr, 2);
    error_printf("a6700-pciedma: channel 0 at 0xF7380000, INTID %u, "
                 "DRAM 0x%" PRIx64 "+0x%" PRIx64 "\n",
                 A6700_PCIEDMA_INTID, s->ram_base, s->ram_size);
}

static bool sony_a6700_get_gpe_execute(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->gpe_execute;
}

static void sony_a6700_set_gpe_execute(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->gpe_execute = value;
}

static bool sony_a6700_get_sfifo_complete(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->sfifo_complete;
}

static void sony_a6700_set_sfifo_complete(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->sfifo_complete = value;
}

static bool sony_a6700_get_gpe_draw(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->gpe_draw;
}

static void sony_a6700_set_gpe_draw(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->gpe_draw = value;
}

static bool sony_a6700_get_hwtimer_irq(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->hwtimer_irq;
}

static void sony_a6700_set_hwtimer_irq(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->hwtimer_irq = value;
}

static bool sony_a6700_get_adc_complete(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->adc_complete;
}

static void sony_a6700_set_adc_complete(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->adc_complete = value;
}

static bool sony_a6700_get_sysv_clock(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->sysv_clock;
}

static void sony_a6700_set_sysv_clock(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->sysv_clock = value;
}

static void sony_a6700_get_sysv_tick_ns(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;
    uint64_t value = s->sysv_tick_ns;

    if (!value) {
        value = A6700_SYSV_TICK_NS_DEFAULT;
    }
    visit_type_uint64(v, name, &value, errp);
}

static void sony_a6700_set_sysv_tick_ns(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;
    uint64_t value;

    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }
    if (value == 0) {
        error_setg(errp, "sysv-tick-ns must be non-zero");
        return;
    }
    s->sysv_tick_ns = value;
}

static void sony_a6700_get_adc_released(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;
    uint16_t value = s->adc_released;

    visit_type_uint16(v, name, &value, errp);
}

static void sony_a6700_set_adc_released(Object *obj, Visitor *v,
                                        const char *name, void *opaque,
                                        Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;
    uint16_t value;

    if (visit_type_uint16(v, name, &value, errp)) {
        s->adc_released = value;
    }
}

static bool sony_a6700_get_gpio_model(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->gpio_model;
}

static void sony_a6700_set_gpio_model(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->gpio_model = value;
}

static char *sony_a6700_get_gpio_reset_high(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return g_strdup(s->gpio_reset_high);
}

static void sony_a6700_set_gpio_reset_high(Object *obj, const char *value,
                                           Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    g_free(s->gpio_reset_high);
    s->gpio_reset_high = g_strdup(value);
}

static bool sony_a6700_get_cp_stub(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->cp_stub;
}

static void sony_a6700_set_cp_stub(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->cp_stub = value;
}

static bool sony_a6700_get_crypt_window_wait(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->crypt_window_wait;
}

static void sony_a6700_set_crypt_window_wait(Object *obj, bool value,
                                             Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->crypt_window_wait = value;
}

static bool sony_a6700_get_pcie_ep(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->pcie_ep;
}

static void sony_a6700_set_pcie_ep(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->pcie_ep = value;
}

static bool sony_a6700_get_pciedma(Object *obj, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    return s->pciedma;
}

static void sony_a6700_set_pciedma(Object *obj, bool value, Error **errp)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->pciedma = value;
}

static void sony_a6700_instance_init(Object *obj)
{
    SonyA6700MachineState *s = (SonyA6700MachineState *)obj;

    s->adc_released = A6700_ADC_RELEASED;
}

static void sony_a6700_init(MachineState *machine)
{
    SonyA6700MachineState *ms = (SonyA6700MachineState *)machine;
    MemoryRegion *sysmem = get_system_memory();
    unsigned ncpus = machine->smp.cpus;
    DeviceState *gic;
    SysBusDevice *gicbus;
    A6700CryptWindow *crypt_window = NULL;
    unsigned i;

    memory_region_add_subregion(sysmem, A6700_RAM_BASE, machine->ram);

    gic = qdev_new(gic_class_name());
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", ncpus);
    qdev_prop_set_uint32(gic, "num-irq", A6700_NUM_IRQS);
    qdev_prop_set_bit(gic, "has-security-extensions", true);
    gicbus = SYS_BUS_DEVICE(gic);
    sysbus_realize_and_unref(gicbus, &error_fatal);
    sysbus_mmio_map(gicbus, 0, A6700_GIC_DIST);
    sysbus_mmio_map(gicbus, 1, A6700_GIC_CPU);
    if (ncpus > 1) {
        qemu_add_vm_change_state_handler(a6700_gic_spi_targets, ARM_GIC_COMMON(gic));
    }

    for (i = 0; i < ncpus; i++) {
        Object *cpuobj = object_new(machine->cpu_type);
        DeviceState *cpudev = DEVICE(cpuobj);
        int ppibase = A6700_NUM_SPI + i * GIC_INTERNAL + GIC_NR_SGIS;

        object_property_set_int(cpuobj, "mp-affinity", i, &error_abort);
        object_property_set_link(cpuobj, "memory", OBJECT(sysmem), &error_abort);
        object_property_set_bool(cpuobj, "has_el3", true, &error_abort);
        object_property_set_bool(cpuobj, "has_el2", true, &error_abort);
        object_property_set_int(cpuobj, "cntfrq", 2000000, &error_abort);
        qdev_realize_and_unref(cpudev, NULL, &error_fatal);

        sysbus_connect_irq(gicbus, i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbus, i + ncpus, qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
        qdev_connect_gpio_out(cpudev, GTIMER_PHYS,
                              qdev_get_gpio_in(gic, ppibase + PPI_TIMER_NS_EL1));
        qdev_connect_gpio_out(cpudev, GTIMER_VIRT,
                              qdev_get_gpio_in(gic, ppibase + PPI_TIMER_VIRT));
        qdev_connect_gpio_out(cpudev, GTIMER_HYP,
                              qdev_get_gpio_in(gic, ppibase + PPI_TIMER_NS_EL2));
        qdev_connect_gpio_out(cpudev, GTIMER_SEC,
                              qdev_get_gpio_in(gic, ppibase + PPI_TIMER_S_EL1));
    }

    /* Unmodelled SoC windows: low priority, read as zero, every access logged. */
    create_unimplemented_device("a6700-soc", 0xF0000000, 0x02000000);
    create_unimplemented_device("a6700-fe", 0xFE000000, 0x01000000);
    /*
     * 0xF2000000..0xF5FFFFFF was unmapped, so libgpe.so DrawCompGpe1_core0 (im.elf, via a
     * /dev/mem mapping of 0xF3400080 size 0x900) took a synchronous external abort on its
     * first store of 0x15 to 0xF3400280 (clock/reset block; same addresses as CXD90045's
     * 0xF3400000 block). Same policy as a6700-soc: read as zero, every access logged.
     */
    create_unimplemented_device("a6700-f2", 0xF2000000, 0x04000000);
    if (ms->sysv_clock) {
        uint64_t tick_ns = ms->sysv_tick_ns;

        if (!tick_ns) {
            tick_ns = A6700_SYSV_TICK_NS_DEFAULT;
        }
        a6700_create_sysv(gic, tick_ns);
    }
    a6700_create_timer(gic, ms->hwtimer_irq);
    if (ms->adc_complete) {
        a6700_create_adc(sysmem, gic, ms->adc_released);
    }
    if (ms->gpio_model) {
        DeviceState *gpio = a6700_create_gpio(sysmem, gic, ms->gpio_reset_high);

        if (ms->cp_stub) {
            A6700CpStub *cp = g_new0(A6700CpStub, 1);

            cp->as = &address_space_memory;
            cp->p17_4 = qdev_get_gpio_in(gpio, A6700_GPIO_INT_PORT * 32 + 4);
            cp->start_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            cp->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_cp_stub_tick, cp);
            timer_mod(cp->timer, cp->start_ns + 1000000000ULL);
            error_printf("a6700-cp: stub enabled (read-only observer, handshake pulses only)\n");
        }
    } else if (ms->cp_stub) {
        error_report("cp-stub requires gpio-model=on: the handshake line is "
                     "P17.4 and INTID 92 is its GPIO interrupt");
        exit(1);
    }
    a6700_create_gpe(sysmem, gic, 0, 0xF3090000, ms->gpe_execute,
                     ms->sfifo_complete, ms->gpe_draw, machine->ram_size);
    a6700_create_gpe(sysmem, gic, 1, 0xF3190000, ms->gpe_execute,
                     ms->sfifo_complete, ms->gpe_draw, machine->ram_size);
    /*
     * PCIe controller/PHY windows from the device tree: pcie_i ctrlreg at 0xF7000000
     * (pcie_m0 0xF6800000 and pcie_m1 0xF6000000 in the same 32 MiB window), PHY at
     * 0xF11C0000 (inside a6700-soc), and the pcie_i config/range windows. dw_pcie_read
     * aborted on 0xF7000000 because it was unmapped (E9202 4e).
     */
    create_unimplemented_device("a6700-pcie", 0xF6000000, 0x02000000);
    create_unimplemented_device("a6700-pcie-i-cfg", 0xDFFC0000, 0x00020000);
    create_unimplemented_device("a6700-pcie-i-range", 0xDFFE0000, 0x00010000);
    if (ms->pciedma && !ms->pcie_ep) {
        error_report("pciedma requires pcie-ep=on: the engine is armed only by "
                     "pci_ep_cp's probe of the 1556:1100 endpoint on bus 1");
        exit(1);
    }
    if (ms->pcie_ep) {
        a6700_create_pcie_ep(sysmem);
        if (ms->pciedma) {
            a6700_create_pciedma(sysmem, gic, machine->ram_size);
        }
    }
    {
        /* eSRAM, 16 MiB at 0xFE000000 (CXD900XX_ESRAM_BASE/SIZE) */
        MemoryRegion *esram = g_new(MemoryRegion, 1);

        memory_region_init_ram(esram, NULL, "a6700.esram", 16 * MiB, &error_fatal);
        memory_region_add_subregion_overlap(sysmem, 0xFE000000, esram, 1);
    }
    /*
     * Fuse/OTP window. crypt-emmc.ko reads its key bytes from 0xFFFFB800..0xFFFFBBFF
     * (observed from the module's disassembly and its data abort). The real fuse
     * content is not available, so the window is read-only zeros: the key is all
     * zeros, never a guessed or fabricated value.
     */
    {
        MemoryRegion *otp = g_new(MemoryRegion, 1);

        memory_region_init_ram(otp, NULL, "a6700.otp", 0x1000, &error_fatal);
        memory_region_set_readonly(otp, true);
        memory_region_add_subregion(sysmem, 0xFFFFB000, otp);
    }
    a6700_create_regs(sysmem, "a6700-scu", 0xF1388000, 0x1000, true);
    a6700_create_regs(sysmem, "a6700-ddrc", 0xF105A000, 0x4000, false);
    a6700_create_regs(sysmem, "a6700-usbphy", 0xF1080000, 0x1000, false);
    {
        A6700Regs *crypt_regs;

        /*
         * crypt-emmc.ko PIO data window: it writes and reads 16-byte blocks at
         * 0xF8000000 + offset (offset checked against 64 MiB). Data passes
         * through unmodified, no AES-XTS is performed.
         *
         * The default is the previous RAM-backed stub. With crypt-window-wait
         * the window is a tracking MMIO region and the SDHCI defers card-bound
         * ADMA descriptors until the DMA330/PIO producer has filled the range.
         */
        if (ms->crypt_window_wait) {
            crypt_window = a6700_create_crypt_window(sysmem);
        } else {
            MemoryRegion *cw = g_new(MemoryRegion, 1);

            memory_region_init_ram(cw, NULL, "a6700.crypt-window", 64 * MiB,
                                   &error_fatal);
            memory_region_add_subregion(sysmem, A6700_CRYPT_WINDOW_BASE, cw);
        }
        crypt_regs = a6700_create_regs(sysmem, "a6700-crypt-emmc",
                                       A6700_CRYPT_EMMC_BASE, 0x1000, false);
        crypt_regs->crypt_window = crypt_window;
    }

    for (i = 0; i < A6700_NUM_UARTS; i++) {
        pl011_create(A6700_UART0 + i * A6700_UART_STRIDE,
                     qdev_get_gpio_in(gic, A6700_UART_SPI0 + i),
                     serial_hd(i));
    }

    /*
     * DMA view shared by the eMMC SDHCI and the DMA330s (E9202 4d): the DMA330 of the camera is
     * started with a microcode address of 0x103b4c20, i.e. only the low 32 bits of a DRAM address,
     * like the SDHCI descriptor data. The view aliases DRAM at 0 as well as the normal map.
     */
    MemoryRegion *dma = g_new(MemoryRegion, 1);
    MemoryRegion *dram_lo = g_new(MemoryRegion, 1);
    MemoryRegion *all = g_new(MemoryRegion, 1);
    uint64_t lo_size = MIN(memory_region_size(machine->ram), 0xF0000000ULL);

    memory_region_init(dma, NULL, "a6700.dma-view", 1ULL << 40);
    memory_region_init_alias(all, NULL, "a6700.dma-view-all", sysmem, 0, 1ULL << 40);
    memory_region_add_subregion_overlap(dma, 0, all, 0);
    memory_region_init_alias(dram_lo, NULL, "a6700.dma-view-lo", machine->ram, 0, lo_size);
    memory_region_add_subregion_overlap(dma, 0, dram_lo, 1);

    a6700_create_pl330(dma, gic, 0xF1056000ULL, 0x50);
    a6700_create_pl330(dma, gic, 0xF1057000ULL, 0x71);

    {
        /*
         * Arasan-style SDHCI of the eMMC (emmc.ko, "arasan_sdhci.c"): standard registers
         * observed at 0xF10D6000 (power 0x28, soft reset 0x2E, version 0xFE, capabilities
         * 0x40). The capabilities advertise ADMA2, SDMA, high speed, 8-bit, 3.3 V and 1.8 V (the driver
         * switches the bus power to 1.8 V after the first data read and waits for it) ("Not supported ADMA2" otherwise). The interrupt is
         * SPI 176 (IRQ_EMMC0 = 208 in Sony's irqs.h). The vendor block at 0xF10D7000 is
         * not yet identified.
         *
         * Bit 28 (64-bit system address) is set because the driver's descriptor builder
         * always writes 12-byte ADMA2-64 descriptors (E9202 4e); without the bit the
         * driver selects ADMA2-32 (8-byte stride) and QEMU reads the middle of the
         * first descriptor as a second one.
         */
        DeviceState *sd = qdev_new("generic-sdhci");
        BusState *bus;
        DeviceState *card;
        DriveInfo *di = drive_get(IF_SD, 0, 0);

        /*
         * DMA view of the controller. emmc.ko programs a 32-bit ADMA2 table whose
         * system address is 0x4_xxxx_xxxx (high word written to 0x5C) but whose
         * descriptor data addresses are only the low 32 bits of the DRAM address
         * (observed: table 0x4_0844F800, data 0x08823E00). The Arasan controller
         * evidently supplies the high word, so the DMA view aliases DRAM at 0 as well
         * as the normal map.
         */
        object_property_set_link(OBJECT(sd), "dma", OBJECT(dma), &error_fatal);
        qdev_prop_set_uint8(sd, "sd-spec-version", 3);
        qdev_prop_set_uint64(sd, "capareg", 0x156CC8B0);
        /* The driver's ADMA2-64 table uses 16-byte entries (E9202 4e). */
        qdev_prop_set_bit(sd, "adma64-16byte", true);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sd), &error_fatal);
        /*
         * Opt-in write-order model: card-bound ADMA descriptors sourced from
         * the crypt window wait until the producer has filled them. The
         * callback is left NULL on the default machine.
         */
        if (crypt_window) {
            SDHCIState *sdhci = SYSBUS_SDHCI(sd);

            sdhci->dma_ready = a6700_crypt_window_ready;
            sdhci->dma_window = a6700_crypt_window_contains;
            sdhci->dma_ready_opaque = crypt_window;
        }
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(sd), 0, 0xF10D6000, 1);
        /* IRQ_EMMC0 = 208 in Sony's irqs.h; global number minus 32 = SPI 176 */
        sysbus_connect_irq(SYS_BUS_DEVICE(sd), 0, qdev_get_gpio_in(gic, 176));
        bus = qdev_get_child_bus(sd, "sd-bus");
        card = qdev_new("emmc");
        /*
         * emmc.ko accepts PARTITION_CONFIG (EXT_CSD[179]) only when (value & ~7) == 0x08,
         * i.e. boot partition 1 enabled for boot (observed in the module's disassembly;
         * anything else panics unless its fix-up flag is set). The boot loader
         * leaves the card in that state.
         */
        qdev_prop_set_uint8(card, "boot-config", 0x08);
        /* emmc.ko supports EXT_CSD revisions 5..8 only (jump table in set_emmc_spec); use 8
         * (eMMC 5.1). The real card's value is not yet read. Needs install_machine.sh's patch. */
        qdev_prop_set_uint8(card, "ext-csd-rev", 8);
        qdev_prop_set_drive_err(card, "drive", di ? blk_by_legacy_dinfo(di) : NULL,
                                &error_fatal);
        qdev_realize_and_unref(card, bus, &error_fatal);
        /* The machine reset returns the card to idle; hand off once the VM starts. */
        qemu_add_vm_change_state_handler(a6700_emmc_vm_state, SD_BUS(bus));
    }

    a6700_load_boot(machine);
}

static void sony_a6700_machine_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Sony ILCE-6700 (CXD90057) first-boot research machine";
    mc->init = sony_a6700_init;
    mc->max_cpus = 4;
    mc->default_cpus = 1;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a35");
    mc->default_ram_size = 512 * MiB;
    mc->default_ram_id = "a6700.ram";
    mc->no_cdrom = true;
    mc->no_floppy = true;
    mc->no_parallel = true;

    object_class_property_add_bool(oc, "gpe-execute",
                                   sony_a6700_get_gpe_execute,
                                   sony_a6700_set_gpe_execute);
    object_class_property_set_description(oc, "gpe-execute",
                                          "Execute GPE C-FIFO register packets and complete the "
                                          "PE-unit sync (default: FIFO-only)");
    object_class_property_add_bool(oc, "sfifo-complete",
                                   sony_a6700_get_sfifo_complete,
                                   sony_a6700_set_sfifo_complete);
    object_class_property_set_description(oc, "sfifo-complete",
                                          "Acknowledge the GPE S-FIFO SP sync (0xd000) with "
                                          "status bit 0x10000000; payloads stay unexecuted "
                                          "(default: off)");
    object_class_property_add_bool(oc, "gpe-draw",
                                   sony_a6700_get_gpe_draw,
                                   sony_a6700_set_gpe_draw);
    object_class_property_set_description(oc, "gpe-draw",
                                          "Execute the GPE CMF FillRect/BitBlit command ring "
                                          "(MMIO +0x70/+0x74/+0x78/+0x80, 0xE000 sprites, "
                                          "0xB00..0xB14) and complete with status 0x01000000; "
                                          "unknown commands produce no completion (default: off)");
    object_class_property_add_bool(oc, "hwtimer-irq",
                                   sony_a6700_get_hwtimer_irq,
                                   sony_a6700_set_hwtimer_irq);
    object_class_property_set_description(oc, "hwtimer-irq",
                                          "Model the PBL timer compare match, flag and hwtimer0..3 "
                                          "level IRQs on GIC 232..235 (default: counter only)");
    object_class_property_add_bool(oc, "adc-complete",
                                   sony_a6700_get_adc_complete,
                                   sony_a6700_set_adc_complete);
    object_class_property_set_description(oc, "adc-complete",
                                          "Model the 0xF1040000 PBL ADC register block and its "
                                          "channel-completion IRQs 264/265 (default: absent)");
    object_class_property_add_bool(oc, "sysv-clock",
                                   sony_a6700_get_sysv_clock,
                                   sony_a6700_set_sysv_clock);
    object_class_property_set_description(oc, "sysv-clock",
                                          "Model the 0xF3402000 SYSV frame-clock block and its "
                                          "INTID 69 (SPI 37) level IRQ (default: off, so the "
                                          "a6700-f2 catch-all keeps reading zero)");
    object_class_property_add(oc, "sysv-tick-ns", "uint64",
                              sony_a6700_get_sysv_tick_ns,
                              sony_a6700_set_sysv_tick_ns, NULL, NULL);
    object_class_property_set_description(oc, "sysv-tick-ns",
                                          "SYSV virtual tick period in ns; the 16666667 ns "
                                          "default is [A] a placeholder, not a verified a6700 "
                                          "rate and not a 60 Hz camera claim");
    object_class_property_add(oc, "adc-released", "uint16",
                              sony_a6700_get_adc_released,
                              sony_a6700_set_adc_released, NULL, NULL);
    object_class_property_set_description(oc, "adc-released",
                                          "16-bit value latched into the result of every ADC "
                                          "port enabled by +0x00 on START when adc-complete=on "
                                          "(default: 1023 = 0x3FF, the derived 10-bit full "
                                          "scale from the BK4 0x01120000 top band 0x304; not "
                                          "an a6400 copy)");
    object_class_property_add_bool(oc, "gpio-model",
                                   sony_a6700_get_gpio_model,
                                   sony_a6700_set_gpio_model);
    object_class_property_set_description(oc, "gpio-model",
                                          "Model the 0xF101D000 19-port GPIO block and its "
                                          "port-17 level IRQs (default: off, catch-all read-zero)");
    object_class_property_add_str(oc, "gpio-reset-high",
                                  sony_a6700_get_gpio_reset_high,
                                  sony_a6700_set_gpio_reset_high);
    object_class_property_set_description(oc, "gpio-reset-high",
                                          "port.pin list driven high at GPIO reset; operator input "
                                          "from a decoded key table, not a decoded table");
    object_class_property_add_bool(oc, "cp-stub",
                                   sony_a6700_get_cp_stub,
                                   sony_a6700_set_cp_stub);
    object_class_property_set_description(oc, "cp-stub",
                                          "Opt-in, fail-closed co-processor message stub: "
                                          "completes the pcie-if handshake (P17.4/INTID 92) and "
                                          "answers only the decoded updater request "
                                          "{dst 0x912503D0, len 8, cmd 4} with {4, 0}; any other "
                                          "request stops without a reply (default: off)");
    object_class_property_add_bool(oc, "crypt-window-wait",
                                   sony_a6700_get_crypt_window_wait,
                                   sony_a6700_set_crypt_window_wait);
    object_class_property_set_description(oc, "crypt-window-wait",
                                          "Defer card-bound SDHCI ADMA descriptors sourced from "
                                          "the 0xF8000000 crypt window until the DMA330/PIO "
                                          "producer has filled the requested range "
                                          "(default: RAM-backed window, no gating)");
    object_class_property_add_bool(oc, "pcie-ep",
                                   sony_a6700_get_pcie_ep,
                                   sony_a6700_set_pcie_ep);
    object_class_property_set_description(oc, "pcie-ep",
                                          "Back the pcie_i DBI/ctrl window 0xF7000000 with "
                                          "storage (byte-merge, iATU CTRL_2 read-back) and the "
                                          "config window 0xDFFC0000 with one static 1556:1100 "
                                          "type-0 endpoint at 0000:01:00.0, no BARs and no IRQ; "
                                          "every other config offset reads zero "
                                          "(default: off, both windows stay read-zero)");
    object_class_property_add_bool(oc, "pciedma",
                                   sony_a6700_get_pciedma,
                                   sony_a6700_set_pciedma);
    object_class_property_set_description(oc, "pciedma",
                                          "Model pcidma channel 0 at 0xF7380000: the issue "
                                          "writes 0x010/0x030 run the slot's 0x300 command list "
                                          "as synchronous DRAM copies and latch 0x04C with "
                                          "INTID 198; out-of-range segments and unknown "
                                          "commands set the error bit and copy nothing "
                                          "(requires pcie-ep=on; default: off)");
}

static const TypeInfo sony_a6700_machine_type = {
    .name       = MACHINE_TYPE_NAME("sony-a6700"),
    .parent     = TYPE_MACHINE,
    .instance_size = sizeof(SonyA6700MachineState),
    .instance_init = sony_a6700_instance_init,
    .class_init = sony_a6700_machine_class_init,
};

static void sony_a6700_machine_register(void)
{
    type_register_static(&sony_a6700_machine_type);
}

type_init(sony_a6700_machine_register)
