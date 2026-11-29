/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Sony ILCE-6700 co-processor (CP) firmware machine - standalone research scaffold.
 *
 * Runs cpapp-b.bin (flat ARM32 image, load PA = entry = 0x00108000) on one AArch32
 * core. RAM layout: [O] the memcfg lines of tomco.txt as attribute windows; [I] DRAM
 * is one contiguous block [0, 0x10000000) (see cp_ram).
 * The 0xD4000000 range is memcfg "du" (device-uncached) and is mapped as plain
 * RAM here [A]. Everything else in the 32-bit space is a catch-all MMIO window that
 * is FAIL-CLOSED: the first access prints an UNMAPPED line and exits with status 2.
 * mmio-stop=off is a diagnostic mode that logs the first 64 distinct addresses once
 * and answers 0; it is never the default. This is not a verified SoC model.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "hw/boards.h"
#include "hw/loader.h"
#include "system/reset.h"
#include "hw/qdev-properties.h"
#include "system/system.h"
#include "exec/address-spaces.h"
#include "hw/char/pl011.h"
#include "hw/intc/arm_gic.h"
#include "hw/sysbus.h"
#include "target/arm/cpu.h"
#include "target/arm/gtimer.h"
#include "target/arm/cpregs.h"

#define CP_ENTRY        0x00108000ULL
/*
 * [I] GICv2 (GIC-400) at dist 0xF13A1000 / cpu if 0xF13A2000: the image's
 * literals and its GICD_IIDR (0x43b) / PIDR2 probe. It derives the dist address
 * as (CBAR & ~0x7fff) | 0x1000, so reset-cbar = 0xF13A0000 [A].
 * [A] 448 SPIs (num-irq 480, a multiple of 32): the image's static INTNO table at
 * 0xE8B664 reaches INTID 453 and ena_int rejects INTNOs above the GIC's max_int,
 * so 352 was too small (cp-link-static.md).
 */
#define CP_GIC_CBAR     0xF13A0000ULL
#define CP_GIC_DIST     (CP_GIC_CBAR + 0x1000)
#define CP_GIC_CPU      (CP_GIC_CBAR + 0x2000)
#define CP_NUM_SPI      448
#define CP_TOMCO_ADDR   0x00100000ULL
#define CP_BACKUP_ADDR  0x04000000ULL
#define CP_BACKUP_LIMIT 0x04C00000ULL   /* memcfg0 start */
#define CP_MAX_LOGGED   64
#define CP_MAX_CORES    4   /* [O] tomco.txt tmon_cpu=0x0F is a 4-bit CPU mask */

typedef struct SonyA6700CpState {
    MachineState parent_obj;
    char *cp_image;
    char *tomco;
    char *backup;
    bool mmio_stop;
    uint32_t cp_cores;
} SonyA6700CpState;

#define TYPE_SONY_A6700_CP_MACHINE MACHINE_TYPE_NAME("sony-a6700-cp")
OBJECT_DECLARE_SIMPLE_TYPE(SonyA6700CpState, SONY_A6700_CP_MACHINE)

static const struct { hwaddr base; uint64_t size; const char *name; } cp_ram[] = {
    /*
     * [I] One contiguous DRAM block [0, 0x10000000). tomco memcfg0 (0x04C00000
     * +4 MB, uc) and memcfg1 (0x09000000 +0x7000000, uc) are attribute windows
     * inside it, not the list of all RAM: memcfg1 ends exactly at 0x10000000 and
     * the image places a ULOG record right after memcfg0, at 0x05000000.
     * 0x10000000..0x1B800000 stays unmapped (fail-closed).
     */
    { 0x00000000, 0x10000000, "cp.dram" },
    { 0x1B800000, 0x24800000, "cp.memcfg2" },  /* [O] memcfg uc */
    { 0x80000000, 0x40000000, "cp.memcfg3" },  /* [O] memcfg uc */
    { 0xD4000000, 0x0C000000, "cp.memcfg4" },  /* [A] memcfg "du", mapped as RAM */
};

static struct {
    bool stop;
    unsigned logged;
    hwaddr seen[CP_MAX_LOGGED];
} cp_mmio;

static void cp_unmapped(hwaddr addr, unsigned size, const char *what, uint64_t val)
{
    ARMCPU *cpu = ARM_CPU(current_cpu);
    fprintf(stderr, "a6700-cp: UNMAPPED %s addr=0x%08" HWADDR_PRIx
            " size=%u val=0x%" PRIx64 " pc=0x%08x\n",
            what, addr, size, val, cpu ? cpu->env.regs[15] : 0);
    fflush(stderr);
    if (cp_mmio.stop) {
        _exit(2);
    }
}

static bool cp_first_seen(hwaddr addr)
{
    for (unsigned i = 0; i < cp_mmio.logged; i++) {
        if (cp_mmio.seen[i] == addr) {
            return false;
        }
    }
    if (cp_mmio.logged == CP_MAX_LOGGED) {
        return false;
    }
    cp_mmio.seen[cp_mmio.logged++] = addr;
    return true;
}

static uint64_t cp_unmapped_read(void *opaque, hwaddr addr, unsigned size)
{
    if (cp_mmio.stop || cp_first_seen(addr)) {
        cp_unmapped(addr, size, "read", 0);
    }
    return 0;
}

static void cp_unmapped_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (cp_mmio.stop || cp_first_seen(addr)) {
        cp_unmapped(addr, size, "write", val);
    }
}

static const MemoryRegionOps cp_unmapped_ops = {
    .read = cp_unmapped_read,
    .write = cp_unmapped_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/*
 * [A] Minimal plain register file, duplicated from the main machine's
 * a6700_create_regs (same address/size/layout; same IP block on the CP LSI is
 * assumed, not proven). Reads return what was written; the only readiness side
 * effect is the SCU PLL lock bit (see cp_regs_read), so any other poll on a
 * hardware-set status bit would spin. setclr: 16-byte groups of
 * {DATA +0x0, SET +0x4, CLR +0x8}.
 */
typedef struct CpRegs {
    MemoryRegion mr;
    uint32_t *r;
    hwaddr base;
    bool setclr;
} CpRegs;

/*
 * [O] SCU PLL0..PLL7 range. The CP code (0xb589b2..0xb58a9c) reads a word here,
 * ORs bit 27 and writes it back, then polls bit 24; the main machine's av-cam
 * 0x12a2330 does the same at +0x0. Because the guest read-modify-writes these
 * words, they are plain storage, not the SET/CLR aliases of the surrounding
 * clock groups. No PLL/VCO is modelled: a requested PLL reports lock (bit 24)
 * on the next read. This is a readiness contract only, not a clock rate.
 */
static bool cp_is_scu_pll(hwaddr abs)
{
    return abs >= 0xF1388100 && abs < 0xF1388120;
}

static uint64_t cp_regs_read(void *opaque, hwaddr off, unsigned size)
{
    CpRegs *s = opaque;
    uint32_t v = s->r[off >> 2];

    if (cp_is_scu_pll(s->base + off) && (v & BIT(27))) {
        v |= BIT(24);
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void cp_regs_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CpRegs *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = (uint32_t)val;

    if (size != 4) {
        unsigned shift = (off & 3) * 8;
        uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;

        v = (s->r[word >> 2] & ~mask) | (((uint32_t)val << shift) & mask);
    }
    if (!s->setclr || cp_is_scu_pll(s->base + word)) {
        s->r[word >> 2] = v;
        return;
    }
    switch (word & 0xC) {
    case 0x0:
        s->r[word >> 2] = v;
        break;
    case 0x4:
        s->r[(word & ~0xFULL) >> 2] |= v;
        break;
    case 0x8:
        s->r[(word & ~0xFULL) >> 2] &= ~v;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps cp_regs_ops = {
    .read = cp_regs_read,
    .write = cp_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cp_create_regs(MemoryRegion *sysmem, const char *name, hwaddr base,
                           hwaddr size, bool setclr)
{
    CpRegs *s = g_new0(CpRegs, 1);

    s->setclr = setclr;
    s->base = base;
    s->r = g_new0(uint32_t, size / 4);
    memory_region_init_io(&s->mr, NULL, &cp_regs_ops, s, name, size);
    memory_region_add_subregion_overlap(sysmem, base, &s->mr, 1);
}

static void cp_reset(void *opaque)
{
    ARMCPU *cpu = opaque;

    /* CPU reset (registered earlier) left SVC mode, IRQ/FIQ masked, MMU off. */
    cpu_set_pc(CPU(cpu), CP_ENTRY);
}

/*
 * Cortex-A53/A57 CPUECTLR (mrrc/mcrr p15, 1, c15). The a15 model lacks it; this
 * constant-zero stand-in (as QEMU's own a57 entry) lets the SMPEN set/readback run.
 */
static const ARMCPRegInfo cp_ectlr = {
    .name = "CPUECTLR", .state = ARM_CP_STATE_AA32, .cp = 15, .opc1 = 1,
    .crm = 15, .access = PL1_RW, .type = ARM_CP_CONST | ARM_CP_64BIT,
    .resetvalue = 0,
};

static void sony_a6700_cp_init(MachineState *machine)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *catchall = g_new0(MemoryRegion, 1);
    DeviceState *gic = qdev_new(gic_class_name());
    SysBusDevice *gicbus = SYS_BUS_DEVICE(gic);
    DeviceState *timer;
    DeviceState *gpio;
    GError *err = NULL;
    uint8_t *data;
    gsize len;

    /* TCG sizes its per-thread contexts from -smp, so it must equal cp-cores. */
    if (machine->smp.cpus != s->cp_cores) {
        error_report("sony-a6700-cp: -smp %u must equal cp-cores %u",
                     machine->smp.cpus, s->cp_cores);
        exit(1);
    }
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", s->cp_cores);
    qdev_prop_set_uint32(gic, "num-irq", CP_NUM_SPI + GIC_INTERNAL);
    /* [A] no EL3 on the a15 model, so the GIC is not security-extended. */
    qdev_prop_set_bit(gic, "has-security-extensions", false);
    sysbus_realize_and_unref(gicbus, &error_fatal);
    sysbus_mmio_map(gicbus, 0, CP_GIC_DIST);
    sysbus_mmio_map(gicbus, 1, CP_GIC_CPU);

    /*
     * [A] The CP uses the same PBL timer layout as the AP (ctrl +0x0, flags +0x4,
     * 0xF1042000 + ch*0x1000, word accesses; 16 channels cover the code's ch <= 8).
     * Same IP block on the CP LSI is assumed, not proven. The registered
     * a6700-timer type is reused by name. Its IRQ lines stay unwired: neither the
     * CP code seen so far nor tomco.txt identifies the INTIDs.
     */
    timer = qdev_new("a6700-timer");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(timer), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(timer), 0, 0xF1042000ULL);

    /*
     * TCG refuses aarch64=off on cortex-a53; the AArch32-only a15 is used. QEMU
     * builds MPIDR with Aff0 = cpu_index (8 cores per cluster), which is the core
     * number the image reads from CP15. All cores start at 0x108000 together:
     * [A] the real release mechanism is unknown.
     */
    for (uint32_t i = 0; i < s->cp_cores; i++) {
        Object *cpuobj = object_new(machine->cpu_type);
        DeviceState *cpudev = DEVICE(cpuobj);
        int ppibase = CP_NUM_SPI + i * GIC_INTERNAL + GIC_NR_SGIS;

        object_property_set_bool(cpuobj, "has_el3", false, &error_fatal);
        object_property_set_bool(cpuobj, "has_el2", false, &error_fatal);  /* SVC */
        define_one_arm_cp_reg(ARM_CPU(cpuobj), &cp_ectlr);
        object_property_set_int(cpuobj, "reset-cbar", CP_GIC_CBAR, &error_fatal);
        /*
         * [I] 2 MHz: the image stores 0x1E8480 at 0x625104..0x625114 and 0x6252B4
         * (not shown to be written to CNTFRQ); the main machine also uses 2 MHz.
         */
        object_property_set_int(cpuobj, "cntfrq", 2000000, &error_fatal);
        qdev_realize(cpudev, NULL, &error_fatal);
        sysbus_connect_irq(gicbus, i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbus, i + s->cp_cores,
                           qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
        /* Usual a15 PPI numbering (as QEMU virt). */
        qdev_connect_gpio_out(cpudev, GTIMER_PHYS, qdev_get_gpio_in(gic, ppibase + 14));
        qdev_connect_gpio_out(cpudev, GTIMER_VIRT, qdev_get_gpio_in(gic, ppibase + 11));
        qdev_connect_gpio_out(cpudev, GTIMER_HYP, qdev_get_gpio_in(gic, ppibase + 10));
        qdev_connect_gpio_out(cpudev, GTIMER_SEC, qdev_get_gpio_in(gic, ppibase + 13));
        qemu_register_reset(cp_reset, cpuobj);
    }

    cp_mmio.stop = s->mmio_stop;
    memory_region_init_io(catchall, NULL, &cp_unmapped_ops, NULL, "cp.unmapped",
                          4 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, catchall, -1000);

    for (size_t i = 0; i < ARRAY_SIZE(cp_ram); i++) {
        MemoryRegion *mr = g_new0(MemoryRegion, 1);

        memory_region_init_ram(mr, NULL, cp_ram[i].name, cp_ram[i].size,
                               &error_fatal);
        memory_region_add_subregion(sysmem, cp_ram[i].base, mr);
    }

    /* [A] SCU at the main machine's 0xF1388000 (RESET(4) SET/CLR seen at 0x344/0x348). */
    cp_create_regs(sysmem, "cp-scu", 0xF1388000, 0x1000, true);
    /*
     * [O] Clock/reset controller at 0xF5400000..0xF540FFFF. The accessors
     * 0xb55434..0xb554d8 read/write [0xF5400000 + 0|4|8 + off] and copy the value
     * into the shadow at 0x19C1FF4; the switch tables of 0x51ec50 / 0x51f2b0 enable
     * one module with bits 1, 4, 0x10 at +off and 1, 4 at +off+0x800 (offsets up to
     * ~0xEF0), and 0xb58572 read-modify-writes the control words at +0x8000..+0x8048.
     * Plain storage is [A]: no clock, reset or power sequence is modelled.
     */
    cp_create_regs(sysmem, "cp-clk", 0xF5400000, 0x10000, false);
    /*
     * [O] 0xF5410000..0xF5411FFF is the CP's main pipeline/register block (1228
     * static references over 678 functions; config words +0x808..+0xAF8 and
     * +0x1000..+0x164C are read-modify-written, e.g. 0x52c310/0x52c450, and the
     * selector at +0x1000 is written with 2/3 by 0xb7f32a). Plain storage is [A]:
     * no pipeline runs and no status bit is produced here.
     */
    cp_create_regs(sysmem, "cp-pipe", 0xF5410000, 0x2000, false);
    /*
     * [A] Watchdog at 0xF1052000 (ctrl +0x0, timeout +0x4, counter +0x8, key +0xC,
     * status +0x10; decoded from 0x626EE0..0x626FE8): plain stored values, size
     * 0x1000 assumed. WDT EXPIRY/RESET IS NOT MODELLED: a CP or firmware hang
     * never triggers a watchdog reset here (known fidelity gap).
     */
    cp_create_regs(sysmem, "cp-wdt", 0xF1052000, 0x1000, false);
    /*
     * [A] PCIe PHY at 0xF11C0000 and PCIe DMAC at 0xF6780000 as plain stored
     * values. The real PHY size is unknown (the code uses offsets up to 0x20274);
     * 0x40000 is assumed. The DMAC is DesignWare-eDMA-like [I] (accesses seen up
     * to +0xC4); 0x1000 assumed. NOT modelled: PHY link-up, DMA start/completion,
     * any hardware-set status bit, and the DMAC's INTID 403 (left unwired), so a
     * poll on such a bit will spin.
     */
    cp_create_regs(sysmem, "cp-pcie-phy", 0xF11C0000, 0x40000, false);
    cp_create_regs(sysmem, "cp-pcie-dmac", 0xF6780000, 0x1000, false);

    /*
     * [A] GPIO: the registered a6700-gpio type, by name, at the main machine's
     * 0xF101D000 + port*0x1000 (19 ports). The CP's accesses match its layout
     * (DIR +0x0, SET/CLR +0x4/+0x8, RDATA +0x10, INEN +0x20.., FUNC +0x30.., WDATA
     * +0x40/+0x44/+0x48); the same block on the CP LSI is assumed. External input
     * pins reset low and none is driven; its IRQ lines stay unwired (the CP's GPIO
     * INTIDs, e.g. 311 and 378..393, are not tied to pins by anything verified).
     */
    /*
     * [A] Standard PL011 at the main machine's first UART address 0xF1000000
     * (0x1000 stride), same IP assumed on the CP LSI; serial 0 goes to the
     * -serial backend, IRQ unwired.
     */
    pl011_create(0xF1000000ULL, NULL, serial_hd(0));

    /*
     * [A] Five DesignWare-I2C-like controllers i2c0..i2c4 at 0xF1012000 + n*0x1000
     * as plain stored values (DW register map is [I]; the DT names i2c0/i2c1 with
     * INTIDs 248/249; IRQs unwired). After IC_ENABLE (+0x6C) = 0 a real controller
     * reads IC_ENABLE_STATUS (+0x9C) bit 0 = 0, so the disable poll passing on a
     * stored zero is consistent. COMP_PARAM_1 (+0xF4), COMP_VERSION (+0xF8) and
     * COMP_TYPE (+0xFC) are IP-configuration constants we do not know and read 0
     * (a real DW I2C has COMP_TYPE 0x44570140; not invented): any code branching
     * on depths/type runs on an invented zero. Transfers, FIFOs and interrupts are
     * NOT modelled: a poll on TFE/RFNE/ACTIVITY will spin or fail.
     */
    cp_create_regs(sysmem, "cp-i2c", 0xF1012000, 5 * 0x1000, false);

    gpio = qdev_new("a6700-gpio");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gpio), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(gpio), 0, 0xF101D000ULL);

    if (!s->cp_image) {
        error_report("sony-a6700-cp: cp-image=<path> is required");
        exit(1);
    }
    if (!g_file_get_contents(s->cp_image, (gchar **)&data, &len, &err)) {
        error_report("sony-a6700-cp: cannot read %s: %s", s->cp_image,
                     err->message);
        exit(1);
    }
    if (CP_ENTRY + len > cp_ram[0].size) {
        error_report("sony-a6700-cp: image does not fit DRAM");
        exit(1);
    }
    rom_add_blob_fixed("cp-image", data, len, CP_ENTRY);
    g_free(data);

    /*
     * Opt-in tomco.txt at PA 0x00100000 [O] (0x6007C8 does strncmp(0x100000,
     * "[TOMCO]", 7); cp-link-static.md). [A] The real boot loader places it
     * there. The parser uses C-string helpers and stops at a NUL; RAM after the
     * file is zero, so it is NUL-terminated without an explicit byte.
     */
    if (s->tomco) {
        if (!g_file_get_contents(s->tomco, (gchar **)&data, &len, &err)) {
            error_report("sony-a6700-cp: cannot read %s: %s", s->tomco,
                         err->message);
            exit(1);
        }
        if (len == 0 || CP_TOMCO_ADDR + len >= CP_ENTRY) {
            error_report("sony-a6700-cp: tomco must be 1..0x7fff bytes");
            exit(1);
        }
        rom_add_blob_fixed("cp-tomco", data, len, CP_TOMCO_ADDR);
        g_free(data);
    }

    /*
     * Opt-in Backup.bin at PA 0x04000000. [O] The CP's backup init (0x551F48 /
     * 0x551FC0) expects BK4 blocks there: "BK4" at +0xC, entry count at +0x10,
     * 6-byte entries at +0x100, next block at base + u32[+0x18] + u32[+0x1C]
     * rounded up to 4 KiB; the AP's Backup.bin has BK4 headers at file offsets 0
     * and 0xE4000 whose first word is 0x04000000 (its own load address). [A] The
     * real loader places the unmodified file here (it may also validate/patch it).
     * The file is only read.
     */
    if (s->backup) {
        if (!g_file_get_contents(s->backup, (gchar **)&data, &len, &err)) {
            error_report("sony-a6700-cp: cannot read %s: %s", s->backup,
                         err->message);
            exit(1);
        }
        if (len == 0 || CP_BACKUP_ADDR + len > CP_BACKUP_LIMIT) {
            error_report("sony-a6700-cp: backup must end below 0x%llx",
                         (unsigned long long)CP_BACKUP_LIMIT);
            exit(1);
        }
        rom_add_blob_fixed("cp-backup", data, len, CP_BACKUP_ADDR);
        g_free(data);
    }
}

static char *cp_get_image(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->cp_image);
}

static void cp_set_image(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->cp_image);
    s->cp_image = g_strdup(value);
}

static char *cp_get_tomco(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->tomco);
}

static void cp_set_tomco(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->tomco);
    s->tomco = g_strdup(value);
}

static char *cp_get_backup(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->backup);
}

static void cp_set_backup(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->backup);
    s->backup = g_strdup(value);
}

static bool cp_get_mmio_stop(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->mmio_stop;
}

static void cp_set_mmio_stop(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->mmio_stop = value;
}

static void cp_get_cores(Object *obj, Visitor *v, const char *name, void *opaque,
                         Error **errp)
{
    visit_type_uint32(v, name, &SONY_A6700_CP_MACHINE(obj)->cp_cores, errp);
}

static void cp_set_cores(Object *obj, Visitor *v, const char *name, void *opaque,
                         Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);
    uint32_t n;

    if (!visit_type_uint32(v, name, &n, errp)) {
        return;
    }
    if (n < 1 || n > CP_MAX_CORES) {
        error_setg(errp, "cp-cores must be 1..%d", CP_MAX_CORES);
        return;
    }
    s->cp_cores = n;
}

static void sony_a6700_cp_instance_init(Object *obj)
{
    SONY_A6700_CP_MACHINE(obj)->cp_cores = CP_MAX_CORES;
    SONY_A6700_CP_MACHINE(obj)->mmio_stop = true;
}

static void sony_a6700_cp_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Sony ILCE-6700 co-processor firmware research machine";
    mc->init = sony_a6700_cp_init;
    mc->max_cpus = CP_MAX_CORES;
    mc->default_cpus = CP_MAX_CORES;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    mc->default_ram_size = 0;
    mc->no_cdrom = true;
    mc->no_floppy = true;
    mc->no_parallel = true;

    object_class_property_add_str(oc, "cp-image", cp_get_image, cp_set_image);
    object_class_property_set_description(oc, "cp-image",
                                          "Flat CP image loaded and entered at 0x00108000");
    object_class_property_add(oc, "cp-cores", "uint32", cp_get_cores, cp_set_cores,
                              NULL, NULL);
    object_class_property_set_description(oc, "cp-cores",
                                          "Number of CP cores, 1..4 (default 4)");
    object_class_property_add_str(oc, "tomco", cp_get_tomco, cp_set_tomco);
    object_class_property_set_description(oc, "tomco",
                                          "File loaded at PA 0x00100000 before reset "
                                          "(default: none)");
    object_class_property_add_str(oc, "backup", cp_get_backup, cp_set_backup);
    object_class_property_set_description(oc, "backup",
                                          "Backup.bin loaded at PA 0x04000000 "
                                          "before reset (default: none)");
    object_class_property_add_bool(oc, "mmio-stop", cp_get_mmio_stop,
                                   cp_set_mmio_stop);
    object_class_property_set_description(oc, "mmio-stop",
                                          "Exit 2 on the first unmapped access (default: on); "
                                          "off logs the first 64 distinct addresses and "
                                          "returns 0 (diagnostic only)");
}

static const TypeInfo sony_a6700_cp_machine_type = {
    .name       = TYPE_SONY_A6700_CP_MACHINE,
    .parent     = TYPE_MACHINE,
    .instance_size = sizeof(SonyA6700CpState),
    .instance_init = sony_a6700_cp_instance_init,
    .class_init = sony_a6700_cp_class_init,
};

static void sony_a6700_cp_machine_register(void)
{
    type_register_static(&sony_a6700_cp_machine_type);
}

type_init(sony_a6700_cp_machine_register)
