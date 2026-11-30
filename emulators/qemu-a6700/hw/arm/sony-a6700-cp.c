/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Sony ILCE-6700 co-processor (CP) firmware machine - standalone research scaffold.
 *
 * Runs cpapp-b.bin (flat ARM32 image, load PA = entry = 0x00108000) on the configured
 * AArch32 cores (default 4); the opt-in cp-loader-exec mode starts the same cores in
 * AArch64 EL3 at 0xFE049000 first. RAM layout: [O] the memcfg lines of tomco.txt as attribute windows; [I] DRAM
 * is one contiguous block [0, 0x10000000) (see cp_ram).
 * The 0xD4000000 range is memcfg "du" (device-uncached) and is mapped as plain
 * RAM here [A]. Everything else in the 32-bit space is a catch-all MMIO window that
 * is FAIL-CLOSED: the first access prints an UNMAPPED line and exits with status 2.
 * mmio-stop=off is a diagnostic mode that logs the first 64 distinct addresses once
 * and answers 0; it is never the default. This is not a verified SoC model.
 *
 * Opt-in cp-loader-exec=on instead resets cortex-a53 cores with EL3/EL2 at the
 * AArch64 loader_spi.bin link base (0xFE049000) and aliases the first 256 MiB of
 * cp_ram[0] at 0x8_00000000. The loader releases cp-cores 2..4 itself through the
 * 0xFE005000 mailbox and every core erets to the real cpapp entry (0x00108000,
 * AArch32 SVC). The default Cortex-A15 AArch32 path is unchanged.
 *
 * Opt-in cp-timer-irq=on adds the one hardware contract the CP's own OSAL sleep
 * needs: the PBL timer's compare-match interrupt (see CP_TIMER_INTID0 below).
 * With it off (default) the timer is plain storage with no compare event, exactly
 * as every receipt before E9224 recorded it ("compare <- ... (no reload/irq)").
 */

#include "qemu/osdep.h"
#include <errno.h>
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
 * [O] loader_spi.bin link base (docs/A6700_CP_LOADER_STAGE.md §2): the raw
 * AArch64 EL3 image resets at 0xFE049000 and erets to AArch32 SVC 0x00108000.
 * [I] The loader's own EL3 stage-1 tables identity-map the 64-bit segment
 * 0x8_00000000, and its sequence writes the mailbox word at 0x8_00107F00 and
 * the TRNG copy destination 0x8_03E210FC. cp-loader-exec aliases the first
 * 256 MiB of cp_ram[0] there; a 64-bit PA above 4 GiB is not the 32-bit
 * catch-all, so without the alias those accesses are unassigned memory.
 */
#define CP_LOADER_ENTRY     0xFE049000ULL
#define CP_DRAM_ALIAS       0x800000000ULL
#define CP_DRAM_ALIAS_SIZE  0x10000000ULL
/*
 * [A] Declared AP-handshake stand-in for the loader's "CM:wait com fin" step
 * (cp-pcie-ep=respond, default off). The loader writes STBY (0x59425453) to
 * 0x8_00107F00 - PA 0x00107F00 - at loader file 0x3FF0..0x4008 and then reads
 * it expecting JUMP (0x504D554A: `mov w9,#0x554a` / `movk w9,#0x504d,lsl16`
 * at loader file 0x4048/0x404c). Nothing in loader_spi.bin writes JUMP: on
 * hardware an external producer (AP or a companion core) must. This cell stores
 * the last written word, answers JUMP while it holds STBY, and a write of 0
 * clears it. It is reachable through both the 32-bit PA and the loader alias,
 * has no other behaviour, and never stands in for guest code.
 */
#define CP_PCIE_EP_ADDR     0x00107F00ULL
#define CP_PCIE_EP_ALIAS    0x800107F00ULL
#define CP_PCIE_EP_SIZE     4
#define CP_PCIE_EP_STBY     0x59425453U   /* "STBY" little-endian bytes */
#define CP_PCIE_EP_JUMP     0x504D554AU   /* "JUMP" little-endian bytes */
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
/*
 * [O] PBL-timer channel INTIDs, from the image's own static INTNO table at
 * 0x00E8C1F0 (0x1C-byte entries: +0x0C INTID, +0x14 Thumb handler, terminated by
 * the 0xFFFFFFFF sentinel at entry 0 or a null handler):
 *
 *   entry 83  0x00E8CB04  INTID 0x19D (413)  handler 0x005F29D8  channel 0
 *   entry 84  0x00E8CB20  INTID 0x19E (414)  handler 0x005F2C10  channel 1
 *   entry 85  0x00E8CB3C  INTID 0x19F (415)  handler 0x005F2C18  channel 2
 *   entry 86  0x00E8CB58  INTID 0x1A0 (416)  handler 0x005F2C20  channel 3
 *
 * The handlers are `mov r0,#ch; b 0x5F29E0`, which reads 0xF1042000+ch*0x1000's
 * flag word (+0x4, W1C bit 0) and dispatches the channel callback. The image
 * programs those four channels through its own HAL (`0xBDE670`: ctrl +0x0,
 * flags +0x4, compare +0x8, counter +0xC) with ctrl 0x1122 =
 * START|compare-arm|IRQ-enable|1 MHz and a +0x8 compare of now+delta [O in
 * cp-trace-005's `a6700-timer*` log]. The generic a6700-timer model produces the
 * compare match and level IRQ only with `compare-irq` on; this machine wires that
 * opt-in (cp-timer-irq=on), default off.
 *
 * The GIC's external input line is the SPI number (INTID - 32), exactly as the
 * AP machine's A6700_TIMER_SPI0 200 -> INTID 232 shows: INTID 413 is line 381.
 */
#define CP_TIMER_INTID0 413
#define CP_TIMER_SPI0   (CP_TIMER_INTID0 - 32)   /* GIC input line, INTID 413 */
#define CP_TIMER_NIRQ   4
/*
 * [O] PL330/DMA330 pair at 0xF1056000 (controller 0) and 0xF1057000
 * (controller 1), 4 KiB each: the image's DMA initialiser `0x00BD9C38` (called
 * as `0x00572E18(5)` from `tsk_init` entry 0x96, timeout 5*1000 units) builds
 * `0xF1056000 + ctrl<<12`, reads the controller word at `+0x0`, and treats
 * `(word & 0xF) == 0` as idle after its SCU reset (module ids 8 and 9 through
 * `0xBD307E`/`0xBD30B6`). It then enables eight channel INTIDs plus one manager
 * INTID per controller, both from the image's static INTNO table:
 *
 *   ctrl 0: channels 0x138..0x13F (312..319), manager 0x158 (344)
 *   ctrl 1: channels 0x159..0x160 (345..352), manager 0x179 (377)
 *
 * `0xBD9C4E mov.w r2,#0x138` + `0xBD9CEA adds r5,#0x21` step the base by 0x21 per
 * controller, and 0x00CCE340/0x00CCE380 map logical channels 0..7 to controller 0
 * and 8..15 to controller 1 (local channel 0..7) [O]. The per-channel config word
 * the image later writes is `0xF1058000 + ctrl*0x1000 + ch*0x20 + 0x110`
 * (`0xBDA084`); that page is NOT part of this model and stays unmapped.
 *
 * [A] cp-dma-window=on maps exactly the two controller pages as plain 4 KiB
 * storage: reads return the last written word, reset value 0 (which the
 * initialiser reads as idle), no command/descriptor execution and no completion
 * interrupt. The engine's command registers, descriptor format and status bits
 * beyond `+0x0 & 0xF` are not measured, so nothing else is answered.
 */
#define CP_DMA0_BASE    0xF1056000ULL
#define CP_DMA1_BASE    0xF1057000ULL
#define CP_DMA_PAGE     0x1000
/*
 * [O] AIF/AIC image-data port register page 0xF3411000 (4 KiB). The image's
 * own port table at 0x010E391C (12-byte entries: +0x0 register base, +0x4
 * secondary register base, +0x8 cfg byte {present, shift nibble, 0xFF}) and
 * its name table at 0x010E50D4 ("PBL_AIC_PORT_...") put the CAM0/CAM1
 * group-0/1 port registers in this page:
 *
 *   row 16 PBL_AIC_PORT_G1_CAM0_L0_R2 base 0xF3411000 field shift 2
 *   row  6 PBL_AIC_PORT_G0_CAM0_L0_W2 base 0xF3411000 field shift 5
 *   row 30 PBL_AIC_PORT_G1_CAM0_L0_W0 shift 3, row 32 .._W1 shift 4
 *
 * and the secondary register group at base+0x300 row 16 / base+0x480 row 6.
 * The first MMIO of the post-tsk_init task is the read-modify-write of +0x8
 * for row 16 at 0x00B44894 (FUN_00B4486E = "RMW a 4-bit field of word
 * base+8", called from the port-table walk FUN_0076F654 at 0x0076F690 with
 * port 16 and value 1). FUN_0076F654 is entered from FUN_00760B70 on cpu 2.
 *
 * [A] cp-aif-window=on maps exactly this one page as plain storage: reads
 * return the last written word, reset 0. In the image, +0x8 is written only
 * by that field setter (FUN_00B4486E / FUN_00B44904 for +0x18); the setter's
 * own read only preserves the bits outside the field and no code branches on
 * the value, so plain storage reproduces the guest's own writes exactly.
 * NOT modelled: any hardware-set port status/run bit, the module clock gate
 * the same function enables afterwards (INTIDs 0x30..0x34/0xBC), transfers,
 * interrupts. The other AIF port pages (0xF3511000, 0xF3822000, 0xF3922000,
 * 0xF3832000, 0xF3932000, 0xF3C11000, 0xF3C22000, 0xF3C32000, 0xF3580000,
 * 0xF3582000, ...) stay unmapped and fail closed.
 */
#define CP_AIF_PORT0_BASE 0xF3411000ULL
#define CP_AIF_PAGE       0x1000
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
    char *preload;
    bool loader;
    bool loader_exec;
    bool pcie_ep;
    bool timer_irq;
    bool dma_window;
    bool aif_window;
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

/*
 * [O] The window resolver at 0xCD0960 maps the 64-bit segments 0xFE000000 and
 * 0xFE800000 identity, each with length 0x500000 (E9217). The loader stage
 * places DGU at 0xFE040800, LdrBkup at 0xFE048800, MIS at 0xFE080000 and the
 * PCIe PHY at 0xFE0A0000, so these two windows must be RAM before preloads are
 * applied. They are opt-in (cp-loader=on) to keep the default fail-closed.
 */
static const struct { hwaddr base; uint64_t size; const char *name; } cp_loader_ram[] = {
    { 0xFE000000, 0x00500000, "cp.loader0" },
    { 0xFE800000, 0x00500000, "cp.loader1" },
};

static struct {
    bool stop;
    unsigned logged;
    hwaddr seen[CP_MAX_LOGGED];
} cp_mmio;

static void cp_unmapped(hwaddr addr, unsigned size, const char *what, uint64_t val)
{
    ARMCPU *cpu = ARM_CPU(current_cpu);
    CPUARMState *env = cpu ? &cpu->env : NULL;

    fprintf(stderr, "a6700-cp: UNMAPPED %s addr=0x%08" HWADDR_PRIx
            " size=%u val=0x%" PRIx64,
            what, addr, size, val);
    if (env && is_a64(env)) {
        /*
         * AArch64 state (cp-loader-exec): regs[15] is a general register, not
         * the PC, so print the 64-bit PC with 16 digits plus the exception
         * level. QEMU keeps PSTATE.M in env->pstate and arm_current_el() reads
         * extract32(pstate, 2, 2). The AArch32 line keeps its eight-digit shape.
         */
        fprintf(stderr, " pc=0x%016" PRIx64 " el=%d\n", env->pc,
                extract32(env->pstate, 2, 2));
    } else {
        fprintf(stderr, " pc=0x%08x\n", env ? env->regs[15] : 0);
    }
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

/*
 * [A] cp-pcie-ep=respond: the four-byte handshake cell the loader waits on
 * (CP_PCIE_EP_* above). It is one 4-byte IO region and one alias of it at the
 * loader's 0x8_00107F00, so the 32-bit PA and the aliased view share one word.
 * Reads return JUMP while the stored word is STBY; every other read returns
 * the stored word. No interrupt, queue, link state or timing is modelled.
 */
typedef struct CpPcieEp {
    MemoryRegion mr;
    uint32_t word;
} CpPcieEp;

static uint64_t cp_pcie_ep_read(void *opaque, hwaddr off, unsigned size)
{
    CpPcieEp *s = opaque;
    uint32_t v = s->word;

    if (v == CP_PCIE_EP_STBY) {
        v = CP_PCIE_EP_JUMP;
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void cp_pcie_ep_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CpPcieEp *s = opaque;
    unsigned shift = (off & 3) * 8;
    uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;

    s->word = (s->word & ~mask) | (((uint32_t)val << shift) & mask);
}

static const MemoryRegionOps cp_pcie_ep_ops = {
    .read = cp_pcie_ep_read,
    .write = cp_pcie_ep_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cp_create_pcie_ep(MemoryRegion *sysmem)
{
    CpPcieEp *s = g_new0(CpPcieEp, 1);
    MemoryRegion *alias = g_new0(MemoryRegion, 1);

    memory_region_init_io(&s->mr, NULL, &cp_pcie_ep_ops, s, "cp.pcie-ep",
                          CP_PCIE_EP_SIZE);
    memory_region_add_subregion_overlap(sysmem, CP_PCIE_EP_ADDR, &s->mr, 1);
    memory_region_init_alias(alias, NULL, "cp.pcie-ep-alias", &s->mr, 0,
                             CP_PCIE_EP_SIZE);
    memory_region_add_subregion_overlap(sysmem, CP_PCIE_EP_ALIAS, alias, 1);
}

/*
 * [A] One CpResetCtx per CPU: the reset PC is CP_ENTRY on the default AArch32
 * path and the loader link base on cp-loader-exec. The reset hook is the only
 * place the board sets the start PC; the loader's own eret sets the rest.
 */
typedef struct CpResetCtx {
    ARMCPU *cpu;
    uint64_t pc;
} CpResetCtx;

static void cp_reset(void *opaque)
{
    CpResetCtx *ctx = opaque;

    /* CPU reset (registered earlier) left EL3/SVC mode, IRQ/FIQ masked, MMU off. */
    cpu_set_pc(CPU(ctx->cpu), ctx->pc);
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

static bool cp_range_inside(hwaddr addr, size_t len, hwaddr base, uint64_t size)
{
    uint64_t end;

    if (addr < base || addr > base + size || len > base + size - addr) {
        return false;
    }
    end = addr + len;
    return end <= base + size && end >= addr;
}

static bool cp_preload_target_ok(hwaddr addr, size_t len, bool loader)
{
    for (size_t i = 0; i < ARRAY_SIZE(cp_ram); i++) {
        if (cp_range_inside(addr, len, cp_ram[i].base, cp_ram[i].size)) {
            return true;
        }
    }
    if (loader) {
        for (size_t i = 0; i < ARRAY_SIZE(cp_loader_ram); i++) {
            if (cp_range_inside(addr, len, cp_loader_ram[i].base,
                                cp_loader_ram[i].size)) {
                return true;
            }
        }
    }
    return false;
}

/*
 * Opt-in loader-state preload: semicolon-separated ADDR=PATH entries. A target
 * inside the CP image (for example the resource/window tables) is patched into
 * the image buffer before the image ROM blob is registered, because QEMU
 * rejects two overlapping ROM regions. Every other target becomes a reset-time
 * blob after the image and Backup loaders. The target must be inside cp_ram, or
 * inside cp_loader_ram with cp-loader=on; anything else is refused before QEMU
 * starts, never mapped silently.
 */
typedef struct CpPreload {
    hwaddr addr;
    uint8_t *data;
    size_t len;
    bool image_patch;
} CpPreload;

static void cp_preload_free(gpointer opaque)
{
    CpPreload *p = opaque;

    g_free(p->data);
    g_free(p);
}

static GPtrArray *cp_parse_preloads(SonyA6700CpState *s)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(cp_preload_free);
    gchar **items;

    if (!s->preload) {
        return out;
    }
    items = g_strsplit(s->preload, ";", -1);
    for (guint i = 0; items[i]; i++) {
        char *item = items[i];
        char *eq, *end;
        unsigned long long addr;
        gchar *data;
        gsize len;
        GError *err = NULL;
        CpPreload *p;

        if (*item == '\0') {
            continue;
        }
        eq = strchr(item, '=');
        if (!eq) {
            error_report("sony-a6700-cp: cp-preload entry needs ADDR=PATH: %s",
                         item);
            exit(1);
        }
        *eq = '\0';
        errno = 0;
        addr = g_ascii_strtoull(item, &end, 0);
        if (errno || end == item || *end || addr > UINT32_MAX) {
            error_report("sony-a6700-cp: cp-preload bad address: %s", item);
            exit(1);
        }
        if (!g_file_get_contents(eq + 1, &data, &len, &err)) {
            error_report("sony-a6700-cp: cannot read %s: %s", eq + 1,
                         err->message);
            exit(1);
        }
        if (len == 0 || !cp_preload_target_ok(addr, len, s->loader)) {
            error_report("sony-a6700-cp: cp-preload 0x%llx+0x%zx is outside "
                         "mapped RAM (cp-loader=%s)", addr, len,
                         s->loader ? "on" : "off");
            exit(1);
        }
        p = g_new0(CpPreload, 1);
        p->addr = addr;
        p->data = (uint8_t *)data;
        p->len = len;
        g_ptr_array_add(out, p);
    }
    g_strfreev(items);
    return out;
}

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
    GPtrArray *preloads;
    MemoryRegion *low_dram = NULL;
    uint8_t *data;
    gsize len;

    /*
     * cp-loader-exec is the AArch64 loader stage: cortex-a53 cores with
     * EL3/EL2, reset at the loader_spi.bin base. It needs the cp-loader
     * windows (the loader image, its tables and MIS live in 0xFE0...).
     *
     * Core count: every core resets at 0xFE049000 and the loader itself
     * decides what each one does from MPIDR (x19 = core id):
     *   - core 0 builds the EL3 tables, enables its MMU, writes the release
     *     mailbox at 0xFE005000 (byte +0x1c+cpu = 0 ready, word +0xc+4*cpu =
     *     entry) and runs the boot sequence;
     *   - cores 1..3 mark their own byte 0xFF and wait in the poll stub at
     *     0xFE0494C0 for that byte to read 0, then branch to the release word.
     * The loader releases twice: 0xFE049000 during the core-0 prologue (the
     * secondaries re-enter and park) and 0xFE0494F8 at the cpapp hand-off
     * (they eret to 0x00108000). cp-cores=1 is allowed and still reaches the
     * eret, but cpapp's four-slot boot-step barrier at 0x019E9614 can then
     * never complete; cp-cores=2..4 is the documented multi-core contract
     * [A]. The default (off) path keeps cortex-a15, no EL3/EL2 and CP_ENTRY.
     */
    if (s->loader_exec) {
        if (!s->loader) {
            error_report("sony-a6700-cp: cp-loader-exec=on requires cp-loader=on");
            exit(1);
        }
        machine->cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    }
    if (s->pcie_ep && !s->loader_exec) {
        error_report("sony-a6700-cp: cp-pcie-ep=respond requires cp-loader-exec=on "
                     "(the handshake belongs to the loader stage)");
        exit(1);
    }

    /* TCG sizes its per-thread contexts from -smp, so it must equal cp-cores. */
    if (machine->smp.cpus != s->cp_cores) {
        error_report("sony-a6700-cp: -smp %u must equal cp-cores %u",
                     machine->smp.cpus, s->cp_cores);
        exit(1);
    }
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", s->cp_cores);
    qdev_prop_set_uint32(gic, "num-irq", CP_NUM_SPI + GIC_INTERNAL);
    /*
     * [A] The GIC stays non-security-extended in both modes: no loader-stage
     * access to 0xF13A1000 is measured yet, so enabling the GICv2 security
     * extensions with EL3 would add an unmeasured contract.
     */
    qdev_prop_set_bit(gic, "has-security-extensions", false);
    sysbus_realize_and_unref(gicbus, &error_fatal);
    sysbus_mmio_map(gicbus, 0, CP_GIC_DIST);
    sysbus_mmio_map(gicbus, 1, CP_GIC_CPU);

    /*
     * [A] The CP uses the same PBL timer layout as the AP (ctrl +0x0, flags +0x4,
     * 0xF1042000 + ch*0x1000, word accesses; 16 channels cover the code's ch <= 8).
     * Same IP block on the CP LSI is assumed, not proven. The registered
     * a6700-timer type is reused by name. The compare-match IRQ is wired only with
     * cp-timer-irq=on (CP_TIMER_INTID0 above); the default keeps the timer as plain
     * storage with no compare event, which is what every pre-E9224 receipt shows.
     */
    timer = qdev_new("a6700-timer");
    if (s->timer_irq) {
        qdev_prop_set_bit(timer, "compare-irq", true);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(timer), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(timer), 0, 0xF1042000ULL);
    if (s->timer_irq) {
        /*
         * [O] INTIDs from the image's static INTNO table (CP_TIMER_INTID0 above).
         * This is a delivery contract only: the counter, the ctrl/compare
         * programming and the ISR are the guest's. No clock rate, tick period or
         * ADC conversion is implied.
         */
        for (uint32_t i = 0; i < CP_TIMER_NIRQ; i++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(timer), i,
                               qdev_get_gpio_in(gic, CP_TIMER_SPI0 + i));
        }
    }

    /*
     * TCG refuses aarch64=off on cortex-a53; the AArch32-only a15 is used on the
     * default path. QEMU builds MPIDR with Aff0 = cpu_index (8 cores per cluster),
     * which is the core number the image reads from CP15. All cores start at
     * 0x108000 together: [A] the real release mechanism is unknown. On
     * cp-loader-exec the cortex-a53 cores start in EL3 at 0xFE049000 and reach
     * cpapp only through the loader's own mailbox release and eret.
     */
    for (uint32_t i = 0; i < s->cp_cores; i++) {
        Object *cpuobj = object_new(machine->cpu_type);
        DeviceState *cpudev = DEVICE(cpuobj);
        int ppibase = CP_NUM_SPI + i * GIC_INTERNAL + GIC_NR_SGIS;
        CpResetCtx *rctx = g_new0(CpResetCtx, 1);

        object_property_set_bool(cpuobj, "has_el3", s->loader_exec, &error_fatal);
        object_property_set_bool(cpuobj, "has_el2", s->loader_exec, &error_fatal);
        if (!s->loader_exec) {
            /* AArch32 SVC on the default path. */
            define_one_arm_cp_reg(ARM_CPU(cpuobj), &cp_ectlr);
        }
        object_property_set_int(cpuobj, "reset-cbar", CP_GIC_CBAR, &error_fatal);
        /*
         * [I] 2 MHz: the image stores 0x1E8480 at 0x625104..0x625114 and 0x6252B4
         * (not shown to be written to CNTFRQ); the main machine also uses 2 MHz.
         * [O] The loader writes the same 0x1E8480 to CNTFRQ_EL0.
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
        rctx->cpu = ARM_CPU(cpuobj);
        rctx->pc = s->loader_exec ? CP_LOADER_ENTRY : CP_ENTRY;
        qemu_register_reset(cp_reset, rctx);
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
        if (i == 0) {
            low_dram = mr;
        }
    }
    if (s->loader_exec) {
        /*
         * [O] The loader's EL3 tables map 0x8_00000000 (its stage-1 descriptor
         * list at file 0x2950 lists 0x800000000..0x800200000 and
         * 0x800200000..0x805000000), and the sequence touches 0x8_00107F00 and
         * 0x8_03E210FC. Both fall inside the first 256 MiB, so one alias of
         * cp_ram[0]'s head covers them; an access above 0x8_0FFFFFFF therefore
         * stays unmapped and is not silently answered.
         */
        MemoryRegion *alias = g_new0(MemoryRegion, 1);

        memory_region_init_alias(alias, NULL, "cp.dram-alias", low_dram, 0,
                                 CP_DRAM_ALIAS_SIZE);
        memory_region_add_subregion(sysmem, CP_DRAM_ALIAS, alias);
    }
    if (s->loader) {
        for (size_t i = 0; i < ARRAY_SIZE(cp_loader_ram); i++) {
            MemoryRegion *mr = g_new0(MemoryRegion, 1);

            memory_region_init_ram(mr, NULL, cp_loader_ram[i].name,
                                   cp_loader_ram[i].size, &error_fatal);
            memory_region_add_subregion(sysmem, cp_loader_ram[i].base, mr);
        }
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
    /*
     * [A] Scaffold windows reached only after the unit-config stream resolves
     * and INIT1 continues past 0xC0135E (run 040, diagnostic mmio-stop=off):
     * 0xF1040000 is pbl_adc channel 0 and 0xF1041000 is pbl_adc channel 1
     * (16-bit registers +0x00..+0x50 in each page; the helpers compute
     * 0xF1040000 + (ch << 12) + off, and no 0xF1050xxx register reference
     * exists in cpapp-b.bin, docs/A6700_CP_STREAM_LINK.md §1/§4.1). The
     * "boot_init_dsp_drv_uart : BACKUP READ ERROR" line is a separate BK4
     * group-0x76 lookup, not this block. 0xF4830000/0xF4840000/0xF4850000 are
     * the three 8-channel stream-link instances (+0xF8/+0x100 writes of
     * 0/0x3FF) and 0xF4930000 is their global control page (+0xE4..+0xEC
     * writes). Plain stored values are [A]: no ADC conversion, link transfer,
     * clock or reset behaviour is modelled, and a poll on a status bit that
     * only hardware sets will spin. Each block is one 4 KiB page until an
     * access proves a larger extent.
     */
    cp_create_regs(sysmem, "cp-adc0", 0xF1040000, 0x1000, false);
    cp_create_regs(sysmem, "cp-adc1", 0xF1041000, 0x1000, false);
    cp_create_regs(sysmem, "cp-dev-f483", 0xF4830000, 0x1000, false);
    cp_create_regs(sysmem, "cp-dev-f484", 0xF4840000, 0x1000, false);
    cp_create_regs(sysmem, "cp-dev-f485", 0xF4850000, 0x1000, false);
    cp_create_regs(sysmem, "cp-dev-f493", 0xF4930000, 0x1000, false);
    /* [A] The same stream-link accessor library continues at +0x4200..+0x4500. */
    cp_create_regs(sysmem, "cp-hs", 0xF4800000, 0x10000, false);
    if (s->dma_window) {
        /*
         * [A] cp-dma-window: the two PL330/DMA330 controller pages the entry-0x96
         * initialiser (0xBD9C38) resets and probes at +0x0 (CP_DMA0_BASE above).
         * Plain storage, reset 0, no command execution and no completion IRQ; the
         * per-channel config page 0xF1058000 is deliberately not mapped.
         */
        cp_create_regs(sysmem, "cp-dma0", CP_DMA0_BASE, CP_DMA_PAGE, false);
        cp_create_regs(sysmem, "cp-dma1", CP_DMA1_BASE, CP_DMA_PAGE, false);
    }
    if (s->aif_window) {
        /*
         * [A] cp-aif-window: the single AIF/AIC port register page the first
         * post-tsk_init task touches (CP_AIF_PORT0_BASE above). Plain storage,
         * reset 0, no status bit, no clock gate, no transfer. One page only:
         * the rest of the port family stays fail-closed.
         */
        cp_create_regs(sysmem, "cp-aif-port0", CP_AIF_PORT0_BASE, CP_AIF_PAGE, false);
    }
    if (s->loader_exec) {
        /*
         * [A] The loader's PCIe controller register traffic (diagnostic
         * cp-run-067, loader file 0x3268..0x32DC and 0x3470..0x3574):
         * 0xF6400000/08/0C/18/1C/2C/34/3C/710/80C/890 and 0xF6500010..24.
         * Two plain 4 KiB pages of stored values, no PCIe core, link, timer or
         * interrupt behaviour. Declared only in loader-exec mode so the default
         * AArch32 path and its fail-closed map are unchanged.
         */
        cp_create_regs(sysmem, "cp-loader-pcie0", 0xF6400000, 0x1000, false);
        cp_create_regs(sysmem, "cp-loader-pcie1", 0xF6500000, 0x1000, false);
    }
    if (s->pcie_ep) {
        cp_create_pcie_ep(sysmem);
    }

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
    preloads = cp_parse_preloads(s);
    for (guint i = 0; i < preloads->len; i++) {
        CpPreload *p = g_ptr_array_index(preloads, i);

        if (p->addr < CP_ENTRY + len && p->addr + p->len > CP_ENTRY) {
            if (!cp_range_inside(p->addr, p->len, CP_ENTRY, len)) {
                error_report("sony-a6700-cp: cp-preload 0x%llx+0x%zx crosses "
                             "the cp-image end", p->addr, p->len);
                exit(1);
            }
            memcpy(data + (p->addr - CP_ENTRY), p->data, p->len);
            p->image_patch = true;
        }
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
    for (guint i = 0; i < preloads->len; i++) {
        CpPreload *p = g_ptr_array_index(preloads, i);
        char *name;

        if (p->image_patch) {
            continue;
        }
        name = g_strdup_printf("cp-preload-%u", i);
        rom_add_blob_fixed(name, p->data, p->len, p->addr);
        g_free(name);
    }
    g_ptr_array_free(preloads, true);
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

static char *cp_get_preload(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->preload);
}

static void cp_set_preload(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->preload);
    s->preload = g_strdup(value);
}

static bool cp_get_loader(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->loader;
}

static void cp_set_loader(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->loader = value;
}

static bool cp_get_loader_exec(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->loader_exec;
}

static void cp_set_loader_exec(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->loader_exec = value;
}

static char *cp_get_pcie_ep(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->pcie_ep ? "respond" : "");
}

static void cp_set_pcie_ep(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    if (!value || !*value || !g_ascii_strcasecmp(value, "off") ||
        !g_ascii_strcasecmp(value, "none") ||
        !g_ascii_strcasecmp(value, "false")) {
        s->pcie_ep = false;
    } else if (!g_ascii_strcasecmp(value, "respond") ||
               !g_ascii_strcasecmp(value, "on") ||
               !g_ascii_strcasecmp(value, "true")) {
        s->pcie_ep = true;
    } else {
        error_setg(errp, "cp-pcie-ep must be 'respond' (or off/none): %s", value);
    }
}

static bool cp_get_mmio_stop(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->mmio_stop;
}

static void cp_set_mmio_stop(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->mmio_stop = value;
}

static bool cp_get_timer_irq(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->timer_irq;
}

static void cp_set_timer_irq(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->timer_irq = value;
}

static bool cp_get_dma_window(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->dma_window;
}

static void cp_set_dma_window(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->dma_window = value;
}

static bool cp_get_aif_window(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->aif_window;
}

static void cp_set_aif_window(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->aif_window = value;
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
    SONY_A6700_CP_MACHINE(obj)->loader = false;
    SONY_A6700_CP_MACHINE(obj)->loader_exec = false;
    SONY_A6700_CP_MACHINE(obj)->pcie_ep = false;
    SONY_A6700_CP_MACHINE(obj)->timer_irq = false;
    SONY_A6700_CP_MACHINE(obj)->dma_window = false;
    SONY_A6700_CP_MACHINE(obj)->aif_window = false;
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
    object_class_property_add_bool(oc, "cp-loader", cp_get_loader, cp_set_loader);
    object_class_property_set_description(oc, "cp-loader",
                                          "Map the 0xFE000000/0xFE800000 loader windows "
                                          "as 5 MiB RAM each (default: off, fail-closed)");
    object_class_property_add_bool(oc, "cp-loader-exec", cp_get_loader_exec,
                                   cp_set_loader_exec);
    object_class_property_set_description(oc, "cp-loader-exec",
                                          "Reset cortex-a53 cores at 0xFE049000 in EL3 with "
                                          "EL2, map 0x8_00000000 over the first 256 MiB of "
                                          "DRAM and let the loader eret to 0x00108000 "
                                          "(requires cp-loader=on; the loader releases "
                                          "cp-cores 2..4 through 0xFE005000; default: off)");
    object_class_property_add_str(oc, "cp-pcie-ep", cp_get_pcie_ep, cp_set_pcie_ep);
    object_class_property_set_description(oc, "cp-pcie-ep",
                                          "Answer JUMP (0x504D554A) on reads of PA "
                                          "0x00107F00 while it holds STBY (0x59425453); "
                                          "'respond' enables it (requires cp-loader-exec=on; "
                                          "default: off)");
    object_class_property_add_str(oc, "cp-preload", cp_get_preload, cp_set_preload);
    object_class_property_set_description(oc, "cp-preload",
                                          "Semicolon-separated ADDR=PATH reset-time blobs "
                                          "inside mapped RAM (default: none)");
    object_class_property_add_bool(oc, "mmio-stop", cp_get_mmio_stop,
                                   cp_set_mmio_stop);
    object_class_property_set_description(oc, "mmio-stop",
                                          "Exit 2 on the first unmapped access (default: on); "
                                          "off logs the first 64 distinct addresses and "
                                          "returns 0 (diagnostic only)");
    object_class_property_add_bool(oc, "cp-timer-irq", cp_get_timer_irq,
                                   cp_set_timer_irq);
    object_class_property_set_description(oc, "cp-timer-irq",
                                          "Raise the PBL timer compare-match IRQ: the "
                                          "a6700-timer compare event on GIC INTIDs 413..416 "
                                          "(channels 0..3, the image's static INTNO table at "
                                          "0x00E8CB04) instead of plain storage with no "
                                          "compare event (default: off)");
    object_class_property_add_bool(oc, "cp-dma-window", cp_get_dma_window,
                                   cp_set_dma_window);
    object_class_property_set_description(oc, "cp-dma-window",
                                          "Map the two PL330/DMA330 controller pages "
                                          "0xF1056000/0xF1057000 (4 KiB each) as plain "
                                          "storage, reset 0 = idle, no command execution "
                                          "and no completion IRQ (default: off, fail-closed)");
    object_class_property_add_bool(oc, "cp-aif-window", cp_get_aif_window,
                                   cp_set_aif_window);
    object_class_property_set_description(oc, "cp-aif-window",
                                          "Map the AIF/AIC port register page 0xF3411000 "
                                          "(4 KiB, port rows 6/16/30/32) as plain storage, "
                                          "reset 0, no status bit, no clock gate and no "
                                          "transfer; the other port pages stay unmapped "
                                          "(default: off, fail-closed)");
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
