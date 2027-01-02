/*
 * Sony ILCE-6400 (BIONZ X / CXD90045 / ARM-CXD900X0) Machine Model
 *
 * Initial Milestone 1 bring-up machine derived from verified CXD90045
 * L2 hardware contracts (src/a6400/machine/soc_cxd90045.py):
 *   - Machine ID: 0x00000DA9 (3497, ARM-CXD900X0)
 *   - RAM bank 0: 0x00000000 .. 0x40000000 (1 GiB)
 *   - RAM bank 1: 0x80000000 .. 0xBF800000 (1016 MiB)
 *   - SRAM:       0xFE000000 .. 0xFE220000 (2 MiB + 128 KiB; backs the two 0xA0480-byte
 *                 Y8 live-view planes the guest programs at 0xFE060000 / 0xFE16A400, E0712)
 *   - A9MPCore:   0xF8000000 (GIC CPU @ 0xF8000100, GIC Dist @ 0xF8001000)
 *   - PL011 UART0:0xF2000000 (IRQ 150 -> SPI 118)
 *   - PL011 UART3:0xF2003000 (IRQ 120 -> SPI 88, null chardev)
 *   - CXD4115 timer: 0xF2403000, channel n -> IRQ 153 + n (E0522)
 *   - 4 x Cortex-A5 (E0522: secondaries released through SRAM mailbox
 *     0xFE005010 + 4 * (cpu - 1) by cxd900x0_smp_init)
 *   - CRCDC Clk:  0xF2A31000 (+0x30 bit 0 ready)
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/core/loader.h"
#include "qemu/bswap.h"
#include "qemu/error-report.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "hw/core/boards.h"
#include "hw/core/irq.h"
#include "hw/core/split-irq.h"
#include "hw/char/pl011.h"
#include "hw/cpu/a9mpcore.h"
#include "hw/misc/unimp.h"
#include "hw/core/qdev-properties.h"
#include "monitor/qdev.h"
#include "hw/sd/sd.h"
#include "hw/sd/sdhci.h"
#include "hw/misc/cxd90014_sio.h"
#include "hw/misc/cxd90014_adc.h"
#include "qemu/cutils.h"
#include "hw/core/or-irq.h"
#include "hw/misc/cxd90045_cam.h"
#include "hw/misc/cxd90045_dfe.h"
#include "hw/misc/cxd90045_fe.h"
#include "hw/misc/cxd90045_i2c.h"
#include "hw/misc/cxd90045_jpeg.h"
#include "hw/misc/cxd90045_peripherals.h"
#include "hw/core/sysbus.h"
#include "system/block-backend-global-state.h"
#include "system/blockdev.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "system/system.h"
#include "migration/vmstate.h"
#include "exec/translation-block.h"
#include "target/arm/cpu.h"
#include "ui/input.h"

#define CXD90045_MACHINE_ID      0x00000DA9
#define CXD90045_RAM0_BASE       0x00000000ULL
#define CXD90045_RAM0_SIZE       (1 * GiB)
#define CXD90045_RAM1_BASE       0x80000000ULL
#define CXD90045_RAM1_SIZE       (1016 * MiB)

static uint64_t sony_active_ram1_size(void);
static uint64_t sony_active_sg_clock_hz(void);
#define CXD90045_SRAM_BASE       0xFE000000ULL
/*
 * The stock guest programs two 1024-wide Y8 live-view planes at 0xFE060000 and 0xFE16A400
 * (pitch 0x480 x 570 lines = 0xA0480 bytes each), so a 1 MiB window truncates the second plane:
 * its DMA writes fall into unassigned memory and the VPH composes zeros (E0712, re-confirmed by
 * the 2026-11-29 probe: fe060000 held bars, fe16a400 read back all zero).  0x220000 covers both.
 */
#define CXD90045_SRAM_SIZE       (0x220000ULL)

#define CXD90045_PERIPH_BASE     0xF8000000ULL
#define CXD90045_UART0_BASE      0xF2000000ULL
#define CXD90045_UART0_SPI       (150 - 32)
#define CXD90045_UART3_BASE      0xF2003000ULL
#define CXD90045_UART3_SPI       (120 - 32)
#define CXD90045_TIMER_BASE      0xF2403000ULL
#define CXD90045_TIMER_IRQ0      153
#define CXD90045_WDT_BASE        0xF2402000ULL
#define CXD90045_MAX_CPUS        4
#define CXD90045_SIO_BASE        0xF2405000ULL
#define CXD90045_SIO_IRQ0        201
#define CXD90045_GPIO_BASE       0xF2910000ULL
#define CXD90045_ADC_BASE        0xF2406000ULL
#define CXD90045_ADC_IRQ0        215

/*
 * GPIO input levels at reset (E0526, E0651), "port.pin" pins that read 1:
 *  - input.ko GPIO keys marked active low ("L") in the a6400 key table
 *    (/proc/udm/input): P0.3 (0x70FD), P0.4 (0x70FE), P0.7 (0x70DC),
 *    P0.10 (0x1F0 MOVIE), P0.11 (0x70C6), P1.1 (0x70EF) -> released;
 *  - P0.2 (rear-controls only): EVF eye-contact sensor (Backup F90427/28,
 *    polled by av-cam 0x6361ac28 -> KEY_OTHER_EYE_CONTACT 0x708B); active
 *    low, high = no eye contact so stock FINDER/MONITOR selects the rear LCD;
 *  - P0.1 and P1.5: body shutter S1/S2, idle high; the captured av-cam
 *    port map gives IRQs 122 and 142. P0.13 keeps its existing idle level.
 *  - P1.4: E-mount lens detect (a6400 Backup F9050C/0D = port 1 pin 4,
 *    IRQ 141 registered); active low on the a5000, high = empty mount
 *    [inference for the polarity]. Holding it low (lens present, unanswered)
 *    did not make av-cam start an SA function before SetContentTarget.
 * P9.22 carries both an "H" key (0x4C) and an "L" key (0x4B), i.e. a
 * two-position switch; it is left at 0 (0x4B side) [assumption].
 *
 * Sub-micro link lines (a6400 Backup ids, cf. a5000 RE_SUBMICRO_LINK.md):
 * request F904CA/CB = P2.5 (a5000 p3.17), strobe F90465/66 = P0.8 / IRQ 129
 * (a5000 p0.12), release-lock F9045F/60 = P0.9 / IRQ 130 (a5000 p0.7),
 * exposure F90200/01 = P1.2 / IRQ 139 (a5000 p0.16), S2REQ F90455/56 =
 * P7.15 (CPU output), CS F900B1/6D = P5.14.  All idle low.
 */
#define CXD90045_GPIO_RESET_HIGH "0.1,0.3,0.4,0.7,0.10,0.11,0.13,1.1,1.4,1.5"
/*
 * NFC RF-detect input (opt-in nfc-rfdet-idle=on).  Backup 0xF904DC/DD = 0/6
 * in every ILCE-6400 2.00 regional Backup (CX62600_*): RFDET = P0.6.  nfc.ko
 * nfc_rsrc_get_approach reads it with gpio_get_data_bit(); 0 = reader field
 * present.  On the start event (state 0 -> 1) a 0 makes the driver pend its
 * own RFDET IRQ (nfc_rsrc_set_irq_rfdet), and the RFDET handler then powers
 * the chip (SW = P7.10, Backup F904D8/D9) and sends the 9-byte set-parameter
 * frame through the SIO service.  No NFC chip is modelled, so that transfer
 * never completes: schedule_timeout(3000) at HZ=100 returns -ETIMEDOUT after
 * 30 s and nfc_rsrc_event_thread hits BUG() at nfc_event.c:319.  The idle
 * level with no phone near the camera is 1 (a6000 a6k_nfc.c, same driver).
 */
#define CXD90045_NFC_RFDET_PIN   "0.6"
#define CXD90045_SHUTTER_S1_LINE  1
#define CXD90045_SHUTTER_S2_LINE  (32 + 5)
#define CXD90045_SM_REQ_LINE     (2 * 32 + 5)
#define CXD90045_SM_STROBE_LINE  (0 * 32 + 8)
#define CXD90045_CRCDC_BASE      0xF2A31000ULL
#define CXD90045_GPES_BAR_BASE   0xF1000000ULL
#define CXD90045_GPES_SPI        (76 - 32)
#define CXD90045_SUGI_CLK_BASE   0xF3400000ULL
#define CXD90045_DFS_CTRL_BASE   0xF2916000ULL
#define CXD90045_L2C_STUB_BASE   0xF8002000ULL
#define CXD90045_EMMC0_BASE      0xF0304000ULL
#define CXD90045_EMMC0_SPI       (227 - 32)
#define CXD90045_MMC0_BASE       0xF0300000ULL
#define CXD90045_MMC0_SPI        (218 - 32)
#define CXD90045_MMC1_BASE       0xF0301000ULL
#define CXD90045_MMC1_SPI        (221 - 32)
#define CXD90045_MMC2_BASE       0xF0302000ULL
#define CXD90045_MMC2_SPI        (224 - 32)
#define CXD90045_EFUSE_CHIPID    0xF2915000ULL
#define CXD90045_SD_MODEREAD     0xF2915010ULL
#define CXD90045_ASV_BASE        0xF2927000ULL
#define CXD90045_XDMAC0_BASE     0xF0000000ULL
#define CXD90045_XDMAC0_SPI_BASE (189 - 32)
#define CXD90045_XDMAC1_BASE     0xF0010000ULL
#define CXD90045_XDMAC1_SPI_BASE (193 - 32)
#define CXD90045_LDEC_BASE       0xF2903000ULL
#define CXD90045_LDEC_IN_BASE    0xF0020000ULL
#define CXD90045_LDEC_IN_SIZE    0x10000ULL
#define CXD90045_LDEC_SPI        (171 - 32)
#define CXD90045_F2A01_BASE      0xF2A01000ULL

#define CXD90045_NUM_IRQS        256

static uint64_t cxd90045_crcdc_read(void *opaque, hwaddr offset, unsigned size)
{
    /* +0x30 bit 0 ready after clock control writes (E0423) */
    if (offset == 0x30) {
        return 0x1;
    }
    return 0;
}

static void cxd90045_crcdc_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
}

static const MemoryRegionOps cxd90045_crcdc_ops = {
    .read = cxd90045_crcdc_read,
    .write = cxd90045_crcdc_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

/*
 * Opt-in stateful CRCDC clock model (E0423): cxd900x0_update_crdm writes 1 to
 * [0xF2A31000 + 0x30], executes dsb, and polls bit 0 until it clears (0),
 * logging "CRCDC timeout" if bit 0 stays 1.  Off by default so historical
 * boot-scorer counts on the legacy +0x30 -> 0x1 stub do not change.
 */
typedef struct CxdCrcdcModel {
    MemoryRegion mmio;
    uint32_t regs[0x400];
} CxdCrcdcModel;

static bool sony_a6400_crcdc_model;

static uint64_t cxd90045_crcdc_model_read(void *opaque, hwaddr offset,
                                          unsigned size)
{
    CxdCrcdcModel *s = opaque;
    size_t idx = offset >> 2;

    if (offset == 0x30) {
        return s->regs[0x30 >> 2] & ~1U;
    }
    if (idx < ARRAY_SIZE(s->regs)) {
        return s->regs[idx];
    }
    return 0;
}

static void cxd90045_crcdc_model_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    CxdCrcdcModel *s = opaque;
    size_t idx = offset >> 2;

    if (offset == 0x30) {
        s->regs[0x30 >> 2] = (uint32_t)value & ~1U;
        return;
    }
    if (idx < ARRAY_SIZE(s->regs)) {
        s->regs[idx] = (uint32_t)value;
    }
}

static const MemoryRegionOps cxd90045_crcdc_model_ops = {
    .read = cxd90045_crcdc_model_read,
    .write = cxd90045_crcdc_model_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void cxd90045_crcdc_model_reset(void *opaque)
{
    CxdCrcdcModel *s = opaque;

    memset(s->regs, 0, sizeof(s->regs));
    /* av-cam 0x63a6f224 base-clock ratio word ([0xF2A31190] & 0xFF == 0x3F) */
    s->regs[0x190 >> 2] = 0x3FU;
}

static void cxd90045_create_crcdc_model(MemoryRegion *sysmem, int priority)
{
    CxdCrcdcModel *s = g_new0(CxdCrcdcModel, 1);

    cxd90045_crcdc_model_reset(s);
    memory_region_init_io(&s->mmio, NULL, &cxd90045_crcdc_model_ops, s,
                          "cxd90045.crcdc-model", 0x1000);
    memory_region_add_subregion_overlap(sysmem, CXD90045_CRCDC_BASE, &s->mmio,
                                        priority);
    qemu_register_reset(cxd90045_crcdc_model_reset, s);
}

static bool sony_get_crcdc_model(Object *obj, Error **errp)
{
    return sony_a6400_crcdc_model;
}

static void sony_set_crcdc_model(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "crcdc-model is a startup option");
        return;
    }
    sony_a6400_crcdc_model = enabled;
}

/*
 * Opt-in PCIe root complex link-up shell (pcie-linkup=on, default off).
 *
 * ILCE-7M3 4.04 vmlinux (175df4fc...): pcie_ctl_init (0x60122e90) records
 * channel 0 DBI at 0xF0140000, channel 1 at 0xF0180000, and each control block
 * at DBI + 0x20000; pcie_ctl_start (0x60122b24) programs the control block and
 * then polls ctrl+0x000 bit 30 (0x60122bb4) up to 1,000,000 times (0x000F4240)
 * before BUG() at pcie_ctl.c (movw r2, #0x1ab).  The a7 III kemco.txt enables
 * both channels (pcie.ch0_enable=Y, pcie.ch1_enable=Y), so without this shell
 * mmc_drv's deferred PCI start oopses at about 0.89 s.  The same contract is
 * modelled by qemu-a7c's sony_a7c.c (A7C_PCIE0_DBI / A7C_PCIE_LINK_UP).
 *
 * [assumption] Every register is plain storage and ctrl+0x000 always reports
 * the link as trained.  Without pcie-rootport=on no root-port header, config
 * window or endpoint is modelled (empty bus); this is not an observed camera
 * register trace.
 *
 * Opt-in root port on channel 1 (pcie-rootport=on, requires pcie-linkup=on).
 * ILCE-7M3 4.04 vmlinux: pcie_ctl_root_config (0x60122938) reads the root
 * port's own config space straight from DBI; pcie_ctl_cfg_io_set (0x6012295c)
 * writes (type << 16 | bus << 8 | slot << 3 | func) to DBI + 0x1110;
 * pcie_ctl_cfg_read (0x60122994) writes ~0 to DBI + 0x1000, reads the config
 * window, and returns 0x86 (unsupported request) when DBI + 0x1000 is then
 * non-zero.  pcie_ctl_start loads the channel 1 config window 0xBFE00000.
 * Without a root-port header, pcie_root_ctrl BUG()s at pcie.c:841 ("RC not
 * found") at about 11.35 s, as qemu-a7c's sony_a7c.c documents for the ILCE-7C.
 * The header values below are qemu-a7c's (vendor/device ids are placeholders
 * [?]; slot 2 hot-plug capable with a power controller, presence detected
 * [assumption: the card reader is soldered on], slot power off at reset).
 * No endpoint is modelled: every config-window access answers unsupported
 * request, so the bus below the root port is empty.
 *
 * Opt-in card reader endpoint (pcie-card-reader=on, requires pcie-rootport=on).
 * ILCE-7M3 4.04 /usr/kmod/mmc_drv.ko carries a PCI id table with 1217:8520
 * (O2 Micro), and with the root port present mmc_drv reports "Slot 1 is PCI
 * Bus" and waits for that reader.  f_pcie2_dme_map_irq (0x60121470) maps
 * channel 1 INTA to ((1 + 0x1D) << 3) = GIC 240 (SPI 208).  The endpoint is
 * qemu-a7c's a7c_create_card_reader: 1217:8520, class SD host / SDHCI with
 * DMA, config byte 0xDF = 0x11 (mmc_drv's "FUJIN2" check on the ILCE-7C
 * [?: not re-derived for this body]), BAR0 4 KiB = a standard QEMU SDHCI,
 * BAR1 2 KiB plain storage [?].  The slot is empty: no SD card is attached
 * and the ILCE-7C card-detect GPIO at 0xF2915010 is not ported, because this
 * machine already models MODEREAD there.  Endpoint answers type-0 accesses
 * to slot 0 function 0 only.
 */
#define CXD90045_PCIE0_DBI       0xF0140000ULL
#define CXD90045_PCIE_STRIDE     0x40000ULL
#define CXD90045_PCIE_CTRL_OFF   0x20000ULL
#define CXD90045_PCIE_LINK_UP    0x40000000U
#define CXD90045_PCIE_ERR_OFF    0x1000
#define CXD90045_PCIE_RP_CAP     0x70
#define CXD90045_PCIE1_CFGWIN    0xBFE00000ULL
#define CXD90045_PCIE_TARGET_OFF 0x1110
#define CXD90045_PCIE1_INTA_SPI  (240 - 32)

typedef struct CxdPcieEp {
    MemoryRegion *sysmem;
    MemoryRegion bar[2];
    uint32_t bar_mask[2];
    uint32_t cfg[64];
    uint32_t bar1_store[0x800 / 4];
    MemoryRegion *sdhci_mr;
    SDBus *sdbus;
    QEMUTimer *cd_timer;
    bool cd_signalled;
} CxdPcieEp;

typedef struct CxdPcieShell {
    MemoryRegion mmio;
    MemoryRegion cfgwin;
    bool root_port;
    CxdPcieEp *ep[2];               /* function 0, function 1 */
    uint32_t regs[CXD90045_PCIE_STRIDE / 4];
} CxdPcieShell;

static bool sony_a6400_pcie_linkup;
static bool sony_a6400_pcie_rootport;
static bool sony_a6400_pcie_card_reader;
static bool sony_a6400_sd_uhs_u3;          /* sd-uhs-u3: also the PCIe reader */
/*
 * PCI device id of the card reader endpoint.  0x8520 is the qemu-a7c /
 * ILCE-7M3 contract.  ILCE-7RM4A 1.13 mmc_drv.ko (2db1e4a8...) binds
 * 1217:8520/8750/8751 (mmc_pci_id_table, .data+0x2A0) but its slot table
 * (.rodata+0xCE) maps only 1217:8750 to the first PCI-bus slot and 1217:8751
 * to the second; mmc_pci_sd_probe (.text+0x8558) rejects 8520 with
 * "Not found a corresponding slot" (E0813).  The slot table gives both
 * entries PCIe channel 1 (byte +4), and the only RC1 link is one root port,
 * so "0x8750+0x8751" models one two-function device: function 0 = 8750,
 * function 1 = 8751, each an SDHCI, sharing INTA / GIC 240 (mmc_drv requests
 * it with IRQF_SHARED, mmc_pci_regist_irq_handler .text+0x8DD8) [I: the
 * device topology is inferred; no board schematic].
 */
static uint16_t sony_a6400_pcie_card_reader_ids[2] = { 0x8520, 0 };
/*
 * Optional cards in the reader: drive "pcie-sd0" on function 0, "pcie-sd1"
 * on function 1.  ILCE-7RM4A card detect (E0813): mcmn_drv.ko (0b8d66b2...)
 * mcmnd_core_getmmccddata (.text+0x878) reads MODEREAD 0xF2915010 bit 24 for
 * MMC0/RM1 and bit 26 for MMC1/RM2 (active low).  A card also sets its
 * sub-micro slot A byte 2 bit (function 0: bit 4, function 1: bit 6); without
 * it a hot-inserted card is never powered up (E0813/E0816 runs).  The
 * consumer is not identified: the link-mode-1 decoder 0x63AAD9F0 is idle on
 * this body (config +0x14 reads mode 0 at run time).
 */
static SDBus *sony_a6400_pcie_sd_bus[2];

static uint32_t cxd90045_pcie_merge(uint32_t old, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    unsigned sh = (offset & 3) * 8;
    uint32_t mask = size >= 4 ? 0xFFFFFFFFU : ((1U << (size * 8)) - 1) << sh;

    return (old & ~mask) | (((uint32_t)value << sh) & mask);
}

static void cxd90045_pcie_rp_init(CxdPcieShell *s)
{
    uint32_t *c = s->regs;
    const unsigned cap = CXD90045_PCIE_RP_CAP / 4;

    c[0x00 / 4] = 0x200010CF;       /* vendor/device: placeholder ids [?] */
    c[0x04 / 4] = 0x00100000;       /* status: capabilities list */
    c[0x08 / 4] = 0x06040001;       /* PCI-PCI bridge */
    c[0x0C / 4] = 0x00010000;       /* header type 1 */
    c[0x34 / 4] = CXD90045_PCIE_RP_CAP;
    c[0x3C / 4] = 0x00000100;       /* INTA */
    c[cap + 0] = 0x01420010;        /* PCIe cap v2, root port, slot */
    c[cap + 1] = 0x00008000;        /* device cap: role-based errors */
    c[cap + 3] = 0x00100011;        /* link cap: 2.5 GT/s x1, DLL active */
    c[cap + 4] = 0x20110000;        /* link status: x1 2.5 GT/s, DLL active */
    /* slot cap: physical slot 2, NCCS, hot-plug capable, power controller */
    c[cap + 5] = (2U << 19) | BIT(18) | BIT(6) | BIT(1);
    /* slot status: presence detected; slot control: power off */
    c[cap + 6] = (BIT(6) << 16) | BIT(10);
}

static bool cxd90045_pcie_rp_write(CxdPcieShell *s, hwaddr offset,
                                   uint64_t value, unsigned size)
{
    unsigned reg = offset & ~3U, idx = reg / 4;
    uint32_t v = cxd90045_pcie_merge(s->regs[idx], offset, value, size);

    if (reg == CXD90045_PCIE_RP_CAP + 0x18) {
        /* slot control RW; slot status RW1C, presence detect state kept */
        uint32_t clr = ((uint32_t)value << ((offset & 3) * 8)) >> 16;
        s->regs[idx] = (v & 0xFFFF) |
                       ((((s->regs[idx] >> 16) & ~clr) | BIT(6)) << 16);
        return true;
    }
    if (reg == CXD90045_PCIE_RP_CAP + 0x08 ||
        reg == CXD90045_PCIE_RP_CAP + 0x10 ||
        reg == CXD90045_PCIE_RP_CAP + 0x1C) {
        /* device / link / root control: low half writable */
        s->regs[idx] = (s->regs[idx] & 0xFFFF0000U) | (v & 0xFFFF);
        return true;
    }
    if (reg >= CXD90045_PCIE_RP_CAP || reg == 0x00 || reg == 0x08 ||
        reg == 0x10 || reg == 0x14 || reg == 0x34 || reg == 0x38) {
        return true;                /* ids, class, header, BARs: read-only */
    }
    if (reg == 0x04) {
        /* command RW; status keeps the capabilities list bit */
        s->regs[1] = (v & 0xFFFF) | 0x00100000;
        return true;
    }
    return false;
}

static uint64_t cxd90045_pcie_shell_read(void *opaque, hwaddr offset,
                                         unsigned size)
{
    CxdPcieShell *s = opaque;
    uint32_t v = s->regs[offset >> 2];

    if ((offset & ~3ULL) == CXD90045_PCIE_CTRL_OFF) {
        v |= CXD90045_PCIE_LINK_UP;
    }
    if (size < 4) {
        v = (v >> ((offset & 3) * 8)) & ((1U << (size * 8)) - 1);
    }
    return v;
}

static void cxd90045_pcie_shell_write(void *opaque, hwaddr offset,
                                      uint64_t value, unsigned size)
{
    CxdPcieShell *s = opaque;
    size_t idx = offset >> 2;

    if (s->root_port && offset < 0x100 &&
        cxd90045_pcie_rp_write(s, offset, value, size)) {
        return;
    }
    if (s->root_port && (offset & ~3ULL) == CXD90045_PCIE_ERR_OFF) {
        s->regs[idx] &= ~(uint32_t)value;   /* write 1 to clear */
        return;
    }
    s->regs[idx] = cxd90045_pcie_merge(s->regs[idx], offset, value, size);
}

static const MemoryRegionOps cxd90045_pcie_shell_ops = {
    .read = cxd90045_pcie_shell_read,
    .write = cxd90045_pcie_shell_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_pcie_ep_update_bars(CxdPcieEp *e)
{
    bool mem = e->cfg[1] & 2;

    for (int i = 0; i < 2; i++) {
        uint32_t addr = e->cfg[4 + i] & ~0xFU;

        if (memory_region_is_mapped(&e->bar[i])) {
            memory_region_del_subregion(e->sysmem, &e->bar[i]);
        }
        if (mem && addr && addr != (e->bar_mask[i] & ~0xFU)) {
            memory_region_add_subregion_overlap(e->sysmem, addr, &e->bar[i], 2);
        }
    }
}

static int cxd90045_pcie_ep_post_load(void *opaque, int version_id)
{
    CxdPcieEp *e = opaque;
    cxd90045_pcie_ep_update_bars(e);
    return 0;
}

static bool cxd90045_pcie_ep_cd_needed(void *opaque)
{
    CxdPcieEp *e = opaque;
    return e->cd_timer != NULL;
}

static const VMStateDescription vmstate_cxd_pcie_ep_cd = {
    .name = "cxd90045-pcie-ep/cd",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxd90045_pcie_ep_cd_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(cd_timer, CxdPcieEp),
        VMSTATE_BOOL(cd_signalled, CxdPcieEp),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_cxd_pcie_ep = {
    .name = "cxd90045-pcie-ep",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = cxd90045_pcie_ep_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(cfg, CxdPcieEp, 64),
        VMSTATE_UINT32_ARRAY(bar1_store, CxdPcieEp, 0x800 / 4),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxd_pcie_ep_cd,
        NULL
    }
};

static const VMStateDescription vmstate_cxd_pcie_shell = {
    .name = "cxd90045-pcie-shell",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, CxdPcieShell, CXD90045_PCIE_STRIDE / 4),
        VMSTATE_END_OF_LIST()
    }
};

static void cxd90045_pcie_ep_write(CxdPcieEp *e, hwaddr offset,
                                   uint64_t value, unsigned size)
{
    unsigned reg = offset & ~3U;
    uint32_t v;

    if (reg >= 0x100) {
        return;
    }
    v = cxd90045_pcie_merge(e->cfg[reg / 4], offset, value, size);
    switch (reg) {
    case 0x04:                      /* command; status bits read-only */
        e->cfg[1] = (e->cfg[1] & 0xFFFF0000U) | (v & 0x0547);
        cxd90045_pcie_ep_update_bars(e);
        return;
    case 0x10:
    case 0x14:
        e->cfg[reg / 4] = v & e->bar_mask[(reg - 0x10) / 4];
        cxd90045_pcie_ep_update_bars(e);
        return;
    case 0x0C:
        e->cfg[3] = (e->cfg[3] & ~0xFFU) | (v & 0xFF);   /* cache line */
        return;
    case 0x3C:
        e->cfg[15] = (e->cfg[15] & ~0xFFU) | (v & 0xFF); /* interrupt line */
        return;
    default:
        return;                     /* everything else read-only */
    }
}

/* The endpoint answers type-0 accesses to device 0, functions 0 and 1. */
static CxdPcieEp *cxd90045_pcie_target(CxdPcieShell *s)
{
    uint32_t t = s->regs[CXD90045_PCIE_TARGET_OFF / 4];
    unsigned fn = t & 7;

    if (((t >> 16) & 1) || ((t >> 3) & 0x1F) != 0 || fn >= 2) {
        return NULL;
    }
    return s->ep[fn];
}

static uint64_t cxd90045_pcie_cfgwin_read(void *opaque, hwaddr offset,
                                          unsigned size)
{
    CxdPcieShell *s = opaque;
    CxdPcieEp *e = cxd90045_pcie_target(s);
    uint32_t v;

    if (!e) {
        s->regs[CXD90045_PCIE_ERR_OFF / 4] |= 1;   /* unsupported request */
        return size >= 4 ? 0xFFFFFFFFU : (1U << (size * 8)) - 1;
    }
    v = (offset & 0xFFC) < 0x100 ? e->cfg[(offset & 0xFFC) / 4] : 0;
    if (size < 4) {
        v = (v >> ((offset & 3) * 8)) & ((1U << (size * 8)) - 1);
    }
    return v;
}

static void cxd90045_pcie_cfgwin_write(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    CxdPcieShell *s = opaque;
    CxdPcieEp *e = cxd90045_pcie_target(s);

    if (!e) {
        s->regs[CXD90045_PCIE_ERR_OFF / 4] |= 1;
        return;
    }
    cxd90045_pcie_ep_write(e, offset & 0xFFF, value, size);
}

static uint64_t cxd90045_pcie_bar1_read(void *opaque, hwaddr offset,
                                        unsigned size)
{
    CxdPcieEp *e = opaque;
    uint32_t v = e->bar1_store[(offset & 0x7FF) >> 2];

    if (size < 4) {
        v = (v >> ((offset & 3) * 8)) & ((1U << (size * 8)) - 1);
    }
    return v;
}

static void cxd90045_pcie_bar1_write(void *opaque, hwaddr offset,
                                     uint64_t value, unsigned size)
{
    CxdPcieEp *e = opaque;
    unsigned i = (offset & 0x7FF) >> 2;

    e->bar1_store[i] = cxd90045_pcie_merge(e->bar1_store[i], offset, value, size);
}

static const MemoryRegionOps cxd90045_pcie_bar1_ops = {
    .read = cxd90045_pcie_bar1_read,
    .write = cxd90045_pcie_bar1_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * QEMU's SDHCI raises "card inserted" at realize time, before the guest
 * powers the PCIe reader and enables NORINTSTSEN (0x34 bit 6).  Poll
 * NORINTSTSEN every 20 ms and re-signal sdbus_set_inserted() once enabled,
 * matching sony_a7c.c's a7c_card_cd_tick.
 */
static void cxd90045_pcie_card_cd_tick(void *opaque)
{
    CxdPcieEp *e = opaque;
    uint64_t v = 0;

    memory_region_dispatch_read(e->sdhci_mr, 0x34, &v, MO_32,
                                MEMTXATTRS_UNSPECIFIED);
    if (!(v & 0x40)) {
        e->cd_signalled = false;
    } else if (!e->cd_signalled) {
        e->cd_signalled = true;
        sdbus_set_inserted(e->sdbus, true);
    }
    timer_mod(e->cd_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20 * SCALE_MS);
}

static CxdPcieEp *cxd90045_create_card_reader(MemoryRegion *sysmem, qemu_irq irq,
                                              uint16_t device, bool multifunction)
{
    CxdPcieEp *e = g_new0(CxdPcieEp, 1);
    DeviceState *sdhci = qdev_new(TYPE_SYSBUS_SDHCI);
    uint32_t ids = ((uint32_t)device << 16) | 0x1217;

    e->sysmem = sysmem;
    e->cfg[0x00 / 4] = ids;         /* O2 Micro (mmc_drv.ko id table) */
    e->cfg[0x08 / 4] = 0x08050101;  /* SD host controller, SDHCI w/ DMA */
    e->cfg[0x2C / 4] = ids;         /* subsystem ids [?] */
    if (multifunction) {
        e->cfg[0x0C / 4] = 0x00800000;  /* header type 0, multi-function */
    }
    e->cfg[0x3C / 4] = 0x00000100;  /* INTA */
    e->cfg[0xDC / 4] = 0x11000000;  /* byte 0xDF = 0x11 [?] */
    e->bar_mask[0] = ~(0x1000U - 1);
    e->bar_mask[1] = ~(0x800U - 1);

    /* BAR0: a standard SDHCI, empty slot */
    qdev_prop_set_uint8(sdhci, "sd-spec-version", 3);
    if (sony_a6400_sd_uhs_u3) {
        /* sd-uhs-u3=on: UHS-I host (SDR50/SDR104/DDR50), as on mmc0. */
        qdev_prop_set_uint8(sdhci, "uhs", UHS_I);
        qdev_prop_set_uint64(sdhci, "capareg", 0x00000007056830b0ULL);
    } else {
        qdev_prop_set_uint64(sdhci, "capareg", 0x05e830b0);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sdhci), &error_fatal);
    sysbus_connect_irq(SYS_BUS_DEVICE(sdhci), 0, irq);
    memory_region_init(&e->bar[0], NULL, "cxd90045.pcie1.card.bar0", 0x1000);
    memory_region_add_subregion(&e->bar[0], 0,
                                sysbus_mmio_get_region(SYS_BUS_DEVICE(sdhci), 0));
    {
        /* 1217:8751 serves the second slot in mmc_drv's table: drive pcie-sd1. */
        unsigned fn = device == 0x8751;
        BlockBackend *blk = blk_by_name(fn ? "pcie-sd1" : "pcie-sd0");

        if (blk) {
            DeviceState *card = qdev_new(TYPE_SD_CARD);
            SDBus *bus = &SYSBUS_SDHCI(sdhci)->sdbus;

            qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
            if (sony_a6400_sd_uhs_u3) {
                qdev_prop_set_uint8(card, "speed-class", 10);
                qdev_prop_set_uint8(card, "uhs-speed-grade", 3);
            }
            qdev_realize_and_unref(card, BUS(bus), &error_fatal);
            sony_a6400_pcie_sd_bus[fn] = bus;
            e->sdbus = bus;
            e->sdhci_mr = sysbus_mmio_get_region(SYS_BUS_DEVICE(sdhci), 0);
            e->cd_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                       cxd90045_pcie_card_cd_tick, e);
            timer_mod(e->cd_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_MS);
        }
    }
    /* BAR1: O2-specific registers, plain storage [?] */
    memory_region_init_io(&e->bar[1], NULL, &cxd90045_pcie_bar1_ops, e,
                          "cxd90045.pcie1.card.bar1", 0x800);
    return e;
}

static const MemoryRegionOps cxd90045_pcie_cfgwin_ops = {
    .read = cxd90045_pcie_cfgwin_read,
    .write = cxd90045_pcie_cfgwin_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_pcie_shell_reset(void *opaque)
{
    CxdPcieShell *s = opaque;

    memset(s->regs, 0, sizeof(s->regs));
    if (s->root_port) {
        cxd90045_pcie_rp_init(s);
    }
}

static void cxd90045_create_pcie_shells(MemoryRegion *sysmem, qemu_irq *pic)
{
    for (int ch = 0; ch < 2; ch++) {
        CxdPcieShell *s = g_new0(CxdPcieShell, 1);

        s->root_port = ch == 1 && sony_a6400_pcie_rootport;
        cxd90045_pcie_shell_reset(s);
        memory_region_init_io(&s->mmio, NULL, &cxd90045_pcie_shell_ops, s,
                              ch ? "cxd90045.pcie1" : "cxd90045.pcie0",
                              CXD90045_PCIE_STRIDE);
        memory_region_add_subregion_overlap(sysmem,
            CXD90045_PCIE0_DBI + ch * CXD90045_PCIE_STRIDE, &s->mmio, 0);
        if (s->root_port && sony_a6400_pcie_card_reader) {
            const uint16_t *ids = sony_a6400_pcie_card_reader_ids;

            if (ids[1]) {
                DeviceState *orgate = qdev_new(TYPE_OR_IRQ);

                qdev_prop_set_uint16(orgate, "num-lines", 2);
                qdev_realize_and_unref(orgate, NULL, &error_fatal);
                qdev_connect_gpio_out(orgate, 0, pic[CXD90045_PCIE1_INTA_SPI]);
                for (int fn = 0; fn < 2; fn++) {
                    s->ep[fn] = cxd90045_create_card_reader(sysmem,
                        qdev_get_gpio_in(orgate, fn), ids[fn], true);
                    vmstate_register(NULL, fn, &vmstate_cxd_pcie_ep, s->ep[fn]);
                }
            } else {
                s->ep[0] = cxd90045_create_card_reader(sysmem,
                    pic[CXD90045_PCIE1_INTA_SPI], ids[0], false);
                vmstate_register(NULL, 0, &vmstate_cxd_pcie_ep, s->ep[0]);
            }
        }
        if (s->root_port) {
            memory_region_init_io(&s->cfgwin, NULL, &cxd90045_pcie_cfgwin_ops,
                                  s, "cxd90045.pcie1.cfg", 0x1000);
            memory_region_add_subregion_overlap(sysmem, CXD90045_PCIE1_CFGWIN,
                                                &s->cfgwin, 0);
        }
        qemu_register_reset(cxd90045_pcie_shell_reset, s);
        vmstate_register(NULL, ch, &vmstate_cxd_pcie_shell, s);
    }
}

static bool sony_get_pcie_card_reader(Object *obj, Error **errp)
{
    return sony_a6400_pcie_card_reader;
}

static void sony_set_pcie_card_reader(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "pcie-card-reader is a startup option");
        return;
    }
    sony_a6400_pcie_card_reader = enabled;
}

static char *sony_get_pcie_card_reader_device(Object *obj, Error **errp)
{
    const uint16_t *ids = sony_a6400_pcie_card_reader_ids;

    return ids[1] ? g_strdup_printf("0x%04x+0x%04x", ids[0], ids[1])
                  : g_strdup_printf("0x%04x", ids[0]);
}

static void sony_set_pcie_card_reader_device(Object *obj, const char *value,
                                             Error **errp)
{
    uint64_t id;

    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "pcie-card-reader-device is a startup option");
        return;
    }
    if (!strcmp(value, "0x8750+0x8751")) {
        sony_a6400_pcie_card_reader_ids[0] = 0x8750;
        sony_a6400_pcie_card_reader_ids[1] = 0x8751;
        return;
    }
    if (qemu_strtou64(value, NULL, 0, &id) < 0 ||
        (id != 0x8520 && id != 0x8750 && id != 0x8751)) {
        error_setg(errp, "pcie-card-reader-device must be 0x8520, 0x8750, "
                   "0x8751 or 0x8750+0x8751 (O2 Micro ids in mmc_drv.ko)");
        return;
    }
    sony_a6400_pcie_card_reader_ids[0] = id;
    sony_a6400_pcie_card_reader_ids[1] = 0;
}

static bool sony_get_pcie_rootport(Object *obj, Error **errp)
{
    return sony_a6400_pcie_rootport;
}

static void sony_set_pcie_rootport(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "pcie-rootport is a startup option");
        return;
    }
    sony_a6400_pcie_rootport = enabled;
}

/*
 * Opt-in polled Front-End DMAC (fe-dmac-poll=on, default off).
 *
 * ILCE-7M3 4.04 av-cam.bin (ORIL at 0x635C6000): the channel dispatcher
 * 0x637AB50C (ch, desc, cb, cb_arg, flags) programs channel ch at
 * 0xFC01D000 + ch * 0x10: it refuses a start while +0x10 bit 31 is set,
 * clears +0x10/+0x14, writes 0x80000000 to 0xFC01D000, src = desc[0] to +0x18,
 * dst = desc[4] to +0x1C, +0x14 = flags | 0x08000000 (| 0x00180000 when a
 * callback is given), then +0x10 = 0xA0800000 | (desc[8] / 4 - 1).  Channels
 * above 4 are accepted only without a callback (error 0x11 otherwise).  With
 * no callback it tail-calls the poll loop 0x63CE8CCA, which has no timeout: it
 * reads +0x14 until a bit of 0x00070000 is set (it returns 8 at once when
 * 0x00180000 is set), clears +0x10/+0x14, and the classifier 0x63CE8C6A maps
 * status (+0x14 >> 16) & 7 == 5 to success (0); 1, 2, 3, 4, 7 are returned as
 * error codes, 6 as 0xFF.
 *
 * Observed (TCG probe, packaged 4.04 boot): the only call before the boot
 * stalls is 0x637A67B8, an indirect register read: channel 5, src 0x0101C0E8,
 * dst 0x0103BFF0, 4 bytes, flags 0 (FE-local window 0x01000000..0x011FFFFF =
 * 0xFC000000..0xFC1FFFFF), after which it reads 0xFC03BFF0.  Without a model
 * the address falls into the generic 0xFC000000 register file, the loop spins
 * forever, and when it lands on CPU 0 it starves the eMMC IRQ thread (GIC 227).
 *
 * Model: channels 0..5.  A polled start (+0x14 & 0x00180000 == 0) whose src
 * and dst both lie in the FE-local window copies the words synchronously,
 * clears +0x10 bit 31 and sets +0x14 status to 5.  [assumption] The copy is
 * synchronous and status 5 is the hardware's success code (inferred from the
 * classifier, not from a camera register trace).  Every other start (callback
 * mode, addresses outside the FE-local window, channel > 5) is logged as
 * LOG_UNIMP and left busy, as before.
 *
 * With still-capture / movie-codec-hle the Front-End model (cxd90045_fe.c)
 * owns the DMAC window but services channels 0..4 only (+0x10..+0x5F).  In
 * that case this model is mapped only over channel 5 (+0x60..+0x6F, an alias
 * above the Front-End model), so the ILCE-7M3 polled channel-5 register read
 * keeps working while channels 0..4 stay with the Front-End model.
 */
#define CXD90045_FE_DMAC_BASE       0xFC01D000ULL
#define CXD90045_FE_DMAC_CHANS      6u
#define CXD90045_FE_LOCAL_LO        0x01000000u
#define CXD90045_FE_LOCAL_SIZE      0x00200000u
#define CXD90045_FE_LOCAL_BUS       0xFC000000u
#define CXD90045_FE_DMAC_IRQ_MODE   0x00180000u
#define CXD90045_FE_DMAC_STATUS     0x00070000u
#define CXD90045_FE_DMAC_STATUS_OK  0x00050000u

typedef struct CxdFeDmacPoll {
    MemoryRegion mmio;
    uint32_t regs[0x100 / 4];
} CxdFeDmacPoll;

static bool sony_a6400_fe_dmac_poll;

static bool cxd90045_fe_local(uint32_t pa, uint32_t len)
{
    return pa >= CXD90045_FE_LOCAL_LO && len <= CXD90045_FE_LOCAL_SIZE &&
           pa - CXD90045_FE_LOCAL_LO <= CXD90045_FE_LOCAL_SIZE - len;
}

static uint64_t cxd90045_fe_dmac_poll_read(void *opaque, hwaddr off,
                                           unsigned size)
{
    CxdFeDmacPoll *s = opaque;

    return s->regs[(off & 0xFC) >> 2] >> ((off & 3) * 8);
}

static void cxd90045_fe_dmac_poll_start(CxdFeDmacPoll *s, unsigned ch,
                                        uint32_t ctrl)
{
    uint32_t *r = &s->regs[(0x10 + ch * 0x10) >> 2];
    uint32_t cfg = r[1], src = r[2], dst = r[3];
    uint32_t bytes = ((ctrl & 0xFFFFFu) + 1u) * 4u;
    uint8_t buf[256];

    if ((cfg & CXD90045_FE_DMAC_IRQ_MODE) || !cxd90045_fe_local(src, bytes) ||
        !cxd90045_fe_local(dst, bytes)) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.fe-dmac-poll: unmodelled start ch=%u "
                      "ctrl=0x%08x cfg=0x%08x src=0x%08x dst=0x%08x\n",
                      ch, ctrl, cfg, src, dst);
        return;
    }
    for (uint32_t pos = 0; pos < bytes; pos += sizeof(buf)) {
        uint32_t n = MIN(bytes - pos, (uint32_t)sizeof(buf));
        hwaddr from = src - CXD90045_FE_LOCAL_LO + CXD90045_FE_LOCAL_BUS + pos;
        hwaddr to = dst - CXD90045_FE_LOCAL_LO + CXD90045_FE_LOCAL_BUS + pos;

        if (address_space_read(&address_space_memory, from,
                               MEMTXATTRS_UNSPECIFIED, buf, n) != MEMTX_OK ||
            address_space_write(&address_space_memory, to,
                                MEMTXATTRS_UNSPECIFIED, buf, n) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "cxd90045.fe-dmac-poll: bus error ch=%u pos=0x%x\n",
                          ch, pos);
            return;
        }
    }
    r[0] = ctrl & ~0x80000000u;
    r[1] = (cfg & ~CXD90045_FE_DMAC_STATUS) | CXD90045_FE_DMAC_STATUS_OK;
}

static void cxd90045_fe_dmac_poll_write(void *opaque, hwaddr off,
                                        uint64_t val, unsigned size)
{
    CxdFeDmacPoll *s = opaque;
    unsigned idx = (off & 0xFC) >> 2;
    uint32_t v = cxd90045_pcie_merge(s->regs[idx], off, val, size);

    s->regs[idx] = v;
    if ((off & ~3) >= 0x10 && (off & ~3) < 0x10 + CXD90045_FE_DMAC_CHANS * 0x10 &&
        (off & 0xC) == 0 && (v & 0x80000000u)) {
        cxd90045_fe_dmac_poll_start(s, ((off & ~3) - 0x10) >> 4, v);
    }
}

static const MemoryRegionOps cxd90045_fe_dmac_poll_ops = {
    .read = cxd90045_fe_dmac_poll_read,
    .write = cxd90045_fe_dmac_poll_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_fe_dmac_poll_reset(void *opaque)
{
    CxdFeDmacPoll *s = opaque;

    memset(s->regs, 0, sizeof(s->regs));
}

static void cxd90045_create_fe_dmac_poll(MemoryRegion *sysmem, bool ch5_only)
{
    CxdFeDmacPoll *s = g_new0(CxdFeDmacPoll, 1);

    memory_region_init_io(&s->mmio, NULL, &cxd90045_fe_dmac_poll_ops, s,
                          "cxd90045.fe-dmac-poll", 0x100);
    if (ch5_only) {
        MemoryRegion *ch5 = g_new(MemoryRegion, 1);

        memory_region_init_alias(ch5, NULL, "cxd90045.fe-dmac-poll-ch5",
                                 &s->mmio, 0x60, 0x10);
        memory_region_add_subregion_overlap(sysmem,
                                            CXD90045_FE_DMAC_BASE + 0x60,
                                            ch5, -300);
    } else {
        memory_region_add_subregion_overlap(sysmem, CXD90045_FE_DMAC_BASE,
                                            &s->mmio, -400);
    }
    qemu_register_reset(cxd90045_fe_dmac_poll_reset, s);
}

/*
 * Opt-in DFE DDR3 ready flags (dfe-ddr-ready=on, default off).
 *
 * ILCE-7M3 4.04 av-cam.bin "DFE DDR3 Init" (0x637A7100..0x637A7420) polls,
 * each with a 2000001-tick timeout on the 0xF3C30000 +0xE0 counter:
 *   - pollingWait_Denali_0E8 (0x637A6840, id, mask): reads the Cadence Denali
 *     DDR controller's INT_STATUS 0xFC01C0E8 through the polled Front-End DMAC
 *     (0x637A67B8, channel 5) until (value & mask) != 0; id 0 waits for
 *     mask 0x8, ids 1/2/3 for 0x10000.
 *   - pollingWait_DdyPhy_F20 (0x637A6884, id): reads 0xFC02CF20 directly
 *     while bit 0 is set (tst #1 / beq exit) after the init sequence writes
 *     1 there, i.e. a self-clearing start/busy bit (8 call sites).
 * The ILCE-7C bring-up (qemu-a7c sony_a7c.c, a7c_denali_read) models the same
 * Denali block as +0x0E8 bit 16 set.  Without ready flags each poll spins on
 * one CPU for 2 s of guest time; on CPU 0 that starves the eMMC IRQ thread.
 *
 * Model: plain storage at 0xFC01C000 (4 KiB) and 0xFC02CF00 (256 B); +0x0E8
 * reads with bits 16 and 3 set, +0xF20 reads with bit 0 clear (the busy bit
 * completes at once).
 * [assumption] The DDR3 behind the controller is not modelled and the flags
 * never clear; anything that relies on DFE DRAM contents is the next stop.
 */
#define CXD90045_DFE_DENALI_BASE    0xFC01C000ULL
#define CXD90045_DFE_DENALI_INT     0x0E8
#define CXD90045_DFE_DENALI_DONE    0x00010008u
#define CXD90045_DFE_DDYPHY_BASE    0xFC02CF00ULL
#define CXD90045_DFE_DDYPHY_F20     0x020
#define CXD90045_DFE_DDYPHY_BUSY    0x00000001u

/*
 * Opt-in DFE DDR low-power handshake (dfe-ddr-lp=on, requires dfe-ddr-ready).
 *
 * ILCE-7M3 4.04 av-cam 0x637A75B8 (reached through 0x63CE60D8, which first
 * runs DFE DDR3 Init 0x637A7544, and through 0x63CE557A; both only by function
 * pointer) writes Denali +0x044 = 0 and +0x05C = 0x20203, then either
 * +0x070 = 0x30000, +0x060 = 0x16E and pollingWait_Denali_060 (0x637A68C4)
 * id 0 for (+0x060 & 0x3F0000) == 0x330000, or +0x060 = 0x066 and id 1 for
 * == 0x240000.  The poller reads +0x060 through the polled FE-DMAC helper
 * 0x637A67B8 with the same 2000001-tick timeout as the +0x0E8 poll; without
 * an answer the packaged boot logs "pollingWait_Denali_060 : polling
 * timeout. ID=1" after the first-boot wizard.
 *
 * Model: a write to +0x060 stores the value and, for the two commands the
 * firmware uses, reports the state it waits for in bits 21:16 at once.  Other
 * values are stored unchanged.  [assumption] The low-power transition
 * completes instantly; the meaning of the command and state codes (Cadence
 * LP_CMD / LP_STATE) is inferred from the firmware's own pairs only.
 */
#define CXD90045_DFE_DENALI_LP      0x060
#define CXD90045_DFE_LP_STATE_MASK  0x003F0000u

/*
 * Opt-in DFE DRAM mode-register reads (dfe-dram-mr8=<byte>, requires
 * dfe-ddr-ready; default off).
 *
 * ILCE-7M3 4.04 av-cam DFE DDR3 Init: 0x637A73B4 writes Denali +0x080 =
 * 0x1000800 (CS0) and, when training kept two ranks, 0x1010800 (CS1), waits
 * INT_STATUS, reads +0x084 through the polled FE-DMAC and stores the byte at
 * VA 0x646EE9DD / 0x646EE9DE; 0x637A7234 sends 0x1000500 and stores +0x084 at
 * 0x646EE9DF.  Read as an LPDDR mode-register read: 0x01 << 24 | CS << 16 |
 * MR << 8 (MR8 = type/density/width, MR5 = manufacturer).  The ids are then
 * matched against the 14-entry table at 0x63E14E04; with +0x084 at 0 nothing
 * matches and the firmware logs "DFE DDR Initialize : CS0/1 combination not
 * found".  Before detection the firmware's own compiled defaults at
 * 0x646EE9C5..C9 (type 3, 8 Gb, 8 Gb, 0, 0) equal the parameters of table
 * entry 7 (CS0 = CS1 = 0x1F).
 *
 * Model: after a write of 0x01xx08xx to +0x080, +0x084 holds the configured
 * MR8 byte (both ranks); after any other mode-register read it holds 0
 * (manufacturer unknown, which keeps the firmware's default low-power branch).
 * [assumption] The MR8 value is chosen by the user (0x1F: the firmware's
 * default, entry 7); it is not read from a camera.
 */
#define CXD90045_DFE_DENALI_MRR     0x080
#define CXD90045_DFE_DENALI_MRDATA  0x084

typedef struct CxdDfeDdrReady {
    MemoryRegion mmio;
    uint32_t ready_off;
    uint32_t ready_set;
    uint32_t ready_clear;
    bool lp_handshake;
    uint32_t mr8;
    uint32_t regs[0x1000 / 4];
} CxdDfeDdrReady;

static bool sony_a6400_dfe_ddr_ready;
static bool sony_a6400_dfe_ddr_lp;
/*
 * Opt-in RCRAW/IDT register read-back (idt-reg-readback=on).  The 0xF3030000
 * page rules come from the ILCE-6400 L0105 boot, where 520 offsets are only
 * written (bulk loader 0x63788006) and so read 0.  The ILCE-7M3 4.04 av-cam
 * reads some of them back: 0x63B3EB4E loads +0x17C4 (an a6400 buffer address
 * 0x16796000), converts it through the liro service table (+0x304, kind 3)
 * and the liro-kliro_80 task dereferences the NULL result at 0x637C6B6E
 * (Unhandled fault 0x01b at 0x000000b0) when the shooting screen opens.
 * DECLARED ASSUMPTION: the page is a read/write register file, so a ZERO
 * word that the guest wrote reads back its last value; words never written
 * still read 0 and RF/CONST rules are unchanged.  Default off.
 */
static bool sony_a6400_idt_reg_readback;
static bool sony_a6400_imager_thermistor;
/*
 * Opt-in HDMI TX wait status (hdmi-lwaitstat=on, needs hdmi-cec or
 * peripherals).  hdmi.ko's executor reads 0xF292C160 (read_sync_burst of the
 * register object addr_0xF292_C160_0, mask 1, ioread32) and
 * hdmi_core_check_oLWAITSTAT (hdmi.ko 4.04 +0xA534) accepts the read only when
 * bit 0 is set; otherwise it returns "retry".  The word is answered by the
 * hdmi-cec device's cxd90045.hdmi-phy-wait region (prio -400, above the
 * F-0101 f292-c rule), which reports 1 only with hdmi-plugged=on.  Unplugged,
 * the executor ends with -5 after 21 retries and hpd_exec_on_completed calls
 * the HPD stop on the HDMI TX worker itself, which then waits for its own
 * work item, so a later warm suspend blocks in hdmi_detect_exec_suspend
 * (E0798).  DECLARED ASSUMPTION: the wait status reports done (bit 0 = 1)
 * with no sink attached too; writes do not change it.  Default off.
 */
static bool sony_a6400_hdmi_lwaitstat;
static uint32_t sony_a6400_dfe_dram_mr8;      /* 0 = off */

static uint32_t cxd90045_dfe_lp_state(uint32_t cmd)
{
    switch (cmd & 0x1FFu) {
    case 0x066:
        return 0x24u << 16;
    case 0x16E:
        return 0x33u << 16;
    default:
        return UINT32_MAX;
    }
}
/* Opt-in NFC RF-detect idle level (nfc-rfdet-idle=on, default off). */
static bool sony_a6400_nfc_rfdet_idle;

static uint64_t cxd90045_dfe_ddr_ready_read(void *opaque, hwaddr off,
                                            unsigned size)
{
    CxdDfeDdrReady *s = opaque;
    uint32_t v = s->regs[(off & ~3) >> 2];

    if ((off & ~3) == s->ready_off) {
        v = (v | s->ready_set) & ~s->ready_clear;
    }
    return v >> ((off & 3) * 8);
}

static void cxd90045_dfe_ddr_ready_write(void *opaque, hwaddr off,
                                         uint64_t val, unsigned size)
{
    CxdDfeDdrReady *s = opaque;
    unsigned idx = (off & ~3) >> 2;

    s->regs[idx] = cxd90045_pcie_merge(s->regs[idx], off, val, size);
    if (s->mr8 && (off & ~3) == CXD90045_DFE_DENALI_MRR &&
        (s->regs[idx] >> 24) == 0x01) {
        unsigned mr = (s->regs[idx] >> 8) & 0xFF;

        s->regs[CXD90045_DFE_DENALI_MRDATA / 4] = mr == 8 ? s->mr8 : 0;
    }
    if (s->lp_handshake && (off & ~3) == CXD90045_DFE_DENALI_LP) {
        uint32_t state = cxd90045_dfe_lp_state(s->regs[idx]);

        if (state != UINT32_MAX) {
            s->regs[idx] = (s->regs[idx] & ~CXD90045_DFE_LP_STATE_MASK) | state;
        }
    }
}

static const MemoryRegionOps cxd90045_dfe_ddr_ready_ops = {
    .read = cxd90045_dfe_ddr_ready_read,
    .write = cxd90045_dfe_ddr_ready_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_dfe_ddr_ready_reset(void *opaque)
{
    CxdDfeDdrReady *s = opaque;

    memset(s->regs, 0, sizeof(s->regs));
}

static void cxd90045_create_dfe_ddr_ready_block(MemoryRegion *sysmem,
                                                const char *name, hwaddr base,
                                                uint64_t size, uint32_t off,
                                                uint32_t set, uint32_t clear,
                                                bool lp_handshake,
                                                uint32_t mr8)
{
    CxdDfeDdrReady *s = g_new0(CxdDfeDdrReady, 1);

    s->lp_handshake = lp_handshake;
    s->mr8 = mr8;
    s->ready_off = off;
    s->ready_set = set;
    s->ready_clear = clear;
    memory_region_init_io(&s->mmio, NULL, &cxd90045_dfe_ddr_ready_ops, s,
                          name, size);
    memory_region_add_subregion_overlap(sysmem, base, &s->mmio, -400);
    qemu_register_reset(cxd90045_dfe_ddr_ready_reset, s);
}

static bool sony_get_dfe_ddr_ready(Object *obj, Error **errp)
{
    return sony_a6400_dfe_ddr_ready;
}

static void sony_set_dfe_ddr_ready(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "dfe-ddr-ready is a startup option");
        return;
    }
    sony_a6400_dfe_ddr_ready = enabled;
}

static bool sony_get_dfe_ddr_lp(Object *obj, Error **errp)
{
    return sony_a6400_dfe_ddr_lp;
}

static void sony_set_dfe_ddr_lp(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "dfe-ddr-lp is a startup option");
        return;
    }
    sony_a6400_dfe_ddr_lp = enabled;
}

static bool sony_get_idt_reg_readback(Object *obj, Error **errp)
{
    return sony_a6400_idt_reg_readback;
}

static void sony_set_idt_reg_readback(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "idt-reg-readback is a startup option");
        return;
    }
    sony_a6400_idt_reg_readback = enabled;
}

static bool sony_get_imager_thermistor(Object *obj, Error **errp)
{
    return sony_a6400_imager_thermistor;
}

static void sony_set_imager_thermistor(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "imager-thermistor is a startup option");
        return;
    }
    sony_a6400_imager_thermistor = enabled;
}

static bool sony_get_hdmi_lwaitstat(Object *obj, Error **errp)
{
    return sony_a6400_hdmi_lwaitstat;
}

static void sony_set_hdmi_lwaitstat(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "hdmi-lwaitstat is a startup option");
        return;
    }
    sony_a6400_hdmi_lwaitstat = enabled;
}

static char *sony_get_dfe_dram_mr8(Object *obj, Error **errp)
{
    return sony_a6400_dfe_dram_mr8 ?
        g_strdup_printf("0x%02x", sony_a6400_dfe_dram_mr8) : g_strdup("off");
}

static void sony_set_dfe_dram_mr8(Object *obj, const char *value, Error **errp)
{
    unsigned int v;

    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "dfe-dram-mr8 is a startup option");
        return;
    }
    if (!strcmp(value, "off")) {
        sony_a6400_dfe_dram_mr8 = 0;
        return;
    }
    if (qemu_strtoui(value, NULL, 0, &v) < 0 || v == 0 || v > 0xFF) {
        error_setg(errp, "dfe-dram-mr8 must be off or a byte 0x01..0xff");
        return;
    }
    sony_a6400_dfe_dram_mr8 = v;
}

static bool sony_get_nfc_rfdet_idle(Object *obj, Error **errp)
{
    return sony_a6400_nfc_rfdet_idle;
}

static void sony_set_nfc_rfdet_idle(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "nfc-rfdet-idle is a startup option");
        return;
    }
    sony_a6400_nfc_rfdet_idle = enabled;
}

static bool sony_get_fe_dmac_poll(Object *obj, Error **errp)
{
    return sony_a6400_fe_dmac_poll;
}

static void sony_set_fe_dmac_poll(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "fe-dmac-poll is a startup option");
        return;
    }
    sony_a6400_fe_dmac_poll = enabled;
}

static bool sony_get_pcie_linkup(Object *obj, Error **errp)
{
    return sony_a6400_pcie_linkup;
}

static void sony_set_pcie_linkup(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "pcie-linkup is a startup option");
        return;
    }
    sony_a6400_pcie_linkup = enabled;
}

static bool sony_a6400_pl310;

static bool sony_get_pl310(Object *obj, Error **errp)
{
    return sony_a6400_pl310;
}

static void sony_set_pl310(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "pl310 is a startup option");
        return;
    }
    sony_a6400_pl310 = enabled;
}

/*
 * CXD90045 PL310 (L2C-310 @ 0xF8002000) register extensions overlaid on stock
 * QEMU l2x0 when pl310=on:
 *   - +0x004 CACHE_TYPE: read-only 0x1C100100 (avoids upstream arm_l2x0.c
 *     mutating s->cache_type on reads)
 *   - +0x200..+0x227: Sony kernel L2 PMU & interrupt registers (0x60120DF4..)
 *   - +0x900..+0x93F: 8-CPU D/I way-lockdown registers (16 words, R/W)
 *   - +0xF40..+0xF83: DEBUG_CTRL (+0x00), PREFETCH_CTRL (+0x20), POWER_CTRL
 */
typedef struct CxdPl310Ext {
    MemoryRegion cache_type_mr;
    MemoryRegion pmu_irq_mr;
    MemoryRegion lockdown_mr;
    MemoryRegion ctrl_ext_mr;
    uint32_t pmu_irq[0x28 >> 2];
    uint32_t lockdown[16];
    uint32_t ctrl_ext[0x44 >> 2];
} CxdPl310Ext;

static uint64_t cxd90045_pl310_ctype_read(void *opaque, hwaddr off, unsigned sz)
{
    return 0x1C100100ULL;
}

static void cxd90045_pl310_ctype_write(void *opaque, hwaddr off, uint64_t v,
                                       unsigned sz)
{
}

static const MemoryRegionOps cxd90045_pl310_ctype_ops = {
    .read = cxd90045_pl310_ctype_read,
    .write = cxd90045_pl310_ctype_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t cxd90045_pl310_pmu_read(void *opaque, hwaddr off, unsigned sz)
{
    CxdPl310Ext *s = opaque;
    return (off >> 2) < ARRAY_SIZE(s->pmu_irq) ? s->pmu_irq[off >> 2] : 0;
}

static void cxd90045_pl310_pmu_write(void *opaque, hwaddr off, uint64_t v,
                                     unsigned sz)
{
    CxdPl310Ext *s = opaque;
    if (off == 0x20) { /* +0x220 INT_CLEAR (W1C on +0x21C INT_RAW_STATUS) */
        s->pmu_irq[0x1C >> 2] &= ~(uint32_t)v;
        s->pmu_irq[0x18 >> 2] = s->pmu_irq[0x1C >> 2] & s->pmu_irq[0x14 >> 2];
        return;
    }
    if ((off >> 2) < ARRAY_SIZE(s->pmu_irq)) {
        s->pmu_irq[off >> 2] = (uint32_t)v;
    }
}

static const MemoryRegionOps cxd90045_pl310_pmu_ops = {
    .read = cxd90045_pl310_pmu_read,
    .write = cxd90045_pl310_pmu_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t cxd90045_pl310_lock_read(void *opaque, hwaddr off, unsigned sz)
{
    CxdPl310Ext *s = opaque;
    return (off >> 2) < ARRAY_SIZE(s->lockdown) ? s->lockdown[off >> 2] : 0;
}

static void cxd90045_pl310_lock_write(void *opaque, hwaddr off, uint64_t v,
                                      unsigned sz)
{
    CxdPl310Ext *s = opaque;
    if ((off >> 2) < ARRAY_SIZE(s->lockdown)) {
        s->lockdown[off >> 2] = (uint32_t)v;
    }
}

static const MemoryRegionOps cxd90045_pl310_lock_ops = {
    .read = cxd90045_pl310_lock_read,
    .write = cxd90045_pl310_lock_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static uint64_t cxd90045_pl310_ext_read(void *opaque, hwaddr off, unsigned sz)
{
    CxdPl310Ext *s = opaque;
    return (off >> 2) < ARRAY_SIZE(s->ctrl_ext) ? s->ctrl_ext[off >> 2] : 0;
}

static void cxd90045_pl310_ext_write(void *opaque, hwaddr off, uint64_t v,
                                     unsigned sz)
{
    CxdPl310Ext *s = opaque;
    if ((off >> 2) < ARRAY_SIZE(s->ctrl_ext)) {
        s->ctrl_ext[off >> 2] = (uint32_t)v;
    }
}

static const MemoryRegionOps cxd90045_pl310_ext_ops = {
    .read = cxd90045_pl310_ext_read,
    .write = cxd90045_pl310_ext_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void cxd90045_pl310_ext_reset(void *opaque)
{
    CxdPl310Ext *s = opaque;
    memset(s->pmu_irq, 0, sizeof(s->pmu_irq));
    memset(s->lockdown, 0, sizeof(s->lockdown));
    memset(s->ctrl_ext, 0, sizeof(s->ctrl_ext));
}

static void cxd90045_create_pl310_ext(MemoryRegion *sysmem)
{
    CxdPl310Ext *s = g_new0(CxdPl310Ext, 1);

    memory_region_init_io(&s->cache_type_mr, NULL, &cxd90045_pl310_ctype_ops, s,
                          "cxd90045.pl310-ctype", 4);
    memory_region_init_io(&s->pmu_irq_mr, NULL, &cxd90045_pl310_pmu_ops, s,
                          "cxd90045.pl310-pmu", 0x28);
    memory_region_init_io(&s->lockdown_mr, NULL, &cxd90045_pl310_lock_ops, s,
                          "cxd90045.pl310-lockdown", 0x40);
    memory_region_init_io(&s->ctrl_ext_mr, NULL, &cxd90045_pl310_ext_ops, s,
                          "cxd90045.pl310-ext", 0x44);
    memory_region_add_subregion_overlap(sysmem, 0xF8002004ULL,
                                        &s->cache_type_mr, 1);
    memory_region_add_subregion_overlap(sysmem, 0xF8002200ULL,
                                        &s->pmu_irq_mr, 1);
    memory_region_add_subregion_overlap(sysmem, 0xF8002900ULL,
                                        &s->lockdown_mr, 1);
    memory_region_add_subregion_overlap(sysmem, 0xF8002F40ULL,
                                        &s->ctrl_ext_mr, 1);
    qemu_register_reset(cxd90045_pl310_ext_reset, s);
}

static uint64_t cxd90045_l2c_stub_read(void *opaque, hwaddr offset, unsigned size)
{
    /* Observed read stub 0xF800277C -> 0x100 */
    if (offset == 0x77C) {
        return 0x100;
    }
    return 0;
}

static void cxd90045_l2c_stub_write(void *opaque, hwaddr offset, uint64_t value,
                                    unsigned size)
{
}

static const MemoryRegionOps cxd90045_l2c_stub_ops = {
    .read = cxd90045_l2c_stub_read,
    .write = cxd90045_l2c_stub_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

typedef struct CxdRwStub {
    MemoryRegion mmio;
    uint32_t *regs;
    size_t num_regs;
    uint32_t mig_nregs;
} CxdRwStub;

static const VMStateDescription vmstate_cxd_rw_stub = {
    .name = "cxd90045-rw-stub",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mig_nregs, CxdRwStub),
        VMSTATE_VARRAY_UINT32(regs, CxdRwStub, mig_nregs, 0,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    }
};

static uint64_t cxd90045_rw_stub_read(void *opaque, hwaddr offset, unsigned size)
{
    CxdRwStub *s = opaque;
    size_t idx = offset >> 2;
    if (idx < s->num_regs) {
        return s->regs[idx];
    }
    return 0;
}

static void cxd90045_rw_stub_write(void *opaque, hwaddr offset, uint64_t value,
                                   unsigned size)
{
    CxdRwStub *s = opaque;
    size_t idx = offset >> 2;
    if (idx < s->num_regs) {
        s->regs[idx] = (uint32_t)value;
    }
}

static const MemoryRegionOps cxd90045_rw_stub_ops = {
    .read = cxd90045_rw_stub_read,
    .write = cxd90045_rw_stub_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static CxdRwStub *cxd90045_create_rw_stub(MemoryRegion *sysmem, const char *name,
                                         hwaddr base, size_t size, int priority)
{
    CxdRwStub *s = g_new0(CxdRwStub, 1);
    s->num_regs = size / sizeof(uint32_t);
    s->mig_nregs = (uint32_t)s->num_regs;
    s->regs = g_new0(uint32_t, s->num_regs);
    memory_region_init_io(&s->mmio, NULL, &cxd90045_rw_stub_ops, s, name, size);
    memory_region_add_subregion_overlap(sysmem, base, &s->mmio, priority);
    vmstate_register(NULL, (int)(base >> 12), &vmstate_cxd_rw_stub, s);
    return s;
}

#define DFS_STATUS       0x610
#define DFS_ENABLE       0x620
#define DFS_START        0x700
#define DFS_DIVIDER      0x720
#define DFS_ENABLE_CPU   0x101
#define DFS_COMPLETE     BIT(0)

typedef struct CxdDfsControl {
    CxdRwStub stub;
    bool divider_staged;
} CxdDfsControl;

static bool sony_a6400_dfs_control;

static uint64_t cxd90045_dfs_read(void *opaque, hwaddr offset, unsigned size)
{
    CxdDfsControl *s = opaque;

    return cxd90045_rw_stub_read(&s->stub, offset, size);
}

static void cxd90045_dfs_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    CxdDfsControl *s = opaque;
    uint32_t *regs = s->stub.regs;

    switch (offset) {
    case DFS_STATUS:
        regs[DFS_STATUS >> 2] &= ~(value & DFS_COMPLETE);
        return;
    case DFS_ENABLE:
        s->divider_staged = false;
        break;
    case DFS_DIVIDER:
        s->divider_staged = regs[DFS_ENABLE >> 2] == DFS_ENABLE_CPU;
        break;
    case DFS_START:
        /*
         * The stock UPM waits for (status & 0x101) == 1, then clears bit 0.
         * Complete the switch synchronously without changing virtual clocks.
         */
        if (value == 1 && s->divider_staged &&
            regs[DFS_ENABLE >> 2] == DFS_ENABLE_CPU &&
            !(regs[DFS_STATUS >> 2] & DFS_COMPLETE)) {
            s->divider_staged = false;
            regs[DFS_STATUS >> 2] |= DFS_COMPLETE;
        } else {
            qemu_log_mask(LOG_UNIMP, "cxd90045.dfs: unsupported switch 0x%"
                          PRIx64 "\n", value);
        }
        break;
    default:
        break;
    }
    cxd90045_rw_stub_write(&s->stub, offset, value, size);
}

static const MemoryRegionOps cxd90045_dfs_ops = {
    .read = cxd90045_dfs_read,
    .write = cxd90045_dfs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void cxd90045_dfs_reset(void *opaque)
{
    CxdDfsControl *s = opaque;

    memset(s->stub.regs, 0, s->stub.num_regs * sizeof(*s->stub.regs));
    s->divider_staged = false;
}

static const VMStateDescription vmstate_cxd_dfs_ctrl = {
    .name = "cxd90045-dfs-ctrl",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(stub.mig_nregs, CxdDfsControl),
        VMSTATE_VARRAY_UINT32(stub.regs, CxdDfsControl, stub.mig_nregs, 0,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_BOOL(divider_staged, CxdDfsControl),
        VMSTATE_END_OF_LIST()
    }
};

static void cxd90045_create_dfs(MemoryRegion *sysmem)
{
    CxdDfsControl *s = g_new0(CxdDfsControl, 1);
    CxdRwStub *stub = &s->stub;

    stub->num_regs = 0x1000 / sizeof(*stub->regs);
    stub->mig_nregs = (uint32_t)stub->num_regs;
    stub->regs = g_new0(uint32_t, stub->num_regs);
    memory_region_init_io(&stub->mmio, NULL, &cxd90045_dfs_ops, s,
                          "cxd90045.dfs_ctrl", 0x1000);
    memory_region_add_subregion_overlap(sysmem, CXD90045_DFS_CTRL_BASE,
                                       &stub->mmio, 0);
    qemu_register_reset(cxd90045_dfs_reset, s);
    vmstate_register(NULL, 0, &vmstate_cxd_dfs_ctrl, s);
}

static bool sony_get_dfs_control(Object *obj, Error **errp)
{
    return sony_a6400_dfs_control;
}

static void sony_set_dfs_control(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "dfs-control is a startup option");
        return;
    }
    sony_a6400_dfs_control = enabled;
}

/*
 * Sugilite / DMP SMAPH-S30 is hw/display/dmp_smaph.c (ported from
 * Oein/a5000-emulator).  It executes PSC fills, PPF copies and P3D
 * command lists, and raises IRQ 76 from status +0x34.  The previous
 * register stub completed jobs without writing a pixel.
 */

typedef struct CxdLdec {
    MemoryRegion mmio;
    qemu_irq irq;
    uint32_t regs[0x100 >> 2];
    uint8_t *in_buf;
    size_t in_cap;
    size_t in_len;
    uint32_t mig_in_len;
} CxdLdec;

static int cxd_ldec_pre_save(void *opaque)
{
    CxdLdec *s = opaque;
    s->mig_in_len = (uint32_t)s->in_len;
    return 0;
}

static int cxd_ldec_post_load(void *opaque, int version_id)
{
    CxdLdec *s = opaque;
    s->in_len = s->mig_in_len;
    s->in_cap = s->mig_in_len;
    return 0;
}

static const VMStateDescription vmstate_cxd_ldec = {
    .name = "cxd90045-ldec",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = cxd_ldec_pre_save,
    .post_load = cxd_ldec_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, CxdLdec, 0x100 >> 2),
        VMSTATE_UINT32(mig_in_len, CxdLdec),
        VMSTATE_VARRAY_UINT32_ALLOC(in_buf, CxdLdec, mig_in_len, 0,
                                    vmstate_info_uint8, uint8_t),
        VMSTATE_END_OF_LIST()
    }
};

static CxdLdec *s_cxd_ldec;

static bool cxd90045_ldec_lz77_decode(const uint8_t *in, size_t in_len,
                                      uint8_t *out, size_t max_out,
                                      size_t *out_len_p)
{
    static const uint32_t lengths[16] = {
        3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16, 32, 64
    };
    size_t pos = 0;
    size_t out_len = 0;
    while (pos < in_len && out_len < max_out) {
        uint8_t kind = in[pos++];
        if (kind == 0x0f) {
            if (pos + 3 > in_len) {
                return false;
            }
            pos++; /* skip 1 byte */
            uint32_t count = in[pos] | ((uint32_t)in[pos + 1] << 8);
            pos += 2;
            if (pos + count > in_len || out_len + count > max_out) {
                return false;
            }
            memcpy(out + out_len, in + pos, count);
            pos += count;
            out_len += count;
        } else if (kind == 0xf0) {
            bool done = false;
            while (!done) {
                if (pos >= in_len) {
                    return false;
                }
                uint8_t flags = in[pos++];
                if (flags == 0) {
                    if (pos + 8 > in_len || out_len + 8 > max_out) {
                        return false;
                    }
                    memcpy(out + out_len, in + pos, 8);
                    pos += 8;
                    out_len += 8;
                    continue;
                }
                for (int bit = 0; bit < 8; bit++) {
                    if ((flags >> bit) & 1) {
                        if (pos + 2 > in_len) {
                            return false;
                        }
                        uint8_t a = in[pos++];
                        uint8_t b = in[pos++];
                        uint32_t dist = ((uint32_t)(a & 0x0f) << 8) | b;
                        if (dist == 0) {
                            done = true;
                            break;
                        }
                        uint32_t len = lengths[a >> 4];
                        if (dist > out_len || out_len + len > max_out) {
                            return false;
                        }
                        for (uint32_t k = 0; k < len; k++) {
                            out[out_len] = out[out_len - dist];
                            out_len++;
                        }
                    } else {
                        if (pos >= in_len || out_len >= max_out) {
                            return false;
                        }
                        out[out_len++] = in[pos++];
                    }
                }
            }
        } else {
            return false;
        }
    }
    *out_len_p = out_len;
    return true;
}

static void cxd90045_ldec_feed(uint32_t dsa_off, uint32_t ssa, uint32_t len)
{
    CxdLdec *s = s_cxd_ldec;
    if (!s || len == 0 || len > (16 * 1024 * 1024) || dsa_off > (16 * 1024 * 1024)) {
        return;
    }
    if (dsa_off == 0) {
        s->in_len = 0;
    }
    size_t need = (size_t)dsa_off + (size_t)len;
    if (need > s->in_cap) {
        s->in_cap = need < 65536 ? 65536 : need * 2;
        s->in_buf = g_realloc(s->in_buf, s->in_cap);
    }
    address_space_read(&address_space_memory, ssa, MEMTXATTRS_UNSPECIFIED,
                       s->in_buf + dsa_off, len);
    if (need > s->in_len) {
        s->in_len = need;
    }
    uint32_t records = s->regs[0x0c >> 2];
    uint32_t dst_phys = s->regs[0x10 >> 2];
    size_t max_out = (records > 0 && records <= 4096) ? (size_t)records * 4096 : (16 * 1024 * 1024);
    if (dst_phys != 0) {
        uint8_t *out_buf = g_malloc0(max_out);
        size_t decoded = 0;
        bool ok = cxd90045_ldec_lz77_decode(s->in_buf, s->in_len, out_buf, max_out, &decoded);
        if (ok && decoded > 0) {
            static int ldec_ok = 0;
            if (ldec_ok < 5) {
                fprintf(stderr,
                        "[LDEC OK #%d] in=0x%zx -> dst=0x%x out=0x%zx (rec=%u)\n",
                        ldec_ok, s->in_len, dst_phys, decoded, records);
                ldec_ok++;
            }
            address_space_write(&address_space_memory, dst_phys,
                                MEMTXATTRS_UNSPECIFIED, out_buf, decoded);
            s->in_len = 0;
            s->regs[0x34 >> 2] = 0x1;
            qemu_irq_raise(s->irq);
        }
        g_free(out_buf);
    }
}

static uint64_t cxd90045_ldec_read(void *opaque, hwaddr offset, unsigned size)
{
    CxdLdec *s = opaque;
    size_t idx = offset >> 2;
    if (idx < ARRAY_SIZE(s->regs)) {
        return s->regs[idx];
    }
    return 0;
}

static void cxd90045_ldec_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    CxdLdec *s = opaque;
    size_t idx = offset >> 2;
    if (idx < ARRAY_SIZE(s->regs)) {
        s->regs[idx] = (uint32_t)value;
    }
    if (offset == 0x30) {
        s->regs[0x34 >> 2] &= ~(uint32_t)value;
        if ((s->regs[0x34 >> 2] & 0x7bU) == 0) {
            qemu_irq_lower(s->irq);
        }
    }
}

static const MemoryRegionOps cxd90045_ldec_ops = {
    .read = cxd90045_ldec_read,
    .write = cxd90045_ldec_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static uint64_t cxd90045_f2a01_read(void *opaque, hwaddr offset, unsigned size)
{
    uint32_t *regs = opaque;
    if (offset == 0x04) {
        return regs[0x04 >> 2] | 0x1U;
    }
    if (offset == 0x2c) {
        return regs[0x2c >> 2] | 0x2U;
    }
    if (offset == 0x30) {
        return 0;
    }
    if ((offset >> 2) < 0x400) {
        return regs[offset >> 2];
    }
    return 0;
}

static void cxd90045_f2a01_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    uint32_t *regs = opaque;
    if (offset == 0x30) {
        return; /* self-clearing trigger */
    }
    if ((offset >> 2) < 0x400) {
        regs[offset >> 2] = (uint32_t)value;
    }
}

static const MemoryRegionOps cxd90045_f2a01_ops = {
    .read = cxd90045_f2a01_read,
    .write = cxd90045_f2a01_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

/*
 * Leo clock generator at 0xFC021000 (av-cam 0x63782020).  Enable bits are
 * written at +0x000; PLL lock is polled at +0x050/+0x054/+0x058 bit0, up to
 * 1001 tight reads.  Unmapped reads are 0, so that poll logs
 * "IMG:Timeout:Leo Clkgen PLL Wait" and the imager init stops there (E0534).
 * Lock is always reported set.  Other offsets read back what was written.
 */
static uint64_t cxd90045_leo_read(void *opaque, hwaddr offset, unsigned size)
{
    uint32_t *regs = opaque;
    uint32_t v = 0;

    if ((offset >> 2) < 0x400) {
        v = regs[offset >> 2];
    }
    /* +0x050/054/058 bit0: Leo PLL lock (av-cam 0x63782020). */
    if (offset == 0x50 || offset == 0x54 || offset == 0x58) {
        v |= 1;
    }
    return v;
}

static void cxd90045_leo_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    uint32_t *regs = opaque;

    if ((offset >> 2) < 0x400) {
        regs[offset >> 2] = (uint32_t)value;
    }
}

static const MemoryRegionOps cxd90045_leo_ops = {
    .read = cxd90045_leo_read,
    .write = cxd90045_leo_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static void cxd90045_create_ldec(MemoryRegion *sysmem, hwaddr base, qemu_irq irq)
{
    CxdLdec *s = g_new0(CxdLdec, 1);
    s->irq = irq;
    s_cxd_ldec = s;
    memory_region_init_io(&s->mmio, NULL, &cxd90045_ldec_ops, s,
                          "cxd90045.ldec", 0x1000);
    memory_region_add_subregion(sysmem, base, &s->mmio);
    vmstate_register(NULL, 0, &vmstate_cxd_ldec, s);
}

/*
 * XDMAC0/1 at 0xF0000000/0xF0010000, four channels from +0x10, stride 0x30.
 * Channel block (offsets from the channel base): +0x00 TBC = byte count - 1,
 * +0x04 SSA source, +0x08 DSA destination, +0x0C SAC / +0x10 DAC access
 * configuration, +0x14 descriptor link, +0x18 DES (non-zero starts the job),
 * +0x1C DPC, +0x20 DSD status (0x8 = normal end; writing 0 acknowledges;
 * XDMAC_DSD_ERROR below for a job that did not complete).
 * The block layout matches the Milbeaut XDMAC (Linux milbeaut-xdmac.c,
 * XDTBC..XDDSD, IS_NORMAL 0x8).  A job completes synchronously.
 *
 * Descriptor chain (E0804): av-cam's movie writer moves the stream from its
 * staging buffer to the 4 MiB card-write buffer on XDMAC0 channel 1, one job
 * per 256 KiB unit of that buffer.  The registers hold the first segment;
 * +0x14 holds a 32-byte aligned descriptor address with bit 0 set.  Each
 * descriptor repeats the block +0x00..+0x14 (TBC, SSA, DSA, SAC, DAC, link)
 * for the next segment; link 0 ends the chain.  Words 6 and 7 were 0 in every
 * captured descriptor and are not interpreted.  In all 40 chained jobs of a
 * stock movie run the segments are contiguous in the destination and end
 * exactly at the next unit, so the chain is part of the job: copying only the
 * register segment left every access unit that starts inside a unit zero in
 * the clip.  A segment whose source cannot be read or whose destination
 * cannot be written, a segment longer than XDMAC_SEG_MAX, a descriptor that
 * cannot be read, or a chain longer than XDMAC_CHAIN_MAX stops the job there
 * (logged under -d guest_errors) and ends it with DSD = XDMAC_DSD_ERROR
 * instead of the normal end 0x8; the IRQ is raised either way, so the guest is
 * never left waiting.  XDMAC_DSD_ERROR is the model's own value: Linux
 * milbeaut-xdmac.c names only the normal end (0x8), and the camera's error
 * codes and how av-cam reacts to one are not known.  0x8 is published only
 * when every byte of every segment was copied.
 */
#define XDMAC_CHAIN_MAX          4096u
#define XDMAC_SEG_MAX            (16u * 1024u * 1024u)
#define XDMAC_DSD_NORMAL         0x8u
#define XDMAC_DSD_ERROR          0x1u

typedef struct CxdXdmac {
    MemoryRegion mmio;
    qemu_irq irqs[4];
    uint32_t regs[0x100 >> 2];
} CxdXdmac;

static const VMStateDescription vmstate_cxd_xdmac = {
    .name = "cxd90045-xdmac",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, CxdXdmac, 0x100 >> 2),
        VMSTATE_END_OF_LIST()
    }
};

static uint64_t cxd90045_xdmac_read(void *opaque, hwaddr offset, unsigned size)
{
    CxdXdmac *s = opaque;
    size_t idx = offset >> 2;
    if (idx < ARRAY_SIZE(s->regs)) {
        return s->regs[idx];
    }
    return 0;
}

/*
 * One segment: count bytes (TBC + 1) from ssa to dsa.  Returns false, with
 * nothing written past the failed chunk, when a read or write fails or the
 * count is out of range.  The LDEC input window keeps its own path.
 */
static bool cxd90045_xdmac_segment(int ch, uint32_t ssa, uint32_t dsa,
                                   uint32_t count)
{
    uint8_t buf[4096];
    uint32_t rem = count;
    uint32_t off = 0;

    if (dsa >= CXD90045_LDEC_IN_BASE &&
        dsa < CXD90045_LDEC_IN_BASE + CXD90045_LDEC_IN_SIZE) {
        cxd90045_ldec_feed((uint32_t)(dsa - CXD90045_LDEC_IN_BASE), ssa, count);
        return true;
    }
    if (count == 0 || count > XDMAC_SEG_MAX) {
        qemu_log_mask(LOG_GUEST_ERROR, "cxd90045.xdmac: ch%d segment of %u bytes "
                      "out of range, job stopped\n", ch, count);
        return false;
    }
    while (rem > 0) {
        uint32_t chunk = rem > sizeof(buf) ? sizeof(buf) : rem;
        if (address_space_read(&address_space_memory, ssa + off,
                               MEMTXATTRS_UNSPECIFIED, buf, chunk) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "cxd90045.xdmac: ch%d source 0x%08x "
                          "not readable, job stopped\n", ch, ssa + off);
            return false;
        }
        if (address_space_write(&address_space_memory, dsa + off,
                                MEMTXATTRS_UNSPECIFIED, buf, chunk) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "cxd90045.xdmac: ch%d destination "
                          "0x%08x not writable, job stopped\n", ch, dsa + off);
            return false;
        }
        off += chunk;
        rem -= chunk;
    }
    return true;
}

/*
 * The register segment, then every descriptor linked from +0x14.  Returns
 * true only when the whole chain was copied.
 */
static bool cxd90045_xdmac_run(CxdXdmac *s, int ch, hwaddr ch_base)
{
    uint32_t link = s->regs[(ch_base + 0x14) >> 2];
    unsigned n;

    if (!cxd90045_xdmac_segment(ch, s->regs[(ch_base + 0x04) >> 2],
                                s->regs[(ch_base + 0x08) >> 2],
                                s->regs[(ch_base + 0x00) >> 2] + 1)) {
        return false;
    }
    for (n = 0; (link & 1u) && n < XDMAC_CHAIN_MAX; n++) {
        uint8_t d[32];
        hwaddr pa = link & ~0x1Fu;
        if (address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                               d, sizeof(d)) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "cxd90045.xdmac: ch%d descriptor at "
                          "0x%08" HWADDR_PRIx " not readable, chain stopped\n",
                          ch, pa);
            return false;
        }
        if (!cxd90045_xdmac_segment(ch, ldl_le_p(d + 0x04), ldl_le_p(d + 0x08),
                                    ldl_le_p(d + 0x00) + 1)) {
            return false;
        }
        link = ldl_le_p(d + 0x14);
    }
    if (link & 1u) {
        qemu_log_mask(LOG_GUEST_ERROR, "cxd90045.xdmac: ch%d chain longer than %u "
                      "descriptors, stopped\n", ch, XDMAC_CHAIN_MAX);
        return false;
    }
    return true;
}

static void cxd90045_xdmac_write(void *opaque, hwaddr offset, uint64_t value,
                                 unsigned size)
{
    CxdXdmac *s = opaque;
    size_t idx = offset >> 2;
    if (idx < ARRAY_SIZE(s->regs)) {
        s->regs[idx] = (uint32_t)value;
    }
    if (offset >= 0x10 && offset < 0x10 + 4 * 0x30) {
        int ch = (int)((offset - 0x10) / 0x30);
        hwaddr ch_off = (offset - 0x10) % 0x30;
        hwaddr ch_base = 0x10 + (hwaddr)ch * 0x30;
        if (ch_off == 0x18 && value != 0) {
            s->regs[(ch_base + 0x20) >> 2] = cxd90045_xdmac_run(s, ch, ch_base)
                                             ? XDMAC_DSD_NORMAL : XDMAC_DSD_ERROR;
            qemu_irq_raise(s->irqs[ch]);
        } else if (ch_off == 0x20 && value == 0) {
            s->regs[(ch_base + 0x20) >> 2] = 0;
            qemu_irq_lower(s->irqs[ch]);
        }
    }
}

static const MemoryRegionOps cxd90045_xdmac_ops = {
    .read = cxd90045_xdmac_read,
    .write = cxd90045_xdmac_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
};

static void cxd90045_create_xdmac(MemoryRegion *sysmem, hwaddr base,
                                  qemu_irq *irqs)
{
    CxdXdmac *s = g_new0(CxdXdmac, 1);
    for (int i = 0; i < 4; i++) {
        s->irqs[i] = irqs[i];
    }
    memory_region_init_io(&s->mmio, NULL, &cxd90045_xdmac_ops, s,
                          "cxd90045.xdmac", 0x10000);
    memory_region_add_subregion(sysmem, base, &s->mmio);
    vmstate_register(NULL, (int)(base >> 16), &vmstate_cxd_xdmac, s);
}

/*
 * Opt-in work DMA copy engine at 0xF0102000 (E0641), from the only stock
 * user, av-cam 0x635DC8B8..0x635DC93E (E0640):
 *   +0x030 bit0 engine enable; +0x008/+0x00C = 0x40 (role not established)
 *   channel block +0x1C0: +0x00 source PA, +0x04 destination PA, +0x08 = 0,
 *   +0x0C config = 0x1C491000 | count (count bits [11:0] in 32-bit words,
 *   0 = 4096: av-cam writes 0x1C491000 for its 16 KiB chunks and
 *   0x1C491000 | rest for the last one), +0x10 = 1 start
 *   +0x01C bit6 busy for that channel; av-cam polls until it clears.
 * Only that configuration is executed, as a plain word copy [I: the source
 * is an ARM vector table copied out of the av-cam image to a run address].
 * Any other config, a start while disabled, or a start on another offset is
 * logged under -d unimp and performs no copy, so an unknown mode is never
 * reported as done with data.  Executed copies are also logged under -d unimp
 * (first and partial chunks) because the model covers one mode only.  The copy completes synchronously, so busy
 * reads 0 (timing not modelled).  Registers otherwise read back.
 */
#define CXD90045_WDMA_BASE       0xF0102000ULL
#define WDMA_EN                  0x030
#define WDMA_BUSY                0x01C
#define WDMA_CH_SRC              0x1C0
#define WDMA_CH_DST              0x1C4
#define WDMA_CH_CFG              0x1CC
#define WDMA_CH_START            0x1D0
#define WDMA_CFG_MODE_MASK       0xFFFFF000u
#define WDMA_CFG_MODE_COPY       0x1C491000u

static bool sony_a6400_work_dma;

typedef struct CxdWorkDma {
    MemoryRegion mmio;
    uint32_t regs[0x1000 >> 2];
    uint64_t copies, bytes, refused;
} CxdWorkDma;

static const VMStateDescription vmstate_cxd_work_dma = {
    .name = "cxd90045-work-dma",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, CxdWorkDma, 0x1000 >> 2),
        VMSTATE_UINT64(copies, CxdWorkDma),
        VMSTATE_UINT64(bytes, CxdWorkDma),
        VMSTATE_UINT64(refused, CxdWorkDma),
        VMSTATE_END_OF_LIST()
    }
};

static uint64_t cxd90045_wdma_read(void *opaque, hwaddr offset, unsigned size)
{
    CxdWorkDma *s = opaque;
    if (offset == WDMA_BUSY) {
        return s->regs[WDMA_BUSY >> 2] & ~0x40u;   /* copy already finished */
    }
    return s->regs[offset >> 2];
}

static void cxd90045_wdma_start(CxdWorkDma *s)
{
    uint32_t src = s->regs[WDMA_CH_SRC >> 2];
    uint32_t dst = s->regs[WDMA_CH_DST >> 2];
    uint32_t cfg = s->regs[WDMA_CH_CFG >> 2];
    uint32_t words = (cfg & 0xFFFu) ? (cfg & 0xFFFu) : 0x1000u;
    uint8_t buf[4096];

    if (!(s->regs[WDMA_EN >> 2] & 1) ||
        (cfg & WDMA_CFG_MODE_MASK) != WDMA_CFG_MODE_COPY || (src | dst) & 3) {
        s->refused++;
        qemu_log_mask(LOG_UNIMP, "cxd90045.work-dma: refused start en=0x%x "
                      "cfg=0x%08x src=0x%08x dst=0x%08x (unsupported, no copy)\n",
                      s->regs[WDMA_EN >> 2], cfg, src, dst);
        return;
    }
    for (uint32_t off = 0, rem = words * 4; rem; ) {
        uint32_t chunk = MIN(rem, (uint32_t)sizeof(buf));
        address_space_read(&address_space_memory, src + off,
                           MEMTXATTRS_UNSPECIFIED, buf, chunk);
        address_space_write(&address_space_memory, dst + off,
                            MEMTXATTRS_UNSPECIFIED, buf, chunk);
        off += chunk;
        rem -= chunk;
    }
    s->copies++;
    s->bytes += words * 4;
    if (s->copies == 1 || (cfg & 0xFFFu)) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.work-dma: copy #%" PRIu64
                      " 0x%08x -> 0x%08x, %u bytes (total %" PRIu64 ")\n",
                      s->copies, src, dst, words * 4, s->bytes);
    }
}

static void cxd90045_wdma_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    CxdWorkDma *s = opaque;
    s->regs[offset >> 2] = (uint32_t)value;
    if (offset == WDMA_CH_START && (value & 1)) {
        cxd90045_wdma_start(s);
        s->regs[WDMA_CH_START >> 2] = 0;
    } else if (offset >= 0x040 && offset < 0x1000 &&
               (offset & 0x3F) == 0x10 && offset != WDMA_CH_START && (value & 1)) {
        s->refused++;
        qemu_log_mask(LOG_UNIMP, "cxd90045.work-dma: start at +0x%03" HWADDR_PRIx
                      " is not a modelled channel (no copy)\n", offset);
    }
}

static const MemoryRegionOps cxd90045_wdma_ops = {
    .read = cxd90045_wdma_read,
    .write = cxd90045_wdma_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void cxd90045_create_work_dma(MemoryRegion *sysmem)
{
    CxdWorkDma *s = g_new0(CxdWorkDma, 1);
    memory_region_init_io(&s->mmio, NULL, &cxd90045_wdma_ops, s,
                          "cxd90045.work-dma", 0x1000);
    memory_region_add_subregion_overlap(sysmem, CXD90045_WDMA_BASE, &s->mmio, 0);
    vmstate_register(NULL, 0, &vmstate_cxd_work_dma, s);
}

static bool sony_get_work_dma(Object *obj, Error **errp)
{
    return sony_a6400_work_dma;
}

/*
 * Opt-in 0xF30A memory-fill engine (E0642 section 1). The routine is av-cam's
 * entry_pre hardware path: the packaged image (90d515cf) calls 0x635DC810 via
 * the 0x635C6044 stub, the captured ORIL image (dd8f8d0c) 0x635DC898. Both
 * program the same registers:
 *   +0x1280 CTRL: 0x20 prepare, then 0x21 start
 *   +0x1284 STATUS: bit 31 busy, clear once the fill has completed
 *   +0x128C written 0 once (role not established), read back
 *   +0x12A0 DST_PA, +0x12A4 BYTE_LEN
 *   +0x12AC..+0x12C4 four 32-bit fill words (0 in the only observation)
 * The routine zeroes LIRO's bss (package 0x0403A000 + 0x497A26, captured
 * 0x04052000 + 0x49D625) and then runs the work DMA copy of av-cam's
 * initialised RW data.  A cold QEMU boot already has that region zero (it is
 * part of the preloaded av-cam image), so the unmodelled engine is harmless
 * there.  A RAM-to-RAM handover from the stock OS starts with av-cam's previous
 * bss and needs the fill, otherwise the 1,878 captured references read stale
 * data (E0644, E0681).
 *
 * Only the observed zero fill is executed.  A non-zero fill word, a zero or
 * oversized length, or an unaligned destination is refused and logged under
 * -d unimp: E0642 records no non-zero fill, alignment or interrupt semantics,
 * so no invented behaviour is reported as done with data.  The fill completes
 * synchronously, so busy reads 0 (timing is not modelled).
 *
 * The engine's registers sit inside the 0xF30A1000 AIF group's second 0x80-byte
 * channel block.  The model is a 0x2000 container at 0xF30A0000 whose only
 * leaf is the 0x80-byte fill window at +0x1280, at a priority above the AIF
 * groups, so every other register in that group (and the rest of 0xF30A0000)
 * still reaches its own model.
 */
#define CXD90045_F30A_BASE       0xF30A0000ULL
#define CXD90045_F30A_SIZE       0x2000ULL
#define CXD90045_F30A_WIN_OFF    0x1280ULL
#define CXD90045_F30A_WIN_SIZE   0x80ULL
/* Window-relative offsets: the leaf MemoryRegion starts at container +0x1280, so
 * E0642's absolute +0x1280 CTRL is offset 0 here. */
#define F30A_CTRL                0x00
#define F30A_STATUS              0x04
#define F30A_DST                 0x20
#define F30A_LEN                 0x24
#define F30A_FILL0               0x2C
#define F30A_FILL1               0x34
#define F30A_FILL2               0x3C
#define F30A_FILL3               0x44
#define F30A_MAX_LEN             (64u << 20)
#define F30A_REG(off)            ((off) >> 2)

static bool sony_a6400_f30a_fill;

typedef struct CxdF30aFill {
    MemoryRegion container;
    MemoryRegion window;
    uint32_t regs[CXD90045_F30A_WIN_SIZE >> 2];
    uint64_t fills, bytes, refused;
} CxdF30aFill;

static uint64_t cxd90045_f30a_read(void *opaque, hwaddr offset, unsigned size)
{
    CxdF30aFill *s = opaque;
    uint32_t v = s->regs[F30A_REG(offset)];

    qemu_log_mask(LOG_UNIMP, "cxd90045.f30a-fill: read +0x%" HWADDR_PRIx
                  " size %u -> 0x%x\n", offset, size, v);
    if (offset == F30A_STATUS) {
        v &= ~0x80000000u;              /* the fill already finished */
    }
    return size == 4 ? v : (v >> ((offset & 3) * 8)) & ((1u << (size * 8)) - 1);
}

static void cxd90045_f30a_run(CxdF30aFill *s)
{
    uint32_t dst = s->regs[F30A_REG(F30A_DST)];
    uint32_t len = s->regs[F30A_REG(F30A_LEN)];
    uint32_t fill[4] = {
        s->regs[F30A_REG(F30A_FILL0)], s->regs[F30A_REG(F30A_FILL1)],
        s->regs[F30A_REG(F30A_FILL2)], s->regs[F30A_REG(F30A_FILL3)],
    };
    uint8_t zeros[4096] = { 0 };

    if (fill[0] || fill[1] || fill[2] || fill[3] || !len ||
        len > F30A_MAX_LEN || (dst & 3)) {
        s->refused++;
        qemu_log_mask(LOG_UNIMP, "cxd90045.f30a-fill: refused fill dst=0x%08x "
                      "len=0x%x words=%08x,%08x,%08x,%08x (not modelled, "
                      "no fill)\n", dst, len, fill[0], fill[1], fill[2],
                      fill[3]);
        return;
    }
    for (uint32_t off = 0; off < len; ) {
        uint32_t chunk = MIN(len - off, (uint32_t)sizeof(zeros));

        address_space_write(&address_space_memory, dst + off,
                            MEMTXATTRS_UNSPECIFIED, zeros, chunk);
        off += chunk;
    }
    s->fills++;
    s->bytes += len;
    qemu_log_mask(LOG_UNIMP, "cxd90045.f30a-fill: fill #%" PRIu64
                  " 0x%08x + 0x%x bytes zero (total %" PRIu64 ")\n",
                  s->fills, dst, len, s->bytes);
}

static void cxd90045_f30a_write(void *opaque, hwaddr offset, uint64_t value,
                                unsigned size)
{
    CxdF30aFill *s = opaque;
    uint32_t v = (uint32_t)value;

    qemu_log_mask(LOG_UNIMP, "cxd90045.f30a-fill: write +0x%" HWADDR_PRIx
                  " size %u <- 0x%x\n", offset, size, v);
    s->regs[F30A_REG(offset)] = v;
    if (offset == F30A_CTRL && v == 0x20) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.f30a-fill: prepare (CTRL=0x20)\n");
    } else if (offset == F30A_CTRL && v == 0x21) {
        cxd90045_f30a_run(s);
    } else if (offset == F30A_CTRL) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.f30a-fill: CTRL=0x%x not modelled\n",
                      v);
    }
}

static const MemoryRegionOps cxd90045_f30a_ops = {
    .read = cxd90045_f30a_read,
    .write = cxd90045_f30a_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const VMStateDescription vmstate_cxd_f30a = {
    .name = "cxd90045-f30a-fill",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, CxdF30aFill, CXD90045_F30A_WIN_SIZE >> 2),
        VMSTATE_UINT64(fills, CxdF30aFill),
        VMSTATE_UINT64(bytes, CxdF30aFill),
        VMSTATE_UINT64(refused, CxdF30aFill),
        VMSTATE_END_OF_LIST()
    }
};

static void cxd90045_create_f30a_fill(MemoryRegion *sysmem)
{
    CxdF30aFill *s = g_new0(CxdF30aFill, 1);

    memory_region_init(&s->container, NULL, "cxd90045.f30a-fill",
                       CXD90045_F30A_SIZE);
    memory_region_init_io(&s->window, NULL, &cxd90045_f30a_ops, s,
                          "cxd90045.f30a-fill-window", CXD90045_F30A_WIN_SIZE);
    memory_region_add_subregion(&s->container, CXD90045_F30A_WIN_OFF,
                                &s->window);
    /* Above the AIF groups (-300) and the unmodelled catch-all (-1000); the
     * container's other addresses have no leaf and stay transparent. */
    memory_region_add_subregion_overlap(sysmem, CXD90045_F30A_BASE,
                                        &s->container, -100);
    vmstate_register(NULL, 0, &vmstate_cxd_f30a, s);
}

static bool sony_get_f30a_fill(Object *obj, Error **errp)
{
    return sony_a6400_f30a_fill;
}

static void sony_set_f30a_fill(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "f30a-fill is a startup option");
        return;
    }
    sony_a6400_f30a_fill = enabled;
}

/*
 * Opt-in bus error inside the reserved first megabyte (E0647).  On a physical
 * ILCE-6400 a user-space /dev/mem read of PA 0x000F8000 returned an external
 * abort ("external abort on non-linefetch (0x008)") and Sony's exception
 * monitor warm-rebooted the camera; the 0x00000000 page read before it did
 * not fault.  The camera's FSR had ExT = 0 (Cortex-A5: AXI DECERR, no slave
 * decodes the address), so the model answers MEMTX_DECODE_ERROR, which QEMU
 * reports with the same FSR (0x008) rather than 0x1008 (SLVERR).  Without this option the board backs the whole megabyte with RAM,
 * so the same access silently succeeds in QEMU.  Only the proven page is
 * modelled; the rest of the megabyte stays RAM [unknown on hardware].
 *
 * The machine ignores transaction failures (unassigned space reads 0).  To raise
 * an abort for this one page without changing any other access, the option
 * re-enables transaction failures on every CPU and maps a whole-space
 * unimplemented device at the lowest priority, so every other unassigned
 * address still reads 0 and drops writes exactly as before.
 */
#define CXD90045_LOWMEM_ABORT_BASE 0x000F8000ULL
#define CXD90045_LOWMEM_ABORT_SIZE 0x1000ULL

static bool sony_a6400_lowmem_abort;
static bool sony_a6400_strict_bus_abort;

static MemTxResult cxd90045_lowmem_abort_read(void *opaque, hwaddr addr,
                                              uint64_t *data, unsigned size,
                                              MemTxAttrs attrs)
{
    qemu_log_mask(LOG_GUEST_ERROR, "cxd90045.lowmem-abort: read PA 0x%08"
                  HWADDR_PRIx " size %u -> decode error (E0647)\n",
                  (hwaddr)(CXD90045_LOWMEM_ABORT_BASE + addr), size);
    *data = 0;
    return MEMTX_DECODE_ERROR;
}

static MemTxResult cxd90045_lowmem_abort_write(void *opaque, hwaddr addr,
                                               uint64_t data, unsigned size,
                                               MemTxAttrs attrs)
{
    qemu_log_mask(LOG_GUEST_ERROR, "cxd90045.lowmem-abort: write PA 0x%08"
                  HWADDR_PRIx " size %u -> decode error (E0647)\n",
                  (hwaddr)(CXD90045_LOWMEM_ABORT_BASE + addr), size);
    return MEMTX_DECODE_ERROR;
}

static const MemoryRegionOps cxd90045_lowmem_abort_ops = {
    .read_with_attrs = cxd90045_lowmem_abort_read,
    .write_with_attrs = cxd90045_lowmem_abort_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static void sony_a6400_create_lowmem_abort(MemoryRegion *sysmem, ARMCPU **cpus,
                                           unsigned ncpu)
{
    MemoryRegion *mr = g_new(MemoryRegion, 1);

    memory_region_init_io(mr, NULL, &cxd90045_lowmem_abort_ops, NULL,
                          "cxd90045.lowmem-abort", CXD90045_LOWMEM_ABORT_SIZE);
    memory_region_add_subregion_overlap(sysmem, CXD90045_LOWMEM_ABORT_BASE,
                                        mr, 10);
    if (!sony_a6400_strict_bus_abort) {
        create_unimplemented_device("cxd90045.unassigned", 0, 1ULL << 32);
    }
    for (unsigned c = 0; c < ncpu; c++) {
        CPU(cpus[c])->ignore_memory_transaction_failures = false;
    }
}

static bool sony_get_lowmem_abort(Object *obj, Error **errp)
{
    return sony_a6400_lowmem_abort;
}

static void sony_set_lowmem_abort(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "lowmem-abort is a startup option");
        return;
    }
    sony_a6400_lowmem_abort = enabled;
}

static bool sony_get_strict_bus_abort(Object *obj, Error **errp)
{
    return sony_a6400_strict_bus_abort;
}

static void sony_set_strict_bus_abort(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "strict-bus-abort is a startup option");
        return;
    }
    sony_a6400_strict_bus_abort = enabled;
}

static void sony_set_work_dma(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "work-dma is a startup option");
        return;
    }
    sony_a6400_work_dma = enabled;
}

/*
 * The direct boot hand-off starts with initialized, idle virtual DDR-B.
 * Model only the UPM idle/active sequence; the register changes finish
 * synchronously. RAM contents remain intact in both modes.
 */
#define CXD90045_DDRB_BASE      0xF0105000ULL
#define DDRB_CLOCK_GATE        0x068
#define DDRB_MODE              0x090
#define DDRB_RANK0             0x0A0
#define DDRB_RANK1             0x0A4
#define DDRB_LIMIT0            0x118
#define DDRB_CONTROL           0x138
#define DDRB_STATUS            0x148
#define DDRB_STATUS_CLEAR      0x14C
#define DDRB_LIMIT1            0x218
#define DDRB_IDLE_RANK0        (1u << 24)
#define DDRB_IDLE_RANK1        1u
#define DDRB_RANK_CONFIG_MASK  0x00030300u
#define DDRB_ACCESS_CONTROL    0x00010000u
#define DDRB_ENABLE_RANKS      0x00000300u
#define DDRB_IDLE_REQUEST      0x01u
#define DDRB_ACTIVE_REQUEST    0x26u
#define DDRB_ACTIVE_MODE       0x24u
#define DDRB_COMMAND_READY     (1u << 29)
#define DDRB_RANK_DONE         (1u << 21)
#define DDRB_MODE_DONE         (1u << 4)

typedef struct CxdDdrbControl {
    MemoryRegion mmio;
    uint32_t rank_config;
    uint32_t gate;
    uint32_t control;
    uint32_t status;
    uint32_t mode;
    uint32_t limit[2];
    bool allow_self_refresh;
} CxdDdrbControl;

/* Default on since L0128 (human decision 2026-11-25): the native DDR-B
 * idle/active sequence (E0650) is state-neutral for the boot (F-0091) and
 * serves the rank-idle poll at +0xA0. ddrb-control=off restores the old
 * unmodelled behaviour. */
static bool sony_a6400_ddrb_control = true;

static uint64_t cxd90045_ddrb_read(void *opaque, hwaddr offset, unsigned size)
{
    CxdDdrbControl *s = opaque;

    switch (offset) {
    case DDRB_RANK0:
        return s->rank_config | DDRB_IDLE_RANK0;
    case DDRB_RANK1:
        return DDRB_IDLE_RANK1;
    case DDRB_CLOCK_GATE:
        return s->gate;
    case DDRB_CONTROL:
        return s->control;
    case DDRB_STATUS:
        return s->status;
    case DDRB_MODE:
        return s->mode | (s->mode << 16);
    case DDRB_LIMIT0:
    case DDRB_LIMIT1:
        return s->limit[offset == DDRB_LIMIT1];
    default:
        qemu_log_mask(LOG_UNIMP, "cxd90045.ddrb: unsupported read at +0x%" HWADDR_PRIx "\n",
                      offset);
        return 0;
    }
}

static void cxd90045_ddrb_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    CxdDdrbControl *s = opaque;
    const uint32_t active_control = DDRB_ACCESS_CONTROL | DDRB_ENABLE_RANKS;

    switch (offset) {
    case DDRB_RANK0:
        s->rank_config = value & DDRB_RANK_CONFIG_MASK;
        return;
    case DDRB_CLOCK_GATE:
        s->gate = value & DDRB_ACCESS_CONTROL;
        return;
    case DDRB_LIMIT0:
    case DDRB_LIMIT1:
        s->limit[offset == DDRB_LIMIT1] = value;
        return;
    case DDRB_CONTROL:
        if (value == active_control) {
            if (s->control == DDRB_ACCESS_CONTROL) {
                s->status |= DDRB_COMMAND_READY | DDRB_RANK_DONE;
            }
            s->control = value;
            return;
        }
        if (value == DDRB_ACCESS_CONTROL && s->control == active_control &&
            !(s->status & DDRB_COMMAND_READY)) {
            s->control = value;
            return;
        }
        break;
    case DDRB_MODE:
        if (value == DDRB_ACTIVE_REQUEST && !s->gate &&
            (s->status & DDRB_COMMAND_READY) &&
            !(s->status & DDRB_RANK_DONE)) {
            s->mode = DDRB_ACTIVE_MODE;
            s->status |= DDRB_MODE_DONE;
            return;
        }
        if (value == DDRB_IDLE_REQUEST && s->mode == DDRB_ACTIVE_MODE) {
            s->mode = 0;
            s->status = 0;
            return;
        }
        /* SRAM power-down stub (0xFE020000, cxd900x0_cpu_suspend) self-refresh */
        if (s->allow_self_refresh && (value == 0xEAu || value == 0x1AEu)) {
            s->mode = (uint32_t)value & 0xFFu;
            s->status |= DDRB_MODE_DONE;
            return;
        }
        break;
    case DDRB_STATUS_CLEAR:
        s->status &= ~(value & (DDRB_RANK_DONE | DDRB_MODE_DONE));
        return;
    default:
        break;
    }
    qemu_log_mask(LOG_UNIMP, "cxd90045.ddrb: unsupported write +0x%" HWADDR_PRIx
                  " = 0x%" PRIx64 "\n", offset, value);
}

static const MemoryRegionOps cxd90045_ddrb_ops = {
    .read = cxd90045_ddrb_read,
    .write = cxd90045_ddrb_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void cxd90045_ddrb_reset(void *opaque)
{
    CxdDdrbControl *s = opaque;

    s->rank_config = DDRB_ENABLE_RANKS;
    s->control = DDRB_ACCESS_CONTROL;
    s->gate = 0;
    s->status = 0;
    s->mode = 0;
    s->limit[0] = 0;
    s->limit[1] = 0;
}

static const VMStateDescription vmstate_cxd_ddrb = {
    .name = "cxd90045-ddrb",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(rank_config, CxdDdrbControl),
        VMSTATE_UINT32(gate, CxdDdrbControl),
        VMSTATE_UINT32(control, CxdDdrbControl),
        VMSTATE_UINT32(status, CxdDdrbControl),
        VMSTATE_UINT32(mode, CxdDdrbControl),
        VMSTATE_UINT32_ARRAY(limit, CxdDdrbControl, 2),
        VMSTATE_END_OF_LIST()
    }
};

static void cxd90045_create_ddrb_at(MemoryRegion *sysmem, hwaddr base,
                                    const char *name, bool self_refresh)
{
    CxdDdrbControl *s = g_new0(CxdDdrbControl, 1);

    cxd90045_ddrb_reset(s);
    s->allow_self_refresh = self_refresh;
    memory_region_init_io(&s->mmio, NULL, &cxd90045_ddrb_ops, s, name, 0x21c);
    memory_region_add_subregion_overlap(sysmem, base, &s->mmio, 0);
    qemu_register_reset(cxd90045_ddrb_reset, s);
    vmstate_register(NULL, VMSTATE_INSTANCE_ID_ANY, &vmstate_cxd_ddrb, s);
}

static bool sony_get_ddrb_control(Object *obj, Error **errp)
{
    return sony_a6400_ddrb_control;
}

static void sony_set_ddrb_control(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "ddrb-control is a startup option");
        return;
    }
    sony_a6400_ddrb_control = enabled;
}

/*
 * Sony boot contract (boot/loadaddr.txt "0x00108000,0x00700000,0x00103000",
 * E0425): the raw kernel Image runs at physical 0x00108000 (TEXT_OFFSET),
 * the initrd sits at 0x00700000, and r2 points at a NUL-terminated
 * "kemco ..." parameter string at 0x00103000 instead of ATAGS/DTB.
 * setup_arch() checks strncmp(ptr, "kemco", 5) and parses from ptr+5.
 * QEMU's generic arm_load_kernel() cannot express this layout, so the
 * machine loads the images itself and enters the kernel on CPU reset.
 */
/* Adapted ZV-E10 UI kernel layout; never selected by the stock profile. */
static bool sony_a6400_zve10_menu_boot;

static bool sony_get_zve10_menu_boot(Object *obj, Error **errp)
{
    return sony_a6400_zve10_menu_boot;
}

static void sony_set_zve10_menu_boot(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "zve10-menu-boot is a startup-only policy");
        return;
    }
    sony_a6400_zve10_menu_boot = enabled;
}

/* Standard ARMv7 Linux ATAGS/DTB boot contract for custom kernels/OSes. */
static bool sony_a6400_linux_boot;

static bool sony_get_linux_boot(Object *obj, Error **errp)
{
    return sony_a6400_linux_boot;
}

static void sony_set_linux_boot(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "linux-boot is a startup-only policy");
        return;
    }
    sony_a6400_linux_boot = enabled;
}

#define CXD90045_KERNEL_LOAD       0x00108000ULL
#define CXD90045_INITRD_LOAD       0x00700000ULL
#define CXD90045_INITRD_MAX        0x00800000ULL
#define CXD90045_LINUX_KERNEL_MAX  0x02000000ULL
#define CXD90045_LINUX_DTB_LOAD    0x0FF00000ULL
#define CXD90045_LINUX_DTB_MAX     0x00100000ULL
#define CXD90045_LINUX_INITRD_LOAD 0x10000000ULL
#define CXD90045_LINUX_INITRD_MAX  0x08000000ULL
#define CXD90045_BOOT_PARAMS       0x00103000ULL
#define CXD90045_BOOT_PARAMS_MAX   (CXD90045_KERNEL_LOAD - CXD90045_BOOT_PARAMS)

/*
 * Boot stubs in the reserved first megabyte (memrsv=1M@0), standing in for
 * what the boot ROM / bootloader does before the kernel runs (E0522):
 *
 *   CPU0 (CXD90045_STUB0): program GICD_ITARGETSR8..63, make the
 *     ack-less frame pulses SYSV 98/99 and vsync 101/102 edge-triggered
 *     (GICD_ICFGR6 = 0x28A0, as the a5000 board stub does), then r0 = 0,
 *     r1 = machine id, r2 = kemco block, jump to the kernel.  Sony's
 *     gic_dist_init never writes SPI targets and its irq_select_affinity
 *     (0x6011feb0) only reads the ITARGETSR byte back into the affinity
 *     mask, so the targets must already be set when the kernel starts.
 *   CPU1..3 (CXD90045_SMPSTUB): WFE until cxd900x0_smp_init stores the
 *     physical cxd900x0_secondary_entry at 0xFE005010 + 4 * (cpu - 1)
 *     and issues SEV, then jump there.  The kernel's own park loop then
 *     waits for pen_release (boot_secondary).
 *
 * Encodings assembled with arm-linux-gnueabi-as (receipt in E0522).
 */
#define CXD90045_STUB0           0x00001000ULL
#define CXD90045_SHUTTER_STUB    0x00001140ULL
#define CXD90045_SMPSTUB         0x00001200ULL
#define CXD90045_SMP_MBOX        0xFE005010ULL

static bool sony_a6400_shutter_edge_irq;

static const uint32_t cxd90045_stub0[20] = {
    0xe59f3030,             /* ldr r3, =0xF8001820 (ITARGETSR8)  */
    0xe59f4030,             /* ldr r4, =0xF8001900               */
    0xe28f6040,             /* add r6, pc, #0x40 (table @ +0x50) */
    0xe4965004,             /* 1: ldr r5, [r6], #4               */
    0xe4835004,             /* str r5, [r3], #4                  */
    0xe1530004,             /* cmp r3, r4                        */
    0x3afffffb,             /* blo 1b                            */
    0xe59f301c,             /* ldr r3, =0xF8001C18 (ICFGR6)      */
    0xe59f501c,             /* ldr r5, =0x28A0                   */
    0xe5835000,             /* str r5, [r3]                      */
    0xe3a00000,             /* mov r0, #0                        */
    0xe59f1014,             /* ldr r1, =CXD90045_MACHINE_ID      */
    0xe59f2014,             /* ldr r2, =CXD90045_BOOT_PARAMS     */
    0xe3a0f942,             /* mov pc, #0x108000 (kernel entry)  */
    0xf8001820,
    0xf8001900,
    0xf8001c18,
    0x000028a0,             /* IRQ 98, 99, 101, 102 edge (E0529) */
    CXD90045_MACHINE_ID,
    0x00103000,
};

/*
 * Optional bootloader policy: latch the body S1/S2 edges in the GIC.
 * The timed GPIO pulses can otherwise disappear before a CPU acknowledges
 * them. This is not a measurement of the camera's GPIO interrupt latch.
 */
static const uint32_t cxd90045_shutter_stub[] = {
    0xe59f3018,             /* ldr r3, =0xF8001C1C (ICFGR7) */
    0xe5934000,             /* ldr r4, [r3] */
    0xe3844602,             /* orr r4, r4, #0x00200000 (IRQ 122) */
    0xe5834000,             /* str r4, [r3] */
    0xe5934004,             /* ldr r4, [r3, #4] (ICFGR8) */
    0xe3844202,             /* orr r4, r4, #0x20000000 (IRQ 142) */
    0xe5834004,             /* str r4, [r3, #4] */
    0xeaffffa7,             /* b 0x1000 (ordinary CPU0 boot stub) */
    0xf8001c1c,
};

static const uint32_t cxd90045_smpstub[11] = {
    0xee103fb0,             /* mrc p15, 0, r3, c0, c0, 5 (MPIDR) */
    0xe2033003,             /* and r3, r3, #3                    */
    0xe2433001,             /* sub r3, r3, #1                    */
    0xe59f2014,             /* ldr r2, =0xFE005010               */
    0xe0822103,             /* add r2, r2, r3, lsl #2            */
    0xe320f002,             /* 1: wfe                            */
    0xe5920000,             /* ldr r0, [r2]                      */
    0xe3500000,             /* cmp r0, #0                        */
    0x0afffffb,             /* beq 1b                            */
    0xe12fff10,             /* bx r0                             */
    0xfe005010,
};

/*
 * SPI target bytes for IRQ 32..255.  Per-CPU sources come from this kernel:
 * clockevent channels ch0/ch2/ch3/ch4 = IRQ 153/155/156/157 for CPU0..3
 * (table 0x604d8d80) and hwtimer0..3 = ch5..8 = IRQ 158..161
 * (hwtimer_devs 0x603c9354; hwtimerN serving CPU N is inferred, and agrees
 * with the a5000 real-camera GICD dump in Oein/a5000-emulator).  Every
 * other SPI targets CPU0 [assumption: no CXD90045 GICD dump yet].
 */
static void cxd90045_spi_targets(uint32_t *words, unsigned ncpu)
{
    uint8_t t[256 - 32];
    static const struct { int irq; unsigned cpu; } percpu[] = {
        { 153, 0 }, { 155, 1 }, { 156, 2 }, { 157, 3 },
        { 158, 0 }, { 159, 1 }, { 160, 2 }, { 161, 3 },
    };

    memset(t, 0x01, sizeof(t));
    for (size_t i = 0; i < ARRAY_SIZE(percpu); i++) {
        if (percpu[i].cpu < ncpu) {
            t[percpu[i].irq - 32] = 1u << percpu[i].cpu;
        }
    }
    for (int i = 0; i < 56; i++) {
        words[i] = cpu_to_le32(t[4 * i] | (t[4 * i + 1] << 8) |
                               (t[4 * i + 2] << 16) |
                               ((uint32_t)t[4 * i + 3] << 24));
    }
}

static void sony_a6400_write_stubs(unsigned ncpu, bool linux_dtb)
{
    uint32_t blob0[20 + 56];
    uint32_t smp[11];

    QEMU_BUILD_BUG_ON(CXD90045_STUB0 + sizeof(blob0) > CXD90045_SHUTTER_STUB);
    QEMU_BUILD_BUG_ON(CXD90045_SHUTTER_STUB + sizeof(cxd90045_shutter_stub) >
                      CXD90045_SMPSTUB);
    for (int i = 0; i < 20; i++) {
        blob0[i] = cpu_to_le32(cxd90045_stub0[i]);
    }
    if (sony_a6400_zve10_menu_boot) {
        /* ARM immediate encoding: mov pc, #0x138000. */
        blob0[13] = cpu_to_le32(0xe3a0f94e);
        blob0[19] = cpu_to_le32(0x100); /* adapted kernel uses Linux ATAGS */
    } else if (sony_a6400_linux_boot && linux_dtb) {
        blob0[19] = cpu_to_le32(CXD90045_LINUX_DTB_LOAD);
    }
    cxd90045_spi_targets(&blob0[20], ncpu);
    rom_add_blob_fixed("sony_a6400.stub0", blob0, sizeof(blob0),
                       CXD90045_STUB0);
    if (sony_a6400_shutter_edge_irq) {
        uint32_t shutter[ARRAY_SIZE(cxd90045_shutter_stub)];

        for (size_t i = 0; i < ARRAY_SIZE(shutter); i++) {
            shutter[i] = cpu_to_le32(cxd90045_shutter_stub[i]);
        }
        rom_add_blob_fixed("sony_a6400.shutter_stub", shutter, sizeof(shutter),
                           CXD90045_SHUTTER_STUB);
    }
    for (int i = 0; i < 11; i++) {
        smp[i] = cpu_to_le32(cxd90045_smpstub[i]);
    }
    rom_add_blob_fixed("sony_a6400.smpstub", smp, sizeof(smp),
                       CXD90045_SMPSTUB);
}

static void sony_a6400_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);

    cpu_reset(cs);
    if (cs->cpu_index == 0) {
        /*
         * A reset sends the secondaries back to the mailbox loop; a stale
         * entry left by the previous kernel must not release them early.
         * SRAM is zero at power-on, which is the state reproduced here.
         */
        uint32_t mbox[3] = { 0 };
        address_space_write(&address_space_memory, CXD90045_SMP_MBOX,
                            MEMTXATTRS_UNSPECIFIED, mbox, sizeof(mbox));
        cpu_set_pc(cs, sony_a6400_shutter_edge_irq ?
                   CXD90045_SHUTTER_STUB : CXD90045_STUB0);
    } else {
        cpu_set_pc(cs, CXD90045_SMPSTUB);
    }
}

/* Standard Linux ATAGS for the rebuilt UI kernel, not the stock Sony ABI. */
static void sony_a6400_menu_atags(MachineState *machine, uint32_t initrd_size)
{
    const char *cmdline = machine->kernel_cmdline ? machine->kernel_cmdline : "";
    size_t cmd_words = (strlen(cmdline) + 1 + 3) / 4;
    size_t count = 5 + 4 + 4 + 2 + cmd_words + 2;
    if (count * 4 > CXD90045_STUB0 - 0x100) {
        error_report("sony-a6400: adapted menu ATAGS exceed reserved space");
        exit(1);
    }
    g_autofree uint32_t *tags = g_new0(uint32_t, count);
    uint32_t *p = tags;

    *p++ = cpu_to_le32(5);
    *p++ = cpu_to_le32(0x54410001); /* ATAG_CORE */
    p += 3;
    *p++ = cpu_to_le32(4);
    *p++ = cpu_to_le32(0x54410002); /* ATAG_MEM */
    *p++ = cpu_to_le32(0x40000000);
    *p++ = 0;
    *p++ = cpu_to_le32(4);
    *p++ = cpu_to_le32(0x54420005); /* ATAG_INITRD2 */
    *p++ = cpu_to_le32(0x10000000);
    *p++ = cpu_to_le32(initrd_size);
    *p++ = cpu_to_le32(2 + cmd_words);
    *p++ = cpu_to_le32(0x54410009); /* ATAG_CMDLINE */
    memcpy(p, cmdline, strlen(cmdline) + 1);
    rom_add_blob_fixed("sony_a6400.menu_atags", tags, count * 4, 0x100);
}

/*
 * Standard ARMv7 Linux ATAGS for custom kernels and OS images (linux-boot=on):
 * placed at 0x00103000 (CXD90045_BOOT_PARAMS) instead of "kemco ...",
 * advertising both CXD90045 DRAM banks (1024 MiB @ 0x00000000, 1016 MiB @
 * 0x80000000, E0416), optional initrd @ 0x10000000, NUL-terminated cmdline,
 * and ATAG_NONE.
 */
static void sony_a6400_linux_atags(MachineState *machine, uint32_t initrd_size)
{
    const char *cmdline = machine->kernel_cmdline ? machine->kernel_cmdline : "";
    size_t cmd_words = (strlen(cmdline) + 1 + 3) / 4;
    size_t count = 5 + 4 + 4 + (initrd_size ? 4 : 0) + 2 + cmd_words + 2;

    if (count * 4 > CXD90045_BOOT_PARAMS_MAX) {
        error_report("sony-a6400: linux-boot ATAGS exceed reserved space");
        exit(1);
    }

    g_autofree uint32_t *tags = g_new0(uint32_t, count);
    uint32_t *p = tags;

    *p++ = cpu_to_le32(5);
    *p++ = cpu_to_le32(0x54410001); /* ATAG_CORE */
    *p++ = 0;
    *p++ = 0;
    *p++ = 0;

    *p++ = cpu_to_le32(4);
    *p++ = cpu_to_le32(0x54410002); /* ATAG_MEM #0 (RAM bank 0: 1024 MiB) */
    *p++ = cpu_to_le32((uint32_t)CXD90045_RAM0_SIZE);
    *p++ = cpu_to_le32((uint32_t)CXD90045_RAM0_BASE);

    *p++ = cpu_to_le32(4);
    *p++ = cpu_to_le32(0x54410002); /* ATAG_MEM #1 (RAM bank 1) */
    *p++ = cpu_to_le32((uint32_t)sony_active_ram1_size());
    *p++ = cpu_to_le32((uint32_t)CXD90045_RAM1_BASE);

    if (initrd_size > 0) {
        *p++ = cpu_to_le32(4);
        *p++ = cpu_to_le32(0x54420005); /* ATAG_INITRD2 */
        *p++ = cpu_to_le32((uint32_t)CXD90045_LINUX_INITRD_LOAD);
        *p++ = cpu_to_le32(initrd_size);
    }

    *p++ = cpu_to_le32(2 + cmd_words);
    *p++ = cpu_to_le32(0x54410009); /* ATAG_CMDLINE */
    memcpy(p, cmdline, strlen(cmdline) + 1);
    p += cmd_words;

    *p++ = 0; /* ATAG_NONE */
    *p++ = 0;
    g_assert((size_t)(p - tags) == count);

    rom_add_blob_fixed("sony_a6400.linux_atags", tags, count * 4,
                       CXD90045_BOOT_PARAMS);
}

static void sony_a6400_linux_load_dtb(const char *dtb_path)
{
    g_autofree gchar *dtb_data = NULL;
    gsize dtb_len = 0;
    g_autoptr(GError) gerr = NULL;

    if (!g_file_get_contents(dtb_path, &dtb_data, &dtb_len, &gerr)) {
        error_report("sony-a6400: could not read DTB '%s': %s",
                     dtb_path, gerr ? gerr->message : "read error");
        exit(1);
    }
    if (dtb_len < 40 || dtb_len > CXD90045_LINUX_DTB_MAX) {
        error_report("sony-a6400: invalid DTB '%s' size %" G_GSIZE_FORMAT
                     " (expected 40..%" PRIu64 " bytes)",
                     dtb_path, dtb_len, (uint64_t)CXD90045_LINUX_DTB_MAX);
        exit(1);
    }
    if ((uint32_t)ldl_be_p(dtb_data) != 0xD00DFEEDU) {
        error_report("sony-a6400: invalid DTB '%s': bad FDT magic 0x%08x "
                     "(expected 0xd00dfeed)",
                     dtb_path, (uint32_t)ldl_be_p(dtb_data));
        exit(1);
    }
    rom_add_blob_fixed("sony_a6400.linux_dtb", dtb_data, dtb_len,
                       CXD90045_LINUX_DTB_LOAD);
}

static void sony_a6400_load_boot_contract(MachineState *machine,
                                          ARMCPU **cpus, unsigned ncpu)
{
    const char *append = machine->kernel_cmdline ? machine->kernel_cmdline : "";
    bool has_dtb = machine->dtb && *machine->dtb;
    g_autofree char *params = NULL;
    ssize_t size;
    ssize_t initrd_size = 0;
    hwaddr kernel_load = sony_a6400_zve10_menu_boot ?
                          0x00138000 : CXD90045_KERNEL_LOAD;
    hwaddr initrd_load = sony_a6400_linux_boot ?
                          CXD90045_LINUX_INITRD_LOAD :
                         (sony_a6400_zve10_menu_boot ?
                          0x10000000 : CXD90045_INITRD_LOAD);
    uint64_t initrd_max = sony_a6400_linux_boot ?
                          CXD90045_LINUX_INITRD_MAX :
                          (sony_a6400_zve10_menu_boot ?
                           0x10000000 : CXD90045_INITRD_MAX);
    uint64_t kernel_max = sony_a6400_linux_boot ?
                          CXD90045_LINUX_KERNEL_MAX :
                          (initrd_load - kernel_load);

    if (sony_a6400_linux_boot && sony_a6400_zve10_menu_boot) {
        error_report("sony-a6400: linux-boot and zve10-menu-boot are mutually "
                     "exclusive");
        exit(1);
    }
    if (sony_a6400_zve10_menu_boot && ncpu != 1) {
        error_report("sony-a6400: adapted ZV-E10 menu requires -smp 1");
        exit(1);
    }
    for (unsigned i = 0; i < ncpu; i++) {
        qemu_register_reset(sony_a6400_cpu_reset, cpus[i]);
    }
    sony_a6400_write_stubs(ncpu, has_dtb);

    if (machine->kernel_filename) {
        size = load_image_targphys(machine->kernel_filename, kernel_load,
                                   kernel_max, &error_fatal);
        if (size <= 0) {
            error_report("sony-a6400: could not load kernel '%s'",
                         machine->kernel_filename);
            exit(1);
        }
    } else if (!sony_a6400_linux_boot) {
        return;
    }

    if (machine->initrd_filename) {
        initrd_size = load_image_targphys(machine->initrd_filename,
                                          initrd_load, initrd_max,
                                          &error_fatal);
        if (initrd_size <= 0) {
            error_report("sony-a6400: could not load initrd '%s'",
                         machine->initrd_filename);
            exit(1);
        }
    }

    if (sony_a6400_linux_boot) {
        if (has_dtb) {
            sony_a6400_linux_load_dtb(machine->dtb);
        } else {
            sony_a6400_linux_atags(machine, (uint32_t)initrd_size);
        }
        return;
    }

    if (sony_a6400_zve10_menu_boot) {
        sony_a6400_menu_atags(machine, (uint32_t)initrd_size);
    }

    params = g_str_has_prefix(append, "kemco") ? g_strdup(append)
                                                : g_strdup_printf("kemco %s", append);
    if (strlen(params) + 1 > CXD90045_BOOT_PARAMS_MAX) {
        error_report("sony-a6400: kemco boot parameters too long");
        exit(1);
    }
    rom_add_blob_fixed("sony_a6400.kemco", params, strlen(params) + 1,
                       CXD90045_BOOT_PARAMS);
}

/*
 * SIO slave used until a channel has a real peer model (E0526): logs every
 * transfer under -d unimp ("sony-a6400 sio chN") and leaves the FIFO as is,
 * which is what the a5000 SIO model does for a channel without a slave.
 */
/*
 * Sub-micro strobe (E0526), the a5000 board's a5k_submicro_tick applied to
 * the a6400 pins: the request line P2.5 stays low (frame exchange, not
 * command), and the strobe P0.8 gives a 1 ms pulse every 50 ms.  Each edge
 * is a link event 0 (IRQ 129).  The strobe must be low when the engine tick
 * samples it, or the CPU skips its slot-A exchange ("FrtComSkip").  The real
 * micro's timing is unknown [assumption: a5000 values].
 */
static DeviceState *sony_a6400_gpio;
static QEMUTimer *sony_a6400_sm_timer;
static int sony_a6400_sm_step;
/* Tracks ONLY sony_a6400_submicro_tick()'s 1 ms heartbeat pulse (untouched by caif_strobe_tick()). */
static bool sony_a6400_sm_in_pulse;
static bool sony_a6400_caif_rx_active;
static bool sony_a6400_caif_tx_active;
static bool sony_a6400_caif_is_busy(void);
/*
 * Opt-in (caif-capture-sync=on, E0820).  With the default timing about half
 * of the ILCE-7RM4A 1.13 still captures lose one sub-micro capture frame and
 * stall before CamCore start, at a different frame each time: either av-cam
 * takes the 8-byte header and never reads the body (no further SIO ch3
 * transfer), or it answers every CAIF strobe with a slot-A exchange and never
 * takes the header.  This option:
 *  - re-strobes every 1 ms after a header until the body read starts (the
 *    body is normally read when the 50 us strobe IRQ re-enters [I]);
 *  - drops SM_REQ for one strobe in eight while a header waits;
 *  - sends the frame after (3, 5) CAP_DATA, i.e. (3, 12) EBC, after 500 us
 *    instead of 2 ms;
 *  - keeps the 50 ms heartbeat off the shared strobe and SM_REQ while the
 *    CAIF link is busy, also when one of its 1 ms pulses was in flight.
 * The last two alone did not remove the stalls; with all four no frame was
 * lost in 8 runs.
 */
static bool sony_a6400_caif_capture_sync;
/*
 * Default on (caif-frame-pad, E0821): send the (3, 0) and (3, 12) capture
 * frames as 24 B instead of 20 B and 14 B, see caif_capture_frame_len().
 * Off reproduces the osal_uipc pool overrun of E0789/E0820.
 */
static bool sony_a6400_caif_frame_pad = true;

static void sony_a6400_submicro_tick(void *opaque)
{
    if (sony_a6400_caif_capture_sync && sony_a6400_caif_is_busy()) {
        /* CAIF owns the strobe and SM_REQ; drop any in-flight pulse. */
        sony_a6400_sm_in_pulse = false;
        timer_mod(sony_a6400_sm_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_MS);
        return;
    }
    if (!sony_a6400_sm_in_pulse && sony_a6400_caif_is_busy()) {
        timer_mod(sony_a6400_sm_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_MS);
        return;
    }
    qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, CXD90045_SM_REQ_LINE), 0);
    sony_a6400_sm_step ^= 1;
    sony_a6400_sm_in_pulse = (sony_a6400_sm_step != 0);
    qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, CXD90045_SM_STROBE_LINE),
                 sony_a6400_sm_step);
    timer_mod(sony_a6400_sm_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (sony_a6400_sm_step ? SCALE_MS : 49 * SCALE_MS));
}

static void sony_a6400_sio_log(void *opaque, int ch, uint32_t mode,
                               uint8_t *buf, int len)
{
    char hex[3 * 48 + 1];
    int n = len < 48 ? len : 48;

    for (int i = 0; i < n; i++) {
        snprintf(hex + 3 * i, 4, "%02x ", buf[i]);
    }
    hex[3 * n] = 0;
    qemu_log_mask(LOG_UNIMP, "sony-a6400 sio ch%d mode=0x%08x len=%d tx: %s\n",
                  ch, mode, len, hex);
    /*
     * Diagnostic only (A6400_SIO_MARKER=1): answer with a recognisable
     * marker so the RX buffer can be located in a RAM dump (E0526).
     */
    if (getenv("A6400_SIO_MARKER") && len >= 128) {
        /* type 0x30 slot-B frame, one TLV id 0x13 (12 B) = marker, CRC */
        static const char mark[] = "A6400RXMARK!";
        uint16_t c = 0xffff;
        memset(buf, 0, len);
        buf[0] = 0x30;
        buf[2] = 4 + 12;
        buf[4] = 0x13;
        buf[5] = 12;
        memcpy(buf + 8, mark, 12);
        for (int i = 0; i < 126; i++) {
            c ^= buf[i] << 8;
            for (int b = 0; b < 8; b++) {
                c = (c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1;
            }
        }
        buf[126] = c;
        buf[127] = c >> 8;
    }
}

/*
 * Sub-micro side of the link (E0527): replay the real camera's frames.
 * "submicro-frames" names a 384-byte file = av-cam's micro->CPU link RX
 * buffer as captured from a live ILCE-6400 at PA 0x034433A4..0x03443523
 * (one read-only 4 KiB /dev/mem page): slot A (type 0x20, task-48 packet),
 * slot C (type 0x60) and slot B (type 0x30, TLV status frame), 128 B each,
 * all CRC-16/CCITT-FALSE valid.  The CPU's TX buffer holds 0x21 / 0x61 /
 * 0x31 in the same order.  Like the a5000 board (a5k_submicro_xfer), each
 * CPU frame is answered by its pair: 0x31 -> slot B, 0x61 -> slot C, any
 * other 128-byte frame -> slot A; a 256-byte exchange gets slot A + B.
 * The board updates only its modeled slot-A inputs and the CRC. Clock
 * bytes and other device state remain at their capture values.
 */
static char *sony_a6400_sm_file;
static uint8_t sony_a6400_sm_frames[384];
static bool sony_a6400_sm_loaded;
static bool sony_a6400_sm_synthetic;
static bool sony_a6400_sm_lens_power;
static SDBus *sony_a6400_sd_bus;
static bool sony_a6400_rear_controls;
/*
 * Opt-in imager thermistor (imager-thermistor=on, default off).
 *
 * ILCE-7M3 4.04 av-cam C_Imager vtable +0x9C (0x635C9F30, reached from
 * GetImagerTemperature(ushort*) 0x63CECC1A through +0x98) reads ADC unit 0
 * channel 1 through 0x63D7FCAA -> 0x63A82340 (0xF2406014 + 4 * ch, 10 bit)
 * and converts it as an NTC divider: V = 3.1 * adc / 1023, R = 4700 * V /
 * (3.1 - V), beta 3380 against 10 kOhm at 298.15 K.  With every unmodelled
 * channel at 1023 (full scale) the divider has a zero denominator, the
 * getter returns 5 and the application logs "Error : GetImagerTemperature".
 *
 * Model: ADC unit 0 channel 1 reads 696 after every reset (cxd90014-adc
 * fixed-channel / fixed-level properties), which the
 * firmware's own formula converts to 25.0 C.  [assumption] 25 C is a chosen
 * operating point, not a measured camera value; the channel's other users
 * (if any) are not traced.
 */
#define CXD90045_IMAGER_THERM_UNIT  0
#define CXD90045_IMAGER_THERM_CH    1
#define CXD90045_IMAGER_THERM_25C   696

static DeviceState *sony_a6400_rear_adc;
static QKeyCode sony_a6400_adc_owner[2];
static uint16_t sony_a6400_front_pressed;
static uint16_t sony_a6400_cakey_latch;
static uint8_t sony_a6400_cakey_left[16];
static bool sony_a6400_power_off;
static bool sony_a6400_af_lever_low;
static bool sony_a6400_eye_sensor_low;
static bool sony_a6400_shutter_half;
static bool sony_a6400_shutter_full;
static uint16_t sony_a6400_wheel_count;
static int sony_a7c_mode_dial_pos;
static int sony_a7c_ev_dial;

static bool sony_body_is_a7c(void);

static void sony_a7c_set_mode_dial(int pos)
{
    static const uint16_t band5[5] = { 45, 182, 356, 520, 686 };

    sony_a7c_mode_dial_pos = pos;
    if (!sony_a6400_rear_adc) {
        return;
    }
    cxd90014_adc_set(sony_a6400_rear_adc, 4,
                     pos >= 0 && pos < 5 ? band5[pos] : 1023);
    cxd90014_adc_set(sony_a6400_rear_adc, 5,
                     pos >= 5 ? band5[pos - 5] : 1023);
}

static void sony_a7c_set_ev_dial(int ev)
{
    static const uint16_t band10[10] = {
        29, 116, 232, 346, 460, 572, 684, 797, 909, 1010,
    };

    sony_a7c_ev_dial = ev;
    if (!sony_a6400_rear_adc) {
        return;
    }
    cxd90014_adc_set(sony_a6400_rear_adc, 6,
                     ev > 0 ? band10[9 - ev] : 1023);
    cxd90014_adc_set(sony_a6400_rear_adc, 7,
                     ev < 0 ? band10[9 + ev] : 1023);
}

static uint64_t sony_a6400_sd_mode_read(void *opaque, hwaddr offset,
                                       unsigned size)
{
    SDBus *bus = opaque;
    /* No Memory Stick is attached to the shared slot (bit 16 is active low). */
    return BIT(16) |
           (sdbus_get_inserted(bus) ? 0 : BIT(24)) |
           (sdbus_get_readonly(bus) ? BIT(25) : 0);
}

static void sony_a6400_sd_mode_write(void *opaque, hwaddr offset,
                                    uint64_t value, unsigned size)
{
    qemu_log_mask(LOG_UNIMP, "sony-a6400: write to SD MODEREAD ignored\n");
}

static const MemoryRegionOps sony_a6400_sd_mode_ops = {
    .read = sony_a6400_sd_mode_read,
    .write = sony_a6400_sd_mode_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * Opt-in CXD90045 MISCREG/eFuse and ASV words (E0643):
 *   0xF2915000 EFUSE_CHIPID / EFUSE_TYPEID -> 0x00000500
 *   0xF2915010 MODEREAD -> 0x0C01002B (live ILCE-6400 with SD inserted;
 *              BIT(24) set -> 0x0D01002B when empty/ejected; BIT(25) set when
 *              write-protected)
 *   0xF2927000 ASV voltage-binning -> 0x00000000
 */
static bool sony_a6400_miscreg;

static uint64_t cxd90045_efuse_chipid_read(void *opaque, hwaddr offset,
                                           unsigned size)
{
    return (0x00000500ULL >> (offset * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void cxd90045_efuse_chipid_write(void *opaque, hwaddr offset,
                                        uint64_t value, unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR,
                  "cxd90045.miscreg: write to EFUSE_CHIPID (0xF2915000+0x%"
                  HWADDR_PRIx ") = 0x%" PRIx64 " ignored\n", offset, value);
}

static const MemoryRegionOps cxd90045_efuse_chipid_ops = {
    .read = cxd90045_efuse_chipid_read,
    .write = cxd90045_efuse_chipid_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * PCIe reader card detect: bit 24 = function 0, bit 26 = function 1, low =
 * card; write protect (mcmnd_core_getmmcwpdata .text+0x7D8/0x7E0): bit 25 =
 * function 0, bit 27 = function 1, high = protected.
 */
static uint32_t cxd90045_pcie_sd_detect(uint32_t val)
{
    static const unsigned bit[2] = { 24, 26 };

    for (int fn = 0; fn < 2; fn++) {
        SDBus *bus = sony_a6400_pcie_sd_bus[fn];
        unsigned cd = bit[fn], wp = bit[fn] + 1;

        if (bus) {
            val &= ~(BIT(cd) | BIT(wp));
            val |= sdbus_get_inserted(bus) ? 0 : BIT(cd);
            val |= sdbus_get_readonly(bus) ? BIT(wp) : 0;
        }
    }
    return val;
}

static uint64_t cxd90045_miscreg_moderead(void *opaque, hwaddr offset,
                                          unsigned size)
{
    uint32_t val = 0x0C01002BU |
        ((sony_a6400_sd_bus && sdbus_get_inserted(sony_a6400_sd_bus)) ?
         0 : BIT(24)) |
        ((sony_a6400_sd_bus && sdbus_get_readonly(sony_a6400_sd_bus)) ?
         BIT(25) : 0);

    val = cxd90045_pcie_sd_detect(val);
    return ((uint64_t)val >> (offset * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static uint64_t cxd90045_pcie_sd_moderead(void *opaque, hwaddr offset,
                                          unsigned size)
{
    /* No Memory Stick (bit 16, active low); both card-detect lines idle high. */
    uint32_t val = cxd90045_pcie_sd_detect(BIT(16) | BIT(24) | BIT(26));

    return ((uint64_t)val >> (offset * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void cxd90045_pcie_sd_modewrite(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR | LOG_UNIMP,
                  "cxd90045: write to MODEREAD (0xF2915010+0x%" HWADDR_PRIx
                  ") = 0x%" PRIx64 " ignored\n", offset, value);
}

static const MemoryRegionOps cxd90045_pcie_sd_mode_ops = {
    .read = cxd90045_pcie_sd_moderead,
    .write = cxd90045_pcie_sd_modewrite,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_miscreg_modewrite(void *opaque, hwaddr offset,
                                       uint64_t value, unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR | LOG_UNIMP,
                  "cxd90045.miscreg: write to MODEREAD (0xF2915010+0x%"
                  HWADDR_PRIx ") = 0x%" PRIx64 " ignored\n", offset, value);
}

static const MemoryRegionOps cxd90045_miscreg_mode_ops = {
    .read = cxd90045_miscreg_moderead,
    .write = cxd90045_miscreg_modewrite,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t cxd90045_asv_read(void *opaque, hwaddr offset, unsigned size)
{
    return 0;
}

static void cxd90045_asv_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    qemu_log_mask(LOG_GUEST_ERROR,
                  "cxd90045.miscreg: write to ASV (0xF2927000+0x%"
                  HWADDR_PRIx ") = 0x%" PRIx64 " ignored\n", offset, value);
}

static const MemoryRegionOps cxd90045_asv_ops = {
    .read = cxd90045_asv_read,
    .write = cxd90045_asv_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_create_miscreg(MemoryRegion *sysmem)
{
    MemoryRegion *efuse = g_new(MemoryRegion, 1);
    MemoryRegion *moderead = g_new(MemoryRegion, 1);
    MemoryRegion *asv = g_new(MemoryRegion, 1);

    memory_region_init_io(efuse, NULL, &cxd90045_efuse_chipid_ops, NULL,
                          "cxd90045.efuse-chipid", 4);
    memory_region_add_subregion_overlap(sysmem, CXD90045_EFUSE_CHIPID,
                                        efuse, 0);

    memory_region_init_io(moderead, NULL, &cxd90045_miscreg_mode_ops, NULL,
                          "cxd90045.miscreg-moderead", 4);
    memory_region_add_subregion_overlap(sysmem, CXD90045_SD_MODEREAD,
                                        moderead, 0);

    memory_region_init_io(asv, NULL, &cxd90045_asv_ops, NULL,
                          "cxd90045.asv", 4);
    memory_region_add_subregion_overlap(sysmem, CXD90045_ASV_BASE, asv, 0);
}

static bool sony_get_miscreg(Object *obj, Error **errp)
{
    return sony_a6400_miscreg;
}

static void sony_set_miscreg(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "miscreg is a startup option");
        return;
    }
    sony_a6400_miscreg = enabled;
}

static uint64_t sony_a6400_wheel_read(void *opaque, hwaddr offset, unsigned size)
{
    return sony_a6400_wheel_count;
}

static void sony_a6400_wheel_write(void *opaque, hwaddr offset, uint64_t value,
                                  unsigned size)
{
    sony_a6400_wheel_count = value;
}

static const MemoryRegionOps sony_a6400_wheel_ops = {
    .read = sony_a6400_wheel_read,
    .write = sony_a6400_wheel_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 2, .max_access_size = 2 },
    .impl = { .min_access_size = 2, .max_access_size = 2 },
};

static void sony_a6400_rear_reset(void *opaque)
{
    memset(sony_a6400_adc_owner, 0, sizeof(sony_a6400_adc_owner));
    sony_a6400_front_pressed = 0;
    sony_a6400_cakey_latch = 0;
    memset(sony_a6400_cakey_left, 0, sizeof(sony_a6400_cakey_left));
    sony_a6400_power_off = false;
    sony_a6400_af_lever_low = false;
    sony_a6400_eye_sensor_low = false;
    sony_a6400_shutter_half = false;
    sony_a6400_shutter_full = false;
    sony_a6400_wheel_count = 0;
    sony_a7c_mode_dial_pos = 0;
    sony_a7c_ev_dial = 0;
    if (sony_body_is_a7c() && sony_a6400_rear_adc) {
        sony_a7c_set_mode_dial(0);
        sony_a7c_set_ev_dial(0);
    }
}

static void sony_a6400_shutter_key(QKeyCode key, bool down)
{
    qemu_irq s1 = qdev_get_gpio_in(sony_a6400_gpio, CXD90045_SHUTTER_S1_LINE);
    qemu_irq s2 = qdev_get_gpio_in(sony_a6400_gpio, CXD90045_SHUTTER_S2_LINE);

    if (key == Q_KEY_CODE_SPC) {
        sony_a6400_shutter_full = down;
        if (!down) {
            qemu_set_irq(s2, 1);
        }
    } else {
        sony_a6400_shutter_half = down;
    }
    /* Full travel closes both contacts; S2 releases before S1. */
    qemu_set_irq(s1, !(sony_a6400_shutter_half || sony_a6400_shutter_full));
    if (key == Q_KEY_CODE_SPC && down) {
        qemu_set_irq(s2, 0);
    }
}

static void sony_a6400_rear_key(DeviceState *dev, QemuConsole *src,
                               QemuInputEvent *event)
{
    static const struct {
        QKeyCode key;
        unsigned channel;
        uint16_t level;
    } keys_a6400[] = {
        { Q_KEY_CODE_RET,   3, 45  },
        { Q_KEY_CODE_UP,    3, 182 },
        { Q_KEY_CODE_LEFT,  3, 356 },
        { Q_KEY_CODE_DOWN,  3, 520 },
        { Q_KEY_CODE_RIGHT, 3, 686 },
        { Q_KEY_CODE_DELETE, 0, 45 },
        { Q_KEY_CODE_F,     0, 520 },
    }, keys_a7c[] = {
        { Q_KEY_CODE_RET,      3, 45  },
        { Q_KEY_CODE_KP_ENTER, 3, 45  },
        { Q_KEY_CODE_UP,       3, 182 },
        { Q_KEY_CODE_LEFT,     3, 356 },
        { Q_KEY_CODE_DOWN,     3, 520 },
        { Q_KEY_CODE_RIGHT,    3, 686 },
        { Q_KEY_CODE_F,        0, 45  },
        { Q_KEY_CODE_DELETE,   0, 520 },
    };
    static const int a7c_dial_key[10] = { 1, 0, 9, 8, 7, 4, 3, 2, 6, 5 };
    bool is_a7c = sony_body_is_a7c();
    QemuInputKeyEvent *key = &event->key;
    QKeyCode code = qemu_input_linux_to_qcode(key->key);
    uint16_t front = 0;

    switch (code) {
    case Q_KEY_CODE_POWER:
        if (key->down) {
            sony_a6400_power_off = !sony_a6400_power_off;
        }
        return;
    case Q_KEY_CODE_H:
        if (is_a7c) {
            sony_a6400_shutter_key(Q_KEY_CODE_S, key->down);
            return;
        }
        break;
    case Q_KEY_CODE_S:
    case Q_KEY_CODE_SPC:
        sony_a6400_shutter_key(code, key->down);
        return;
    case Q_KEY_CODE_BRACKET_LEFT:
    case Q_KEY_CODE_BRACKET_RIGHT:
        if (key->down) {
            int step = is_a7c ? 1 : 4;
            /* The captured a6400 JogTpu path divides the phase count by four. */
            sony_a6400_wheel_count += code == Q_KEY_CODE_BRACKET_RIGHT ? step : -step;
        }
        return;
    case Q_KEY_CODE_1 ... Q_KEY_CODE_0:
        if (is_a7c && key->down) {
            sony_a7c_set_mode_dial(a7c_dial_key[code == Q_KEY_CODE_0 ? 9
                                                : code - Q_KEY_CODE_1]);
            return;
        }
        break;
    case Q_KEY_CODE_EQUAL:
    case Q_KEY_CODE_KP_ADD:
        if (is_a7c && key->down) {
            sony_a7c_set_ev_dial(MIN(sony_a7c_ev_dial + 1, 9));
            return;
        }
        break;
    case Q_KEY_CODE_MINUS:
    case Q_KEY_CODE_KP_SUBTRACT:
        if (is_a7c && key->down) {
            sony_a7c_set_ev_dial(MAX(sony_a7c_ev_dial - 1, -9));
            return;
        }
        break;
    case Q_KEY_CODE_A:
        qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, 7), !key->down);
        return;
    case Q_KEY_CODE_C:
        if (is_a7c) {
            qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, 3), !key->down);
            return;
        }
        break;
    case Q_KEY_CODE_B:
        if (key->down) {
            sony_a6400_af_lever_low = !sony_a6400_af_lever_low;
            qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, 11),
                         !sony_a6400_af_lever_low);
        }
        return;
    case Q_KEY_CODE_E:
        if (key->down) {
            sony_a6400_eye_sensor_low = !sony_a6400_eye_sensor_low;
            qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, 2),
                         !sony_a6400_eye_sensor_low);
        }
        return;
    case Q_KEY_CODE_M:
        front = BIT(2);
        break;
    case Q_KEY_CODE_P:
        front = BIT(1);
        break;
    case Q_KEY_CODE_L:
        front = BIT(9);
        break;
    case Q_KEY_CODE_R:
        qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, 10), !key->down);
        return;
    default:
        break;
    }
    if (front) {
        if (key->down) {
            sony_a6400_front_pressed |= front;
            for (unsigned b = 0; b < 16; b++) {
                if (front & (1u << b)) {
                    sony_a6400_cakey_latch |= 1u << b;
                    sony_a6400_cakey_left[b] = 2;
                }
            }
        } else {
            sony_a6400_front_pressed &= ~front;
        }
        return;
    }
    const size_t nkeys = is_a7c ? ARRAY_SIZE(keys_a7c) : ARRAY_SIZE(keys_a6400);
    for (size_t i = 0; i < nkeys; i++) {
        const typeof(keys_a6400[0]) *k = is_a7c ? &keys_a7c[i] : &keys_a6400[i];
        if (k->key != code) {
            continue;
        }
        unsigned channel = k->channel;
        QKeyCode *owner = &sony_a6400_adc_owner[channel != 0];
        if (key->down) {
            *owner = code;
            cxd90014_adc_set(sony_a6400_rear_adc, channel, k->level);
        } else if (*owner == code) {
            *owner = Q_KEY_CODE_UNMAPPED;
            cxd90014_adc_set(sony_a6400_rear_adc, channel, 1023);
        }
        return;
    }
}

static const QemuInputHandler sony_a6400_rear_handler = {
    .name = "Sony a6400 rear controls",
    .mask = INPUT_EVENT_MASK_KEY,
    .event = sony_a6400_rear_key,
};

static bool sony_a6400_get_rear_controls(Object *obj, Error **errp)
{
    return sony_a6400_rear_controls;
}

static void sony_a6400_set_rear_controls(Object *obj, bool value, Error **errp)
{
    sony_a6400_rear_controls = value;
}

static bool sony_get_shutter_edge_irq(Object *obj, Error **errp)
{
    return sony_a6400_shutter_edge_irq;
}

static void sony_set_shutter_edge_irq(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "shutter-edge-irq is a startup option");
        return;
    }
    sony_a6400_shutter_edge_irq = enabled;
}

static bool sony_a6400_campig_enable_readback;
static bool sony_a6400_sgc1_event_a;

/*
 * E0568: Sgc1 input sync experiment. The 36 MHz clock is inferred from
 * the programmed a6400 geometry and the nominal 33367 us frame period.
 */
#define SGC1_BASE 0xF3120000ULL
#define SGC1_CLOCK_HZ 36000000ULL
#define SGC1_START BIT(0)
#define SGC1_CONTINUOUS BIT(8)
#define SGC1_EVENT_A BIT(0)

typedef enum SonySgc1Register {
    SGC1_STATUS, SGC1_ENABLE, SGC1_CONTROL, SGC1_GEOMETRY, SGC1_COMPARE,
    SGC1_REGISTER_COUNT,
} SonySgc1Register;

typedef struct SonySgc1 SonySgc1;

typedef struct SonySgc1Word {
    MemoryRegion mr;
    SonySgc1 *sg;
    SonySgc1Register reg;
} SonySgc1Word;

struct SonySgc1 {
    SonySgc1Word words[SGC1_REGISTER_COUNT];
    uint32_t regs[SGC1_REGISTER_COUNT];
    QEMUTimer *timer;
    qemu_irq irq;
    int64_t frame_end;
    bool compare_pending;
};

static void sony_sgc1_update_irq(SonySgc1 *sg)
{
    qemu_set_irq(sg->irq, (sg->regs[SGC1_STATUS] &
                         sg->regs[SGC1_ENABLE] & SGC1_EVENT_A) != 0);
}

static void sony_sgc1_start_frame(SonySgc1 *sg, int64_t now)
{
    uint32_t geometry = sg->regs[SGC1_GEOMETRY];
    uint64_t lines = ((geometry >> 16) & 0x3fff) + 1;
    uint64_t clocks_per_line = (geometry & 0x3fff) + 1;
    uint64_t compare = sg->regs[SGC1_COMPARE];

    if (!geometry) {
        sg->regs[SGC1_CONTROL] &= ~SGC1_START;
        return;
    }

    sg->frame_end = now + DIV_ROUND_UP(lines * clocks_per_line *
                                       NANOSECONDS_PER_SECOND, SGC1_CLOCK_HZ);
    sg->compare_pending = compare < lines;
    if (sg->compare_pending) {
        timer_mod(sg->timer, now +
                  DIV_ROUND_UP(compare * clocks_per_line *
                               NANOSECONDS_PER_SECOND, SGC1_CLOCK_HZ));
    } else {
        timer_mod(sg->timer, sg->frame_end);
    }
}

static void sony_sgc1_tick(void *opaque)
{
    SonySgc1 *sg = opaque;

    if (sg->compare_pending) {
        sg->compare_pending = false;
        sg->regs[SGC1_STATUS] |= SGC1_EVENT_A;
        sony_sgc1_update_irq(sg);
        timer_mod(sg->timer, sg->frame_end);
    } else if (sg->regs[SGC1_CONTROL] & SGC1_CONTINUOUS) {
        sony_sgc1_start_frame(sg, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    } else {
        sg->regs[SGC1_CONTROL] &= ~SGC1_START;
    }
}

static uint64_t sony_sgc1_read(void *opaque, hwaddr off, unsigned size)
{
    SonySgc1Word *word = opaque;

    return word->sg->regs[word->reg];
}

static void sony_sgc1_write(void *opaque, hwaddr off, uint64_t value,
                             unsigned size)
{
    SonySgc1Word *word = opaque;
    SonySgc1 *sg = word->sg;
    uint32_t *reg = &sg->regs[word->reg];
    bool running;

    switch (word->reg) {
    case SGC1_STATUS:
        *reg &= ~(value & SGC1_EVENT_A);
        sony_sgc1_update_irq(sg);
        break;
    case SGC1_ENABLE:
        *reg = value & SGC1_EVENT_A;
        sony_sgc1_update_irq(sg);
        break;
    case SGC1_CONTROL:
        running = *reg & SGC1_START;
        *reg = value & (SGC1_START | SGC1_CONTINUOUS);
        if (!(*reg & SGC1_START)) {
            timer_del(sg->timer);
        } else if (!running) {
            sony_sgc1_start_frame(sg, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
        break;
    case SGC1_COMPARE:
        *reg = value & 0x3fff;
        break;
    case SGC1_GEOMETRY:
        *reg = value;
        break;
    default:
        g_assert_not_reached();
    }
}

static const MemoryRegionOps sony_sgc1_ops = {
    .read = sony_sgc1_read,
    .write = sony_sgc1_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void sony_sgc1_reset(void *opaque)
{
    SonySgc1 *sg = opaque;

    timer_del(sg->timer);
    memset(sg->regs, 0, sizeof(sg->regs));
    sg->compare_pending = false;
    sony_sgc1_update_irq(sg);
}

static const VMStateDescription vmstate_sony_sgc1 = {
    .name = "cxd90045-sgc1-event-a",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, SonySgc1, SGC1_REGISTER_COUNT),
        VMSTATE_TIMER_PTR(timer, SonySgc1),
        VMSTATE_INT64(frame_end, SonySgc1),
        VMSTATE_BOOL(compare_pending, SonySgc1),
        VMSTATE_END_OF_LIST()
    }
};

static void sony_sgc1_create(MachineState *machine, qemu_irq irq)
{
    static const hwaddr offsets[SGC1_REGISTER_COUNT] = {
        [SGC1_STATUS] = 0x48, [SGC1_ENABLE] = 0x50, [SGC1_CONTROL] = 0x210,
        [SGC1_GEOMETRY] = 0x220, [SGC1_COMPARE] = 0x224,
    };
    SonySgc1 *sg = g_new0(SonySgc1, 1);

    sg->irq = irq;
    sg->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sony_sgc1_tick, sg);
    for (size_t i = 0; i < ARRAY_SIZE(offsets); i++) {
        SonySgc1Word *word = &sg->words[i];

        word->sg = sg;
        word->reg = i;
        memory_region_init_io(&word->mr, OBJECT(machine), &sony_sgc1_ops, word,
                              "cxd90045.sgc1-event-a", 4);
        memory_region_add_subregion_overlap(get_system_memory(),
                                            SGC1_BASE + offsets[i],
                                            &word->mr, -500);
    }
    qemu_register_reset(sony_sgc1_reset, sg);
    vmstate_register(NULL, 0, &vmstate_sony_sgc1, sg);
}

static bool sony_a6400_get_sgc1_event_a(Object *obj, Error **errp)
{
    return sony_a6400_sgc1_event_a;
}

static void sony_a6400_set_sgc1_event_a(Object *obj, bool value, Error **errp)
{
    sony_a6400_sgc1_event_a = value;
}

/*
 * Declared stimulus (cond. PROBE gate-force), opt-in and off by default. This
 * is NOT a model or a fix: when enabled it patches the av-cam step-26 producer
 * cbz halfword (0xB103 -> Thumb NOP 0xBF00) at guest PA 0x03874fd0, so the
 * producer always stores 1. That is the same force as F-0047's debugger probe,
 * applied without a debugger. Only the exact av-cam build whose six producer
 * bytes are 03 b1 01 23 ab 71 is patched; the check repeats every 100 ms of
 * virtual time until it has patched once, then the timer stops.
 */
#define GATE_FORCE_PA_A6400  0x03874FD0ULL
#define GATE_FORCE_PA_A6400A 0x0386AFD4ULL
#define GATE_FORCE_PERIOD_NS (100 * 1000 * 1000LL)

static bool sony_a6400_gate_force_probe;
static QEMUTimer *sony_a6400_gate_force_timer;
static hwaddr sony_active_gate_force_pa = GATE_FORCE_PA_A6400;
static hwaddr sony_active_entry_force_pa = 0x0386CDC0ULL;
static hwaddr sony_active_entry_force_s_pa = 0x0431B594ULL;

static void sony_a6400_gate_force_tick(void *opaque)
{
    static const uint8_t expected[6] = { 0x03, 0xb1, 0x01, 0x23, 0xab, 0x71 };
    uint8_t bytes[6];
    uint16_t nop = 0xbf00;
    hwaddr pa = sony_active_gate_force_pa;

    address_space_read(&address_space_memory, pa,
                       MEMTXATTRS_UNSPECIFIED, bytes, sizeof(bytes));
    if (memcmp(bytes, expected, sizeof(expected)) != 0) {
        timer_mod(sony_a6400_gate_force_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + GATE_FORCE_PERIOD_NS);
        return;
    }
    address_space_write(&address_space_memory, pa,
                        MEMTXATTRS_UNSPECIFIED, &nop, sizeof(nop));
    fprintf(stderr, "a6400: gate-force-probe patched 0x%08" HWADDR_PRIx "\n",
            pa);
}

static bool sony_a6400_get_gate_force_probe(Object *obj, Error **errp)
{
    return sony_a6400_gate_force_probe;
}

static void sony_a6400_set_gate_force_probe(Object *obj, bool value,
                                            Error **errp)
{
    sony_a6400_gate_force_probe = value;
}

/*
 * Declared stimulus (cond. PROBE entry-force), opt-in and off by default. This
 * is NOT a model or a fix: while the camera-control state S (VA 0x6431B594)
 * is 240, it patches the av-cam entry dispatch at VA 0x6386CDC0 from
 * "add.w r3, r0, #-1" to "movs r0, #1; movs r3, #0". The tbh at 0x6386CDD8
 * then selects index 0, so the first entry takes the r0 = 1 path exactly as
 * F-0060's debugger write did (r0 = 1, r10 = 1). Only the exact av-cam bytes
 * 00 f1 ff 33 are patched. The original bytes are restored and the translation
 * blocks invalidated as soon as S leaves 240, so later entries behave
 * naturally. The timer polls every 100 us of virtual time: the S = 240
 * window at the first entry is only tens of ms long (L0068 DBG2).
 */
#define ENTRY_FORCE_PA_A6400    0x0386CDC0ULL
#define ENTRY_FORCE_S_PA_A6400  0x0431B594ULL
#define ENTRY_FORCE_PA_A6400A   0x038793ACULL
#define ENTRY_FORCE_S_PA_A6400A 0x0432AEACULL
#define ENTRY_FORCE_PERIOD_NS   (100 * 1000LL)
#define ENTRY_FORCE_S_READY     0xf0

static bool sony_a6400_entry_force_probe;
static QEMUTimer *sony_a6400_entry_force_timer;

static void sony_a6400_entry_force_tick(void *opaque)
{
    static const uint8_t orig[4] = { 0x00, 0xf1, 0xff, 0x33 };
    static const uint8_t forced[4] = { 0x01, 0x20, 0x00, 0x23 };
    uint8_t bytes[4];
    uint8_t s;
    hwaddr s_pa = sony_active_entry_force_s_pa;
    hwaddr e_pa = sony_active_entry_force_pa;

    address_space_read(&address_space_memory, s_pa,
                       MEMTXATTRS_UNSPECIFIED, &s, sizeof(s));
    address_space_read(&address_space_memory, e_pa,
                       MEMTXATTRS_UNSPECIFIED, bytes, sizeof(bytes));
    if (s == ENTRY_FORCE_S_READY && memcmp(bytes, orig, sizeof(orig)) == 0) {
        address_space_write(&address_space_memory, e_pa,
                            MEMTXATTRS_UNSPECIFIED, forced, sizeof(forced));
        tb_invalidate_phys_range(NULL, e_pa, e_pa + sizeof(forced) - 1);
        fprintf(stderr, "a6400: entry-force-probe applied "
                "0x%08" PRIx64 "=0x2001,0x2300 (dispatch add.w r3,r0,#-1)\n",
                (uint64_t)(e_pa + 0x60000000ULL));
    } else if (s != ENTRY_FORCE_S_READY &&
               memcmp(bytes, forced, sizeof(forced)) == 0) {
        address_space_write(&address_space_memory, e_pa,
                            MEMTXATTRS_UNSPECIFIED, orig, sizeof(orig));
        tb_invalidate_phys_range(NULL, e_pa, e_pa + sizeof(orig) - 1);
    }
    timer_mod(sony_a6400_entry_force_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ENTRY_FORCE_PERIOD_NS);
}

static bool sony_a6400_get_entry_force_probe(Object *obj, Error **errp)
{
    return sony_a6400_entry_force_probe;
}

static void sony_a6400_set_entry_force_probe(Object *obj, bool value,
                                             Error **errp)
{
    sony_a6400_entry_force_probe = value;
}

static bool sony_a6400_get_campig_enable_readback(Object *obj, Error **errp)
{
    return sony_a6400_campig_enable_readback;
}

static void sony_a6400_set_campig_enable_readback(Object *obj, bool value,
                                                Error **errp)
{
    sony_a6400_campig_enable_readback = value;
}

/*
 * E0580: the original FUSB handler samples bit 0 at 0xF2920010.
 * Its UDIF descriptor requests rising-edge IRQ 230. A virtual cable
 * transition updates the input before pulsing that interrupt.
 */
typedef struct SonyUsbVbus {
    MemoryRegion status;
    qemu_irq irq;
    bool present;
} SonyUsbVbus;

static bool sony_a6400_usb_vbus_test;
static bool sony_a6400_usb_cid_high;
/* L0154: default on so the E0590 model serves the guest's GCTL/PHY/DCTL
 * accesses; unknown offsets log as cxd90045-dwc3 unimp and the certified
 * boot produces none. */
static bool sony_a6400_dwc3_gadget = true;
static bool sony_a6400_pl330_dma;
static SonyUsbVbus *sony_a6400_usb_vbus;

static uint64_t sony_usb_vbus_read(void *opaque, hwaddr addr, unsigned size)
{
    SonyUsbVbus *vbus = opaque;

    return (vbus->present ? 1U : 0U) | (sony_a6400_usb_cid_high ? 2U : 0U);
}

static bool sony_usb_vbus_accepts(void *opaque, hwaddr addr, unsigned size,
                                  bool is_write, MemTxAttrs attrs)
{
    return !is_write;
}

static const MemoryRegionOps sony_usb_vbus_ops = {
    .read = sony_usb_vbus_read,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = {
        .min_access_size = 4,
        .max_access_size = 4,
        .accepts = sony_usb_vbus_accepts,
    },
};

static void sony_usb_vbus_reset(void *opaque)
{
    SonyUsbVbus *vbus = opaque;

    vbus->present = false;
    qemu_irq_lower(vbus->irq);
}

static const VMStateDescription vmstate_sony_usb_vbus = {
    .name = "cxd90045-usb-vbus",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(present, SonyUsbVbus),
        VMSTATE_END_OF_LIST()
    }
};

static void sony_usb_vbus_create(MachineState *machine, qemu_irq irq)
{
    SonyUsbVbus *vbus = g_new0(SonyUsbVbus, 1);

    vbus->irq = irq;
    memory_region_init_io(&vbus->status, OBJECT(machine), &sony_usb_vbus_ops,
                          vbus, "cxd90045.usb-vbus-status", 4);
    memory_region_add_subregion_overlap(get_system_memory(), 0xF2920010ULL,
                                        &vbus->status, 0);
    qemu_register_reset(sony_usb_vbus_reset, vbus);
    vmstate_register(NULL, 0, &vmstate_sony_usb_vbus, vbus);
    sony_a6400_usb_vbus = vbus;
}

static bool sony_get_usb_vbus_test(Object *obj, Error **errp)
{
    return sony_a6400_usb_vbus_test;
}

static void sony_set_usb_vbus_test(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "usb-vbus-test is a startup option");
        return;
    }
    sony_a6400_usb_vbus_test = enabled;
}

static bool sony_get_usb_cid_high(Object *obj, Error **errp)
{
    return sony_a6400_usb_cid_high;
}

static void sony_set_usb_cid_high(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "usb-cid-high is a startup option");
        return;
    }
    sony_a6400_usb_cid_high = enabled;
}

static bool sony_get_dwc3_gadget(Object *obj, Error **errp)
{
    return sony_a6400_dwc3_gadget;
}

static void sony_set_dwc3_gadget(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "dwc3-gadget is a startup option");
        return;
    }
    sony_a6400_dwc3_gadget = enabled;
}

/*
 * Hardware watchdog, on by default (Custom OS prerequisite 3, E0636).  The
 * stock kernel's cxd900x0_wdt_setup/start/stop and watchdog_touch/tick
 * (nflasha3-Image, 0x60120050..0x60120534) drive one CXD4115 channel at
 * 0xF2402000: CTRL 0x80000012, CMP 1001 * timeout_ms, CTRL 0x80001012
 * (START), kick CLR 0x10, stop CTRL 0 + CLR 0x11.
 *
 * L0159: default on so the E0636 model serves the kernel's watchdog setup and
 * kicks; a missed kick resets the machine (-action watchdog=).  watchdog=off
 * restores the write-dropped behaviour.
 */
static bool sony_a6400_watchdog = true;

static bool sony_get_watchdog(Object *obj, Error **errp)
{
    return sony_a6400_watchdog;
}

static void sony_set_watchdog(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "watchdog is a startup option");
        return;
    }
    sony_a6400_watchdog = enabled;
}

static bool sony_get_pl330_dma(Object *obj, Error **errp)
{
    return sony_a6400_pl330_dma;
}

static void sony_set_pl330_dma(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "pl330-dma is a startup option");
        return;
    }
    sony_a6400_pl330_dma = enabled;
}

static bool sony_get_usb_vbus(Object *obj, Error **errp)
{
    return sony_a6400_usb_vbus && sony_a6400_usb_vbus->present;
}

static void sony_set_usb_vbus(Object *obj, bool present, Error **errp)
{
    SonyUsbVbus *vbus = sony_a6400_usb_vbus;

    if (!vbus) {
        error_setg(errp, "usb-vbus requires a running machine with usb-vbus-test enabled");
        return;
    }
    if (vbus->present != present) {
        vbus->present = present;
        qemu_irq_pulse(vbus->irq);
    }
}

static char *sony_a6400_liveview_source;
static Cxd90045LiveViewSource sony_a6400_lv_src;

static char *sony_a6400_get_liveview_source(Object *obj, Error **errp)
{
    return g_strdup(sony_a6400_liveview_source);
}

static void sony_a6400_set_liveview_source(Object *obj, const char *value,
                                           Error **errp)
{
    g_free(sony_a6400_liveview_source);
    sony_a6400_liveview_source = g_strdup(value);
}

typedef struct CxdRegBlock400 {
    uint32_t regs[0x400];
} CxdRegBlock400;

static const VMStateDescription vmstate_cxd_regblock400 = {
    .name = "cxd90045-regblock400",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, CxdRegBlock400, 0x400),
        VMSTATE_END_OF_LIST()
    }
};

static uint64_t cxd90045_sif_read(void *opaque, hwaddr off, unsigned size)
{
    uint32_t *r = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t v;

    if (w == 0x08) {
        r[2] += 100;
        v = r[2];
    } else if (w == 0x0C) {
        r[3] += 1000;
        v = r[3];
    } else {
        v = r[w >> 2];
    }
    return size == 4 ? v : (v >> sh) & ((1u << (size * 8)) - 1);
}

static void cxd90045_sif_write(void *opaque, hwaddr off, uint64_t val,
                               unsigned size)
{
    uint32_t *r = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1) << sh;

    r[w >> 2] = (r[w >> 2] & ~m) | (((uint32_t)val << sh) & m);
}

static const MemoryRegionOps cxd90045_sif_ops = {
    .read = cxd90045_sif_read,
    .write = cxd90045_sif_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * L0100: 0xF2920000 block, per-offset rule windows for the resolved kernel
 * OTG and av-cam A/E sub-blocks (F-0099 contract table).  The block is not
 * CamCore and not one device, so this is a local rule block instead of a
 * camcore table:
 *
 *   0xF2920000 (0x3000)  kernel FUSB/OTG (udif "otg", PC 0x602AD2A8..;
 *                        4 offsets)
 *   0xF292A000 (0x1000)  av-cam sub-block A (literals at 0x637989C0..;
 *                        5 offsets)
 *   0xF292E000 (0x1000)  av-cam sub-block E (literals at 0x63AA2F18/1C;
 *                        2 offsets)
 *
 * The unresolved 0xF292C000 page is deliberately not mapped (F-0099: no
 * static owner in the bound images; only a carved emmc module names it).
 *
 * Rule kinds: RF reads back the last value written; ZERO reads 0 (F-0099
 * status words the guest never writes, and write-only config words, for
 * which 0 is the certified catch-all baseline).  Writes are stored for
 * every offset.  An offset without a rule is not claimed: it logs through
 * the same "<name>.unmodelled: unimplemented device ..." format and offset
 * base (0xF0000000) as the board catch-all, so an unruled gap in a mapped
 * window still counts as unmodelled.  Each retired offset has its own rule
 * and the F-0099 reading/writing PC.
 */
#define CXD90045_F292_UNMODELLED_BASE 0xF0000000ULL

typedef enum Cxd90045F292Kind {
    CXD90045_F292_ZERO, /* read 0 (status never written, or write-only) */
    CXD90045_F292_RF,   /* read back the last value written */
    CXD90045_F292_CONST, /* read a captured constant; writes do not change it */
} Cxd90045F292Kind;

typedef struct Cxd90045F292Rule {
    uint32_t off;
    Cxd90045F292Kind kind;
    const char *why;
    uint32_t value;      /* CXD90045_F292_CONST only */
} Cxd90045F292Rule;

/* Kernel FUSB/OTG window 0xF2920000..0xF2922FFF (F-0099). */
static const Cxd90045F292Rule cxd90045_f292_rules_otg[] = {
    { 0x0010, CXD90045_F292_ZERO,
      "status VBUS bit0/CID bit1: read 0x602AD2AC/DB74/DB80/DB330, "
      "never written (F-0099)" },
    { 0x0040, CXD90045_F292_RF,
      "RMW ldr 0x602AD5BC / str 0x602AD5E4 (F-0099)" },
    { 0x0050, CXD90045_F292_RF,
      "RMW ldr 0x602AD5EC/0x602AD674 / str 0x602AD694 (F-0099)" },
    { 0x0100, CXD90045_F292_RF,
      "RMW ldr 0x602AD748 / str 0x602AD76C (F-0099)" },
};

/* av-cam sub-block A 0xF292A000..0xF292AFFF (F-0099). */
static const Cxd90045F292Rule cxd90045_f292_rules_avcam_a[] = {
    { 0x010, CXD90045_F292_RF,
      "RMW bfi helper 0x63CEEF86/90/9A/A4/AE; leaf str 0x637989F8 (F-0099)" },
    { 0x044, CXD90045_F292_ZERO,
      "write-only config: str 0x63798A10, helper 0x63CEF008/01C; no "
      "read in the baseline (F-0099)" },
    { 0x070, CXD90045_F292_ZERO,
      "status getter 0x63CEF038 (ubfx #8,#5); never written (F-0099)" },
    { 0x074, CXD90045_F292_ZERO,
      "write-only config: str 0x63CEF030/040; no read in the baseline "
      "(F-0099)" },
    { 0x080, CXD90045_F292_ZERO,
      "status getter 0x63CEF054 (ubfx #8,#5); never written (F-0099)" },
};

/* av-cam sub-block E 0xF292E000..0xF292EFFF (F-0099). */
static const Cxd90045F292Rule cxd90045_f292_rules_avcam_e[] = {
    { 0x008, CXD90045_F292_ZERO,
      "write-only config: 0x63AA2F00 stores 1 via 0x63D99230; no read "
      "in the baseline (F-0099)" },
    { 0x018, CXD90045_F292_ZERO,
      "write-only config: 0x63AA2F0A stores 0x100000 via 0x63D99230; "
      "no read in the baseline (F-0099)" },
};

/*
 * HDMI TX page 0xF292C000..0xF292CFFF (F-0101/L0102).  The page is live:
 * a 120 s certified boot logs 11 distinct (read|write, offset) pairs / 41
 * accesses.  The ten write offsets run at PC 0x5F519BEC / LR 0x5F519BE8
 * (module space) and are write-only in the boot (no read of any of them);
 * +0x160 is a 21-read poll at PC 0x5F519B34 / LR 0x5F519F94 and is never
 * written, so the catch-all returns 0 and ZERO preserves that observed
 * value.  There is no read-follows-write on this page, so no offset is RF.
 * Every rule still stores writes (the shared handler) and reads 0, i.e.
 * the certified catch-all baseline for these offsets.
 */
static const Cxd90045F292Rule cxd90045_f292_rules_c[] = {
    { 0x004, CXD90045_F292_ZERO,
      "2 writes 0x00010000/0x00000000 at PC 0x5F519BEC; no read (F-0101)" },
    { 0x008, CXD90045_F292_ZERO,
      "2 writes 0x001f0000/0x0000000c at PC 0x5F519BEC; no read (F-0101)" },
    { 0x104, CXD90045_F292_ZERO,
      "2 writes 0x1/0x10 at PC 0x5F519BEC; no read (F-0101)" },
    { 0x108, CXD90045_F292_ZERO,
      "2 writes 0x1/0x10 at PC 0x5F519BEC; no read (F-0101)" },
    { 0x114, CXD90045_F292_ZERO,
      "1 write 0x1 at PC 0x5F519BEC; no read (F-0101)" },
    { 0x118, CXD90045_F292_ZERO,
      "1 write 0x1 at PC 0x5F519BEC; no read (F-0101)" },
    { 0x124, CXD90045_F292_ZERO,
      "4 writes 0x001f0000/0x2000/0/0 at PC 0x5F519BEC; no read (F-0101)" },
    { 0x128, CXD90045_F292_ZERO,
      "4 writes 0x007f0000/0x7f00/0x30/0x0f at PC 0x5F519BEC; no read "
      "(F-0101)" },
    { 0x154, CXD90045_F292_ZERO,
      "1 write 0x0e82 at PC 0x5F519BEC; no read (F-0101)" },
    { 0x158, CXD90045_F292_ZERO,
      "1 write 0xffff at PC 0x5F519BEC; no read (F-0101)" },
    { 0x160, CXD90045_F292_ZERO,
      "21 reads at PC 0x5F519B34 / LR 0x5F519F94, never written; returns "
      "0 as the catch-all did (F-0101)" },
};

/*
 * L0105: RCRAW/IDT compressor page 0xF3030000..0xF303FFFF.  A 120 s
 * certified boot (loop/runs/L0105/base-120, qemu sha256 59eaf180...)
 * logs 547 distinct catch-all (read|write, offset) pairs / 9471
 * accesses in the page: 532 write offsets and 15 read offsets, of
 * which 13 are both.  The oracle's `unmodelled_top` list is capped at
 * 200 entries, so only 112 of these pairs appear there (13 reads + 99
 * writes); the full -d unimp log is the ground truth used here.
 *
 * Reader PCs are gdbstub Z3 first hits (readwatch-120/watch.json),
 * writer PCs are Z2 first hits (writewatch-120/watch.json).  Kinds:
 * RF for the 12 offsets where a read follows a write; ZERO for the 2
 * read-only status words and for the 520 non-RF write offsets (519 never
 * read, plus 0x000 read only before its write); 0 is the certified reply.  Writes are
 * stored for every offset.  Unruled offsets in the 64 KiB window still
 * log as cxd90045.f303.unmodelled, so the window is not a blanket zero.
 */
#define CXD90045_F303_BULK(o) \
    { (o), CXD90045_F292_ZERO, \
      "bulk zero-fill word, write 0x63788006/LR 0x63B50B0F, no read (F-0105)" }

static const Cxd90045F292Rule cxd90045_f303_rules[] = {
    { 0x0000, CXD90045_F292_ZERO,
      "read 0x63787F6A/LR 0x63788095, never written; catch-all reply 0 (F-0105)" },
    { 0x0004, CXD90045_F292_RF,
      "write 0x00000001 at 0x63787F80/LR 0x6378808F, read 0x63787F7A/LR 0x6378808F (read-after-write, F-0105)" },
    { 0x0008, CXD90045_F292_ZERO,
      "write-only 0x80000000 at 0x63787F8A/LR 0x6378809D, no read (F-0105)" },
    { 0x000C, CXD90045_F292_RF,
      "write 0x00000001/0x00000002 at 0x63787B34/LR 0x63775513, read 0x63787B2E/LR 0x63775513 (read-after-write, F-0105)" },
    { 0x0030, CXD90045_F292_ZERO,
      "write-only 0x20152000 at 0x63787FA2/LR 0x637880A7, no read (F-0105)" },
    { 0x0084, CXD90045_F292_ZERO,
      "read 0x63787F96/LR 0x63773487, never written; catch-all reply 0 (F-0105)" },
    { 0x0104, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787B8A/LR 0x63CE7755, no read (F-0105)" },
    { 0x0108, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787BA2/LR 0x63CE777F, no read (F-0105)" },
    { 0x0110, CXD90045_F292_ZERO,
      "write-only 0x00040000 at 0x63787B4E/LR 0x63CE770B, no read (F-0105)" },
    { 0x0144, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787BAE/LR 0x63CE775B, no read (F-0105)" },
    { 0x0148, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787BC6/LR 0x63CE7785, no read (F-0105)" },
    { 0x0204, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787BD2/LR 0x63CE7761, no read (F-0105)" },
    { 0x0208, CXD90045_F292_ZERO,
      "write-only 0 at 0x63787BEA/LR 0x63CE778B, no read (F-0105)" },
    { 0x0220, CXD90045_F292_ZERO,
      "read 0x63787FEA/LR 0x63B48C71, never written; catch-all reply 0 (F-0105)" },
    { 0x0304, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787BF6/LR 0x63CE7767, no read (F-0105)" },
    { 0x0308, CXD90045_F292_ZERO,
      "write-only 0 at 0x63787C0E/LR 0x63CE7791, no read (F-0105)" },
    { 0x0404, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787C1A/LR 0x63CE776D, no read (F-0105)" },
    { 0x0408, CXD90045_F292_ZERO,
      "write-only 0 at 0x63787C32/LR 0x63CE7797, no read (F-0105)" },
    { 0x0504, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787C3E/LR 0x63CE7773, no read (F-0105)" },
    { 0x0508, CXD90045_F292_ZERO,
      "write-only 0 at 0x63787C56/LR 0x63CE779D, no read (F-0105)" },
    { 0x0604, CXD90045_F292_ZERO,
      "write-only 0x000000ff at 0x63787C62/LR 0x63CE7779, no read (F-0105)" },
    { 0x0608, CXD90045_F292_ZERO,
      "write-only 0 at 0x63787C7A/LR 0x63B50493, no read (F-0105)" },
    CXD90045_F303_BULK(0x1000),
    CXD90045_F303_BULK(0x1004),
    CXD90045_F303_BULK(0x1008),
    CXD90045_F303_BULK(0x100C),
    CXD90045_F303_BULK(0x1010),
    CXD90045_F303_BULK(0x1014),
    CXD90045_F303_BULK(0x1018),
    CXD90045_F303_BULK(0x101C),
    CXD90045_F303_BULK(0x1020),
    CXD90045_F303_BULK(0x1024),
    CXD90045_F303_BULK(0x1028),
    CXD90045_F303_BULK(0x102C),
    CXD90045_F303_BULK(0x1030),
    CXD90045_F303_BULK(0x1034),
    CXD90045_F303_BULK(0x1038),
    CXD90045_F303_BULK(0x103C),
    CXD90045_F303_BULK(0x1040),
    CXD90045_F303_BULK(0x1044),
    CXD90045_F303_BULK(0x1048),
    CXD90045_F303_BULK(0x104C),
    CXD90045_F303_BULK(0x1050),
    CXD90045_F303_BULK(0x1054),
    CXD90045_F303_BULK(0x1058),
    CXD90045_F303_BULK(0x105C),
    CXD90045_F303_BULK(0x1060),
    CXD90045_F303_BULK(0x1064),
    CXD90045_F303_BULK(0x1068),
    CXD90045_F303_BULK(0x106C),
    CXD90045_F303_BULK(0x1070),
    CXD90045_F303_BULK(0x1074),
    CXD90045_F303_BULK(0x1078),
    CXD90045_F303_BULK(0x107C),
    CXD90045_F303_BULK(0x1080),
    CXD90045_F303_BULK(0x1084),
    CXD90045_F303_BULK(0x1088),
    { 0x108C, CXD90045_F292_ZERO,
      "write-only 0x1679dd80/0x1679df00 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x1090, CXD90045_F292_RF,
      "write None at 0x63788006/LR 0x63B50B0F, read 0x63B3FFF0/LR 0x63B3FFED (read-after-write, F-0105)" },
    { 0x1094, CXD90045_F292_RF,
      "write None at 0x63788006/LR 0x63B50B0F, read 0x63B3FFF4/LR 0x63B3FFED (read-after-write, F-0105)" },
    { 0x1098, CXD90045_F292_ZERO,
      "write-only 0x1679e100/0x1679e180 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x109C, CXD90045_F292_ZERO,
      "write-only 0x1679e280 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    CXD90045_F303_BULK(0x10A0),
    { 0x10A4, CXD90045_F292_ZERO,
      "write-only 0x167a1b80/0x167a1c80 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x10A8, CXD90045_F292_RF,
      "write None at 0x63788006/LR 0x63B50B0F, read 0x63B3AFF8/LR 0x63B48CBF (read-after-write, F-0105)" },
    { 0x10AC, CXD90045_F292_RF,
      "write None at 0x63788006/LR 0x63B50B0F, read 0x63B3AFFA/LR 0x63B48CBF (read-after-write, F-0105)" },
    { 0x10B0, CXD90045_F292_ZERO,
      "write-only 0x167a1d80 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    CXD90045_F303_BULK(0x10B4),
    { 0x10B8, CXD90045_F292_RF,
      "write None at 0x63788006/LR 0x63B50B0F, read 0x6378801A/LR 0x63778307 (read-after-write, F-0105)" },
    { 0x10BC, CXD90045_F292_ZERO,
      "write-only 0x167a1e80/0x167a1f00 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x10C0, CXD90045_F292_RF,
      "write None at 0x63788006/LR 0x63B50B0F, read 0x63B3CA9A/LR 0x63B48CC3 (read-after-write, F-0105)" },
    { 0x10C4, CXD90045_F292_RF,
      "write None at 0x63788006/LR 0x63B50B0F, read 0x63B3CAA0/LR 0x63B48CC3 (read-after-write, F-0105)" },
    CXD90045_F303_BULK(0x10C8),
    CXD90045_F303_BULK(0x10CC),
    CXD90045_F303_BULK(0x10D0),
    CXD90045_F303_BULK(0x10D4),
    CXD90045_F303_BULK(0x10D8),
    CXD90045_F303_BULK(0x10DC),
    CXD90045_F303_BULK(0x10E0),
    CXD90045_F303_BULK(0x10E4),
    CXD90045_F303_BULK(0x10E8),
    CXD90045_F303_BULK(0x10EC),
    CXD90045_F303_BULK(0x10F0),
    CXD90045_F303_BULK(0x10F4),
    { 0x10F8, CXD90045_F292_RF,
      "write None at 0x63788006/LR 0x63B50B0F, read 0x63B4EAAC/LR 0x63B48D31 (read-after-write, F-0105)" },
    CXD90045_F303_BULK(0x10FC),
    CXD90045_F303_BULK(0x1100),
    CXD90045_F303_BULK(0x1104),
    CXD90045_F303_BULK(0x1108),
    CXD90045_F303_BULK(0x110C),
    CXD90045_F303_BULK(0x1110),
    CXD90045_F303_BULK(0x1114),
    CXD90045_F303_BULK(0x1118),
    CXD90045_F303_BULK(0x111C),
    CXD90045_F303_BULK(0x1120),
    CXD90045_F303_BULK(0x1124),
    CXD90045_F303_BULK(0x1128),
    CXD90045_F303_BULK(0x112C),
    CXD90045_F303_BULK(0x1130),
    CXD90045_F303_BULK(0x1134),
    CXD90045_F303_BULK(0x1138),
    CXD90045_F303_BULK(0x113C),
    CXD90045_F303_BULK(0x1140),
    CXD90045_F303_BULK(0x1144),
    CXD90045_F303_BULK(0x1148),
    CXD90045_F303_BULK(0x114C),
    CXD90045_F303_BULK(0x1150),
    CXD90045_F303_BULK(0x1154),
    CXD90045_F303_BULK(0x1158),
    CXD90045_F303_BULK(0x115C),
    { 0x1160, CXD90045_F292_ZERO,
      "write-only 0xfe32d500 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x1164, CXD90045_F292_ZERO,
      "write-only 0x17cbc000 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    CXD90045_F303_BULK(0x1168),
    CXD90045_F303_BULK(0x116C),
    CXD90045_F303_BULK(0x1170),
    CXD90045_F303_BULK(0x1174),
    { 0x1178, CXD90045_F292_ZERO,
      "write-only 0x1991f800/0xfe471e80 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x117C, CXD90045_F292_ZERO,
      "write-only 0x00002300 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    CXD90045_F303_BULK(0x1180),
    CXD90045_F303_BULK(0x1184),
    CXD90045_F303_BULK(0x1188),
    CXD90045_F303_BULK(0x118C),
    CXD90045_F303_BULK(0x1190),
    CXD90045_F303_BULK(0x1194),
    CXD90045_F303_BULK(0x1198),
    CXD90045_F303_BULK(0x119C),
    CXD90045_F303_BULK(0x11A0),
    CXD90045_F303_BULK(0x11A4),
    CXD90045_F303_BULK(0x11A8),
    CXD90045_F303_BULK(0x11AC),
    CXD90045_F303_BULK(0x11B0),
    CXD90045_F303_BULK(0x11B4),
    CXD90045_F303_BULK(0x11B8),
    CXD90045_F303_BULK(0x11BC),
    CXD90045_F303_BULK(0x11C0),
    CXD90045_F303_BULK(0x11C4),
    CXD90045_F303_BULK(0x11C8),
    CXD90045_F303_BULK(0x11CC),
    CXD90045_F303_BULK(0x11D0),
    CXD90045_F303_BULK(0x11D4),
    CXD90045_F303_BULK(0x11D8),
    CXD90045_F303_BULK(0x11DC),
    CXD90045_F303_BULK(0x11E0),
    CXD90045_F303_BULK(0x11E4),
    CXD90045_F303_BULK(0x11E8),
    CXD90045_F303_BULK(0x11EC),
    CXD90045_F303_BULK(0x11F0),
    CXD90045_F303_BULK(0x11F4),
    CXD90045_F303_BULK(0x11F8),
    CXD90045_F303_BULK(0x11FC),
    CXD90045_F303_BULK(0x1200),
    CXD90045_F303_BULK(0x1204),
    CXD90045_F303_BULK(0x1208),
    CXD90045_F303_BULK(0x120C),
    CXD90045_F303_BULK(0x1210),
    CXD90045_F303_BULK(0x1214),
    CXD90045_F303_BULK(0x1218),
    CXD90045_F303_BULK(0x121C),
    CXD90045_F303_BULK(0x1220),
    CXD90045_F303_BULK(0x1224),
    CXD90045_F303_BULK(0x1228),
    CXD90045_F303_BULK(0x122C),
    CXD90045_F303_BULK(0x1230),
    CXD90045_F303_BULK(0x1234),
    CXD90045_F303_BULK(0x1238),
    CXD90045_F303_BULK(0x123C),
    CXD90045_F303_BULK(0x1240),
    CXD90045_F303_BULK(0x1244),
    CXD90045_F303_BULK(0x1248),
    CXD90045_F303_BULK(0x124C),
    CXD90045_F303_BULK(0x1250),
    CXD90045_F303_BULK(0x1254),
    CXD90045_F303_BULK(0x1258),
    CXD90045_F303_BULK(0x125C),
    CXD90045_F303_BULK(0x1260),
    CXD90045_F303_BULK(0x1264),
    CXD90045_F303_BULK(0x1268),
    CXD90045_F303_BULK(0x126C),
    CXD90045_F303_BULK(0x1270),
    CXD90045_F303_BULK(0x1274),
    CXD90045_F303_BULK(0x1278),
    CXD90045_F303_BULK(0x127C),
    CXD90045_F303_BULK(0x1280),
    CXD90045_F303_BULK(0x1284),
    CXD90045_F303_BULK(0x1288),
    CXD90045_F303_BULK(0x128C),
    CXD90045_F303_BULK(0x1290),
    CXD90045_F303_BULK(0x1294),
    CXD90045_F303_BULK(0x1298),
    CXD90045_F303_BULK(0x129C),
    CXD90045_F303_BULK(0x12A0),
    CXD90045_F303_BULK(0x12A4),
    CXD90045_F303_BULK(0x12A8),
    CXD90045_F303_BULK(0x12AC),
    CXD90045_F303_BULK(0x12B0),
    CXD90045_F303_BULK(0x12B4),
    CXD90045_F303_BULK(0x12B8),
    CXD90045_F303_BULK(0x12BC),
    CXD90045_F303_BULK(0x12C0),
    CXD90045_F303_BULK(0x12C4),
    CXD90045_F303_BULK(0x12C8),
    CXD90045_F303_BULK(0x12CC),
    CXD90045_F303_BULK(0x12D0),
    CXD90045_F303_BULK(0x12D4),
    CXD90045_F303_BULK(0x12D8),
    CXD90045_F303_BULK(0x12DC),
    CXD90045_F303_BULK(0x12E0),
    CXD90045_F303_BULK(0x12E4),
    CXD90045_F303_BULK(0x12E8),
    CXD90045_F303_BULK(0x12EC),
    CXD90045_F303_BULK(0x12F0),
    CXD90045_F303_BULK(0x12F4),
    CXD90045_F303_BULK(0x12F8),
    CXD90045_F303_BULK(0x12FC),
    CXD90045_F303_BULK(0x1300),
    CXD90045_F303_BULK(0x1304),
    CXD90045_F303_BULK(0x1308),
    CXD90045_F303_BULK(0x130C),
    CXD90045_F303_BULK(0x1310),
    CXD90045_F303_BULK(0x1314),
    CXD90045_F303_BULK(0x1318),
    CXD90045_F303_BULK(0x131C),
    CXD90045_F303_BULK(0x1320),
    CXD90045_F303_BULK(0x1324),
    CXD90045_F303_BULK(0x1328),
    CXD90045_F303_BULK(0x132C),
    CXD90045_F303_BULK(0x1330),
    CXD90045_F303_BULK(0x1334),
    CXD90045_F303_BULK(0x1338),
    CXD90045_F303_BULK(0x133C),
    CXD90045_F303_BULK(0x1340),
    CXD90045_F303_BULK(0x1344),
    CXD90045_F303_BULK(0x1348),
    CXD90045_F303_BULK(0x134C),
    CXD90045_F303_BULK(0x1350),
    CXD90045_F303_BULK(0x1354),
    CXD90045_F303_BULK(0x1358),
    CXD90045_F303_BULK(0x135C),
    CXD90045_F303_BULK(0x1360),
    CXD90045_F303_BULK(0x1364),
    CXD90045_F303_BULK(0x1368),
    CXD90045_F303_BULK(0x136C),
    CXD90045_F303_BULK(0x1370),
    CXD90045_F303_BULK(0x1374),
    CXD90045_F303_BULK(0x1378),
    CXD90045_F303_BULK(0x137C),
    CXD90045_F303_BULK(0x1380),
    CXD90045_F303_BULK(0x1384),
    CXD90045_F303_BULK(0x1388),
    CXD90045_F303_BULK(0x138C),
    CXD90045_F303_BULK(0x1390),
    CXD90045_F303_BULK(0x1394),
    CXD90045_F303_BULK(0x1398),
    CXD90045_F303_BULK(0x139C),
    CXD90045_F303_BULK(0x13A0),
    CXD90045_F303_BULK(0x13A4),
    CXD90045_F303_BULK(0x13A8),
    CXD90045_F303_BULK(0x13AC),
    CXD90045_F303_BULK(0x13B0),
    CXD90045_F303_BULK(0x13B4),
    CXD90045_F303_BULK(0x13B8),
    CXD90045_F303_BULK(0x13BC),
    CXD90045_F303_BULK(0x13C0),
    CXD90045_F303_BULK(0x13C4),
    CXD90045_F303_BULK(0x13C8),
    CXD90045_F303_BULK(0x13CC),
    CXD90045_F303_BULK(0x13D0),
    CXD90045_F303_BULK(0x13D4),
    CXD90045_F303_BULK(0x13D8),
    CXD90045_F303_BULK(0x13DC),
    CXD90045_F303_BULK(0x13E0),
    CXD90045_F303_BULK(0x13E4),
    CXD90045_F303_BULK(0x13E8),
    CXD90045_F303_BULK(0x13EC),
    CXD90045_F303_BULK(0x13F0),
    CXD90045_F303_BULK(0x13F4),
    CXD90045_F303_BULK(0x13F8),
    CXD90045_F303_BULK(0x13FC),
    CXD90045_F303_BULK(0x1400),
    CXD90045_F303_BULK(0x1404),
    CXD90045_F303_BULK(0x1408),
    CXD90045_F303_BULK(0x140C),
    CXD90045_F303_BULK(0x1410),
    CXD90045_F303_BULK(0x1414),
    CXD90045_F303_BULK(0x1418),
    CXD90045_F303_BULK(0x141C),
    CXD90045_F303_BULK(0x1420),
    CXD90045_F303_BULK(0x1424),
    CXD90045_F303_BULK(0x1428),
    CXD90045_F303_BULK(0x142C),
    CXD90045_F303_BULK(0x1430),
    CXD90045_F303_BULK(0x1434),
    CXD90045_F303_BULK(0x1438),
    CXD90045_F303_BULK(0x143C),
    CXD90045_F303_BULK(0x1440),
    CXD90045_F303_BULK(0x1444),
    CXD90045_F303_BULK(0x1448),
    CXD90045_F303_BULK(0x144C),
    CXD90045_F303_BULK(0x1450),
    CXD90045_F303_BULK(0x1454),
    CXD90045_F303_BULK(0x1458),
    CXD90045_F303_BULK(0x145C),
    CXD90045_F303_BULK(0x1460),
    CXD90045_F303_BULK(0x1464),
    CXD90045_F303_BULK(0x1468),
    CXD90045_F303_BULK(0x146C),
    CXD90045_F303_BULK(0x1470),
    CXD90045_F303_BULK(0x1474),
    CXD90045_F303_BULK(0x1478),
    CXD90045_F303_BULK(0x147C),
    CXD90045_F303_BULK(0x1480),
    CXD90045_F303_BULK(0x1484),
    CXD90045_F303_BULK(0x1488),
    CXD90045_F303_BULK(0x148C),
    CXD90045_F303_BULK(0x1490),
    CXD90045_F303_BULK(0x1494),
    CXD90045_F303_BULK(0x1498),
    CXD90045_F303_BULK(0x149C),
    CXD90045_F303_BULK(0x14A0),
    CXD90045_F303_BULK(0x14A4),
    CXD90045_F303_BULK(0x14A8),
    CXD90045_F303_BULK(0x14AC),
    CXD90045_F303_BULK(0x14B0),
    CXD90045_F303_BULK(0x14B4),
    CXD90045_F303_BULK(0x14B8),
    CXD90045_F303_BULK(0x14BC),
    CXD90045_F303_BULK(0x14C0),
    CXD90045_F303_BULK(0x14C4),
    CXD90045_F303_BULK(0x14C8),
    CXD90045_F303_BULK(0x14CC),
    CXD90045_F303_BULK(0x14D0),
    CXD90045_F303_BULK(0x14D4),
    CXD90045_F303_BULK(0x14D8),
    CXD90045_F303_BULK(0x14DC),
    CXD90045_F303_BULK(0x14E0),
    CXD90045_F303_BULK(0x14E4),
    CXD90045_F303_BULK(0x14E8),
    CXD90045_F303_BULK(0x14EC),
    CXD90045_F303_BULK(0x14F0),
    CXD90045_F303_BULK(0x14F4),
    CXD90045_F303_BULK(0x14F8),
    CXD90045_F303_BULK(0x14FC),
    CXD90045_F303_BULK(0x1500),
    CXD90045_F303_BULK(0x1504),
    CXD90045_F303_BULK(0x1508),
    CXD90045_F303_BULK(0x150C),
    CXD90045_F303_BULK(0x1510),
    CXD90045_F303_BULK(0x1514),
    CXD90045_F303_BULK(0x1518),
    CXD90045_F303_BULK(0x151C),
    CXD90045_F303_BULK(0x1520),
    CXD90045_F303_BULK(0x1524),
    CXD90045_F303_BULK(0x1528),
    CXD90045_F303_BULK(0x152C),
    CXD90045_F303_BULK(0x1530),
    CXD90045_F303_BULK(0x1534),
    CXD90045_F303_BULK(0x1538),
    CXD90045_F303_BULK(0x153C),
    CXD90045_F303_BULK(0x1540),
    CXD90045_F303_BULK(0x1544),
    CXD90045_F303_BULK(0x1548),
    CXD90045_F303_BULK(0x154C),
    CXD90045_F303_BULK(0x1550),
    CXD90045_F303_BULK(0x1554),
    CXD90045_F303_BULK(0x1558),
    CXD90045_F303_BULK(0x155C),
    CXD90045_F303_BULK(0x1560),
    CXD90045_F303_BULK(0x1564),
    CXD90045_F303_BULK(0x1568),
    CXD90045_F303_BULK(0x156C),
    CXD90045_F303_BULK(0x1570),
    CXD90045_F303_BULK(0x1574),
    CXD90045_F303_BULK(0x1578),
    CXD90045_F303_BULK(0x157C),
    CXD90045_F303_BULK(0x1580),
    CXD90045_F303_BULK(0x1584),
    CXD90045_F303_BULK(0x1588),
    CXD90045_F303_BULK(0x158C),
    CXD90045_F303_BULK(0x1590),
    CXD90045_F303_BULK(0x1594),
    CXD90045_F303_BULK(0x1598),
    CXD90045_F303_BULK(0x159C),
    CXD90045_F303_BULK(0x15A0),
    CXD90045_F303_BULK(0x15A4),
    CXD90045_F303_BULK(0x15A8),
    CXD90045_F303_BULK(0x15AC),
    CXD90045_F303_BULK(0x15B0),
    CXD90045_F303_BULK(0x15B4),
    CXD90045_F303_BULK(0x15B8),
    CXD90045_F303_BULK(0x15BC),
    CXD90045_F303_BULK(0x15C0),
    CXD90045_F303_BULK(0x15C4),
    CXD90045_F303_BULK(0x15C8),
    CXD90045_F303_BULK(0x15CC),
    CXD90045_F303_BULK(0x15D0),
    CXD90045_F303_BULK(0x15D4),
    CXD90045_F303_BULK(0x15D8),
    CXD90045_F303_BULK(0x15DC),
    CXD90045_F303_BULK(0x15E0),
    CXD90045_F303_BULK(0x15E4),
    CXD90045_F303_BULK(0x15E8),
    CXD90045_F303_BULK(0x15EC),
    CXD90045_F303_BULK(0x15F0),
    CXD90045_F303_BULK(0x15F4),
    CXD90045_F303_BULK(0x15F8),
    CXD90045_F303_BULK(0x15FC),
    CXD90045_F303_BULK(0x1600),
    CXD90045_F303_BULK(0x1604),
    CXD90045_F303_BULK(0x1608),
    CXD90045_F303_BULK(0x160C),
    CXD90045_F303_BULK(0x1610),
    CXD90045_F303_BULK(0x1614),
    CXD90045_F303_BULK(0x1618),
    CXD90045_F303_BULK(0x161C),
    CXD90045_F303_BULK(0x1620),
    CXD90045_F303_BULK(0x1624),
    CXD90045_F303_BULK(0x1628),
    CXD90045_F303_BULK(0x162C),
    CXD90045_F303_BULK(0x1630),
    CXD90045_F303_BULK(0x1634),
    CXD90045_F303_BULK(0x1638),
    CXD90045_F303_BULK(0x163C),
    CXD90045_F303_BULK(0x1640),
    CXD90045_F303_BULK(0x1644),
    CXD90045_F303_BULK(0x1648),
    CXD90045_F303_BULK(0x164C),
    CXD90045_F303_BULK(0x1650),
    CXD90045_F303_BULK(0x1654),
    CXD90045_F303_BULK(0x1658),
    CXD90045_F303_BULK(0x165C),
    CXD90045_F303_BULK(0x1660),
    CXD90045_F303_BULK(0x1664),
    CXD90045_F303_BULK(0x1668),
    CXD90045_F303_BULK(0x166C),
    CXD90045_F303_BULK(0x1670),
    CXD90045_F303_BULK(0x1674),
    CXD90045_F303_BULK(0x1678),
    CXD90045_F303_BULK(0x167C),
    CXD90045_F303_BULK(0x1680),
    CXD90045_F303_BULK(0x1684),
    CXD90045_F303_BULK(0x1688),
    CXD90045_F303_BULK(0x168C),
    CXD90045_F303_BULK(0x1690),
    CXD90045_F303_BULK(0x1694),
    CXD90045_F303_BULK(0x1698),
    CXD90045_F303_BULK(0x169C),
    CXD90045_F303_BULK(0x16A0),
    CXD90045_F303_BULK(0x16A4),
    CXD90045_F303_BULK(0x16A8),
    CXD90045_F303_BULK(0x16AC),
    CXD90045_F303_BULK(0x16B0),
    CXD90045_F303_BULK(0x16B4),
    CXD90045_F303_BULK(0x16B8),
    CXD90045_F303_BULK(0x16BC),
    CXD90045_F303_BULK(0x16C0),
    CXD90045_F303_BULK(0x16C4),
    CXD90045_F303_BULK(0x16C8),
    CXD90045_F303_BULK(0x16CC),
    CXD90045_F303_BULK(0x16D0),
    CXD90045_F303_BULK(0x16D4),
    CXD90045_F303_BULK(0x16D8),
    CXD90045_F303_BULK(0x16DC),
    CXD90045_F303_BULK(0x16E0),
    CXD90045_F303_BULK(0x16E4),
    CXD90045_F303_BULK(0x16E8),
    CXD90045_F303_BULK(0x16EC),
    CXD90045_F303_BULK(0x16F0),
    CXD90045_F303_BULK(0x16F4),
    CXD90045_F303_BULK(0x16F8),
    CXD90045_F303_BULK(0x16FC),
    CXD90045_F303_BULK(0x1700),
    CXD90045_F303_BULK(0x1704),
    CXD90045_F303_BULK(0x1708),
    CXD90045_F303_BULK(0x170C),
    CXD90045_F303_BULK(0x1710),
    CXD90045_F303_BULK(0x1714),
    CXD90045_F303_BULK(0x1718),
    CXD90045_F303_BULK(0x171C),
    CXD90045_F303_BULK(0x1720),
    CXD90045_F303_BULK(0x1724),
    CXD90045_F303_BULK(0x1728),
    CXD90045_F303_BULK(0x172C),
    CXD90045_F303_BULK(0x1730),
    CXD90045_F303_BULK(0x1734),
    CXD90045_F303_BULK(0x1738),
    CXD90045_F303_BULK(0x173C),
    CXD90045_F303_BULK(0x1740),
    CXD90045_F303_BULK(0x1744),
    CXD90045_F303_BULK(0x1748),
    CXD90045_F303_BULK(0x174C),
    CXD90045_F303_BULK(0x1750),
    CXD90045_F303_BULK(0x1754),
    CXD90045_F303_BULK(0x1758),
    CXD90045_F303_BULK(0x175C),
    CXD90045_F303_BULK(0x1760),
    CXD90045_F303_BULK(0x1764),
    CXD90045_F303_BULK(0x1768),
    CXD90045_F303_BULK(0x176C),
    CXD90045_F303_BULK(0x1770),
    CXD90045_F303_BULK(0x1774),
    CXD90045_F303_BULK(0x1778),
    CXD90045_F303_BULK(0x177C),
    CXD90045_F303_BULK(0x1780),
    CXD90045_F303_BULK(0x1784),
    CXD90045_F303_BULK(0x1788),
    CXD90045_F303_BULK(0x178C),
    CXD90045_F303_BULK(0x1790),
    CXD90045_F303_BULK(0x1794),
    CXD90045_F303_BULK(0x1798),
    CXD90045_F303_BULK(0x179C),
    CXD90045_F303_BULK(0x17A0),
    CXD90045_F303_BULK(0x17A4),
    CXD90045_F303_BULK(0x17A8),
    CXD90045_F303_BULK(0x17AC),
    CXD90045_F303_BULK(0x17B0),
    CXD90045_F303_BULK(0x17B4),
    CXD90045_F303_BULK(0x17B8),
    { 0x17BC, CXD90045_F292_ZERO,
      "write-only 0x167a1e00 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17C0, CXD90045_F292_RF,
      "write 0xfe413e80 at 0x63788006/LR 0x63B50B0F, read 0x63B48C5C/LR 0x63B48C15 (read-after-write, F-0105)" },
    { 0x17C4, CXD90045_F292_ZERO,
      "write-only 0x16796000 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17C8, CXD90045_F292_RF,
      "write 0x016000f0 at 0x63788006/LR 0x63B50B0F, read 0x63B48C60/LR 0x63B48C15 (read-after-write, F-0105)" },
    CXD90045_F303_BULK(0x17CC),
    CXD90045_F303_BULK(0x17D0),
    { 0x17D4, CXD90045_F292_ZERO,
      "write-only 0x1679af28 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17D8, CXD90045_F292_ZERO,
      "write-only 0x1679aed8 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17DC, CXD90045_F292_ZERO,
      "write-only 0x64411be0 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17E0, CXD90045_F292_ZERO,
      "write-only 0x643cf4f4 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17E4, CXD90045_F292_ZERO,
      "write-only 0x1679f200 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17E8, CXD90045_F292_ZERO,
      "write-only 0x1679f230 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17EC, CXD90045_F292_ZERO,
      "write-only 0x1679f2b0 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17F0, CXD90045_F292_ZERO,
      "write-only 0x00800080 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17F4, CXD90045_F292_ZERO,
      "write-only 0x00000004 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17F8, CXD90045_F292_ZERO,
      "write-only 0x00000004 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
    { 0x17FC, CXD90045_F292_ZERO,
      "write-only 0x00010001 at 0x63788006/LR 0x63B50B0F, no read (F-0105)" },
};
#undef CXD90045_F303_BULK

/*
 * L0108: 0xF3040000 page (PA 0xF3040000..0xF304FFFF).  A 120 s certified
 * boot of the L0105 baseline (loop/runs/L0108/base-120, qemu sha256
 * dea94742...) logs 17 distinct catch-all (read|write, offset) pairs / 67
 * accesses in the low page: 4 read offsets and 13 write offsets, of which
 * 3 are both.  The AIF group at 0xF3041000 (2 channels, 0x800 bytes) stays
 * with the live-view pipeline at -300; the window below is at -600, so it
 * fills only around it.
 *
 * Reader PCs are gdbstub Z3 first hits (loop/runs/L0108/watch-120 and
 * readwatch-004), writer PCs are Z2 first hits.  Kinds: RF for the 3 offsets
 * where a read follows a write (0x108/0x110/0x120); ZERO for the read-only
 * status word 0x004 and for the 10 write-only offsets, where 0 is the
 * certified catch-all reply.  Writes are stored for every offset.  Unruled
 * offsets inside the window still log as cxd90045.f304.unmodelled, so the
 * window is not a blanket zero.
 *
 * L0179 DECLARED ASSUMPTION: a 4-byte write of 0 to +0x100 clears the stored
 * +0x110 value (the firmware's own stop-and-wait sequence; no hardware
 * capture).
 */
static const Cxd90045F292Rule cxd90045_f304_rules[] = {
    { 0x0004, CXD90045_F292_ZERO,
      "read 0x637884F2/LR 0x63788201, never written; catch-all reply 0 "
      "(F-0108)" },
    { 0x0008, CXD90045_F292_ZERO,
      "write-only 0x00000006/0x00000000 at 0x63788506/LR 0x63788297, no "
      "read (F-0108)" },
    { 0x0100, CXD90045_F292_ZERO,
      "write-only 0x00000001/0x00000000 at 0x6378839A/LR 0x6378818B, no "
      "read (F-0108)" },
    { 0x0108, CXD90045_F292_RF,
      "write 0x00000000/0x00000001 at 0x637883AC/LR 0x63CE78FF, read "
      "0x637883A6/LR 0x63CE78FF (read-after-write, F-0108)" },
    { 0x0110, CXD90045_F292_RF,
      "write 0x00000001 at 0x637883CC/LR 0x637882A5, read 0x637883C6/LR "
      "0x637882A5 (read-after-write, F-0108)" },
    { 0x011C, CXD90045_F292_ZERO,
      "write-only 0x00000000 at 0x637883E2/LR 0x6378817F, no read "
      "(F-0108)" },
    { 0x0120, CXD90045_F292_RF,
      "write 0x00A00000/0x000001AA at 0x637883F6/LR 0x637885D3, read "
      "0x637883F0/LR 0x637885D3 (read-after-write, F-0108)" },
    { 0x0124, CXD90045_F292_ZERO,
      "write-only 0x00000000 at 0x63788422/LR 0x63788279, no read "
      "(F-0108)" },
    { 0x0128, CXD90045_F292_ZERO,
      "write-only 0x167C5200/0x16890A00/0x1695C200/0x16A27A00 at "
      "0x6378842E/LR 0x63CE799F, no read (F-0108)" },
    { 0x012C, CXD90045_F292_ZERO,
      "write-only 0x1685B200/0x16926A00/0x169F2200/0x16ABDA00 at "
      "0x6378843A/LR 0x63CE79BB, no read (F-0108)" },
    { 0x0130, CXD90045_F292_ZERO,
      "write-only 0x16880A00/0x1694C200/0x16A17A00/0x16AE3200 at "
      "0x63788446/LR 0x63CE79D5, no read (F-0108)" },
    { 0x0134, CXD90045_F292_ZERO,
      "write-only 0x1688BE00/0x16957600/0x16A22E00/0x16AEE600 at "
      "0x63788452/LR 0x63CE79EF, no read (F-0108)" },
    { 0x0138, CXD90045_F292_ZERO,
      "write-only 0x1688FA00/0x1695B200/0x16A26A00/0x16AF2200 at "
      "0x6378845E/LR 0x63CE7A09, no read (F-0108)" },
    { 0x013C, CXD90045_F292_ZERO,
      "write-only 0x0000001F at 0x6378846A/LR 0x63CE7A1B, no read "
      "(F-0108)" },
};

/*
 * FUSB block: kernel UDIF resource 'add' at PA 0xF0220000, size 0x20000
 * (F-0106, L0112, L0114).  The bound images show 5 distinct offsets / 9
 * unmodelled pairs.  +0x0, +0x4 and +0x11008 are read-modify-write in the
 * firmware (F-0106), but they are ruled ZERO (read 0, the catch-all value)
 * because RF read-back was non-deterministic in L0112 (F-0112): read-back
 * changed the kernel driver's path.  +0x11080 and +0x11084 are write-only and
 * ZERO.  Writes are stored but never read back.  Probe PC 0x602AD52C, handler
 * 0x602B6778.  Every other offset in the 0x20000 window still logs as
 * unmodelled, so the window is not a blanket zero.  DWC3 (0xF020C000, 0x4000)
 * does not overlap.
 */
static const Cxd90045F292Rule cxd90045_f022_rules[] = {
    { 0x00000, CXD90045_F292_ZERO,
      "read returns 0, the catch-all-equivalent value; RF read-back was "
      "non-deterministic in L0112 (F-0112) (L0114)" },
    { 0x00004, CXD90045_F292_ZERO,
      "read returns 0, the catch-all-equivalent value; RF read-back was "
      "non-deterministic in L0112 (F-0112) (L0114)" },
    { 0x11008, CXD90045_F292_ZERO,
      "read returns 0, the catch-all-equivalent value; RF read-back was "
      "non-deterministic in L0112 (F-0112) (L0114)" },
    { 0x11080, CXD90045_F292_ZERO,
      "write-only; the value is stored but never read back (L0114)" },
    { 0x11084, CXD90045_F292_ZERO,
      "write-only; the value is stored but never read back (L0114)" },
};

/*
 * clkrst3 clock/reset bank at PA 0xF2900000, size 0x1000 (F-0104, L0116).
 * The kernel clk-init and av-cam clock code write these offsets; the reads
 * the catch-all used to answer are 0, and the rows below keep that value.
 * Every ZERO row reads 0 and stores writes that are never read back, so the
 * guest sees no change.  +0x030 is read and branched on (F-0104).  It returns
 * the value observed on an ILCE-6100 (idle, no lens; a different camera and
 * kernel build from the emulated ILCE-6400), a post-init observation, not a
 * reset value.  The 4 KiB page is the only range this
 * window covers; the LDEC page at 0xF2903000 and the 0xF2800000 regfile are
 * separate.  Unruled offsets still log, so the window is not a blanket zero.
 */
static const Cxd90045F292Rule cxd90045_f290_rules[] = {
    { 0x030, CXD90045_F292_CONST,
      "PCIe power-save status; captured 0x008E56FC, observed on ILCE-6100, "
      "idle", 0x008e56fc },
    { 0x004, CXD90045_F292_ZERO,
      "write/read pair; read returns 0, the catch-all value (F-0104) (L0116)" },
    { 0x008, CXD90045_F292_ZERO,
      "write/read pair; read returns 0, the catch-all value (F-0104) (L0116)" },
    { 0x028, CXD90045_F292_ZERO,
      "kernel clk-init write 0x60122F60..0x60123044; no read (F-0104) (L0116)" },
    { 0x034, CXD90045_F292_ZERO,
      "kernel clk-init write; no read (F-0104) (L0116)" },
    { 0x038, CXD90045_F292_ZERO,
      "kernel clk-init write; no read (F-0104) (L0116)" },
    { 0x044, CXD90045_F292_ZERO,
      "write-only; the value is stored but never read back (F-0104) (L0116)" },
    { 0x0A4, CXD90045_F292_ZERO,
      "write-only; the value is stored but never read back (F-0104) (L0116)" },
    { 0x0A8, CXD90045_F292_ZERO,
      "write-only; the value is stored but never read back (F-0104) (L0116)" },
    { 0x0C4, CXD90045_F292_ZERO,
      "kernel clk-init write/read pair; read returns 0 (F-0104) (L0116)" },
};

/*
 * L0128b: with ddrb-control on by default the UPM/DFS chain (E0650) writes
 * these three clock/reset-group words; write-only in the captured boot
 * (F-0128).  Each value is the one write from the L0128b boot log.
 */
static const Cxd90045F292Rule cxd90045_f290e_rules[] = {
    { 0x004, CXD90045_F292_ZERO,
      "write-only in the captured L0128 boot (one write 0); read returns 0, the catch-all value (L0128b)" },
    { 0x008, CXD90045_F292_ZERO,
      "write-only in the captured L0128 boot (one write 0); read returns 0, the catch-all value (L0128b)" },
    { 0x210, CXD90045_F292_ZERO,
      "write-only in the captured L0128 boot (one write 0); read returns 0, the catch-all value (L0128b)" },
};

/*
 * L0118: four clock/reset-group pages next to the f2a_clk siblings
 * (0xF2A01000..0xF2A30000, f2a_bases[] below, which reads back written values
 * and is NOT extended).  F-0107 names 0xF2A00000 and 0xF2A10000 as the
 * group's offset-0 pages; 0xF2A20000 and 0xF2A32000 are added from the
 * baseline unmodelled list only.  All four are ZERO-only windows: every row
 * reads 0, the catch-all value, and writes are stored but never read back.
 * F-0107 classifies +0x004/+0x008/+0x024/+0x028 as read-modify-write (RF);
 * RF is deferred until their read-back values are captured, so these rows are
 * ZERO.  Write-only rows also answer an (unobserved) read with 0 instead of
 * logging it.  Unruled offsets still log as unmodelled.
 */
static const Cxd90045F292Rule cxd90045_f2a0_rules[] = {
    { 0x008, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
    { 0x024, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
    { 0x028, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
    { 0x0A4, CXD90045_F292_ZERO,
      "write-only; the value is stored but never read back (F-0107) (L0118)" },
};

static const Cxd90045F292Rule cxd90045_f2a1_rules[] = {
    { 0x004, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
    { 0x008, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
    { 0x024, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
    { 0x028, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
};

static const Cxd90045F292Rule cxd90045_f2a2_rules[] = {
    { 0x024, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
    { 0x028, CXD90045_F292_ZERO,
      "read/write pair; read returns 0, the catch-all value (F-0107) (L0118)" },
};

static const Cxd90045F292Rule cxd90045_f2a3_rules[] = {
    { 0x030, CXD90045_F292_ZERO,
      "write-only; the value is stored but never read back (F-0107) (L0118)" },
    { 0x1A0, CXD90045_F292_ZERO,
      "write-only; the value is stored but never read back (F-0107) (L0118)" },
};

/*
 * L0122: six unmapped pages, ZERO-only windows (F-0115: no static owner,
 * contract NEEDS-CAPTURE).  Each row is a baseline pair the catch-all
 * answered with 0, so ZERO keeps the final state.  Reads return 0, the
 * catch-all value; the registers' real contract is uncaptured, and unruled
 * offsets in these pages still log as unmodelled.
 *
 * L0122 keeps only the write-only pages of L0120 (F-0120): the read pages
 * 0xF2932000 and 0xF35D0000 are left unmodelled.
 */
static const Cxd90045F292Rule cxd90045_f2931_rules[] = {
    { 0x100, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
    { 0x104, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
    { 0x12C, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
    { 0x130, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
};

static const Cxd90045F292Rule cxd90045_f3203_rules[] = {
    { 0x384, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
    { 0x904, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
};

static const Cxd90045F292Rule cxd90045_f3212_rules[] = {
    { 0x05C, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
    { 0x068, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
    { 0x06C, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
};

static const Cxd90045F292Rule cxd90045_f3215_rules[] = {
    { 0xB00, CXD90045_F292_ZERO,
      "write-only in the baseline; read returns 0, the catch-all value (F-0115) (L0122)" },
};

typedef struct Cxd90045F292 {
    MemoryRegion mmio;
    const Cxd90045F292Rule *rules;
    size_t nrules;
    uint32_t *regs;      /* one word per 4 bytes of the mapped window */
    hwaddr base;
    uint64_t size;
    const char *name;
    uint8_t *written;    /* idt-reg-readback: one flag per word, else NULL */
    uint32_t mig_nregs;  /* migration: number of words in regs */
    uint32_t mig_nwritten; /* migration: bytes in written (0 when NULL) */
} Cxd90045F292;

static const Cxd90045F292Rule *cxd90045_f292_rule(const Cxd90045F292 *s,
                                                  uint32_t off)
{
    size_t i;

    for (i = 0; i < s->nrules; i++) {
        if (s->rules[i].off == off) {
            return &s->rules[i];
        }
    }
    return NULL;
}

static void cxd90045_f292_log_unlisted(const Cxd90045F292 *s, bool write,
                                       hwaddr off, unsigned size, uint64_t v)
{
    uint64_t o = (s->base + off) - CXD90045_F292_UNMODELLED_BASE;

    if (write) {
        qemu_log_mask(LOG_UNIMP, "%s.unmodelled: unimplemented device write "
                      "(size %u, offset 0x%" PRIx64 ", value 0x%" PRIx64 ")\n",
                      s->name, size, o, v);
    } else {
        qemu_log_mask(LOG_UNIMP, "%s.unmodelled: unimplemented device read "
                      "(size %u, offset 0x%" PRIx64 ")\n",
                      s->name, size, o);
    }
}

static uint64_t cxd90045_f292_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045F292 *s = opaque;
    hwaddr w = off & ~3ULL;
    const Cxd90045F292Rule *r = cxd90045_f292_rule(s, w);
    uint32_t v = 0;

    if (!r) {
        cxd90045_f292_log_unlisted(s, false, off, size, 0);
    } else if (r->kind == CXD90045_F292_RF) {
        v = s->regs[w >> 2];
    } else if (r->kind == CXD90045_F292_CONST) {
        v = r->value;
    } else if (r->kind == CXD90045_F292_ZERO && s->written &&
               s->written[w >> 2]) {
        /* idt-reg-readback: a ZERO word the guest wrote reads back. */
        v = s->regs[w >> 2];
    }
    /* ZERO and unlisted offsets read 0, as the certified catch-all did. */
    v >>= (off & 3) * 8;
    if (size < 4) {
        v &= (1u << (size * 8)) - 1;
    }
    return v;
}

static void cxd90045_f292_write(void *opaque, hwaddr off, uint64_t v,
                                unsigned size)
{
    Cxd90045F292 *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t mask = size >= 4 ? 0xffffffffu : ((1u << (size * 8)) - 1) << sh;
    uint32_t old = s->regs[w >> 2];

    if (!cxd90045_f292_rule(s, w)) {
        cxd90045_f292_log_unlisted(s, true, off, size, v);
    }
    s->regs[w >> 2] = (old & ~mask) | (((uint32_t)v << sh) & mask);
    if (s->written) {
        s->written[w >> 2] = 1;
    }
    /*
     * L0179 DECLARED ASSUMPTION (no hardware capture): the av-cam stop-and-
     * wait sequence writes 0 to +0x100 and then polls +0x110 for 0
     * (CPU2 loop 0x637881D2).  A 4-byte write of 0 to +0x100 clears the
     * stored +0x110 value so that wait can exit.  Only the cxd90045.f304
     * window is affected; writes to +0x110 still read back.
     */
    if (s->base == 0xF3040000ULL && w == 0x100 && size == 4 && v == 0) {
        s->regs[0x110 >> 2] = 0;
    }
}

static const MemoryRegionOps cxd90045_f292_ops = {
    .read = cxd90045_f292_read,
    .write = cxd90045_f292_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * Snapshot state: the stored words of every rule window (RF reads them back) and, when
 * idt-reg-readback allocated it, the per-word "written" flags. Without this a loadvm
 * restored the guest RAM but left these words 0 (E0797: av-cam's 0xF30317C4 read-back
 * faulted again after resuming a snapshot taken on the shooting screen).
 */
static bool cxd90045_f292_written_needed(void *opaque)
{
    Cxd90045F292 *s = opaque;

    return s->written != NULL;
}

static int cxd90045_f292_pre_save(void *opaque)
{
    Cxd90045F292 *s = opaque;

    s->mig_nwritten = s->written ? s->mig_nregs : 0;
    return 0;
}

static const VMStateDescription vmstate_cxd90045_f292_written = {
    .name = "cxd90045-f292/written",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxd90045_f292_written_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mig_nwritten, Cxd90045F292),
        VMSTATE_VBUFFER_ALLOC_UINT32(written, Cxd90045F292, 0, NULL,
                                     mig_nwritten),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_cxd90045_f292 = {
    .name = "cxd90045-f292",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = cxd90045_f292_pre_save,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(mig_nregs, Cxd90045F292),
        VMSTATE_VARRAY_UINT32(regs, Cxd90045F292, mig_nregs, 0,
                              vmstate_info_uint32, uint32_t),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxd90045_f292_written,
        NULL
    }
};

static Cxd90045F292 *cxd90045_f292_create(MemoryRegion *sysmem, hwaddr base,
                                           uint64_t size, const char *name,
                                           const Cxd90045F292Rule *rules,
                                           size_t nrules)
{
    Cxd90045F292 *s = g_new0(Cxd90045F292, 1);

    s->base = base;
    s->size = size;
    s->name = name;
    s->rules = rules;
    s->nrules = nrules;
    s->regs = g_new0(uint32_t, size / sizeof(uint32_t));
    s->mig_nregs = (uint32_t)(size / sizeof(uint32_t));
    memory_region_init_io(&s->mmio, NULL, &cxd90045_f292_ops, s, name, size);
    memory_region_add_subregion_overlap(sysmem, base, &s->mmio, -600);
    /* Instance ids follow creation order: two windows share 0xF2931000. */
    vmstate_register(NULL, VMSTATE_INSTANCE_ID_ANY, &vmstate_cxd90045_f292, s);
    return s;
}

/*
 * Remaining E0705 / main scored-boot peripheral rule tables (-600, above
 * cxd90045.unmodelled -1000; unruled offsets still log as <name>.unmodelled).
 */
static const Cxd90045F292Rule cxd90045_emmc0_vendor_rules[] = {
    { 0x000, CXD90045_F292_ZERO, "emmc.ko VR_RESET +0x100 write 0x7" },
    { 0x008, CXD90045_F292_RF,   "emmc.ko VR_CLK_CTRL +0x108 RMW" },
    { 0x00C, CXD90045_F292_ZERO, "emmc.ko VR_STAT +0x10C read 0 ready" },
    { 0x024, CXD90045_F292_RF,   "emmc.ko VR_TIMING +0x124 RMW" },
    { 0x058, CXD90045_F292_RF,   "emmc.ko VR_HS200_DLL +0x158 RMW" },
    { 0x104, CXD90045_F292_RF,   "emmc.ko BCTL +0x204 RMW" },
    { 0x108, CXD90045_F292_ZERO, "emmc.ko BRST +0x208 reset pulse 0x7" },
    { 0x144, CXD90045_F292_RF,   "emmc.ko B_AXI +0x244 RMW 0x8000" },
    { 0x3FC, CXD90045_F292_RF,   "emmc.ko VR_LOCK +0x4FC RMW" },
};

static const Cxd90045F292Rule cxd90045_spi0_rules[] = {
    { 0x000, CXD90045_F292_ZERO, "av-cam spi0 SPICR0 0x63a6bf8e write 0x40" },
};

static const Cxd90045F292Rule cxd90045_sircs_rules[] = {
    { 0x000, CXD90045_F292_ZERO, "sircs.ko SIRCS_CTRL +0x00 write 0x654C" },
    { 0x008, CXD90045_F292_ZERO, "sircs.ko SIRCS_MODE +0x08 write 0x12" },
    { 0x01C, CXD90045_F292_ZERO, "sircs.ko SIRCS_INT +0x1C write 0x1" },
    { 0x020, CXD90045_F292_ZERO, "sircs.ko SIRCS_RX_EN +0x20 write 0xA01" },
};

static const Cxd90045F292Rule cxd90045_combophy_rx_rules[] = {
    { 0x100, CXD90045_F292_ZERO, "av-cam ComboPHY LANE_MODE +0x100" },
    { 0x104, CXD90045_F292_ZERO, "av-cam ComboPHY LANE_STOP +0x104" },
    { 0x12C, CXD90045_F292_ZERO, "av-cam ComboPHY RX_CAL_CFG +0x12C" },
    { 0x130, CXD90045_F292_ZERO, "av-cam ComboPHY RX_RST_CTRL +0x130" },
};

static const Cxd90045F292Rule cxd90045_combophy_mon_rules[] = {
    { 0x0C0, CXD90045_F292_ZERO, "av-cam link monitor ERR_STAT +0xC0 (0=ok)" },
    { 0x0C8, CXD90045_F292_ZERO, "av-cam link monitor ERR_MASK +0xC8" },
};

static const Cxd90045F292Rule cxd90045_pbl_aic0_rules[] = {
    { 0x000, CXD90045_F292_RF, "av-cam PBL AIC0 CTRL +0x00" },
    { 0x004, CXD90045_F292_RF, "av-cam PBL AIC0 DICARB +0x04" },
    { 0x008, CXD90045_F292_RF, "av-cam PBL AIC0 EICARB +0x08" },
    { 0x00C, CXD90045_F292_RF, "av-cam PBL AIC0 MASK +0x0C" },
    { 0x010, CXD90045_F292_RF, "av-cam PBL AIC0 DIC0_VMC +0x10" },
    { 0x014, CXD90045_F292_RF, "av-cam PBL AIC0 DIC1_VMC +0x14" },
    { 0x018, CXD90045_F292_RF, "av-cam PBL AIC0 EIC0_VMC +0x18" },
    { 0x01C, CXD90045_F292_RF, "av-cam PBL AIC0 EIC1_VMC +0x1C" },
};

static const Cxd90045F292Rule cxd90045_cal_nor_rules[] = {
    { 0x000, CXD90045_F292_ZERO, "av-cam 0xF6000000 calibration header [0..3]" },
    { 0x004, CXD90045_F292_ZERO, "av-cam 0xF6000004 calibration header [4..7]" },
    { 0x008, CXD90045_F292_ZERO, "av-cam 0xF6000008 calibration header [8..11]" },
    { 0x00C, CXD90045_F292_ZERO, "av-cam 0xF600000C calibration header [12..15]" },
    { 0x010, CXD90045_F292_ZERO, "av-cam 0xF6000010 calibration header [16]" },
};

/*
 * GP-DMAC Unit 1 at 0xF0103000 (av-cam 0x63a68c42..0x63a693cd, twin of Unit 0
 * at 0xF0102000): models IRQ_CLR (+0x08 W1C), IRQ_EN (+0x10), DMA_EN (+0x30),
 * ARB_MASK (+0x34), and Ch0/Ch3/Ch4 CFG/CTRL (+0x10C/+0x110, +0x16C/+0x170,
 * +0x18C/+0x190 with self-clearing BIT(0) start and BIT(18) busy == 0).
 * Unlisted offsets still log as cxd90045.gpdmac1.unmodelled.
 */
typedef struct Cxd90045GpDmac1 {
    MemoryRegion mmio;
    uint32_t regs[0x1000 >> 2];
    bool still_capture;
} Cxd90045GpDmac1;

static Cxd90045GpDmac1 *sony_a6400_gpdmac1;

bool cxd90045_gpdmac1_consume_pbl_lli(uint64_t resizer_base, uint32_t *out_lli)
{
    if (!sony_a6400_gpdmac1 || !out_lli) {
        return false;
    }
    for (unsigned ch = 0; ch < 8; ch++) {
        hwaddr off = 0x100 + 0x20 * ch;
        uint32_t dst = sony_a6400_gpdmac1->regs[(off + 0x04) >> 2];
        uint32_t lli = sony_a6400_gpdmac1->regs[(off + 0x08) >> 2];
        if (dst == (uint32_t)(resizer_base + 0x0044ULL) &&
            lli >= 0x04000000u && lli < 0x40000000u) {
            *out_lli = lli;
            sony_a6400_gpdmac1->regs[(off + 0x08) >> 2] = 0;
            return true;
        }
    }
    return false;
}

static bool cxd90045_gpdmac1_known(const Cxd90045GpDmac1 *s, hwaddr off)
{
    if (off >= 0x100 && off < 0x200) {
        if (s->still_capture && (off & 0x1c) <= 0x10) {
            return true;
        }
        if ((off & 0x1c) <= 0x08) {
            return true;
        }
    }
    switch (off) {
    case 0x008:
    case 0x010:
    case 0x030:
    case 0x034:
    case 0x10C:
    case 0x110:
    case 0x16C:
    case 0x170:
    case 0x18C:
    case 0x190:
        return true;
    default:
        return false;
    }
}

static bool cxd90045_gpdmac1_is_cfg(const Cxd90045GpDmac1 *s, hwaddr w)
{
    if (s->still_capture && w >= 0x100 && w < 0x200 &&
        (w & 0x1c) == 0x10) {
        return true;
    }
    return w == 0x110 || w == 0x170 || w == 0x190;
}

static uint64_t cxd90045_gpdmac1_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045GpDmac1 *s = opaque;
    hwaddr w = off & ~3ULL;

    (void)size;
    if (!cxd90045_gpdmac1_known(s, w) || w == 0x008) {
        uint64_t o = (0xF0103000ULL + off) - CXD90045_F292_UNMODELLED_BASE;
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.gpdmac1.unmodelled: unimplemented device read "
                      "(size %u, offset 0x%" PRIx64 ")\n", size, o);
        return 0;
    }
    uint32_t v = s->regs[w >> 2];
    if (cxd90045_gpdmac1_is_cfg(s, w)) {
        v &= ~((1U << 18) | 1U); /* busy == 0, start self-cleared */
    }
    return v;
}

static void cxd90045_gpdmac1_write(void *opaque, hwaddr off, uint64_t v,
                                   unsigned size)
{
    Cxd90045GpDmac1 *s = opaque;
    hwaddr w = off & ~3ULL;

    if (!cxd90045_gpdmac1_known(s, w)) {
        uint64_t o = (0xF0103000ULL + off) - CXD90045_F292_UNMODELLED_BASE;
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.gpdmac1.unmodelled: unimplemented device write "
                      "(size %u, offset 0x%" PRIx64 ", value 0x%" PRIx64 ")\n",
                      size, o, v);
        return;
    }
    if (w == 0x008) {
        s->regs[0x004 >> 2] &= ~(uint32_t)v; /* W1C IRQ status */
        return;
    }
    s->regs[w >> 2] = (uint32_t)v;
    if (cxd90045_gpdmac1_is_cfg(s, w) && (v & 1U)) {
        s->regs[w >> 2] &= ~1U;
    }
}

static const MemoryRegionOps cxd90045_gpdmac1_ops = {
    .read = cxd90045_gpdmac1_read,
    .write = cxd90045_gpdmac1_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

/*
 * Verified hardware clock/reset, ZMA0/RC0 PBL IP, and SoC reset / PMIC power-off
 * models (clkrst-model=on, pmic-reset=on).
 *
 * 1. Universal CXD90045 0x10-stride clock/reset triplet bank (clkrst3 0xF2900000
 *    and f2a0..f2a3 0xF2A00000..0xF2A32000):
 *      slot + 0x0: STAT / VAL (R: state, W: state = v)
 *      slot + 0x4: SET (W1S: state |= v, R: state)
 *      slot + 0x8: CLR (W1C: state &= ~v, R: 0)
 *      slot + 0xC: AUX (R/W latch)
 */
static bool sony_a6400_clkrst_model;
static bool sony_a6400_pmic_reset;
static bool sony_a6400_remote_suspend_bypass;
static bool sony_a6400_still_capture;
static bool sony_a6400_movie_codec_hle;
static bool sony_a6400_movie_60p_clock;

/*
 * Active 0xF3030000 IDT/RCRAW compressor/decompressor (still-capture=on,
 * mapped at -450 above cxd90045.f303 -600, wired to GIC IRQ 88):
 *   - +0x00C SA_SEND_A bit 0: executes +0x110 mailbox command:
 *       0x00040000 Init          -> reply +0x120 = 0x00040000
 *       0x00060000/1 CompressRaw -> writes 16B Sony cRAW2 blocks + +0x13F0 len
 *       0x00050004 DecompressRaw -> unpacks cRAW2 blocks, reply 0x00050000
 *   - +0x100 clear, +0x104 factor (W1C), +0x108 mask -> GIC IRQ 88
 */
static const hwaddr rcraw_idt_bank_base[7] = {
    0x0100, 0x0140, 0x0200, 0x0300, 0x0400, 0x0500, 0x0600,
};

typedef struct Cxd90045RcrawIdtState {
    MemoryRegion mr;
    qemu_irq irqs[7]; /* GIC IRQs 88..94 */
    QEMUTimer *ch_timer;
    uint32_t regs[0x10000 >> 2];
    uint32_t factor[7];
    uint32_t mask[7];
    uint32_t pending_ch_mask;
} Cxd90045RcrawIdtState;

static void cxd90045_rcraw_idt_update_irq(Cxd90045RcrawIdtState *s)
{
    for (unsigned i = 0; i < 7; i++) {
        if (s->irqs[i]) {
            qemu_set_irq(s->irqs[i], (s->factor[i] & s->mask[i]) != 0);
        }
    }
}

static bool rcraw_pa_valid(uint32_t pa, size_t len)
{
    if (pa >= 0x04000000u && (uint64_t)pa + len <= 0x40000000ULL) {
        return true;
    }
    if (pa >= CXD90045_RAM1_BASE &&
        (uint64_t)pa + len <= CXD90045_RAM1_BASE + sony_active_ram1_size()) {
        return true;
    }
    return false;
}

static bool cxd90045_rcraw_idt_fill_opd_result(uint32_t out_pa)
{
    if (!rcraw_pa_valid(out_pa, 0x1000)) {
        return false;
    }

    uint8_t buf[0x1000] = {0};
    for (unsigned i = 0; i < 99; i++) {
        uint8_t *cell = buf + i * 12;
        stw_le_p(cell + 0, 64u);
        stw_le_p(cell + 2, 64u);
        stl_le_p(cell + 4, 64u * 0x0800u);
        stl_le_p(cell + 8, 64u * 0x0800u);

        stw_le_p(buf + 0x538 + i * 2, 0x0800u);
        stl_le_p(buf + 0x600 + i * 4, 0x0800u);

        uint8_t *s16 = buf + 0x78C + i * 16;
        stw_le_p(s16 + 0, 0x0800u);
        stl_le_p(s16 + 4, 0x0400u);
        stl_le_p(s16 + 8, 64u);
        stl_le_p(s16 + 12, 0x0400u);

        uint8_t *p2 = buf + 0xDBC + i * 4;
        stw_le_p(p2 + 0, 0x0800u);
        stw_le_p(p2 + 2, 0x0800u);
    }
    return address_space_write(&address_space_memory, out_pa,
                               MEMTXATTRS_UNSPECIFIED, buf,
                               sizeof(buf)) == MEMTX_OK;
}

static void cxd90045_rcraw_idt_fire_ch(Cxd90045RcrawIdtState *s, uint32_t ch)
{
    s->regs[0x000C >> 2] &= ~(ch & ((1u << 2) | (1u << 3) | (1u << 4)));
    qemu_log_mask(LOG_UNIMP, "cxd90045.rcraw-idt: ch_cb fire ch=0x%x\n", ch);
    /* +0x00C bit 2 -> bank 3 (+0x300, IRQ 91); bit 3 -> bank 4 (IRQ 92); bit 4 -> bank 5 (IRQ 93) */
    if (ch & (1u << 2)) {
        uint32_t cap_out = s->regs[0x155C >> 2];
        uint32_t ee_out = s->regs[0x109C >> 2];
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.rcraw-idt: idtsa ch2 in=0x%08x cap_out=0x%08x ee_out=0x%08x\n",
                      s->regs[0x1558 >> 2], cap_out, ee_out);
        if (cxd90045_rcraw_idt_fill_opd_result(cap_out)) {
            s->regs[0x1578 >> 2] = 0x1000u;
        }
        if (ee_out != cap_out && cxd90045_rcraw_idt_fill_opd_result(ee_out)) {
            s->regs[0x10B8 >> 2] = 0x1000u;
        }
        s->factor[3] |= 0x01u;
    }
    if (ch & (1u << 3)) {
        s->factor[4] |= 0x01u;
    }
    if (ch & (1u << 4)) {
        s->factor[5] |= 0x01u;
    }
    uint32_t fdt_slots = (ch >> 8) & 0xFu;
    if (fdt_slots) {
        s->factor[1] |= fdt_slots;
    }
    cxd90045_rcraw_idt_update_irq(s);
}

static void cxd90045_rcraw_idt_ch_cb(void *opaque)
{
    Cxd90045RcrawIdtState *s = opaque;
    uint32_t ch = s->pending_ch_mask;

    s->pending_ch_mask = 0;
    cxd90045_rcraw_idt_fire_ch(s, ch);
}

static void cxd90045_rcraw_idt_exec(Cxd90045RcrawIdtState *s)
{
    uint32_t cmd = s->regs[0x110 >> 2];

    if (cmd == 0x00040000u) {
        s->regs[0x120 >> 2] = 0x00040000u;
        s->factor[0] |= 0x01u;
    } else if (cmd == 0x00040001u) {
        s->regs[0x120 >> 2] = 0x00040001u;
        s->factor[0] |= 0x02u;
    } else if ((cmd & 0xFFFFFFFEu) == 0x00060000u) {
        uint32_t dst_pa = s->regs[0x1180 >> 2];
        if (!rcraw_pa_valid(dst_pa, 1)) {
            dst_pa = s->regs[0x1164 >> 2];
        }
        uint32_t w_px = 6000, h_ln = 4000;
        size_t total_bytes = (size_t)w_px * h_ln; /* 1 byte/px in ARW 2.3 cRAW2 */
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.rcraw-idt: exec cmd=0x%08x dst=0x%08x bytes=%zu\n",
                      cmd, dst_pa, total_bytes);
        if (!rcraw_pa_valid(dst_pa, total_bytes)) {
            qemu_log_mask(LOG_GUEST_ERROR,
                          "cxd90045.rcraw-idt: invalid cRAW2 dst=0x%08x bytes=%zu\n",
                          dst_pa, total_bytes);
            s->regs[0x13F0 >> 2] = 0;
            return;
        }
        /*
         * Neither the ILCE-6400 2.00 nor the ILCE-7RM4A 1.13 RAW+JPEG capture
         * issues this command (E0822: their ARW strip is the FE AIF cRAW2
         * buffer); kept for its qtest contract.  Rows are 6000 bytes; the
         * last 16 bytes of a row (half of a 32-pixel block pair) stay zero.
         */
        g_autofree uint8_t *rows = g_malloc0(2 * (size_t)w_px);
        cxd90045_craw2_encode_bars_row(rows, w_px & ~31u, w_px, 0);
        cxd90045_craw2_encode_bars_row(rows + w_px, w_px & ~31u, w_px, 1);
        for (uint32_t y = 0; y < h_ln; y++) {
            const uint8_t *crow = rows + (y & 1) * (size_t)w_px;
            hwaddr row_pa = (hwaddr)dst_pa + (uint64_t)y * w_px;
            MemTxResult res = address_space_write(&address_space_memory,
                                                  row_pa,
                                                  MEMTXATTRS_UNSPECIFIED,
                                                  crow, w_px);
            if (res != MEMTX_OK) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "cxd90045.rcraw-idt: cRAW2 write failed row=%u pa=0x%"
                              HWADDR_PRIx " res=%d\n",
                              y, row_pa, res);
                s->regs[0x13F0 >> 2] = 0;
                return;
            }
        }
        s->regs[0x13F0 >> 2] = (uint32_t)total_bytes;
        s->regs[0x120 >> 2] = cmd & ~0xF0u;
        s->factor[0] |= 0x01u;
    } else if ((cmd & 0xFFFF00FFu) == 0x00050003u) {
        s->regs[0x120 >> 2] = cmd & ~0xF0u;
        s->factor[0] |= 0x03u;
        uint32_t slots = (s->regs[0x13F0 >> 2] ? 1u : 0u) |
                         (s->regs[0x13F4 >> 2] ? 2u : 0u);
        if (slots) {
            s->pending_ch_mask |= (slots << 8);
            timer_mod(s->ch_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500 * SCALE_US);
        }
    } else if (cmd == 0x00050004u) {
        s->regs[0x120 >> 2] = 0x00050004u;
        s->factor[0] |= 0x04u;
        if (s->regs[0x13F8 >> 2] != 0) {
            s->pending_ch_mask |= (0x4u << 8);
            timer_mod(s->ch_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500 * SCALE_US);
        }
    } else if ((cmd & 0xFFFF00FFu) == 0x00060007u) {
        s->regs[0x120 >> 2] = cmd & ~0xF0u;
        s->factor[0] |= 0x06u;
        if (s->regs[0x13FC >> 2] != 0) {
            s->pending_ch_mask |= (0x8u << 8);
            timer_mod(s->ch_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500 * SCALE_US);
        }
    } else if (cmd == 0x00070009u) {
        s->regs[0x120 >> 2] = 0x00070009u;
        s->factor[0] |= 0x07u;
    } else if (cmd == 0x0007000Au) {
        s->regs[0x120 >> 2] = 0x0007000Au;
        s->factor[0] |= 0x08u;
    } else if (cmd == 0x0007000Cu) {
        s->regs[0x120 >> 2] = 0x0007000Cu;
        s->factor[0] |= 0x0Au;
    } else {
        /* Preserve E0702 non-still OPD/TOP baseline without spurious IRQ 88 */
        return;
    }
    cxd90045_rcraw_idt_update_irq(s);
}

static int rcraw_idt_bank_for_off(hwaddr w, hwaddr *reg_off)
{
    for (unsigned i = 0; i < 7; i++) {
        hwaddr b = rcraw_idt_bank_base[i];
        if (w >= b && w < b + 0x0C) {
            *reg_off = w - b;
            return (int)i;
        }
    }
    return -1;
}

static uint64_t cxd90045_rcraw_idt_read(void *opaque, hwaddr off, unsigned sz)
{
    Cxd90045RcrawIdtState *s = opaque;
    hwaddr w = off & ~3ULL;
    hwaddr breg = 0;
    uint32_t v = 0;

    int bank = rcraw_idt_bank_for_off(w, &breg);
    if (bank >= 0) {
        if (breg == 0x04) {
            v = s->factor[bank];
        } else if (breg == 0x08) {
            v = s->mask[bank];
        } else {
            v = 0;
        }
        return (v >> ((off & 3) * 8)) &
               (sz >= 4 ? 0xFFFFFFFFU : ((1U << (sz * 8)) - 1));
    }

    if (w >= 0x1000 && w < 0x2000) {
        v = s->regs[w >> 2];
    } else {
        switch (w) {
        case 0x0004:
        case 0x000C:
        case 0x0110:
        case 0x0120:
        case 0x0128:
        case 0x0150:
        case 0x0164:
            v = s->regs[w >> 2];
            break;
        default:
            /* Self-clearing reset/trigger/status words (E0702 ZERO contract) */
            v = 0;
            break;
        }
    }
    return (v >> ((off & 3) * 8)) & (sz >= 4 ? 0xFFFFFFFFU : ((1U << (sz * 8)) - 1));
}

static void cxd90045_rcraw_idt_write(void *opaque, hwaddr off, uint64_t val,
                                     unsigned sz)
{
    Cxd90045RcrawIdtState *s = opaque;
    hwaddr w = off & ~3ULL;
    hwaddr breg = 0;
    unsigned sh = (off & 3) * 8;
    uint32_t m = sz >= 4 ? 0xFFFFFFFFU : ((1U << (sz * 8)) - 1) << sh;
    uint32_t wv = ((uint32_t)val << sh) & m;

    if (w == 0x0100) {
        s->factor[0] &= ~wv;
        cxd90045_rcraw_idt_update_irq(s);
        return;
    }
    int bank = rcraw_idt_bank_for_off(w, &breg);
    if (bank >= 0 && (breg == 0x04 || breg == 0x08)) {
        if (breg == 0x04) {
            s->factor[bank] &= ~wv;
        } else {
            uint32_t v = (s->mask[bank] & ~m) | wv;
            s->mask[bank] = v;
            qemu_log_mask(LOG_UNIMP,
                          "cxd90045.rcraw-idt: bank%d mask = 0x%08x (reg00C=0x%08x)\n",
                          bank, v, s->regs[0x000C >> 2]);
            if (v != 0 && bank >= 3 && bank <= 5 &&
                (s->regs[0x000C >> 2] & (1u << (bank - 1)))) {
                cxd90045_rcraw_idt_fire_ch(s, 1u << (bank - 1));
                return;
            }
        }
        cxd90045_rcraw_idt_update_irq(s);
        return;
    }
    uint32_t v = wv;
    if ((w >> 2) < ARRAY_SIZE(s->regs)) {
        v = (s->regs[w >> 2] & ~m) | wv;
        s->regs[w >> 2] = v;
    }
    if (w == 0x0110) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.rcraw-idt: wr +0x110 cmd = 0x%08x\n", v);
    }
    if (w == 0x000C) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.rcraw-idt: wr +0x00C = 0x%08x (m3=0x%x m4=0x%x m5=0x%x)\n",
                      wv, s->mask[3], s->mask[4], s->mask[5]);
        if (wv & 1u) {
            cxd90045_rcraw_idt_exec(s);
        }
        if (wv & (1u << 16)) {
            uint32_t cmd_b = s->regs[0x150 >> 2];
            if (cmd_b == 0x00050005u) {
                s->regs[0x164 >> 2] = 0x00050005u;
                s->factor[0] |= 0x05u;
                cxd90045_rcraw_idt_update_irq(s);
            }
        }
        uint32_t trig = 0;
        if ((wv & (1u << 2)) && s->mask[3]) {
            trig |= (1u << 2);
        }
        if ((wv & (1u << 3)) && s->mask[4]) {
            trig |= (1u << 3);
        }
        if ((wv & (1u << 4)) && s->mask[5]) {
            trig |= (1u << 4);
        }
        if (trig) {
            cxd90045_rcraw_idt_fire_ch(s, trig);
        }
    }
}

static const MemoryRegionOps cxd90045_rcraw_idt_ops = {
    .read = cxd90045_rcraw_idt_read,
    .write = cxd90045_rcraw_idt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_rcraw_idt_reset(void *opaque)
{
    Cxd90045RcrawIdtState *s = opaque;

    timer_del(s->ch_timer);
    memset(s->regs, 0, sizeof(s->regs));
    memset(s->factor, 0, sizeof(s->factor));
    memset(s->mask, 0, sizeof(s->mask));
    s->pending_ch_mask = 0;
    cxd90045_rcraw_idt_update_irq(s);
}

static const VMStateDescription vmstate_cxd_rcraw_idt = {
    .name = "cxd90045-rcraw-idt",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Cxd90045RcrawIdtState, 0x10000 >> 2),
        VMSTATE_UINT32_ARRAY(factor, Cxd90045RcrawIdtState, 7),
        VMSTATE_UINT32_ARRAY(mask, Cxd90045RcrawIdtState, 7),
        VMSTATE_UINT32(pending_ch_mask, Cxd90045RcrawIdtState),
        VMSTATE_TIMER_PTR(ch_timer, Cxd90045RcrawIdtState),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * Stateful PRC (0xF3040000..0xF30402FF, opt-in when clkrst-model=on,
 * priority -450 above cxd90045.f304 -600).
 * av-cam.bin PRC stop (0x637794a0) writes 0 to +0x100 (PRC_EN) and polls
 * +0x110 (PRC_RUN) == 0 via 0x63cd5f14 -> 0x637796bc. Under the static L0108
 * RF rule on +0x110, writing 0 to +0x100 never cleared +0x110, stalling
 * EE_STOP (0x010e) on CPU#2/#3.
 */
typedef struct Cxd90045Prc {
    MemoryRegion mr;
    qemu_irq irq;
    QEMUTimer *done_timer;
    uint32_t irq_status;
    uint32_t irq_enable;
    uint32_t enabled;
    uint32_t cfg_108;
    uint32_t run_110;
    uint32_t cfg_120;
    uint32_t reg_200;
    uint32_t reg_284;
    uint32_t reg_288;
} Cxd90045Prc;

static void cxd90045_prc_update_irq(Cxd90045Prc *s)
{
    if (s->irq) {
        qemu_set_irq(s->irq, (s->irq_status & s->irq_enable) != 0);
    }
}

static void cxd90045_prc_done_cb(void *opaque)
{
    Cxd90045Prc *s = opaque;

    s->run_110 &= ~1u;
    if (s->enabled) {
        s->irq_status |= 0x2u;
    }
    cxd90045_prc_update_irq(s);
}

static void cxd90045_prc_reset(void *opaque)
{
    Cxd90045Prc *s = opaque;

    if (s->done_timer) {
        timer_del(s->done_timer);
    }
    s->irq_status = 0;
    s->irq_enable = 0;
    s->enabled = 0;
    s->cfg_108 = 0;
    s->run_110 = 0;
    s->cfg_120 = 0;
    s->reg_200 = 0;
    s->reg_284 = 0;
    s->reg_288 = 0;
    if (s->irq) {
        qemu_irq_lower(s->irq);
    }
}

static uint64_t cxd90045_prc_read(void *opaque, hwaddr offset, unsigned size)
{
    Cxd90045Prc *s = opaque;

    switch (offset) {
    case 0x000:
    case 0x100: /* L0108 Z0.0100_reads_zero */
    case 0x11C:
    case 0x124:
    case 0x128:
    case 0x12C:
    case 0x130:
    case 0x134:
    case 0x138:
    case 0x13C:
        return 0;
    case 0x004:
        return s->irq_status & 0xFu;
    case 0x008:
        return s->irq_enable & 0xFu;
    case 0x108:
        return s->cfg_108;
    case 0x110:
        return s->run_110;
    case 0x120:
        return s->cfg_120;
    case 0x200:
        return s->reg_200;
    case 0x284:
        return s->reg_284;
    case 0x288:
        return s->reg_288;
    default:
        qemu_log_mask(LOG_UNIMP, "cxd90045.prc: unmodelled read at +0x%"
                      HWADDR_PRIx "\n", offset);
        return 0;
    }
}

static void cxd90045_prc_write(void *opaque, hwaddr offset, uint64_t value,
                               unsigned size)
{
    Cxd90045Prc *s = opaque;
    uint32_t v = (uint32_t)value;

    switch (offset) {
    case 0x000:
        if (v & 0xFu) {
            s->irq_status |= (v & 0xFu);
            cxd90045_prc_update_irq(s);
        }
        return;
    case 0x004:
        s->irq_status &= ~(v & 0xFu);
        cxd90045_prc_update_irq(s);
        return;
    case 0x008:
        s->irq_enable = v & 0xFu;
        cxd90045_prc_update_irq(s);
        return;
    case 0x11C:
    case 0x124:
    case 0x128:
    case 0x12C:
    case 0x130:
    case 0x134:
    case 0x138:
    case 0x13C:
        return;
    case 0x100:
        s->enabled = v & 1u;
        if (!s->enabled) {
            if (s->done_timer) {
                timer_del(s->done_timer);
            }
            s->run_110 &= ~1u;
        }
        return;
    case 0x108:
        s->cfg_108 = v;
        return;
    case 0x110:
        s->run_110 = v;
        if (s->enabled && (v & 1u)) {
            if (s->done_timer) {
                timer_mod(s->done_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          200 * SCALE_US);
            }
        } else if (s->done_timer) {
            timer_del(s->done_timer);
        }
        return;
    case 0x120:
        s->cfg_120 = v;
        return;
    case 0x200:
        s->reg_200 = v & 0x6u;
        return;
    case 0x284:
        s->reg_284 = v & (1u << 30);
        return;
    case 0x288:
        s->reg_288 = v & (1u << 31);
        return;
    default:
        qemu_log_mask(LOG_UNIMP, "cxd90045.prc: unmodelled write +0x%"
                      HWADDR_PRIx " = 0x%x\n", offset, v);
        return;
    }
}

static const MemoryRegionOps cxd90045_prc_ops = {
    .read = cxd90045_prc_read,
    .write = cxd90045_prc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static int cxd90045_prc_post_load(void *opaque, int version_id)
{
    Cxd90045Prc *s = opaque;

    cxd90045_prc_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_cxd_prc = {
    .name = "cxd90045-prc",
    .version_id = 2,
    .minimum_version_id = 2,
    .post_load = cxd90045_prc_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(irq_status, Cxd90045Prc),
        VMSTATE_UINT32(irq_enable, Cxd90045Prc),
        VMSTATE_UINT32(enabled, Cxd90045Prc),
        VMSTATE_UINT32(cfg_108, Cxd90045Prc),
        VMSTATE_UINT32(run_110, Cxd90045Prc),
        VMSTATE_UINT32(cfg_120, Cxd90045Prc),
        VMSTATE_UINT32(reg_200, Cxd90045Prc),
        VMSTATE_UINT32(reg_284, Cxd90045Prc),
        VMSTATE_UINT32(reg_288, Cxd90045Prc),
        VMSTATE_TIMER_PTR(done_timer, Cxd90045Prc),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * Post-boot Sub-Micro CAIF shutter/exposure command state machine
 * (av-cam CaptureUtilityCAIF.cpp 0x6375a9e4..0x6375df98, enabled when
 * still-capture=on).
 * Exact Backup.bin GPIO mapping (av-cam.bin 0x6374ce3c / setting.tar):
 *   S2REQ      F90455/56 = P7.15 (cmd=0/3)
 *   EXP_READY  F9045D/5E = P7.14 (cmd=2/7)
 *   READ_START F90457/58 = P7.13 (cmd=5/6)
 *   EXP_IRQ    F90200/01 = P1.2  (ISR 0x6374c6a0, GIC IRQ 139)
 */
typedef struct CaifMsg {
    uint8_t cat;
    uint8_t subcmd;
    uint16_t len;
} CaifMsg;

typedef struct Cxd90045CaifState {
    CaifMsg queue[16];
    unsigned q_head;
    unsigned q_tail;
    bool rx_active;
    bool rx_hdr_sent;
    uint16_t rx_rem;
    bool tx_active;
    uint16_t tx_rem;
    uint8_t cur_cat;
    uint8_t cur_sub;
    uint16_t cur_len;
    int last_s2req;
    int last_exp_ready[2];
    int last_read_start[2];
    int exp_pulse_step;
    QEMUTimer *strobe_timer;
    QEMUTimer *exp_timer;
} Cxd90045CaifState;

static Cxd90045CaifState *sony_a6400_caif;
static DeviceState *sony_a6400_frames_split;
static DeviceState *sony_a6400_fe_dev;

static void cxd90045_caif_reset(void *opaque)
{
    Cxd90045CaifState *c = opaque;

    timer_del(c->strobe_timer);
    timer_del(c->exp_timer);
    memset(c->queue, 0, sizeof(c->queue));
    c->q_head = 0;
    c->q_tail = 0;
    c->rx_active = false;
    c->rx_hdr_sent = false;
    c->rx_rem = 0;
    c->tx_active = false;
    c->tx_rem = 0;
    c->cur_cat = 0;
    c->cur_sub = 0;
    c->cur_len = 0;
    c->last_s2req = 0;
    c->last_exp_ready[0] = 0;
    c->last_exp_ready[1] = 0;
    c->last_read_start[0] = 0;
    c->last_read_start[1] = 0;
    c->exp_pulse_step = 0;
    sony_a6400_caif_rx_active = false;
    sony_a6400_caif_tx_active = false;
    sony_a6400_sm_in_pulse = false;
}

static int cxd90045_caif_post_load(void *opaque, int version_id)
{
    Cxd90045CaifState *c = opaque;

    (void)version_id;
    if (c->q_head >= ARRAY_SIZE(c->queue) || c->q_tail >= ARRAY_SIZE(c->queue)) {
        return -EINVAL;
    }
    sony_a6400_caif_rx_active = c->rx_active;
    sony_a6400_caif_tx_active = c->tx_active;
    return 0;
}

static bool sony_a6400_caif_is_busy(void)
{
    return sony_a6400_caif_rx_active || sony_a6400_caif_tx_active ||
           (sony_a6400_caif &&
            (sony_a6400_caif->q_head != sony_a6400_caif->q_tail ||
             sony_a6400_caif->last_s2req != 0));
}

static const VMStateDescription vmstate_cxd_caif_msg = {
    .name = "cxd90045-caif-msg",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(cat, CaifMsg),
        VMSTATE_UINT8(subcmd, CaifMsg),
        VMSTATE_UINT16(len, CaifMsg),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_cxd_caif = {
    .name = "cxd90045-caif",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = cxd90045_caif_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_STRUCT_ARRAY(queue, Cxd90045CaifState, 16, 1,
                             vmstate_cxd_caif_msg, CaifMsg),
        VMSTATE_UINT32(q_head, Cxd90045CaifState),
        VMSTATE_UINT32(q_tail, Cxd90045CaifState),
        VMSTATE_BOOL(rx_active, Cxd90045CaifState),
        VMSTATE_BOOL(rx_hdr_sent, Cxd90045CaifState),
        VMSTATE_UINT16(rx_rem, Cxd90045CaifState),
        VMSTATE_BOOL(tx_active, Cxd90045CaifState),
        VMSTATE_UINT16(tx_rem, Cxd90045CaifState),
        VMSTATE_UINT8(cur_cat, Cxd90045CaifState),
        VMSTATE_UINT8(cur_sub, Cxd90045CaifState),
        VMSTATE_UINT16(cur_len, Cxd90045CaifState),
        VMSTATE_INT32(last_s2req, Cxd90045CaifState),
        VMSTATE_INT32_ARRAY(last_exp_ready, Cxd90045CaifState, 2),
        VMSTATE_INT32_ARRAY(last_read_start, Cxd90045CaifState, 2),
        VMSTATE_INT32(exp_pulse_step, Cxd90045CaifState),
        VMSTATE_TIMER_PTR(strobe_timer, Cxd90045CaifState),
        VMSTATE_TIMER_PTR(exp_timer, Cxd90045CaifState),
        VMSTATE_END_OF_LIST()
    }
};

static void caif_pulse_strobe(Cxd90045CaifState *c, int64_t delay_us)
{
    timer_mod(c->strobe_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay_us * SCALE_US);
}

/*
 * caif-capture-sync bookkeeping (not migrated: a snapshot taken mid-frame
 * restarts the watchdog from zero, which only delays a recovery edge).
 */
static unsigned sony_a6400_caif_hdr_wait_ticks;

static void caif_strobe_tick(void *opaque)
{
    Cxd90045CaifState *c = opaque;
    bool req = true;

    if (c && sony_a6400_caif_capture_sync && c->rx_active && c->rx_hdr_sent &&
        c->rx_rem == c->cur_len) {
        /*
         * Header taken, body not started: av-cam reads the body when the
         * strobe IRQ re-enters, which a 50 us pin pulse does not always
         * cover.  Give it another edge every 1 ms until the body starts.
         */
        sony_a6400_sm_step ^= 1;
        qemu_log_mask(LOG_UNIMP, "cxd90045.caif: body re-strobe step=%d\n",
                      sony_a6400_sm_step);
        qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, CXD90045_SM_STROBE_LINE),
                     sony_a6400_sm_step);
        caif_pulse_strobe(c, 1000);
        return;
    }

    if (!c || ((!c->rx_active || c->rx_hdr_sent) && !c->tx_active)) {
        return;
    }

    if (c->rx_active && !c->rx_hdr_sent) {
        if (sony_a6400_caif_capture_sync &&
            (++sony_a6400_caif_hdr_wait_ticks % 8) == 0) {
            /* Header still not taken after 8 strobes: drop SM_REQ once. */
            req = false;
            qemu_log_mask(LOG_UNIMP, "cxd90045.caif: header wait, SM_REQ re-edge\n");
        }
        qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, CXD90045_SM_REQ_LINE), req);
    }

    /* Single-edge toggle on P0.8 (SM_STROBE, IRQ 129) */
    sony_a6400_sm_step ^= 1;
    qemu_log_mask(LOG_UNIMP, "cxd90045.caif: strobe_tick step=%d\n",
                  sony_a6400_sm_step);
    qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, CXD90045_SM_STROBE_LINE),
                 sony_a6400_sm_step);
    if ((c->rx_active && !c->rx_hdr_sent) || c->tx_active) {
        caif_pulse_strobe(c, 10000);
    }
}

static void caif_kick_next_rx(Cxd90045CaifState *c, int64_t delay_us)
{
    if (c->rx_active || c->q_head == c->q_tail) {
        return;
    }
    CaifMsg m = c->queue[c->q_head];
    c->q_head = (c->q_head + 1) % ARRAY_SIZE(c->queue);
    c->rx_active = true;
    sony_a6400_caif_rx_active = true;
    c->rx_hdr_sent = false;
    c->cur_cat = m.cat;
    c->cur_sub = m.subcmd;
    c->cur_len = m.len;
    c->rx_rem = m.len;
    /* Assert P2.5 (SM_REQ = 1) atomically on strobe_tick after delay_us gap */
    caif_pulse_strobe(c, delay_us);
}

/*
 * caif-frame-pad (default on; E0820, E0821): av-cam receives a CAIF body
 * into an osal_uipc message that it allocates with exactly the header length
 * but fills from message offset 8 (SIO read called at 0x63AA2776 in
 * ILCE-7RM4A 1.13 and at 0x63A5C7EA in ILCE-6400 2.00; same code).
 * osal_uipc places the message at block + 12 of a 32-byte fblock
 * (length <= 20) or of a ((length + 0x2B) & ~0x1F)-byte vblock, so a length
 * with length % 32 in 13..20 overruns the block by length % 32 - 12 bytes
 * and overwrites the start (free-list link) of the next block.  The model's
 * (3, 0) 20 B and (3, 12) 14 B frames are in that window; send them as 24 B
 * (zero body, as before).  The real frame lengths are not known.
 */
static uint16_t caif_capture_frame_len(uint16_t len)
{
    unsigned r = len & 31u;

    if (sony_a6400_caif_frame_pad && r >= 13 && r <= 20) {
        return (uint16_t)((len & ~31u) + 24);
    }
    return len;
}

static void caif_enqueue(Cxd90045CaifState *c, uint8_t cat, uint8_t sub,
                         uint16_t len)
{
    unsigned next = (c->q_tail + 1) % ARRAY_SIZE(c->queue);

    len = caif_capture_frame_len(len);
    if (next == c->q_head) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "cxd90045.caif: rx queue full, dropping (%u,%u len=%u)\n",
                      cat, sub, len);
        return;
    }
    c->queue[c->q_tail] = (CaifMsg){ .cat = cat, .subcmd = sub, .len = len };
    c->q_tail = next;
    caif_kick_next_rx(c, sony_a6400_sm_in_pulse ? 2000 : 500);
}

static void caif_exp_tick(void *opaque)
{
    Cxd90045CaifState *c = opaque;
    int exp_line = 1 * 32 + 2; /* P1.2 exposure IRQ 139 */

    if (c->exp_pulse_step == 0) {
        /* Leave P1.2 HIGH so av-cam ISR (0x6374c6a0) reads 1 -> CA_BEFORE_EXP */
        qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, exp_line), 1);
        c->exp_pulse_step = 1;
        timer_mod(c->exp_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2000 * SCALE_US);
    } else if (c->exp_pulse_step == 1) {
        /* Falling edge so av-cam ISR (0x6374c6a0) reads 0 -> CA_EXP_END */
        qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio, exp_line), 0);
        c->exp_pulse_step = 2;
        timer_mod(c->exp_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2000 * SCALE_US);
    } else {
        caif_enqueue(c, 3, 3, 0x000A);  /* (3, 3) START_END */
        caif_enqueue(c, 3, 5, 0x0608);  /* (3, 5) CAP_DATA (1544 B) */
        caif_enqueue(c, 3, 12, 0x000E); /* (3, 12) EBC (14 B) */
    }
}

static void caif_on_s2req_gpio(void *opaque, int n, int level)
{
    Cxd90045CaifState *c = opaque;
    int prev_s2req = c->last_s2req;

    c->last_s2req = level;
    if (prev_s2req == 0 && level == 1) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.caif: s2req 0->1 -> enqueue (3,0)+(3,2)+(3,10)\n");
        if (sony_a6400_sm_timer && !sony_a6400_sm_in_pulse) {
            timer_mod(sony_a6400_sm_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 50 * SCALE_MS);
        }
        caif_enqueue(c, 3, 0, 0x0014); /* (3, 0) CAP_START */
        caif_enqueue(c, 3, 2, 0x0060); /* (3, 2) exposure/shutter params */
        caif_enqueue(c, 3, 10, 0x000A); /* (3, 10) post-setting ack */
    } else if (prev_s2req == 1 && level == 0) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.caif: s2req 1->0 (CAP_REQ_CLR)\n");
    }
}

static void caif_on_exp_ready_gpio(void *opaque, int n, int level)
{
    Cxd90045CaifState *c = opaque;
    int idx = (n >= 0 && n < 2) ? n : 0;
    if (c->last_exp_ready[idx] == 0 && level == 1) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.caif: exp_ready[%d] 0->1\n", idx);
        c->exp_pulse_step = 0;
        timer_mod(c->exp_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500 * SCALE_US);
    }
    c->last_exp_ready[idx] = level;
}

static void caif_on_read_start_gpio(void *opaque, int n, int level)
{
    Cxd90045CaifState *c = opaque;
    int idx = (n >= 0 && n < 2) ? n : 0;
    if (c->last_read_start[idx] == 0 && level == 1) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.caif: read_start[%d] 0->1 -> pulse frames_split\n", idx);
        if (sony_a6400_frames_split) {
            qemu_set_irq(qdev_get_gpio_in(sony_a6400_frames_split, 0), 1);
            qemu_set_irq(qdev_get_gpio_in(sony_a6400_frames_split, 0), 0);
        }
        cxd90045_fe_kick_irq_banks(sony_a6400_fe_dev);
    }
    c->last_read_start[idx] = level;
}

typedef struct Cxd90045RcCore {
    MemoryRegion mr;
    uint32_t regs[0x1000 >> 2];
} Cxd90045RcCore;

static Cxd90045RcCore *sony_a6400_rc0_core;
static DeviceState *sony_a6400_rc0_aif;
static Cxd90045RcCore *sony_a6400_rc1_core;
static DeviceState *sony_a6400_rc1_aif;

static uint64_t cxd90045_rc_core_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045RcCore *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t v = (w < 0x1000) ? s->regs[w >> 2] : 0;

    return size == 4 ? v : (v >> sh) & ((1U << (size * 8)) - 1);
}

static void cxd90045_rc_core_write(void *opaque, hwaddr off, uint64_t val,
                                   unsigned size)
{
    Cxd90045RcCore *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFU : ((1U << (size * 8)) - 1) << sh;
    uint32_t v;

    if (w >= 0x1000) {
        return;
    }
    v = (s->regs[w >> 2] & ~m) | (((uint32_t)val << sh) & m);
    if (w == 0x000C) {
        s->regs[w >> 2] &= ~(((uint32_t)val << sh) & m);
        return;
    }
    if (w == 0x0034) {
        s->regs[w >> 2] = v & ~0x101U;
        return;
    }
    s->regs[w >> 2] = v;
}

static const MemoryRegionOps cxd90045_rc_core_ops = {
    .read = cxd90045_rc_core_read,
    .write = cxd90045_rc_core_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_rc_core_reset(void *opaque)
{
    Cxd90045RcCore *s = opaque;
    memset(s->regs, 0, sizeof(s->regs));
}

static const VMStateDescription vmstate_cxd_rc_core = {
    .name = "cxd90045-rc-core",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Cxd90045RcCore, 0x1000 >> 2),
        VMSTATE_END_OF_LIST()
    }
};

static void sony_a6400_on_fe_frame(void *opaque, int n, int level)
{
    (void)opaque;
    (void)n;
    if (level && sony_a6400_fe_dev) {
        cxd90045_fe_kick_irq_banks(sony_a6400_fe_dev);
    }
    if (level && sony_a6400_movie_codec_hle && sony_a6400_rc0_core &&
        sony_a6400_rc0_aif && (sony_a6400_rc0_core->regs[0x40 >> 2] & 0x2u)) {
        cxd90045_aif_trigger_pipe1(sony_a6400_rc0_aif);
    }
    if (level && sony_a6400_movie_codec_hle && sony_a6400_rc1_core &&
        sony_a6400_rc1_aif && (sony_a6400_rc1_core->regs[0x40 >> 2] & 0x2u)) {
        cxd90045_aif_trigger_pipe1(sony_a6400_rc1_aif);
    }
}

typedef struct Cxd90045ClkRstBank {
    MemoryRegion mr;
    const char *name;
    hwaddr base;
    uint64_t valid_slot_bitmap;
    uint32_t val[64];
    uint32_t aux[64];
} Cxd90045ClkRstBank;

static uint64_t cxd90045_clkrst_bank_read(void *opaque, hwaddr off, unsigned sz)
{
    Cxd90045ClkRstBank *b = opaque;
    unsigned slot = (off & ~3ULL) >> 4;
    unsigned sub = (off & ~3ULL) & 0xFU;
    uint32_t v = 0;

    if (slot >= 64 || !((b->valid_slot_bitmap >> slot) & 1ULL)) {
        qemu_log_mask(LOG_UNIMP, "%s: unimp read +0x%03" HWADDR_PRIx "\n",
                      b->name, off);
        return 0;
    }
    if (sub == 0x0 || sub == 0x4) {
        v = b->val[slot];
    } else if (sub == 0xC) {
        v = b->aux[slot];
    }
    return (v >> ((off & 3) * 8)) & (sz >= 4 ? 0xFFFFFFFFU : ((1U << (sz * 8)) - 1));
}

static void cxd90045_clkrst_bank_write(void *opaque, hwaddr off, uint64_t val,
                                       unsigned sz)
{
    Cxd90045ClkRstBank *b = opaque;
    unsigned slot = (off & ~3ULL) >> 4;
    unsigned sub = (off & ~3ULL) & 0xFU;
    unsigned sh = (off & 3) * 8;
    uint32_t m = sz >= 4 ? 0xFFFFFFFFU : ((1U << (sz * 8)) - 1) << sh;
    uint32_t v = ((uint32_t)val << sh) & m;

    if (slot >= 64 || !((b->valid_slot_bitmap >> slot) & 1ULL)) {
        qemu_log_mask(LOG_UNIMP, "%s: unimp write +0x%03" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", b->name, off, val);
        return;
    }
    if (sub == 0x0) {
        b->val[slot] = (b->val[slot] & ~m) | v;
    } else if (sub == 0x4) {
        b->val[slot] |= v;
    } else if (sub == 0x8) {
        b->val[slot] &= ~v;
    } else if (sub == 0xC) {
        b->aux[slot] = (b->aux[slot] & ~m) | v;
    }
}

static const MemoryRegionOps cxd90045_clkrst_bank_ops = {
    .read = cxd90045_clkrst_bank_read,
    .write = cxd90045_clkrst_bank_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cxd90045_clkrst_bank_reset(void *opaque)
{
    Cxd90045ClkRstBank *b = opaque;
    memset(b->val, 0, sizeof(b->val));
    memset(b->aux, 0, sizeof(b->aux));
}

static void cxd90045_create_clkrst_bank(MemoryRegion *sysmem, hwaddr base,
                                        const char *name, uint64_t slot_mask)
{
    Cxd90045ClkRstBank *b = g_new0(Cxd90045ClkRstBank, 1);

    b->name = name;
    b->base = base;
    b->valid_slot_bitmap = slot_mask;
    memory_region_init_io(&b->mr, NULL, &cxd90045_clkrst_bank_ops, b, name,
                          0x1000);
    memory_region_add_subregion_overlap(sysmem, base, &b->mr, -450);
    qemu_register_reset(cxd90045_clkrst_bank_reset, b);
}

/*
 * 2. Stateful CXD90045 Clkgen F28 (0xF2800000..0xF2807FFF): BAM_POWERSAVE
 *    (+0x00..+0x07), ISP SRAM port gates (+0x2000..+0x209F), and ISP/GPU clock
 *    dividers & QoS (+0x4000..+0x42FF, +0x5000..+0x51FF, +0x6000..+0x62BF,
 *    +0x7000..+0x703F). Unverified holes log LOG_UNIMP.
 */
typedef struct Cxd90045ClkgenF28 {
    MemoryRegion mr;
    uint8_t regs[0x8000];
} Cxd90045ClkgenF28;

static bool cxd90045_clkgen_f28_valid(hwaddr off)
{
    return off < 0x0008 ||
           (off >= 0x2000 && off < 0x20A0) ||
           (off >= 0x4000 && off < 0x4300) ||
           (off >= 0x5000 && off < 0x5200) ||
           (off >= 0x6000 && off < 0x62C0) ||
           (off >= 0x7000 && off < 0x7040);
}

static uint64_t cxd90045_clkgen_f28_read(void *opaque, hwaddr off, unsigned sz)
{
    Cxd90045ClkgenF28 *s = opaque;
    uint64_t v = 0;

    if (!cxd90045_clkgen_f28_valid(off)) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.clkgen-f28-model: unimp read +0x%04"
                      HWADDR_PRIx "\n", off);
        return 0;
    }
    for (unsigned i = 0; i < sz && off + i < sizeof(s->regs); i++) {
        v |= (uint64_t)s->regs[off + i] << (8 * i);
    }
    return v;
}

static void cxd90045_clkgen_f28_write(void *opaque, hwaddr off, uint64_t val,
                                      unsigned sz)
{
    Cxd90045ClkgenF28 *s = opaque;

    if (!cxd90045_clkgen_f28_valid(off)) {
        qemu_log_mask(LOG_UNIMP, "cxd90045.clkgen-f28-model: unimp write +0x%04"
                      HWADDR_PRIx " = 0x%" PRIx64 "\n", off, val);
        return;
    }
    for (unsigned i = 0; i < sz && off + i < sizeof(s->regs); i++) {
        s->regs[off + i] = (val >> (8 * i)) & 0xFFU;
    }
}

static const MemoryRegionOps cxd90045_clkgen_f28_ops = {
    .read = cxd90045_clkgen_f28_read,
    .write = cxd90045_clkgen_f28_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * 3. Stateful PBL IP shell (ZMA0 @ 0xF3500000 and RC0 @ 0xF3880000):
 *    - AIC (+0x00..+0x5F): +0x0C IRQ_CLR W1C, +0x34 CORE_TRIG (0x1/0x100
 *      self-clearing reset/start strobes)
 *    - AIF (+0x1000..+0x13FF): +0x1008 BIT(24) soft-reset auto-clears while
 *      preserving channel nibbles [23:0]; channel ch=0..3 (+0x1200 + 0x80*ch)
 *      +0x04 BIT(30) stop request clears +0x00 BIT(0) active and keeps BIT(31)
 *      hung-flag == 0 (av-cam 0x63a1fd08..10)
 *    - Core pipeline sub-pages (+0x2000..+0xF3FF)
 */
typedef struct Cxd90045PblIp {
    MemoryRegion mr;
    const char *name;
    uint32_t regs[0x10000 >> 2];
} Cxd90045PblIp;

static bool cxd90045_pbl_ip_valid(hwaddr off)
{
    return off < 0x0060 ||
           (off >= 0x1000 && off < 0x1400) ||
           (off >= 0x2000 && off < 0xF400);
}

static uint64_t cxd90045_pbl_ip_read(void *opaque, hwaddr off, unsigned sz)
{
    Cxd90045PblIp *s = opaque;
    hwaddr w = off & ~3ULL;

    if (!cxd90045_pbl_ip_valid(w)) {
        qemu_log_mask(LOG_UNIMP, "%s: unimp read +0x%04" HWADDR_PRIx "\n",
                      s->name, off);
        return 0;
    }
    uint32_t v = s->regs[w >> 2];
    return (v >> ((off & 3) * 8)) & (sz >= 4 ? 0xFFFFFFFFU : ((1U << (sz * 8)) - 1));
}

static void cxd90045_pbl_ip_write(void *opaque, hwaddr off, uint64_t val,
                                  unsigned sz)
{
    Cxd90045PblIp *s = opaque;
    hwaddr w = off & ~3ULL;
    uint32_t v = (uint32_t)val;

    if (!cxd90045_pbl_ip_valid(w)) {
        qemu_log_mask(LOG_UNIMP, "%s: unimp write +0x%04" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", s->name, off, val);
        return;
    }
    if (w == 0x000C) { /* AIC IRQ_CLR W1C */
        s->regs[0x000C >> 2] &= ~v;
        return;
    }
    if (w == 0x0034) { /* AIC CORE_TRIG: 0x101 strobes self-clear */
        s->regs[0x0034 >> 2] = v & ~0x101U;
        return;
    }
    if (w == 0x1008) { /* AIF_RST_NIBBLE: BIT(24) reset auto-clears */
        s->regs[0x1008 >> 2] = v & ~(1U << 24);
        return;
    }
    if (w >= 0x1200 && w < 0x1400 && ((w - 0x1200) & 0x7FU) == 0x04) {
        /* Channel CH_STOP_ACK: BIT(30) stops channel and keeps BIT(31) == 0 */
        hwaddr ch_ctl = w - 0x04;
        if (v & (1U << 30)) {
            s->regs[ch_ctl >> 2] &= ~1U;
        }
        s->regs[w >> 2] = v & ~(3U << 30);
        return;
    }
    unsigned sh = (off & 3) * 8;
    uint32_t mask = sz >= 4 ? 0xFFFFFFFFU : ((1U << (sz * 8)) - 1) << sh;
    s->regs[w >> 2] = (s->regs[w >> 2] & ~mask) | ((v << sh) & mask);
}

static const MemoryRegionOps cxd90045_pbl_ip_ops = {
    .read = cxd90045_pbl_ip_read,
    .write = cxd90045_pbl_ip_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

/*
 * 4. MISCREG SoC Warm Reset (0xF2915040..0xF2915053, cxd900x0_reset @
 *    0x6011f640) & Hardware Power-Off (cfg.poff=10,5 -> GPIO P10.5 after
 *    XRSTREQ_CLR 0xF2915048 = 0x10 in SRAM 0xFE020000 stub).
 */
typedef struct Cxd90045RstMiscState {
    MemoryRegion mr;
    uint32_t rst_ctrl;
    uint32_t emg_mask;
    bool poff_armed;
} Cxd90045RstMiscState;

static uint64_t cxd90045_rstmisc_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045RstMiscState *s = opaque;
    switch (off) {
    case 0x00:
    case 0x04:
        return s->rst_ctrl;
    case 0x08:
        return 0;
    case 0x10:
        return s->emg_mask;
    default:
        qemu_log_mask(LOG_UNIMP, "cxd90045.rstmisc: unimp read +0x%02"
                      HWADDR_PRIx "\n", off);
        return 0;
    }
}

static void cxd90045_rstmisc_write(void *opaque, hwaddr off, uint64_t val,
                                   unsigned size)
{
    Cxd90045RstMiscState *s = opaque;
    uint32_t v = (uint32_t)val;

    switch (off) {
    case 0x00:
        s->rst_ctrl = v;
        break;
    case 0x04:
        s->rst_ctrl |= v;
        break;
    case 0x08:
        if (v & (1U << 4)) {
            s->poff_armed = true;
        }
        s->rst_ctrl &= ~v;
        return;
    case 0x10:
        s->emg_mask = v;
        return;
    default:
        qemu_log_mask(LOG_UNIMP, "cxd90045.rstmisc: unimp write +0x%02"
                      HWADDR_PRIx " = 0x%x\n", off, v);
        return;
    }
    if (v & 0x1U) {
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
    }
}

static const MemoryRegionOps cxd90045_rstmisc_ops = {
    .read = cxd90045_rstmisc_read,
    .write = cxd90045_rstmisc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void cxd90045_rstmisc_reset(void *opaque)
{
    Cxd90045RstMiscState *s = opaque;
    s->rst_ctrl = 0;
    s->emg_mask = 0;
    s->poff_armed = false;
}

static void cxd90045_poff_gpio_handler(void *opaque, int n, int level)
{
    Cxd90045RstMiscState *s = opaque;
    if (level == 0 && s->poff_armed) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_GUEST_SHUTDOWN);
    }
}

static void sony_a6400_create_liveview_pipeline(MachineState *machine,
                                                MemoryRegion *sysmem,
                                                qemu_irq *pic)
{
    static const struct {
        hwaddr base;
        uint32_t nch;
        int irq0;
        int irq1;
        uint32_t irq0_mask;
        int32_t lv_ch;
    } aif_groups[] = {
        { 0xF3020000ULL, 6, 0,  0,  0xF0u, -1 },
        { 0xF3041000ULL, 2, 0,  0,  0xF0u, -1 },
        { 0xF3881000ULL, 4, 40, 41, 0xF0u,  3 }, /* RC0 -> live-view DRAM */
        { 0xF3501000ULL, 4, 42, 43, 0xF0u, -1 },
        { 0xF3981000ULL, 4, 44, 45, 0xF0u,  3 }, /* RC1 */
        { 0xF30A1000ULL, 2, 46, 0,  0xF0u, -1 },
        { 0xF30B1000ULL, 2, 47, 0,  0xF0u, -1 },
        { 0xF31A1000ULL, 2, 48, 0,  0xF0u, -1 },
        { 0xF31B1000ULL, 2, 49, 0,  0xF0u, -1 },
        { 0xF31C1000ULL, 2, 50, 0,  0xF0u, -1 },
        { 0xF3811000ULL, 3, 0,  0,  0xF0u, -1 },
        { 0xF3911000ULL, 3, 0,  0,  0xF0u, -1 },
        { 0xF3800000ULL, 5, 0,  0,  0xF0u, -1 },
        { 0xF3900000ULL, 5, 0,  0,  0xF0u, -1 },
        { 0xF31D0000ULL, 4, 0,  0,  0xF0u, -1 },
        { 0xF31E6000ULL, 3, 0,  0,  0xF0u, -1 },
    };
    static const struct {
        const char *name;
        hwaddr base;
    } core_regfiles[] = {
        { "cxd90045.rc0-core",  0xF3880000ULL },
        { "cxd90045.rc1-core",  0xF3980000ULL },
        { "cxd90045.f350-core", 0xF3500000ULL },
    };
    DeviceState *sg, *frames, *pig[2], *fe_aif[2];
    MemoryRegion *sif_mmio = g_new(MemoryRegion, 1);
    CxdRegBlock400 *sif_blk = g_new0(CxdRegBlock400, 1);

    cxd90045_liveview_source_parse(&sony_a6400_lv_src,
                                   sony_a6400_liveview_source, &error_fatal);

    sg = qdev_new(TYPE_CXD90045_CAMPIG);
    qdev_prop_set_bit(sg, "is-sg", true);
    qdev_prop_set_bit(sg, "still-capture",
                      sony_a6400_still_capture || sony_a6400_movie_codec_hle);
    qdev_prop_set_uint32(sg, "mmio-size", 0x2000);
    qdev_prop_set_uint64(sg, "sg-clock-hz", sony_active_sg_clock_hz());
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sg), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(sg), 0, 0xF3120000ULL, -400);
    sysbus_connect_irq(SYS_BUS_DEVICE(sg), 0, pic[35 - 32]);

    frames = qdev_new(TYPE_SPLIT_IRQ);
    qdev_prop_set_uint16(frames, "num-lines", ARRAY_SIZE(pig) + 1);
    qdev_realize_and_unref(frames, NULL, &error_fatal);
    qdev_connect_gpio_out_named(sg, "frame", 0, qdev_get_gpio_in(frames, 0));
    qdev_connect_gpio_out(frames, ARRAY_SIZE(pig),
                          qemu_allocate_irq(sony_a6400_on_fe_frame, NULL, 0));
    sony_a6400_frames_split = frames;

    memory_region_init_io(sif_mmio, OBJECT(machine), &cxd90045_sif_ops,
                          sif_blk->regs, "cxd90045.sif", 0x1000);
    memory_region_add_subregion_overlap(sysmem, 0xF3122000ULL, sif_mmio, -400);
    vmstate_register(NULL, 100, &vmstate_cxd_regblock400, sif_blk);

    MemoryRegion *sif1_mmio = g_new(MemoryRegion, 1);
    CxdRegBlock400 *sif1_blk = g_new0(CxdRegBlock400, 1);
    memory_region_init_io(sif1_mmio, OBJECT(machine), &cxd90045_sif_ops,
                          sif1_blk->regs, "cxd90045.sif1", 0x1000);
    memory_region_add_subregion_overlap(sysmem, 0xF3123000ULL, sif1_mmio, -400);
    vmstate_register(NULL, 200, &vmstate_cxd_regblock400, sif1_blk);

    for (int u = 0; u < 2; u++) {
        hwaddr fe_base = 0xF3000000ULL + (hwaddr)u * 0x100000ULL;

        pig[u] = qdev_new(TYPE_CXD90045_CAMPIG);
        qdev_prop_set_bit(pig[u], "still-capture",
                          sony_a6400_still_capture || sony_a6400_movie_codec_hle);
        qdev_prop_set_uint32(pig[u], "mmio-size", 0x20000);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(pig[u]), &error_fatal);
        cxd90045_campig_set_source(pig[u], &sony_a6400_lv_src);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(pig[u]), 0, fe_base, -400);
        sysbus_connect_irq(SYS_BUS_DEVICE(pig[u]), 0, pic[(36 + u) - 32]);
        qdev_connect_gpio_out(frames, u,
                             qdev_get_gpio_in_named(pig[u], "input-frame", 0));

        fe_aif[u] = qdev_new(TYPE_CXD90045_AIF);
        qdev_prop_set_uint32(fe_aif[u], "nch", 6);
        qdev_prop_set_bit(fe_aif[u], "frame-sync", true);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(fe_aif[u]), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(fe_aif[u]), 0,
                                fe_base + 0x2000ULL, -300);
        qdev_connect_gpio_out_named(pig[u], "frame", 0,
                                    qdev_get_gpio_in_named(fe_aif[u],
                                                           "frame", 0));
    }

    for (size_t k = 0; k < ARRAY_SIZE(core_regfiles); k++) {
        DeviceState *rf = qdev_new("cxd90014-regfile");

        qdev_prop_set_string(rf, "name", core_regfiles[k].name);
        qdev_prop_set_uint64(rf, "size", 0x1000);
        qdev_prop_set_uint64(rf, "base", core_regfiles[k].base);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0,
                                core_regfiles[k].base, -400);
    }

    if (sony_a6400_movie_codec_hle) {
        Cxd90045RcCore *rc0_core = g_new0(Cxd90045RcCore, 1);
        memory_region_init_io(&rc0_core->mr, NULL, &cxd90045_rc_core_ops,
                              rc0_core, "cxd90045.rc0-core-movie", 0x1000);
        memory_region_add_subregion_overlap(sysmem, 0xF3880000ULL,
                                            &rc0_core->mr, -350);
        qemu_register_reset(cxd90045_rc_core_reset, rc0_core);
        vmstate_register(NULL, VMSTATE_INSTANCE_ID_ANY,
                         &vmstate_cxd_rc_core, rc0_core);
        sony_a6400_rc0_core = rc0_core;

        Cxd90045RcCore *rc1_core = g_new0(Cxd90045RcCore, 1);
        memory_region_init_io(&rc1_core->mr, NULL, &cxd90045_rc_core_ops,
                              rc1_core, "cxd90045.rc1-core-movie", 0x1000);
        memory_region_add_subregion_overlap(sysmem, 0xF3980000ULL,
                                            &rc1_core->mr, -350);
        qemu_register_reset(cxd90045_rc_core_reset, rc1_core);
        vmstate_register(NULL, VMSTATE_INSTANCE_ID_ANY,
                         &vmstate_cxd_rc_core, rc1_core);
        sony_a6400_rc1_core = rc1_core;
    }

    for (size_t k = 0; k < ARRAY_SIZE(aif_groups); k++) {
        DeviceState *aif = qdev_new(TYPE_CXD90045_AIF);
        bool fe_rcraw = (sony_a6400_still_capture &&
                         aif_groups[k].base == 0xF3020000ULL);
        bool rc1_still = (sony_a6400_still_capture &&
                          aif_groups[k].base == 0xF3981000ULL);
        bool rcv_movie = ((sony_a6400_still_capture ||
                           sony_a6400_movie_codec_hle) &&
                          aif_groups[k].base == 0xF3501000ULL);
        bool vfx_still = (sony_a6400_still_capture &&
                          (aif_groups[k].base == 0xF30A1000ULL ||
                           aif_groups[k].base == 0xF30B1000ULL ||
                           aif_groups[k].base == 0xF31A1000ULL ||
                           aif_groups[k].base == 0xF31B1000ULL ||
                           aif_groups[k].base == 0xF31C1000ULL));
        bool vfx_f380 = (sony_a6400_still_capture &&
                         (aif_groups[k].base == 0xF3800000ULL ||
                          aif_groups[k].base == 0xF3900000ULL));
        uint32_t irq0_mask = vfx_f380 ? 0x000FFFFFu :
                             ((rc1_still || rcv_movie || vfx_still)
                              ? 0x000000FFu
                              : aif_groups[k].irq0_mask);
        int irq0 = vfx_f380 ? (aif_groups[k].base == 0xF3800000ULL ? 77 : 78)
                            : aif_groups[k].irq0;
        int32_t lv_ch = rc1_still ? -1 : aif_groups[k].lv_ch;

        qdev_prop_set_uint32(aif, "nch", aif_groups[k].nch);
        qdev_prop_set_uint32(aif, "irq0-mask", irq0_mask);
        if (rc1_still || rcv_movie) {
            qdev_prop_set_uint32(aif, "irq1-mask", 0x0000FF00u);
        }
        qdev_prop_set_int32(aif, "liveview-ch", lv_ch);
        qdev_prop_set_uint64(aif, "mmio-base", aif_groups[k].base);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(aif), &error_fatal);
        if (aif_groups[k].lv_ch >= 0 || rc1_still) {
            cxd90045_aif_set_source(aif, &sony_a6400_lv_src);
        }
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(aif), 0,
                                aif_groups[k].base, -300);
        if (aif_groups[k].base == 0xF3881000ULL) {
            sony_a6400_rc0_aif = aif;
        }
        if (aif_groups[k].base == 0xF3981000ULL) {
            sony_a6400_rc1_aif = aif;
        }
        if (irq0) {
            sysbus_connect_irq(SYS_BUS_DEVICE(aif), 0, pic[irq0 - 32]);
        }
        if (aif_groups[k].irq1) {
            sysbus_connect_irq(SYS_BUS_DEVICE(aif), 1,
                               pic[aif_groups[k].irq1 - 32]);
        }
        if (fe_rcraw) {
            for (int rch = 0; rch < 3; rch++) {
                sysbus_connect_irq(SYS_BUS_DEVICE(aif), 2 + rch,
                                   pic[(70 + rch) - 32]);
            }
        }
    }

    if (sony_a6400_still_capture || sony_a6400_movie_codec_hle) {
        static const struct {
            hwaddr base;
            int irq;
        } f381_units[] = {
            { 0xF3810000ULL, 81 },
            { 0xF3910000ULL, 82 },
        };
        static const struct {
            const char *name;
            hwaddr base;
        } still_regfiles[] = {
            { "cxd90045.f381-lut",  0xF3817000ULL },
            { "cxd90045.f391-lut",  0xF3917000ULL },
            { "cxd90045.vfx1-core", 0xF30B0000ULL },
            { "cxd90045.vfx-f3801", 0xF3801000ULL },
            { "cxd90045.vfx-f3901", 0xF3901000ULL },
            { "cxd90045.vfx-f3802", 0xF3802000ULL },
            { "cxd90045.vfx-f3902", 0xF3902000ULL },
        };
        for (size_t k = 0; k < ARRAY_SIZE(f381_units); k++) {
            DeviceState *f381 = qdev_new(TYPE_CXD90045_F381);
            qdev_prop_set_uint64(f381, "mmio-base", f381_units[k].base);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(f381), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(f381), 0,
                                    f381_units[k].base, -300);
            sysbus_connect_irq(SYS_BUS_DEVICE(f381), 0,
                               pic[f381_units[k].irq - 32]);
        }
        for (size_t k = 0; k < ARRAY_SIZE(still_regfiles); k++) {
            DeviceState *rf = qdev_new("cxd90014-regfile");
            qdev_prop_set_string(rf, "name", still_regfiles[k].name);
            qdev_prop_set_uint64(rf, "size", 0x1000);
            qdev_prop_set_uint64(rf, "base", still_regfiles[k].base);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0,
                                    still_regfiles[k].base, -400);
        }
    }
}

static void sony_a6400_submicro_crc(uint8_t frame[128])
{
    uint16_t crc = 0xffff;

    for (unsigned i = 0; i < 126; i++) {
        crc ^= frame[i] << 8;
        for (unsigned bit = 0; bit < 8; bit++) {
            crc = (crc & 0x8000) ? (crc << 1) ^ 0x1021 : crc << 1;
        }
    }
    frame[126] = crc;
    frame[127] = crc >> 8;
}

/*
 * Synthesize clean-room powered idle RX slots A (0x20), C (0x60), and B (0x30)
 * from the verified ILCE-6400 contracts (E0526, E0527 §0.2, E0591, E0650,
 * and Oein/a5000-emulator RE_SUBMICRO_LINK.md §4):
 *   - Slot A [0..127]:  type 0x20, CAkey1 [28]=0x01 (POWER ON, Play/Menu idle),
 *                       [29]=0xff (active-low upper keys idle); [2] bit 4 SD0
 *                       presence is synced per exchange from sony_a6400_sd_bus.
 *   - Slot C [128..255]: type 0x60 idle status packet.
 *   - Slot B [256..383]: type 0x30 TLV packet carrying the 8 documented a6400
 *                       TLVs: 0x00 (version 01 02 01 38), 0x01 (4B 0),
 *                       0x02 (4B 0), 0x03 (powered 00 00 00 03), 0x0a (32B),
 *                       0x0b (16B nominal battery), 0x10 (4B 0), 0x14 (12B 0).
 */
static void sony_a6400_init_synthetic_submicro(uint8_t frames[384])
{
    static const uint8_t tlv00[4]  = { 0x01, 0x02, 0x01, 0x38 };
    static const uint8_t zero4[4]  = { 0x00, 0x00, 0x00, 0x00 };
    static const uint8_t tlv03[4]  = { 0x00, 0x00, 0x00, 0x03 };
    static const uint8_t tlv0a[32] = {
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff, 0xff,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    static const uint8_t tlv0b[16] = {
        0x02, 0x40, 0x02, 0x00, 0xc0, 0x00, 0x00, 0x00,
        0x31, 0x15, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
    };
    static const uint8_t zero12[12] = { 0 };
    static const struct {
        uint8_t id;
        uint8_t len;
        const uint8_t *data;
    } tlvs[] = {
        { 0x00, sizeof(tlv00),  tlv00  },
        { 0x01, sizeof(zero4),  zero4  },
        { 0x02, sizeof(zero4),  zero4  },
        { 0x03, sizeof(tlv03),  tlv03  },
        { 0x0a, sizeof(tlv0a),  tlv0a  },
        { 0x0b, sizeof(tlv0b),  tlv0b  },
        { 0x10, sizeof(zero4),  zero4  },
        { 0x14, sizeof(zero12), zero12 },
    };
    uint8_t *slot_a = frames;
    uint8_t *slot_c = frames + 128;
    uint8_t *slot_b = frames + 256;
    unsigned pos = 4;

    memset(frames, 0, 384);

    slot_a[0] = 0x20;
    slot_a[28] = 0x01; /* POWER ON (bit 0 = 1), Play/Menu released */
    slot_a[29] = 0xff; /* Active-low upper CAkey1 lines released */
    sony_a6400_submicro_crc(slot_a);

    slot_c[0] = 0x60;
    sony_a6400_submicro_crc(slot_c);

    slot_b[0] = 0x30;
    for (size_t i = 0; i < ARRAY_SIZE(tlvs); i++) {
        g_assert(pos + 4 + tlvs[i].len <= 126);
        slot_b[pos] = tlvs[i].id;
        slot_b[pos + 1] = tlvs[i].len;
        memcpy(slot_b + pos + 4, tlvs[i].data, tlvs[i].len);
        pos += 4 + tlvs[i].len;
    }
    slot_b[2] = pos - 4;
    sony_a6400_submicro_crc(slot_b);

}
static DeviceState *sony_a6400_hdmi_cec_dev;
static bool sony_a6400_sm_rail_on;
static bool sony_a6400_sm_movie_0d09;
static bool sony_a6400_sm_mode_0d20;

static bool sony_a6400_submicro_frame_valid(const uint8_t frame[128])
{
    unsigned end = 4 + frame[2] + ((unsigned)frame[3] << 8);

    if (end > 126) {
        return false;
    }
    for (unsigned pos = 4; pos + 4 <= end;) {
        unsigned size = frame[pos + 1];
        if (size > end - pos - 4) {
            return false;
        }
        pos += 4 + size;
    }
    return true;

}

static const uint8_t *sony_a6400_submicro_tlv(const uint8_t frame[128],
                                             uint8_t id, unsigned min_len)
{
    unsigned end = 4 + frame[2] + ((unsigned)frame[3] << 8);

    if (!sony_a6400_submicro_frame_valid(frame)) {
        return NULL;
    }
    for (unsigned pos = 4; pos + 4 <= end;) {
        unsigned size = frame[pos + 1];
        if (frame[pos] == id) {
            return size >= min_len ? frame + pos + 4 : NULL;
        }
        pos += 4 + size;
    }
    return NULL;
}

static bool sony_a6400_submicro_has_tlv_id(const uint8_t frame[128], uint8_t id)
{
    unsigned end = 4 + frame[2] + ((unsigned)frame[3] << 8);

    if (!sony_a6400_submicro_frame_valid(frame)) {
        return false;
    }
    for (unsigned pos = 4; pos + 4 <= end;) {
        unsigned size = frame[pos + 1];
        if (frame[pos] == id) {
            return true;
        }
        pos += 4 + size;
    }
    return false;
}

static void sony_a6400_submicro_init_rail_state(void)
{
    const uint8_t *status =
        sony_a6400_submicro_tlv(sony_a6400_sm_frames + 256, 0x03, 4);
    sony_a6400_sm_rail_on = status ? ((status[3] & BIT(0)) != 0) : false;
    sony_a6400_sm_movie_0d09 = status ? ((status[1] & BIT(0)) != 0) : false;
    sony_a6400_sm_mode_0d20 = status ? ((status[1] & BIT(6)) != 0) : false;
}

/*
 * Opt-in sub-micro memory window (submicro-mem=on, default off).
 *
 * A CPU frame of type 0x41 is a sub-micro memory request: bytes 1..4 =
 * micro address (LE), byte 5 = length (<= 0x78; bit 7 = write, data at
 * 6..).  The micro answers in the same position of the NEXT exchange with
 * type 0x40: bytes 1..4 address echo, byte 5 length, data at 6.. (a write is
 * answered with length 0).  Contract and region table as modelled by the
 * sony-a6000 (emulators/a6000 sony_a6000.c, from docs/reference/RE_REBOOT.md
 * A.4 of that project) and qemu-a7c (sony_a7c.c) machines.
 *
 * ILCE-7M3 4.04 av-cam: the power-off path of the sub-micro mode controller
 * (0x637719D4, request 0x0D20) sends {0x20000500, 0x100} and then
 * {0x00030100, 0x100} to the RAM-access task (queue 0x2804C1, receive
 * 0x63A8B7A8).  That task fills both 128-byte halves of a 256-byte exchange
 * with type 0x41 (0x63A92698, payload 0x63A91478, 0xF0 bytes per exchange)
 * and accepts the answer only when both halves are type 0x40 (0x63A91FE6 ->
 * 0x63A91724: length at +5 & 0x7F, data at +6, into a 0x200 buffer); it
 * then logs RAM_ACC_RECV_DWN_FIN and replies to the controller.
 * The 256-byte exchange reaches the link as two 128-byte transfers (TCG
 * probes on 0x63A91FE6: with a per-transfer answer the reply pairs arrive
 * shifted by one frame and are discarded), so the model tracks the position
 * inside each logical exchange: 0x21 opens one (position 0), 0x61 is its
 * second frame, and a 0x41 is position 1 only right after a position-0
 * 0x21/0x41.  A request latched at position p is answered at position p of
 * the next logical exchange; slot-B frames (0x31) are left alone.
 * Limit (ILCE-7M3 E0801): av-cam's receiver accepts these pairs but the
 * transfer does not complete; it only ever processes the answers to its
 * second request pair.  The micro's answer timing for back-to-back request
 * exchanges is not known, so the power-off read stays open.
 * [assumption] The region contents are unknown and start zero-filled, as on
 * the other two machines; nothing on the power-off path is known to check
 * them.  Requests outside the four regions are answered with zeros.
 */
static bool sony_a6400_sm_mem_enabled;
static bool sony_a6400_sm_rd_cur[2];       /* latched in this exchange */
static bool sony_a6400_sm_rd_due[2];       /* answered in this exchange */
static uint8_t sony_a6400_sm_rd_cur_hdr[2][5];
static uint8_t sony_a6400_sm_rd_due_hdr[2][5];
static uint8_t sony_a6400_sm_next_pos;
static uint8_t sony_a6400_sm_mem[4][0x180];

static const struct {
    uint32_t addr, len;
} sony_a6400_sm_regions[4] = {
    { 0x00010100, 0x080 },
    { 0x00020280, 0x180 },
    { 0x20000500, 0x100 },
    { 0x00030100, 0x100 },
};

static uint8_t *sony_a6400_sm_mem_ptr(uint32_t addr, unsigned n)
{
    for (unsigned i = 0; i < ARRAY_SIZE(sony_a6400_sm_regions); i++) {
        uint32_t off = addr - sony_a6400_sm_regions[i].addr;
        if (addr >= sony_a6400_sm_regions[i].addr &&
            off + n <= sony_a6400_sm_regions[i].len) {
            return sony_a6400_sm_mem[i] + off;
        }
    }
    qemu_log_mask(LOG_UNIMP, "sony-a6400: sub-micro memory 0x%08x+%u "
                  "outside the known regions (zeros)\n", addr, n);
    return NULL;
}

static void sony_a6400_submicro_crc(uint8_t frame[128]);

/* Position of this 128-byte CPU frame in its logical exchange. */
static unsigned sony_a6400_submicro_mem_pos(uint8_t type)
{
    unsigned p;

    if (type == 0x21) {
        p = 0;
    } else if (type == 0x61) {
        p = 1;
    } else if (type == 0x41) {
        p = sony_a6400_sm_next_pos;
    } else {
        /* slot B (0x31) and other frames: outside the A/C pair, no answer */
        return 2;
    }
    if (p == 0) {
        memcpy(sony_a6400_sm_rd_due, sony_a6400_sm_rd_cur,
               sizeof(sony_a6400_sm_rd_due));
        memcpy(sony_a6400_sm_rd_due_hdr, sony_a6400_sm_rd_cur_hdr,
               sizeof(sony_a6400_sm_rd_due_hdr));
        memset(sony_a6400_sm_rd_cur, 0, sizeof(sony_a6400_sm_rd_cur));
    }
    sony_a6400_sm_next_pos = (p == 0 && (type == 0x21 || type == 0x41)) ? 1 : 0;
    return p;
}

/* Answer the request latched at this position in the previous exchange. */
static void sony_a6400_submicro_mem_reply(unsigned k, uint8_t out[128])
{
    const uint8_t *hdr = sony_a6400_sm_rd_due_hdr[k];
    bool wr = (hdr[4] & 0x80) != 0;
    unsigned n = wr ? 0 : MIN(hdr[4] & 0x7fu, 0x78u);
    uint8_t *m = n ? sony_a6400_sm_mem_ptr(ldl_le_p(hdr), n) : NULL;

    memset(out, 0, 128);
    out[0] = 0x40;
    memcpy(out + 1, hdr, 4);
    out[5] = n;
    if (m) {
        memcpy(out + 6, m, n);
    }
    sony_a6400_submicro_crc(out);
}

/* Latch this exchange's request at position k (answered next exchange). */
static void sony_a6400_submicro_mem_tx(unsigned k, const uint8_t tx[128])
{
    sony_a6400_sm_rd_cur[k] = tx[0] == 0x41;
    if (!sony_a6400_sm_rd_cur[k]) {
        return;
    }
    memcpy(sony_a6400_sm_rd_cur_hdr[k], tx + 1, 5);
    if (tx[5] & 0x80) {
        unsigned n = MIN(tx[5] & 0x7fu, 0x78u);
        uint8_t *m = sony_a6400_sm_mem_ptr(ldl_le_p(tx + 1), n);
        if (m) {
            memcpy(m, tx + 6, n);
        }
    }
}

static void sony_a6400_submicro_lens_reply(const uint8_t tx[128],
                                           uint8_t reply[128])
{
    const uint8_t *request = sony_a6400_submicro_tlv(tx, 0x0a, 2);
    const uint8_t *status = sony_a6400_submicro_tlv(reply, 0x03, 4);
    unsigned pos;

    if (!sony_a6400_submicro_frame_valid(tx) || !status) {
        qemu_log_mask(LOG_UNIMP, "sony-a6400: missing lens power TLV\n");
        return;
    }
    if (request) {
        sony_a6400_sm_rail_on = (request[1] & BIT(0)) != 0;
        if (sony_a6400_movie_codec_hle) {
            sony_a6400_sm_movie_0d09 = (request[1] & BIT(1)) != 0;
            sony_a6400_sm_mode_0d20 = (request[1] & BIT(6)) != 0;
        }
    } else if (sony_a6400_submicro_has_tlv_id(tx, 0x0a)) {
        /* Truncated TLV 0x0a (< 2 bytes): refuse without altering reply. */
        qemu_log_mask(LOG_UNIMP, "sony-a6400: truncated lens power TLV\n");
        return;
    }
    /* av-cam 0x6386ACDA requests the rail; 0x6386AC28 reads its status.
     * Persist the latched rail state across Slot-B polls that omit TLV 0x0a. */
    pos = (status - reply) + 3;
    reply[pos] = (reply[pos] & ~BIT(0)) | (sony_a6400_sm_rail_on ? BIT(0) : 0);
    if (sony_a6400_movie_codec_hle) {
        unsigned pos1 = (status - reply) + 1;
        reply[pos1] = (reply[pos1] & ~(BIT(0) | BIT(6))) |
                      (sony_a6400_sm_movie_0d09 ? BIT(0) : 0) |
                      (sony_a6400_sm_mode_0d20 ? BIT(6) : 0);
    }
    sony_a6400_submicro_crc(reply);
}

static void sony_a6400_advance_rtc(uint8_t out[6], const uint8_t base[6],
                                   uint64_t add_s)
{
    static const uint8_t mdays[12] = {
        31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31
    };
    uint32_t yy = base[0];
    uint32_t mo = base[1];
    uint32_t dd = base[2];
    uint32_t hh = base[3];
    uint32_t mm = base[4];
    uint32_t ss = base[5];

    if (yy == 0 && mo == 0 && dd == 0) {
        yy = 19;
        mo = 1;
        dd = 4;
        hh = 9;
        mm = 37;
        ss = 47;
    }
    if (mo < 1 || mo > 12) {
        mo = 1;
    }
    uint32_t init_dim = mdays[mo - 1];
    if (mo == 2 && (yy % 4u) == 0) {
        init_dim = 29;
    }
    if (dd < 1 || dd > init_dim) {
        dd = 1;
    }

    uint64_t total_s = (uint64_t)ss + add_s;
    ss = total_s % 60;
    uint64_t total_m = (uint64_t)mm + total_s / 60;
    mm = total_m % 60;
    uint64_t total_h = (uint64_t)hh + total_m / 60;
    hh = total_h % 24;
    uint64_t carry_d = total_h / 24;

    while (carry_d > 0) {
        uint32_t dim = mdays[mo - 1];
        if (mo == 2 && (yy % 4u) == 0) {
            dim = 29;
        }
        uint32_t rem = dim - dd + 1;
        if (carry_d < rem) {
            dd += (uint32_t)carry_d;
            carry_d = 0;
        } else {
            carry_d -= rem;
            dd = 1;
            mo++;
            if (mo > 12) {
                mo = 1;
                yy = (yy + 1) % 100;
            }
        }
    }

    out[0] = (uint8_t)yy;
    out[1] = (uint8_t)mo;
    out[2] = (uint8_t)dd;
    out[3] = (uint8_t)hh;
    out[4] = (uint8_t)mm;
    out[5] = (uint8_t)ss;
}

static void sony_a6400_patch_slot_a(uint8_t slot[128])
{
    if (slot[0] != 0x20) {
        return;
    }
    if (!sony_a6400_sd_bus && !sony_a6400_hdmi_cec_dev &&
        !sony_a6400_pcie_sd_bus[0] && !sony_a6400_pcie_sd_bus[1] &&
        !sony_a6400_movie_codec_hle &&
        !(sony_a6400_rear_controls &&
          (sony_a6400_front_pressed || sony_a6400_cakey_latch ||
           sony_a6400_power_off))) {
        return;
    }
    if (sony_a6400_movie_codec_hle) {
        uint64_t elapsed_s =
            (uint64_t)qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) /
            NANOSECONDS_PER_SECOND;
        sony_a6400_advance_rtc(slot + 7, slot + 7, elapsed_s);
    }
    /* Captured ORIL 0x63A755C6 decodes slot A byte 2 bit 4 as SD0 presence. */
    if (sony_a6400_sd_bus) {
        slot[2] &= ~BIT(4);
        if (sdbus_get_inserted(sony_a6400_sd_bus)) {
            slot[2] |= BIT(4);
        }
    }
    /*
     * PCIe reader media presence (E0813, E0816): slot 1 (function 0) is
     * slot A byte 2 bit 4, slot 2 (function 1) is bit 6.  Found by runs: a
     * sweep of byte 2 bits 0-3 and 5-7 for slot 2 powered the reader only
     * for bit 6.
     */
    for (int fn = 0; fn < 2; fn++) {
        if (sony_a6400_pcie_sd_bus[fn]) {
            unsigned bit = fn ? 6 : 4;

            slot[2] &= ~BIT(bit);
            if (sdbus_get_inserted(sony_a6400_pcie_sd_bus[fn])) {
                slot[2] |= BIT(bit);
            }
        }
    }
    /* Sub-micro Slot A byte 29 (CAkey2) bit 6 = HDMI cable HPD (0x63A64C7E). */
    if (sony_a6400_hdmi_cec_dev) {
        if (cxd90045_hdmi_is_plugged(sony_a6400_hdmi_cec_dev)) {
            slot[29] |= BIT(6);
        } else {
            slot[29] &= ~BIT(6);
        }
    }
    /* E0526: the OFF position clears CAkey1 bit 0. */
    if (sony_a6400_rear_controls || sony_a6400_power_off) {
        if (sony_a6400_power_off) {
            slot[28] &= ~BIT(0);
        }
        if (sony_a6400_rear_controls) {
            uint16_t keys = sony_a6400_front_pressed | sony_a6400_cakey_latch;
            slot[28] |= keys & (BIT(1) | BIT(2));
            slot[29] &= ~(keys >> 8);
            for (unsigned b = 0; b < 16; b++) {
                if ((sony_a6400_cakey_latch & (1u << b)) &&
                    !--sony_a6400_cakey_left[b]) {
                    sony_a6400_cakey_latch &= ~(1u << b);
                }
            }
        }
    }
    sony_a6400_submicro_crc(slot);
}

static size_t sony_a6400_submicro_slot_offset(uint8_t req_cmd, size_t fallback)
{
    if (req_cmd == 0x31) {
        return 256;
    }
    if (req_cmd == 0x61) {
        return 128;
    }
    if (req_cmd == 0x21) {
        return 0;
    }
    return fallback;
}

static void sony_a6400_submicro_xfer(void *opaque, int ch, uint32_t mode,
                                    uint8_t *buf, int len)
{
    uint8_t out[384];
    bool rx_only = ((mode & 0x20000000u) == 0);
    bool is_slot_tx = !rx_only && len > 0 &&
                      (buf[0] == 0x21 || buf[0] == 0x31 || buf[0] == 0x61);

    sony_a6400_sio_log(opaque, ch, mode, buf, len);
    if (sony_a6400_caif && len > 0 &&
        ((sony_a6400_caif->rx_active && sony_a6400_caif->rx_hdr_sent &&
          rx_only) || !is_slot_tx)) {
        Cxd90045CaifState *c = sony_a6400_caif;
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.caif: xfer ch=%d mode=0x%08x len=%d rx=%d hdr=%d "
                      "tx=%d rem=%u b0=0x%02x b1=0x%02x b2=0x%02x\n",
                      ch, mode, len, c->rx_active, c->rx_hdr_sent, c->tx_active,
                      c->rx_active ? c->rx_rem : c->tx_rem,
                      buf[0], len > 1 ? buf[1] : 0, len > 2 ? buf[2] : 0);
        if (c->rx_active) {
            if (!c->rx_hdr_sent && len == 8 &&
                buf[1] == 0 && buf[2] == 0 && buf[4] == 0 && buf[5] == 0) {
                uint8_t hdr[8] = {
                    0x00, c->cur_cat, c->cur_sub, 0x00,
                    (uint8_t)(c->cur_len & 0xFFu),
                    (uint8_t)(c->cur_len >> 8),
                    0x00, 0x00,
                };
                memcpy(buf, hdr, 8);
                c->rx_hdr_sent = true;
                sony_a6400_caif_hdr_wait_ticks = 0;
                if (sony_a6400_caif_capture_sync) {
                    caif_pulse_strobe(c, 1000);   /* body watchdog */
                } else {
                    timer_del(c->strobe_timer);
                }
                return;
            }
            if (c->rx_hdr_sent && (rx_only || !is_slot_tx)) {
                uint16_t take = (uint16_t)MIN((uint32_t)len, (uint32_t)c->rx_rem);
                if (sony_a6400_caif_capture_sync && c->rx_rem == c->cur_len) {
                    timer_del(c->strobe_timer);   /* body started */
                }
                memset(buf, 0, len);
                c->rx_rem -= take;
                if (c->rx_rem == 0) {
                    c->rx_active = false;
                    c->rx_hdr_sent = false;
                    sony_a6400_caif_rx_active = false;
                    timer_del(c->strobe_timer);
                    qemu_set_irq(qdev_get_gpio_in(sony_a6400_gpio,
                                                  CXD90045_SM_REQ_LINE), 0);
                    caif_kick_next_rx(c, (sony_a6400_caif_capture_sync &&
                                          c->cur_cat == 3 &&
                                          c->cur_sub == 5) ? 500 : 2000);
                }
                return;
            }
        }
        /* Post-boot CPU -> Sub-Micro command TX (e.g. (3, 4) CAP_SETTING) */
        if (!c->tx_active && len == 8) {
            if (buf[1] != 0 || buf[2] != 0 || buf[4] != 0 || buf[5] != 0) {
                uint16_t tlen = (uint16_t)buf[4] | ((uint16_t)buf[5] << 8);
                if (tlen > 0) {
                    c->tx_active = true;
                    c->tx_rem = tlen;
                    sony_a6400_caif_tx_active = true;
                    caif_pulse_strobe(c, 200);
                }
            }
            return;
        }
        if (c->tx_active) {
            uint16_t take = (uint16_t)MIN((uint32_t)len, (uint32_t)c->tx_rem);
            c->tx_rem -= take;
            if (c->tx_rem == 0) {
                c->tx_active = false;
                sony_a6400_caif_tx_active = false;
                timer_del(c->strobe_timer);
            } else {
                caif_pulse_strobe(c, 200);
            }
            return;
        }
    }
    if (!sony_a6400_sm_loaded || len < 128) {
        return;
    }
    size_t n = (size_t)MIN(len, 384) & ~(size_t)127;
    for (size_t off = 0; off + 128 <= n; off += 128) {
        unsigned k = sony_a6400_sm_mem_enabled ?
                     sony_a6400_submicro_mem_pos(buf[off]) : 2;
        if (k < 2 && sony_a6400_sm_rd_due[k]) {
            sony_a6400_sm_rd_due[k] = false;
            sony_a6400_submicro_mem_reply(k, out + off);
        } else {
            size_t slot_off = sony_a6400_submicro_slot_offset(
                buf[off], k < 2 ? k * 128 : (off == 0 ? 0 : 256));
            memcpy(out + off, sony_a6400_sm_frames + slot_off, 128);
            if (out[off] == 0x20) {
                sony_a6400_patch_slot_a(out + off);
            } else if (sony_a6400_sm_lens_power && buf[off] == 0x31 &&
                       out[off] == 0x30) {
                sony_a6400_submicro_lens_reply(buf + off, out + off);
            }
        }
        if (k < 2) {
            sony_a6400_submicro_mem_tx(k, buf + off);
        }
    }
    memcpy(buf, out, n);
}

static char *sony_a6400_get_sm_file(Object *obj, Error **errp)
{
    return g_strdup(sony_a6400_sm_file);
}

static bool sony_a6400_get_sm_mem(Object *obj, Error **errp)
{
    return sony_a6400_sm_mem_enabled;
}

static void sony_a6400_set_sm_mem(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "submicro-mem is a startup option");
        return;
    }
    sony_a6400_sm_mem_enabled = enabled;
}

static bool sony_a6400_get_sm_lens_power(Object *obj, Error **errp)
{
    return sony_a6400_sm_lens_power;
}

static void sony_a6400_set_sm_lens_power(Object *obj, bool enabled, Error **errp)
{
    sony_a6400_sm_lens_power = enabled;
}

static bool sony_a6400_get_sm_synthetic(Object *obj, Error **errp)
{
    return sony_a6400_sm_synthetic;
}

static void sony_a6400_set_sm_synthetic(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "submicro-synthetic is a startup option");
        return;
    }
    sony_a6400_sm_synthetic = enabled;
}

/*
 * "hostwin" (developer option, not a hardware model): a host file mapped as shared RAM at
 * PA 0x50000000 (16 MiB, between RAM bank 0 and bank 1, unused by the CXD90045 map). The host
 * writes test files into it and a guest helper copies them out through /dev/mem, so test inputs
 * reach a running guest without the serial console (emulators/qemu-a6400/tools/warm.py, hostwin_get).
 */
#define CXD90045_HOSTWIN_PA   0x50000000ULL
#define CXD90045_HOSTWIN_SIZE 0x01000000ULL
static char *sony_a6400_hostwin;

static char *sony_a6400_get_hostwin(Object *obj, Error **errp)
{
    return g_strdup(sony_a6400_hostwin);
}

static void sony_a6400_set_hostwin(Object *obj, const char *value, Error **errp)
{
    g_free(sony_a6400_hostwin);
    sony_a6400_hostwin = g_strdup(value);
}

static void sony_a6400_set_sm_file(Object *obj, const char *value,
                                   Error **errp)
{
    g_free(sony_a6400_sm_file);
    sony_a6400_sm_file = g_strdup(value);
}

typedef struct SonyA6400BoardMig {
    QEMUTimer *sm_timer;
    int32_t sm_step;
    bool sm_in_pulse;
    uint8_t sm_frames[384];
    bool sm_loaded;
    uint16_t front_pressed;
    bool power_off;
    bool af_lever_low;
    bool eye_sensor_low;
    bool shutter_half;
    bool shutter_full;
    uint16_t wheel_count;
    int32_t adc_owner[2];
    bool sm_rd_cur[2];
    bool sm_rd_due[2];
    uint8_t sm_rd_cur_hdr[2 * 5];
    uint8_t sm_rd_due_hdr[2 * 5];
    uint8_t sm_next_pos;
    uint8_t sm_mem[4 * 0x180];
    uint16_t cakey_latch;
    uint8_t cakey_left[16];
    int32_t a7c_mode_dial_pos;
    int32_t a7c_ev_dial;
} SonyA6400BoardMig;

static SonyA6400BoardMig sony_a6400_board_mig;

static int sony_a6400_board_pre_save(void *opaque)
{
    SonyA6400BoardMig *m = opaque;
    m->sm_timer = sony_a6400_sm_timer;
    m->sm_step = sony_a6400_sm_step;
    m->sm_in_pulse = sony_a6400_sm_in_pulse;
    memcpy(m->sm_frames, sony_a6400_sm_frames, sizeof(m->sm_frames));
    m->sm_loaded = sony_a6400_sm_loaded;
    m->front_pressed = sony_a6400_front_pressed;
    m->power_off = sony_a6400_power_off;
    m->af_lever_low = sony_a6400_af_lever_low;
    m->eye_sensor_low = sony_a6400_eye_sensor_low;
    m->shutter_half = sony_a6400_shutter_half;
    m->shutter_full = sony_a6400_shutter_full;
    m->wheel_count = sony_a6400_wheel_count;
    m->adc_owner[0] = (int32_t)sony_a6400_adc_owner[0];
    m->adc_owner[1] = (int32_t)sony_a6400_adc_owner[1];
    memcpy(m->sm_rd_cur, sony_a6400_sm_rd_cur, sizeof(m->sm_rd_cur));
    memcpy(m->sm_rd_due, sony_a6400_sm_rd_due, sizeof(m->sm_rd_due));
    memcpy(m->sm_rd_cur_hdr, sony_a6400_sm_rd_cur_hdr, sizeof(m->sm_rd_cur_hdr));
    memcpy(m->sm_rd_due_hdr, sony_a6400_sm_rd_due_hdr, sizeof(m->sm_rd_due_hdr));
    m->sm_next_pos = sony_a6400_sm_next_pos;
    memcpy(m->sm_mem, sony_a6400_sm_mem, sizeof(m->sm_mem));
    m->cakey_latch = sony_a6400_cakey_latch;
    memcpy(m->cakey_left, sony_a6400_cakey_left, sizeof(m->cakey_left));
    m->a7c_mode_dial_pos = (int32_t)sony_a7c_mode_dial_pos;
    m->a7c_ev_dial = (int32_t)sony_a7c_ev_dial;
    return 0;
}

static int sony_a6400_board_post_load(void *opaque, int version_id)
{
    SonyA6400BoardMig *m = opaque;
    sony_a6400_sm_step = m->sm_step;
    sony_a6400_sm_in_pulse = (version_id >= 2)
        ? m->sm_in_pulse
        : (!sony_a6400_caif_is_busy() && sony_a6400_sm_step != 0);
    memcpy(sony_a6400_sm_frames, m->sm_frames, sizeof(m->sm_frames));
    sony_a6400_sm_loaded = m->sm_loaded;
    sony_a6400_front_pressed = m->front_pressed;
    sony_a6400_power_off = m->power_off;
    sony_a6400_af_lever_low = m->af_lever_low;
    sony_a6400_eye_sensor_low = m->eye_sensor_low;
    sony_a6400_shutter_half = m->shutter_half;
    sony_a6400_shutter_full = m->shutter_full;
    sony_a6400_wheel_count = m->wheel_count;
    sony_a6400_adc_owner[0] = (QKeyCode)m->adc_owner[0];
    sony_a6400_adc_owner[1] = (QKeyCode)m->adc_owner[1];
    if (sony_a6400_sm_mem_enabled) {
        memcpy(sony_a6400_sm_rd_cur, m->sm_rd_cur, sizeof(m->sm_rd_cur));
        memcpy(sony_a6400_sm_rd_due, m->sm_rd_due, sizeof(m->sm_rd_due));
        memcpy(sony_a6400_sm_rd_cur_hdr, m->sm_rd_cur_hdr,
               sizeof(m->sm_rd_cur_hdr));
        memcpy(sony_a6400_sm_rd_due_hdr, m->sm_rd_due_hdr,
               sizeof(m->sm_rd_due_hdr));
        sony_a6400_sm_next_pos = m->sm_next_pos & 1;
        memcpy(sony_a6400_sm_mem, m->sm_mem, sizeof(m->sm_mem));
    }
    sony_a6400_cakey_latch = m->cakey_latch;
    memcpy(sony_a6400_cakey_left, m->cakey_left, sizeof(m->cakey_left));
    if (sony_body_is_a7c()) {
        sony_a7c_set_mode_dial(m->a7c_mode_dial_pos);
        sony_a7c_set_ev_dial(m->a7c_ev_dial);
    }
    return 0;
}

static bool sony_a6400_board_sm_mem_needed(void *opaque)
{
    return sony_a6400_sm_mem_enabled;
}

static bool sony_a6400_board_a7c_needed(void *opaque)
{
    SonyA6400BoardMig *m = opaque;
    return sony_body_is_a7c() || m->cakey_latch != 0;
}

static const VMStateDescription vmstate_sony_a6400_board_a7c = {
    .name = "sony-a6400-board/a7c",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sony_a6400_board_a7c_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT16(cakey_latch, SonyA6400BoardMig),
        VMSTATE_UINT8_ARRAY(cakey_left, SonyA6400BoardMig, 16),
        VMSTATE_INT32(a7c_mode_dial_pos, SonyA6400BoardMig),
        VMSTATE_INT32(a7c_ev_dial, SonyA6400BoardMig),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_sony_a6400_board_sm_mem = {
    .name = "sony-a6400-board/submicro-mem",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sony_a6400_board_sm_mem_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL_ARRAY(sm_rd_cur, SonyA6400BoardMig, 2),
        VMSTATE_BOOL_ARRAY(sm_rd_due, SonyA6400BoardMig, 2),
        VMSTATE_UINT8_ARRAY(sm_rd_cur_hdr, SonyA6400BoardMig, 2 * 5),
        VMSTATE_UINT8_ARRAY(sm_rd_due_hdr, SonyA6400BoardMig, 2 * 5),
        VMSTATE_UINT8(sm_next_pos, SonyA6400BoardMig),
        VMSTATE_UINT8_ARRAY(sm_mem, SonyA6400BoardMig, 4 * 0x180),
        VMSTATE_END_OF_LIST()
    },
};

static const VMStateDescription vmstate_sony_a6400_board = {
    .name = "sony-a6400-board",
    .version_id = 2,
    .minimum_version_id = 1,
    .pre_save = sony_a6400_board_pre_save,
    .post_load = sony_a6400_board_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(sm_timer, SonyA6400BoardMig),
        VMSTATE_INT32(sm_step, SonyA6400BoardMig),
        VMSTATE_BOOL_V(sm_in_pulse, SonyA6400BoardMig, 2),
        VMSTATE_UINT8_ARRAY(sm_frames, SonyA6400BoardMig, 384),
        VMSTATE_BOOL(sm_loaded, SonyA6400BoardMig),
        VMSTATE_UINT16(front_pressed, SonyA6400BoardMig),
        VMSTATE_BOOL(power_off, SonyA6400BoardMig),
        VMSTATE_BOOL(af_lever_low, SonyA6400BoardMig),
        VMSTATE_BOOL(eye_sensor_low, SonyA6400BoardMig),
        VMSTATE_BOOL(shutter_half, SonyA6400BoardMig),
        VMSTATE_BOOL(shutter_full, SonyA6400BoardMig),
        VMSTATE_UINT16(wheel_count, SonyA6400BoardMig),
        VMSTATE_INT32_ARRAY(adc_owner, SonyA6400BoardMig, 2),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_sony_a6400_board_sm_mem,
        &vmstate_sony_a6400_board_a7c,
        NULL
    }
};

typedef struct CxdOptTimerMig {
    QEMUTimer *t;
} CxdOptTimerMig;

static const VMStateDescription vmstate_cxd_opt_timer = {
    .name = "cxd90045-opt-timer",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(t, CxdOptTimerMig),
        VMSTATE_END_OF_LIST()
    }
};

/*
 * Multi-body CXD90045 hardware catalog matching DEFAULT_REGISTRY in
 * src/a6400/targets/catalog.py (8 modeled camera bodies).
 */
typedef struct SonyBodyProfile {
    const char *machine_name;
    const char *target_id;
    const char *short_alias;
    const char *desc;
    bool has_evf;       /* false on EVF-less ZV-E10 -> P0.2 idle high */
    bool has_ibis_imu;  /* 6-axis gyro/accel responder on SIO ch4 */
    bool has_dual_sd;   /* second SDHCI removable slot at mmc2 (0xF0302000) */
    bool full_frame;    /* defaults kit E-mount lens to FE 50mm F1.8 vs PZ1650 */
    uint64_t ram1_size; /* RAM bank 1 size at 0x80000000 */
    uint64_t sg_clock_hz;     /* E9317: CamPig SG raster clock (Hz) */
    uint32_t vph_aif_busy_us; /* E9317: VPH AIF busy duration (us, 0 = vsync) */
} SonyBodyProfile;

static const SonyBodyProfile sony_body_profiles[] = {
    {
        "sony-a6400",  "ilce_6400",  "a6400",
        "Sony ILCE-6400 (BIONZ X / CXD90045)",
        true,  false, false, false, CXD90045_RAM1_SIZE, SGC1_CLOCK_HZ, 0,
    },
    {
        "sony-a6400a", "ilce_6400a", "a6400a",
        "Sony ILCE-6400A (BIONZ X / CXD90045, J3 panel)",
        true,  false, false, false, CXD90045_RAM1_SIZE, SGC1_CLOCK_HZ, 0,
    },
    {
        "sony-zve10",  "zv_e10",     "zve10",
        "Sony ZV-E10 (BIONZ X / CXD90045, vari-angle, no EVF)",
        false, true,  false, false, CXD90045_RAM1_SIZE, SGC1_CLOCK_HZ, 0,
    },
    {
        "sony-a6100",  "ilce_6100",  "a6100",
        "Sony ILCE-6100 (BIONZ X / CXD90045)",
        true,  false, false, false, CXD90045_RAM1_SIZE, SGC1_CLOCK_HZ, 0,
    },
    {
        "sony-a6600",  "ilce_6600",  "a6600",
        "Sony ILCE-6600 (BIONZ X / CXD90045, IBIS)",
        true,  true,  false, false, CXD90045_RAM1_SIZE, SGC1_CLOCK_HZ, 0,
    },
    {
        "sony-a7c",    "ilce_7c",    "a7c",
        "Sony ILCE-7C (BIONZ X / CXD90045, Full-Frame IBIS)",
        true,  true,  false, true, 256 * MiB, 43156837ULL, 2000,
    },
    {
        "sony-a7m3",   "ilce_7m3",   "a7m3",
        "Sony ILCE-7M3 (BIONZ X / CXD90045, Full-Frame IBIS, Dual SD)",
        true,  true,  true,  true, CXD90045_RAM1_SIZE, SGC1_CLOCK_HZ, 0,
    },
    {
        "sony-a7rm4a", "ilce_7rm4a", "a7rm4a",
        "Sony ILCE-7RM4A (BIONZ X / CXD90045, Full-Frame IBIS, Dual SD, J3)",
        true,  true,  true,  true, CXD90045_RAM1_SIZE, SGC1_CLOCK_HZ, 0,
    },
};

static char *sony_a6400_camera_model;
static const SonyBodyProfile *sony_active_body = &sony_body_profiles[0];

static bool sony_body_is_a7c(void)
{
    return sony_active_body &&
           strcmp(sony_active_body->target_id, "ilce_7c") == 0;
}
static bool sony_a6400_peripherals;
static bool sony_a6400_touchscreen;
static bool sony_a6400_bcm4339;
static bool sony_a6400_hdmi_cec;
static bool sony_a6400_hdmi_plugged = true;
static DeviceState *sony_a6400_hdmi_dev;
static bool sony_a6400_audio_io;
static bool sony_a6400_audio_mic_plugged;
static char *sony_a6400_audio_input;
static char *sony_a6400_emount_lens;
static uint64_t sony_a6400_sg_clock_hz;
static int sony_a6400_vph_aif_busy = -1;

static uint64_t sony_active_ram1_size(void)
{
    return sony_active_body ? sony_active_body->ram1_size : CXD90045_RAM1_SIZE;
}

static uint64_t sony_active_sg_clock_hz(void)
{
    if (sony_a6400_sg_clock_hz) {
        return sony_a6400_sg_clock_hz;
    }
    return sony_active_body ? sony_active_body->sg_clock_hz : SGC1_CLOCK_HZ;
}

static const SonyBodyProfile *sony_find_body_profile(const char *key)
{
    if (!key || !*key) {
        return NULL;
    }
    for (size_t i = 0; i < ARRAY_SIZE(sony_body_profiles); i++) {
        const SonyBodyProfile *p = &sony_body_profiles[i];
        if (g_ascii_strcasecmp(key, p->machine_name) == 0 ||
            g_ascii_strcasecmp(key, p->target_id) == 0 ||
            g_ascii_strcasecmp(key, p->short_alias) == 0) {
            return p;
        }
    }
    return NULL;
}

static char *sony_get_camera_model(Object *obj, Error **errp)
{
    if (sony_a6400_camera_model && *sony_a6400_camera_model) {
        const SonyBodyProfile *p = sony_find_body_profile(sony_a6400_camera_model);
        return g_strdup(p ? p->target_id : sony_a6400_camera_model);
    }
    MachineClass *mc = MACHINE_GET_CLASS(obj);
    const SonyBodyProfile *p = sony_find_body_profile(mc->name);
    return g_strdup(p ? p->target_id : "ilce_6400");
}

static void sony_set_camera_model(Object *obj, const char *value, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "camera-model is a startup option");
        return;
    }
    if (value && *value && !sony_find_body_profile(value)) {
        error_setg(errp, "unknown CXD90045 camera-model '%s' (expected "
                   "ilce_6400, ilce_6400a, zv_e10, ilce_6100, ilce_6600, "
                   "ilce_7c, ilce_7m3, or ilce_7rm4a)", value);
        return;
    }
    g_free(sony_a6400_camera_model);
    sony_a6400_camera_model = g_strdup(value);
}

static const SonyBodyProfile *sony_resolve_prop_body(Object *obj)
{
    if (sony_a6400_camera_model && *sony_a6400_camera_model) {
        const SonyBodyProfile *p = sony_find_body_profile(sony_a6400_camera_model);
        if (p) {
            return p;
        }
    }
    return sony_find_body_profile(MACHINE_GET_CLASS(obj)->name);
}

static void sony_get_sg_clock_hz(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    const SonyBodyProfile *p = sony_resolve_prop_body(obj);
    uint64_t value = sony_a6400_sg_clock_hz
        ? sony_a6400_sg_clock_hz
        : (p ? p->sg_clock_hz : SGC1_CLOCK_HZ);
    visit_type_uint64(v, name, &value, errp);
}

static void sony_set_sg_clock_hz(Object *obj, Visitor *v, const char *name,
                                 void *opaque, Error **errp)
{
    uint64_t value = 0;
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "sg-clock-hz is a startup option");
        return;
    }
    if (!visit_type_uint64(v, name, &value, errp)) {
        return;
    }
    sony_a6400_sg_clock_hz = value;
}

static bool sony_get_vph_aif_busy(Object *obj, Error **errp)
{
    if (sony_a6400_vph_aif_busy >= 0) {
        return sony_a6400_vph_aif_busy != 0;
    }
    const SonyBodyProfile *p = sony_resolve_prop_body(obj);
    return p ? (p->vph_aif_busy_us > 0) : false;
}

static void sony_set_vph_aif_busy(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "vph-aif-busy is a startup option");
        return;
    }
    sony_a6400_vph_aif_busy = enabled ? 1 : 0;
}

static bool sony_get_peripherals(Object *obj, Error **errp)
{
    return sony_a6400_peripherals;
}

static void sony_set_peripherals(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "peripherals is a startup option");
        return;
    }
    sony_a6400_peripherals = enabled;
}

static bool sony_get_touchscreen(Object *obj, Error **errp)
{
    return sony_a6400_touchscreen || sony_a6400_peripherals;
}

static void sony_set_touchscreen(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "touchscreen is a startup option");
        return;
    }
    sony_a6400_touchscreen = enabled;
}

static bool sony_get_bcm4339(Object *obj, Error **errp)
{
    return sony_a6400_bcm4339 || sony_a6400_peripherals;
}

static void sony_set_bcm4339(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "bcm4339 is a startup option");
        return;
    }
    sony_a6400_bcm4339 = enabled;
}

static bool sony_get_hdmi_cec(Object *obj, Error **errp)
{
    return sony_a6400_hdmi_cec || sony_a6400_peripherals;
}

static void sony_set_hdmi_cec(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "hdmi-cec is a startup option");
        return;
    }
    sony_a6400_hdmi_cec = enabled;
}

static bool sony_get_hdmi_plugged(Object *obj, Error **errp)
{
    if (sony_a6400_hdmi_dev) {
        return object_property_get_bool(OBJECT(sony_a6400_hdmi_dev),
                                        "hdmi-plugged", errp);
    }
    return (sony_a6400_hdmi_cec || sony_a6400_peripherals) &&
           sony_a6400_hdmi_plugged;
}

static void sony_set_hdmi_plugged(Object *obj, bool enabled, Error **errp)
{
    sony_a6400_hdmi_plugged = enabled;
    if (sony_a6400_hdmi_dev) {
        object_property_set_bool(OBJECT(sony_a6400_hdmi_dev),
                                 "hdmi-plugged", enabled, errp);
    }
}

static bool sony_get_audio_io(Object *obj, Error **errp)
{
    return sony_a6400_audio_io || sony_a6400_peripherals;
}

static void sony_set_audio_io(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "audio-io is a startup option");
        return;
    }
    sony_a6400_audio_io = enabled;
}

static bool sony_get_audio_mic_plugged(Object *obj, Error **errp)
{
    return sony_a6400_audio_mic_plugged;
}

static void sony_set_audio_mic_plugged(Object *obj, bool enabled, Error **errp)
{
    sony_a6400_audio_mic_plugged = enabled;
}

static char *sony_get_audio_input(Object *obj, Error **errp)
{
    return g_strdup(sony_a6400_audio_input ? sony_a6400_audio_input : "sine440");
}

static void sony_set_audio_input(Object *obj, const char *value, Error **errp)
{
    g_free(sony_a6400_audio_input);
    sony_a6400_audio_input = g_strdup(value);
}

static char *sony_get_emount_lens(Object *obj, Error **errp)
{
    if (sony_a6400_emount_lens && *sony_a6400_emount_lens) {
        return g_strdup(sony_a6400_emount_lens);
    }
    if (sony_a6400_peripherals) {
        return g_strdup(sony_active_body->full_frame ? "fe50f18" : "selp1650");
    }
    return g_strdup("none");
}

static void sony_set_emount_lens(Object *obj, const char *value, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "emount-lens is a startup option");
        return;
    }
    g_free(sony_a6400_emount_lens);
    sony_a6400_emount_lens = g_strdup(value);
}

static bool sony_get_clkrst_model(Object *obj, Error **errp)
{
    return sony_a6400_clkrst_model;
}

static void sony_set_clkrst_model(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "clkrst-model is a startup option");
        return;
    }
    sony_a6400_clkrst_model = enabled;
}

static bool sony_get_pmic_reset(Object *obj, Error **errp)
{
    return sony_a6400_pmic_reset;
}

static void sony_set_pmic_reset(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "pmic-reset is a startup option");
        return;
    }
    sony_a6400_pmic_reset = enabled;
}

static bool sony_get_sd_uhs_u3(Object *obj, Error **errp)
{
    return sony_a6400_sd_uhs_u3;
}

static void sony_set_sd_uhs_u3(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "sd-uhs-u3 is a startup option");
        return;
    }
    sony_a6400_sd_uhs_u3 = enabled;
}

static bool sony_get_power_off(Object *obj, Error **errp)
{
    return sony_a6400_power_off;
}

static void sony_set_power_off(Object *obj, bool enabled, Error **errp)
{
    sony_a6400_power_off = enabled;
}

static bool sony_get_remote_suspend_bypass(Object *obj, Error **errp)
{
    return sony_a6400_remote_suspend_bypass;
}

static void sony_set_remote_suspend_bypass(Object *obj, bool enabled,
                                           Error **errp)
{
    sony_a6400_remote_suspend_bypass = enabled;
}

static bool sony_get_caif_capture_sync(Object *obj, Error **errp)
{
    return sony_a6400_caif_capture_sync;
}

static void sony_set_caif_capture_sync(Object *obj, bool enabled,
                                       Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "caif-capture-sync is a startup option");
        return;
    }
    sony_a6400_caif_capture_sync = enabled;
}

static bool sony_get_caif_frame_pad(Object *obj, Error **errp)
{
    return sony_a6400_caif_frame_pad;
}

static void sony_set_caif_frame_pad(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "caif-frame-pad is a startup option");
        return;
    }
    sony_a6400_caif_frame_pad = enabled;
}

static bool sony_get_still_capture(Object *obj, Error **errp)
{
    return sony_a6400_still_capture;
}

static void sony_set_still_capture(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "still-capture is a startup option");
        return;
    }
    sony_a6400_still_capture = enabled;
}

static bool sony_get_movie_codec_hle(Object *obj, Error **errp)
{
    return sony_a6400_movie_codec_hle;
}

static void sony_set_movie_codec_hle(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "movie-codec-hle is a startup option");
        return;
    }
    sony_a6400_movie_codec_hle = enabled;
}

static bool sony_get_movie_60p_clock(Object *obj, Error **errp)
{
    return sony_a6400_movie_60p_clock;
}

static void sony_set_movie_60p_clock(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "movie-60p-clock is a startup option");
        return;
    }
    sony_a6400_movie_60p_clock = enabled;
}

static bool sony_a6400_dfe_sensor;
static bool sony_a6400_dfe_path_end;
static bool sony_a6400_sysv_cold;
static bool sony_a6400_ccnr_movie_stripes;

static bool sony_get_ccnr_movie_stripes(Object *obj, Error **errp)
{
    return sony_a6400_ccnr_movie_stripes;
}

static void sony_set_ccnr_movie_stripes(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "ccnr-movie-stripes is a startup option");
        return;
    }
    sony_a6400_ccnr_movie_stripes = enabled;
}

static bool sony_get_dfe_path_end(Object *obj, Error **errp)
{
    return sony_a6400_dfe_path_end;
}

static void sony_set_dfe_path_end(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "dfe-path-end is a startup option");
        return;
    }
    sony_a6400_dfe_path_end = enabled;
}

static bool sony_get_dfe_sensor(Object *obj, Error **errp)
{
    return sony_a6400_dfe_sensor;
}

static void sony_set_dfe_sensor(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "dfe-sensor is a startup option");
        return;
    }
    sony_a6400_dfe_sensor = enabled;
}

static bool sony_a6400_imola_static_luma;

static bool sony_get_imola_static_luma(Object *obj, Error **errp)
{
    return sony_a6400_imola_static_luma;
}

static void sony_set_imola_static_luma(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "imola-static-luma is a startup option");
        return;
    }
    sony_a6400_imola_static_luma = enabled;
}

static bool sony_get_sysv_cold(Object *obj, Error **errp)
{
    return sony_a6400_sysv_cold;
}

static void sony_set_sysv_cold(Object *obj, bool enabled, Error **errp)
{
    if (phase_check(PHASE_MACHINE_INITIALIZED)) {
        error_setg(errp, "sysv-cold is a startup option");
        return;
    }
    sony_a6400_sysv_cold = enabled;
}

/*
 * Stationary 6-axis MEMS IMU responder on SIO channel 4 (0xF2405800, IRQ 205)
 * for IBIS and active-gyro bodies (ZV-E10, ILCE-6600, ILCE-7C, ILCE-7M3,
 * ILCE-7RM4A): answers SPI register reads (bit 7 = 1) with WHO_AM_I = 0x69,
 * gyro = [0, 0, 0], and accel = [0, 0, +16384 (+1g)].
 */
static void sony_cxd90045_imu_xfer(void *opaque, int ch, uint32_t mode,
                                   uint8_t *buf, int len)
{
    sony_a6400_sio_log(opaque, ch, mode, buf, len);
    if (len < 2 || !(buf[0] & 0x80)) {
        return;
    }
    uint8_t reg = buf[0] & 0x7Fu;
    buf[0] = 0x00;
    for (int i = 1; i < len; i++) {
        uint8_t r = (uint8_t)(reg + (i - 1));
        switch (r) {
        case 0x0F: /* WHO_AM_I (BMI160/LSM6DS-style IMU ID) */
        case 0x75: /* MPU-style WHO_AM_I */
            buf[i] = 0x69;
            break;
        case 0x1E: /* STATUS: gyro + accel data ready */
            buf[i] = 0x03;
            break;
        case 0x2C: /* Accel Z low (+1g = 0x4000 LE) */
            buf[i] = 0x00;
            break;
        case 0x2D: /* Accel Z high */
            buf[i] = 0x40;
            break;
        case 0x3F: /* Big-endian Accel Z high (+1g = 0x4000 BE) */
            buf[i] = 0x40;
            break;
        default:
            buf[i] = 0x00;
            break;
        }
    }
}

/*
 * L0137: SA core 4 (base 0xF35D0000, index 4 of av-cam's SA base pool) ID
 * words.  av-cam 0x63A7ED50 compares them with the firmware constant
 * "SA1_V1.0SA5_V1.0" (F-0136); only the ID is evidenced, so the rest of the
 * core is left unmodelled (no IRQs, no other registers).  Expected value
 * from firmware, not a bus capture.
 */
static const uint8_t cxd90045_sa4_id[16] = {
    'S', 'A', '1', '_', 'V', '1', '.', '0',
    'S', 'A', '5', '_', 'V', '1', '.', '0',
};

static uint64_t cxd90045_sa4_id_read(void *opaque, hwaddr off, unsigned size)
{
    uint64_t v = 0;
    unsigned i;

    for (i = 0; i < size; i++) {
        v |= (uint64_t)cxd90045_sa4_id[(off + i) & 0xF] << (i * 8);
    }
    return v;
}

static void cxd90045_sa4_id_write(void *opaque, hwaddr off, uint64_t v,
                                  unsigned size)
{
    qemu_log_mask(LOG_UNIMP,
                  "cxd90045.sa4-id: write +0x%x size %u value 0x%" PRIx64
                  " ignored\n", (unsigned)off, size, v);
}

static const MemoryRegionOps cxd90045_sa4_id_ops = {
    .read = cxd90045_sa4_id_read,
    .write = cxd90045_sa4_id_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void sony_a6400_init(MachineState *machine)
{
    MachineClass *mc = MACHINE_GET_CLASS(machine);
    const SonyBodyProfile *body =
        sony_find_body_profile(sony_a6400_camera_model);
    if (!body) {
        body = sony_find_body_profile(mc->name);
    }
    if (!body) {
        body = &sony_body_profiles[0];
    }
    sony_active_body = body;
    if (sony_a6400_ccnr_movie_stripes &&
        (strcmp(mc->name, "sony-a6400") ||
         strcmp(body->target_id, "ilce_6400") ||
         !sony_a6400_movie_codec_hle)) {
        error_report("ccnr-movie-stripes=on requires ILCE-6400 "
                     "and movie-codec-hle=on");
        exit(1);
    }
    sony_a6400_hdmi_cec_dev = NULL;
    sony_a6400_caif = NULL;
    sony_a6400_caif_rx_active = false;
    sony_a6400_caif_tx_active = false;
    sony_a6400_gpdmac1 = NULL;
    sony_a6400_rc0_core = NULL;
    sony_a6400_rc0_aif = NULL;
    sony_a6400_rc1_core = NULL;
    sony_a6400_rc1_aif = NULL;
    sony_a6400_frames_split = NULL;
    sony_a6400_fe_dev = NULL;
    if (strcmp(body->target_id, "ilce_6400a") == 0) {
        sony_active_gate_force_pa = GATE_FORCE_PA_A6400A;
        sony_active_entry_force_pa = ENTRY_FORCE_PA_A6400A;
        sony_active_entry_force_s_pa = ENTRY_FORCE_S_PA_A6400A;
    } else {
        sony_active_gate_force_pa = GATE_FORCE_PA_A6400;
        sony_active_entry_force_pa = ENTRY_FORCE_PA_A6400;
        sony_active_entry_force_s_pa = ENTRY_FORCE_S_PA_A6400;
    }

    bool touch_on = sony_a6400_touchscreen || sony_a6400_peripherals;
    bool bcm4339_on = sony_a6400_bcm4339 || sony_a6400_peripherals;
    bool hdmi_cec_on = sony_a6400_hdmi_cec || sony_a6400_peripherals;
    bool audio_io_on = sony_a6400_audio_io || sony_a6400_peripherals;
    if (sony_a6400_movie_60p_clock &&
        (strcmp(mc->name, "sony-a6400") || strcmp(body->target_id, "ilce_6400") ||
         !sony_a6400_movie_codec_hle || !audio_io_on)) {
        error_report("movie-60p-clock=on requires ILCE-6400, movie-codec-hle=on "
                     "and audio-io=on or peripherals=on");
        exit(1);
    }
    const char *lens_cfg = (sony_a6400_emount_lens && *sony_a6400_emount_lens) ?
        sony_a6400_emount_lens :
        (sony_a6400_peripherals ?
         (body->full_frame ? "fe50f18" : "selp1650") : NULL);
    bool lens_on = lens_cfg && strcmp(lens_cfg, "none") != 0 &&
                   strcmp(lens_cfg, "off") != 0;
    if (lens_on) {
        sony_a6400_sm_lens_power = true;
    }

    bool liveview = sony_a6400_liveview_source && *sony_a6400_liveview_source;
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *ram0 = g_new(MemoryRegion, 1);
    MemoryRegion *ram1 = g_new(MemoryRegion, 1);
    MemoryRegion *sram = g_new(MemoryRegion, 1);
    CxdRwStub *sugi_clk;
    DeviceState *a9mp;
    DeviceState *i2c0_dev = NULL;
    DeviceState *vph_dev = NULL;
    DeviceState *audio = NULL;
    DeviceState *imola = sony_a6400_movie_codec_hle ? qdev_new("cxd90045-imola") : NULL;
    DeviceState *movie_clock = (sony_body_is_a7c() || sony_a6400_movie_60p_clock)
                               ? imola : NULL;
    SysBusDevice *sbd;
    qemu_irq pic[CXD90045_NUM_IRQS];
    unsigned ncpu = machine->smp.cpus;
    ARMCPU *cpus[CXD90045_MAX_CPUS];
    DeviceState *timer;
    BlockBackend *sd_blk;
    BlockBackend *sd2_blk;
    int i;

    if (sony_a6400_imola_static_luma &&
        (strcmp(mc->name, "sony-a6400") ||
         strcmp(body->target_id, "ilce_6400") || !imola)) {
        error_report("imola-static-luma=on requires ILCE-6400 "
                     "and movie-codec-hle=on");
        exit(1);
    }
    if (imola) {
        qdev_prop_set_bit(imola, "static-luma", sony_a6400_imola_static_luma);
    }
    sony_a6400_sd_bus = NULL;
    sony_a6400_pcie_sd_bus[0] = sony_a6400_pcie_sd_bus[1] = NULL;
    sony_a6400_hdmi_dev = NULL;

    for (unsigned c = 0; c < ncpu; c++) {
        Object *cpuobj = object_new(machine->cpu_type);
        object_property_set_bool(cpuobj, "has_el3", false, &error_fatal);
        if (object_property_find(cpuobj, "reset-cbar")) {
            object_property_set_int(cpuobj, "reset-cbar",
                                    CXD90045_PERIPH_BASE, &error_fatal);
        }
        /* secondaries run from reset too; they park in the mailbox stub */
        qdev_realize(DEVICE(cpuobj), NULL, &error_fatal);
        cpus[c] = ARM_CPU(cpuobj);
    }

    memory_region_init_ram(ram0, NULL, "sony_a6400.ram0",
                           CXD90045_RAM0_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, CXD90045_RAM0_BASE, ram0);

    memory_region_init_ram(ram1, NULL, "sony_a6400.ram1",
                           body->ram1_size, &error_fatal);
    memory_region_add_subregion(sysmem, CXD90045_RAM1_BASE, ram1);

    /* FW 2.03 allocates enc_bin_buf here. Still capture uses this window
     * outside the Linux RAM1 boot tag for the ARW payload (E0892).
     */
    if (sony_body_is_a7c() && sony_a6400_still_capture) {
        MemoryRegion *buf = g_new(MemoryRegion, 1);
        memory_region_init_ram(buf, NULL, "sony_a7c.enc-bin",
                               60 * MiB, &error_fatal);
        memory_region_add_subregion(sysmem, 0x96000000, buf);
    }

    /* FW 2.03 gives IMOLA this elementary-stream buffer in CREATE_CH.
     * PL330 reads the same bus addresses when draining the encoded data.
     * The Linux RAM1 boot tag describes only the lower 256 MiB (E0892).
     */
    if (sony_body_is_a7c() && sony_a6400_movie_codec_hle) {
        MemoryRegion *es = g_new(MemoryRegion, 1);
        MemoryRegion *staging = g_new(MemoryRegion, 1);

        /* The 240 MiB movie staging ring starts at 0x87000000. RAM1
         * already backs its first 144 MiB. XDMAC also reads the tail. */
        memory_region_init_ram(staging, NULL, "sony_a7c.movie-staging",
                               96 * MiB, &error_fatal);
        memory_region_add_subregion(sysmem, 0x90000000, staging);
        memory_region_init_ram(es, NULL, "sony_a7c.imola-es",
                               100 * MiB, &error_fatal);
        memory_region_add_subregion(sysmem, 0xB3800000, es);
    }

    memory_region_init_ram(sram, NULL, "sony_a6400.sram",
                           CXD90045_SRAM_SIZE, &error_fatal);
    memory_region_add_subregion(sysmem, CXD90045_SRAM_BASE, sram);

    if (sony_a6400_still_capture || sony_a6400_movie_codec_hle) {
        MemoryRegion *esram = g_new(MemoryRegion, 1);
        memory_region_init_ram(esram, NULL, "sony_a6400.esram",
                               7 * MiB, &error_fatal);
        memory_region_add_subregion(sysmem, 0xFE100000ULL, esram);
    }

    /*
     * ILCE-7C: the kernel maps 0xFD000000..0xFEFFFFFF 1:1 and av-cam keeps
     * live data past the 2 MiB + 128 KiB SRAM (e.g. 0xFE5F0B00 + 0x4948..0x4960
     * feed YC/image-pipeline objects; a NULL readback at 0xFE5F5450 crashed
     * liro-kliro_65 at 0x63daea30 in FW 2.03). Back 0xFE220000..0xFEFFFFFF
     * with RAM at low priority (-1) on sony-a7c so modelled devices win.
     */
    if (sony_body_is_a7c()) {
        MemoryRegion *xram = g_new(MemoryRegion, 1);
        memory_region_init_ram(
            xram, NULL, "sony_a7c.fe_xram",
            0xFF000000ULL - (CXD90045_SRAM_BASE + CXD90045_SRAM_SIZE),
            &error_fatal);
        memory_region_add_subregion_overlap(
            sysmem, CXD90045_SRAM_BASE + CXD90045_SRAM_SIZE, xram, -1);
    }

    a9mp = qdev_new(TYPE_A9MPCORE_PRIV);
    qdev_prop_set_uint32(a9mp, "num-cpu", ncpu);
    qdev_prop_set_uint32(a9mp, "num-irq", CXD90045_NUM_IRQS);
    sbd = SYS_BUS_DEVICE(a9mp);
    sysbus_realize_and_unref(sbd, &error_fatal);
    sysbus_mmio_map(sbd, 0, CXD90045_PERIPH_BASE);
    for (unsigned c = 0; c < ncpu; c++) {
        sysbus_connect_irq(sbd, c,
                           qdev_get_gpio_in(DEVICE(cpus[c]), ARM_CPU_IRQ));
        sysbus_connect_irq(sbd, c + ncpu,
                           qdev_get_gpio_in(DEVICE(cpus[c]), ARM_CPU_FIQ));
    }

    for (i = 0; i < CXD90045_NUM_IRQS - 32; i++) {
        pic[i] = qdev_get_gpio_in(a9mp, i);
    }

    pl011_create(CXD90045_UART0_BASE, pic[CXD90045_UART0_SPI], serial_hd(0));
    /*
     * UART3 is a second, independent PL011.  The kernel's udif table names it
     * "uart3" at 0xF2003000 (size 0x1000, IRQ 120) and AMBA-probes it as
     * uart_devs[3]; without the device the PrimeCell ID reads return 0 and
     * registration fails.  The stock pl011 already exposes PID 0x00141011 /
     * CID 0xB105F00D, matching the kernel's expected AMBA IDs.  No second
     * -serial is passed, so the chardev is NULL and UART0/console is untouched.
     */
    {
        Chardev *uart3_chr = serial_hd(1);
        if (!uart3_chr && bcm4339_on) {
            uart3_chr = cxd90045_bcm4339_bt_chardev_new("bcm4339-bt");
        }
        pl011_create(CXD90045_UART3_BASE, pic[CXD90045_UART3_SPI], uart3_chr);
    }

    timer = qdev_new("cxd4115-timer");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(timer), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(timer), 0, CXD90045_TIMER_BASE);
    for (i = 0; i < 16; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(timer), i,
                           pic[CXD90045_TIMER_IRQ0 + i - 32]);
    }

    if (sony_a6400_watchdog) {
        /*
         * One-channel CXD4115 instance with CTRL bit 31 = reset on match.
         * Expiry runs QEMU's -action watchdog= policy (default reset).  No
         * IRQ is connected: the kernel's wdt_intr is reached through GPIO
         * 0xF2915050, not through this channel [I].
         */
        DeviceState *wdt = qdev_new("cxd4115-timer");

        qdev_prop_set_uint32(wdt, "num-channels", 1);
        qdev_prop_set_bit(wdt, "watchdog", true);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(wdt), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(wdt), 0, CXD90045_WDT_BASE);
    }
    if (sony_a6400_work_dma && !lens_on) {
        cxd90045_create_work_dma(get_system_memory());
    }
    if (sony_a6400_f30a_fill) {
        cxd90045_create_f30a_fill(get_system_memory());
    }
    if (sony_a6400_ddrb_control) {
        cxd90045_create_ddrb_at(sysmem, CXD90045_DDRB_BASE, "cxd90045.ddrb",
                                sony_a6400_pmic_reset);
    }
    if (sony_a6400_lowmem_abort || sony_a6400_strict_bus_abort) {
        sony_a6400_create_lowmem_abort(sysmem, cpus, ncpu);
    }
    if (sony_a6400_hostwin && *sony_a6400_hostwin) {
#ifdef _WIN32
        error_report("sony-a6400: hostwin requires a POSIX host");
        exit(1);
#else
        MemoryRegion *win = g_new0(MemoryRegion, 1);
        if (!memory_region_init_ram_from_file(win, NULL, "a6400.hostwin", CXD90045_HOSTWIN_SIZE,
                                              0, RAM_SHARED, sony_a6400_hostwin, 0, &error_fatal)) {
            exit(1);
        }
        memory_region_add_subregion_overlap(sysmem, CXD90045_HOSTWIN_PA, win, 10);
#endif
    }

    /*
     * Catch-all for unmodelled peripherals (E0525): same behaviour as the
     * unassigned space it covers (reads 0, writes dropped, see
     * ignore_memory_transaction_failures), but every access is logged
     * under -d unimp so missing devices are visible instead of silent.
     * A global read-back register file here broke dwc3 (a self-clearing
     * reset bit read back as set: "failed to initialize core", -110), so
     * read-back is applied per block below (E0528).
     */
    create_unimplemented_device("cxd90045.unmodelled", 0xF0000000ULL,
                                0x08000000ULL);
    if (liveview) {
        sony_a6400_create_liveview_pipeline(machine, sysmem, pic);
    } else if (sony_a6400_sgc1_event_a) {
        sony_sgc1_create(machine, pic[35 - 32]);
    }
    if (sony_a6400_gate_force_probe) {
        CxdOptTimerMig *tm = g_new0(CxdOptTimerMig, 1);
        sony_a6400_gate_force_timer =
            timer_new_ns(QEMU_CLOCK_VIRTUAL, sony_a6400_gate_force_tick, NULL);
        tm->t = sony_a6400_gate_force_timer;
        vmstate_register(NULL, 1, &vmstate_cxd_opt_timer, tm);
        timer_mod(sony_a6400_gate_force_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + GATE_FORCE_PERIOD_NS);
    }
    if (sony_a6400_entry_force_probe) {
        CxdOptTimerMig *tm = g_new0(CxdOptTimerMig, 1);
        sony_a6400_entry_force_timer =
            timer_new_ns(QEMU_CLOCK_VIRTUAL, sony_a6400_entry_force_tick, NULL);
        tm->t = sony_a6400_entry_force_timer;
        vmstate_register(NULL, 2, &vmstate_cxd_opt_timer, tm);
        timer_mod(sony_a6400_entry_force_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  ENTRY_FORCE_PERIOD_NS);
    }
    if (sony_a6400_usb_vbus_test) {
        sony_usb_vbus_create(machine, pic[230 - 32]);
    }
    if (sony_a6400_dwc3_gadget) {
        DeviceState *dwc3 = qdev_new("cxd90045-dwc3");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dwc3), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dwc3), 0, 0xF020C000ULL, -500);
        sysbus_connect_irq(SYS_BUS_DEVICE(dwc3), 0, pic[229 - 32]);
    }
    if (sony_a6400_pl330_dma) {
        DeviceState *pl330 = qdev_new("pl330");
        SysBusDevice *pl330_sbd = SYS_BUS_DEVICE(pl330);
        object_property_set_link(OBJECT(pl330), "memory",
                                 OBJECT(sysmem), &error_fatal);
        qdev_prop_set_uint32(pl330, "num_chnls", 4);
        qdev_prop_set_uint8(pl330, "num_periph_req", 0);
        qdev_prop_set_uint8(pl330, "num_events", 4);
        qdev_prop_set_uint32(pl330, "INS", 0xffffffffU);
        qdev_prop_set_uint32(pl330, "PNS", 0xffffffffU);
        sysbus_realize_and_unref(pl330_sbd, &error_fatal);
        sysbus_mmio_map_overlap(pl330_sbd, 0, 0xF0030000ULL, 1);
        sysbus_connect_irq(pl330_sbd, 0, pic[119 - 32]); /* dm330_abort */
        for (int ev = 0; ev < 4; ev++) {
            sysbus_connect_irq(pl330_sbd, ev + 1, pic[(115 + ev) - 32]); /* dm330_0..3 */
        }
    }

    /*
     * E0566: CamPig IRQ setup reads back +0x50 before setting its next
     * enable bit. Bind only the observed word in this opt-in experiment.
     */
    if (!liveview && sony_a6400_campig_enable_readback) {
        DeviceState *rf = qdev_new("cxd90014-regfile");

        qdev_prop_set_string(rf, "name", "cxd90045.campig-enable");
        qdev_prop_set_uint64(rf, "size", 4);
        qdev_prop_set_uint64(rf, "base", 0xF3000050ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0, 0xF3000050ULL, -500);
    }

    /*
     * AudioIp (E0528): the av-cam audio driver writes and reads back plain
     * config registers in 0xF3420000-0xF3423FFF (a5000 RE_AUDIO.md section
     * 1.1, where a read-back register file let audio initialise fully); the
     * a6400 av-cam also touches 0xF3428000.  Read-back over 32 KiB, logged.
     */
    {
        DeviceState *rf = qdev_new("cxd90014-regfile");
        qdev_prop_set_string(rf, "name", "cxd90045.audioip");
        qdev_prop_set_uint64(rf, "size", 0x9000);
        qdev_prop_set_uint64(rf, "base", 0xF3420000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0, 0xF3420000ULL, -500);
    }
    if (audio_io_on) {
        audio = cxd90045_audio_create(machine, sysmem, sony_a6400_audio_input,
                                      sony_a6400_audio_mic_plugged, movie_clock);
    }

    /*
     * CXD90045 clock generator (docs/architecture/cxd90045-sugilite-cross-gen-
     * parity.md, "Clock-Up & Divider Sequence"): sugilite_clock_up_internal
     * does a read-modify-write on the clock dividers
     * 0xF28040C4/0xF28041A8/0xF28050B8/0xF280518C, `(val & ~0xF) | 6`, so
     * they read back what was written.  av-cam touches only the 4 KiB pages
     * 0xF2800000, 0xF2802000 and 0xF2804000-0xF2807FFF; cover them with one
     * contiguous 32 KiB read-back window.  No `clkgen` property: this block
     * has no lock/self-clear status words, those live at 0xF2A0xxxx.
     */
    {
        DeviceState *rf = qdev_new("cxd90014-regfile");

        qdev_prop_set_string(rf, "name", "cxd90045.clkgen-f28");
        qdev_prop_set_uint64(rf, "size", 0x8000);
        qdev_prop_set_uint64(rf, "base", 0xF2800000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0, 0xF2800000ULL, -500);
    }

    /*
     * Unidentified configuration block at 0xF3500000.  No documentation
     * names it; the only evidence is the av-cam access log:
     * 439 distinct (read|write, offset) pairs in 477 accesses across the
     * 64 KiB block, almost all one-time writes.  Every read either follows a
     * write to the same word or hits a never-written word (14 offsets), and
     * no word is polled (longest run of consecutive reads is 2).  Plain
     * read-back therefore matches the current all-zero reads except where
     * the guest checks what it wrote.  The block's identity is not known.
     */
    {
        DeviceState *rf = qdev_new("cxd90014-regfile");

        qdev_prop_set_string(rf, "name", "cxd90045.f35-cfg");
        qdev_prop_set_uint64(rf, "size", 0x10000);
        qdev_prop_set_uint64(rf, "base", 0xF3500000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0, 0xF3500000ULL, -500);
    }

    /*
     * Unidentified configuration block at 0xF3880000.  No documentation
     * names it; the only evidence is the av-cam access log: 94 distinct
     * (read|write, offset) pairs in 236 accesses, one-time configuration
     * followed by write-then-read verification.  No word is polled (longest
     * run of consecutive reads is 2) and every read either follows a write
     * to the same word or hits a never-written word (11 offsets), so plain
     * read-back matches the current all-zero reads except where the guest
     * checks what it wrote.  Four words (offsets 0x1008, 0x1200, 0x1380,
     * 0x2004) are read-modify-written: with read-back the guest keeps the
     * bits it set earlier (e.g. +0x1200 0x10802 | 0x1 = 0x10803), where the
     * all-zero read made it drop them.  The block's identity is not known.
     */
    {
        DeviceState *rf = qdev_new("cxd90014-regfile");

        qdev_prop_set_string(rf, "name", "cxd90045.f388-cfg");
        qdev_prop_set_uint64(rf, "size", 0x10000);
        qdev_prop_set_uint64(rf, "base", 0xF3880000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0, 0xF3880000ULL, -500);
    }
    {
        DeviceState *rf = qdev_new("cxd90014-regfile");

        qdev_prop_set_string(rf, "name", "cxd90045.f398-cfg");
        qdev_prop_set_uint64(rf, "size", 0x10000);
        qdev_prop_set_uint64(rf, "base", 0xF3980000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0, 0xF3980000ULL, -500);
    }

    /*
     * CamCore block at 0xF3010000 (64 KiB).  The av-cam core maps it 1:1
     * (virtual 0xF30x0000 = physical, E0564).  The baseline access log
     * (loop/runs/L0016/run1/qemu-d.log) has 1012 distinct (kind, offset)
     * pairs, 219810 accesses, but only 28 read offsets; the other 984
     * offsets are write-only.  The 28 reads are: 16 read-modify-write words
     * (0x4b00/04, 0x5a04/14/18/1c/28/2c/30/48/4c, 0x5ac8/cc/d0/d4, 0x5e00)
     * that read back the last write; 0x5020, which the guest writes
     * 0x01030001 and reads back (nibble getters at 0x63cd0a1c/0x63cd0a28);
     * and 11 status words (0x5600/04, 0x5b80/84/8c/90/94/98/9c/a0/a4) that
     * the guest never writes and whose getters only mask (PCs in
     * cxd90045_camcore.c), so they stay 0 as in the baseline.  The identity
     * is CamCore: it is the av-cam block E0564's ydet window reaches.
     */
    {
        DeviceState *cc = qdev_new("cxd90045-camcore");

        qdev_prop_set_string(cc, "name", "cxd90045.camcore-f301");
        qdev_prop_set_uint64(cc, "size", 0x10000);
        qdev_prop_set_uint64(cc, "base", 0xF3010000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(cc), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(cc), 0, 0xF3010000ULL, -500);
    }

    /*
     * CamCore block at 0xF3000000 (64 KiB), the same device with the
     * per-block rule table selected by "base".  The fresh v11 baseline log
     * (loop/runs/L0028/base/qemu-d.log) has 789 distinct (kind, offset)
     * pairs, 57 read offsets and 732 write-only offsets.  23 read offsets
     * are read-back (every baseline read is followed by a write: ldr/bfi/
     * str RMW words); the other 34 return 0 (never-written status words,
     * 0x2008/0x2280/0x2400/0x2480 whose reads are mostly not followed by a
     * write, and the guest-written one-shot words, all 0 on the baseline
     * path).  Mapped at -600, below the E0566 CamPig read-back word at
     * 0xF3000050 (-500), so that opt-in model still wins.
     */
    {
        DeviceState *cc = qdev_new("cxd90045-camcore");

        qdev_prop_set_string(cc, "name", "cxd90045.camcore-f300");
        qdev_prop_set_uint64(cc, "size", 0x10000);
        qdev_prop_set_uint64(cc, "base", 0xF3000000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(cc), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(cc), 0, 0xF3000000ULL, -600);
    }

    /*
     * CamCore block at 0xF3120000 (64 KiB).  The fresh v11 baseline log has
     * 100 distinct (kind, offset) pairs, 13 read offsets and 87 write-only
     * offsets.  5 read offsets are read-back (every baseline read is
     * followed by a write); the other 8 return 0 (never-written status,
     * guest-written one-shot words, and +0x0410, whose read-back=1 enables
     * extra channels and stalls YUV, so it keeps the baseline 0).  Mapped at
     * -600, below the SGC1 words
     * at +0x48/+0x50/+0x210/+0x220/+0x224 (-500), so sony_sgc1_create still
     * owns those.
     */
    {
        DeviceState *cc = qdev_new("cxd90045-camcore");

        qdev_prop_set_string(cc, "name", "cxd90045.camcore-f312");
        qdev_prop_set_uint64(cc, "size", 0x10000);
        qdev_prop_set_uint64(cc, "base", 0xF3120000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(cc), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(cc), 0, 0xF3120000ULL, -600);
    }

    /*
     * L0031: uncovered sub-windows of two more register blocks, modelled by
     * the same generic cxd90045-camcore rule file (base selects the block
     * table, window says where this sub-window starts).  Each window is
     * mapped at -600: above the cxd90045.unmodelled catch-all (-1000) and
     * below every existing device model, which therefore keep winning:
     *   (0xF2400000 is left unmodelled: guest-written status words, see
     *   cxd90045_camcore.c.)
     *   - 0xF3C00000: 0xF3C04000..0xF3C08FFF; the P2S page
     *     0xF3C00000..0xF3C00FFF and the evsel block 0xF3C30000 are not
     *     covered.
     *   - 0xF2910000: 0xF2912000/0x4000/0x5000; the 18-port GPIO model covers
     *     only 0x100*18 = 0x1200 bytes (0xF2910000..0xF29111FF), so these
     *     three pages are outside it, and DFS 0xF2916000 is not covered.
     *   - 0xF3020000: 0xF3020800..0xF3020BFF (L0090); the AIF model at
     *     0xF3020000 covers only its first 0x800 bytes.  L0093 adds the rest
     *     of the page above it (0xF3020C00..0xF3020FFF), and L0096 the 4 KiB
     *     above that (0xF3021000..0xF3021FFF); the 120 s baseline writes
     *     all of it only.
     */
    {
        static const struct {
            hwaddr base;
            hwaddr window;
            uint64_t size;
            const char *name;
        } cc_windows[] = {
            { 0xF3C00000ULL, 0xF3C04000ULL, 0x5000, "cxd90045.camcore-f3c0-4000" },
            { 0xF2910000ULL, 0xF2912000ULL, 0x1000, "cxd90045.camcore-f291-2000" },
            { 0xF2910000ULL, 0xF2914000ULL, 0x1000, "cxd90045.camcore-f291-4000" },
            { 0xF2910000ULL, 0xF2915000ULL, 0x1000, "cxd90045.camcore-f291-5000" },
            { 0xF3020000ULL, 0xF3020800ULL, 0x400,  "cxd90045.camcore-f302-0800" },
            { 0xF3020000ULL, 0xF3020C00ULL, 0x400,  "cxd90045.camcore-f302-rest" },
            { 0xF3020000ULL, 0xF3021000ULL, 0x1000, "cxd90045.camcore-f302-1000" },
        };
        size_t k;

        for (k = 0; k < ARRAY_SIZE(cc_windows); k++) {
            DeviceState *cc = qdev_new("cxd90045-camcore");

            qdev_prop_set_string(cc, "name", cc_windows[k].name);
            qdev_prop_set_uint64(cc, "size", cc_windows[k].size);
            qdev_prop_set_uint64(cc, "base", cc_windows[k].base);
            qdev_prop_set_uint64(cc, "window", cc_windows[k].window);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(cc), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(cc), 0,
                                    cc_windows[k].window, -600);
        }
    }

    /*
     * L0100: the 0xF2920000 block's resolved kernel OTG (0x3000) and av-cam
     * A/E (0x1000 each) windows, from the F-0099 contract.  Each window is a
     * local per-offset rule block mapped at -600, above the
     * cxd90045.unmodelled catch-all (-1000); the 0xF292C000 page was not
     * mapped then (F-0099: no static owner).
     * L0102: F-0101 found that page live (11 pairs / 41 accesses, PCs in
     * module space), so it gets its own 0x1000 rule window below.
     * Unruled offsets inside any of these windows still log as unmodelled
     * (see cxd90045_f292_* above).
     */
    cxd90045_f292_create(sysmem, 0xF2920000ULL, 0x3000,
                         "cxd90045.f292-otg", cxd90045_f292_rules_otg,
                         ARRAY_SIZE(cxd90045_f292_rules_otg));
    cxd90045_f292_create(sysmem, 0xF292A000ULL, 0x1000,
                         "cxd90045.f292-avcam-a",
                         cxd90045_f292_rules_avcam_a,
                         ARRAY_SIZE(cxd90045_f292_rules_avcam_a));
    cxd90045_f292_create(sysmem, 0xF292E000ULL, 0x1000,
                         "cxd90045.f292-avcam-e",
                         cxd90045_f292_rules_avcam_e,
                         ARRAY_SIZE(cxd90045_f292_rules_avcam_e));
    cxd90045_f292_create(sysmem, 0xF292C000ULL, 0x1000,
                         "cxd90045.f292-c", cxd90045_f292_rules_c,
                         ARRAY_SIZE(cxd90045_f292_rules_c));

    /*
     * L0105: RCRAW/IDT hardware compressor page 0xF3030000..0xF303FFFF.
     * The certified 120 s boot logs 547 distinct catch-all pairs here; the
     * table above rules every one of the 534 distinct offsets, and one
     * 64 KiB window at -600 (above cxd90045.unmodelled at -1000) retires
     * them.  The CAMPIG windows at 0xF3000000/0xF3100000 end below this
     * page.  Unruled offsets inside the window still log (see
     * cxd90045_f292_* above), so the window is not a blanket zero.
     */
    {
        Cxd90045F292 *f303 = cxd90045_f292_create(
            sysmem, 0xF3030000ULL, 0x10000ULL, "cxd90045.f303",
            cxd90045_f303_rules, ARRAY_SIZE(cxd90045_f303_rules));
        if (sony_a6400_idt_reg_readback) {
            f303->written = g_new0(uint8_t, 0x10000 / sizeof(uint32_t));
        }
    }

    /*
     * L0108: 0xF3040000 page.  The certified 120 s boot logs 17 distinct
     * catch-all pairs (4 reads + 13 writes, 3 both); the table above rules
     * every one.  One 64 KiB window at -600 sits above the
     * cxd90045.unmodelled catch-all (-1000) and below the live-view AIF
     * group at 0xF3041000 (-300), which therefore keeps its 0x800-byte
     * register block.  Unruled offsets inside the window still log (see
     * cxd90045_f292_* above), so the window is not a blanket zero.
     */
    cxd90045_f292_create(sysmem, 0xF3040000ULL, 0x10000ULL,
                         "cxd90045.f304", cxd90045_f304_rules,
                         ARRAY_SIZE(cxd90045_f304_rules));

    /*
     * L0112: FUSB block at 0xF0220000 (F-0106), priority -600 as in L0108.
     * Rules above; unruled offsets still log as cxd90045.f022.unmodelled.
     */
    cxd90045_f292_create(sysmem, 0xF0220000ULL, 0x20000ULL,
                         "cxd90045.f022", cxd90045_f022_rules,
                         ARRAY_SIZE(cxd90045_f022_rules));

    /*
     * L0116: clkrst3 clock/reset bank at 0xF2900000 (F-0104), priority -600
     * as in L0108.  Rules above; +0x030 has no rule and still logs.
     */
    cxd90045_f292_create(sysmem, 0xF2900000ULL, 0x1000ULL,
                         "cxd90045.f290", cxd90045_f290_rules,
                         ARRAY_SIZE(cxd90045_f290_rules));

    /*
     * L0128b: three write-only clock/reset-group words in the 0xF290E000
     * page exposed by DDR-B control (F-0128).  One page window with ZERO
     * rows retires them; any other offset in the page still logs.
     */
    cxd90045_f292_create(sysmem, 0xF290E000ULL, 0x1000ULL,
                         "cxd90045.f290e", cxd90045_f290e_rules,
                         ARRAY_SIZE(cxd90045_f290e_rules));

    /*
     * L0118: clock/reset-group pages beside f2a_clk, ZERO-only, priority -600.
     * The f2a_clk siblings at 0xF2A01000/0xF2A11000/... are separate pages.
     */
    cxd90045_f292_create(sysmem, 0xF2A00000ULL, 0x1000ULL,
                         "cxd90045.f2a0", cxd90045_f2a0_rules,
                         ARRAY_SIZE(cxd90045_f2a0_rules));
    cxd90045_f292_create(sysmem, 0xF2A10000ULL, 0x1000ULL,
                         "cxd90045.f2a1", cxd90045_f2a1_rules,
                         ARRAY_SIZE(cxd90045_f2a1_rules));
    cxd90045_f292_create(sysmem, 0xF2A20000ULL, 0x1000ULL,
                         "cxd90045.f2a2", cxd90045_f2a2_rules,
                         ARRAY_SIZE(cxd90045_f2a2_rules));
    cxd90045_f292_create(sysmem, 0xF2A32000ULL, 0x1000ULL,
                         "cxd90045.f2a3", cxd90045_f2a3_rules,
                         ARRAY_SIZE(cxd90045_f2a3_rules));

    /* Remaining E0705 / main scored-boot peripheral windows (-600). */
    {
        Cxd90045GpDmac1 *dmac1 = g_new0(Cxd90045GpDmac1, 1);
        dmac1->still_capture = sony_a6400_still_capture ||
                               sony_a6400_movie_codec_hle;
        sony_a6400_gpdmac1 = dmac1;
        memory_region_init_io(&dmac1->mmio, NULL, &cxd90045_gpdmac1_ops, dmac1,
                              "cxd90045.gpdmac1", 0x1000);
        memory_region_add_subregion_overlap(sysmem, 0xF0103000ULL,
                                            &dmac1->mmio, -600);
    }
    cxd90045_f292_create(sysmem, 0xF0304100ULL, 0x400ULL,
                         "cxd90045.emmc0-vendor", cxd90045_emmc0_vendor_rules,
                         ARRAY_SIZE(cxd90045_emmc0_vendor_rules));
    cxd90045_f292_create(sysmem, 0xF2006000ULL, 0x1000ULL,
                         "cxd90045.spi0", cxd90045_spi0_rules,
                         ARRAY_SIZE(cxd90045_spi0_rules));
    cxd90045_f292_create(sysmem, 0xF2400000ULL, 0x1000ULL,
                         "cxd90045.sircs", cxd90045_sircs_rules,
                         ARRAY_SIZE(cxd90045_sircs_rules));
    cxd90045_f292_create(sysmem, 0xF2931000ULL, 0x1000ULL,
                         "cxd90045.combophy-rx", cxd90045_combophy_rx_rules,
                         ARRAY_SIZE(cxd90045_combophy_rx_rules));
    cxd90045_f292_create(sysmem, 0xF2932000ULL, 0x1000ULL,
                         "cxd90045.combophy-mon", cxd90045_combophy_mon_rules,
                         ARRAY_SIZE(cxd90045_combophy_mon_rules));
    cxd90045_f292_create(sysmem, 0xF30A0000ULL, 0x1000ULL,
                         "cxd90045.pbl-aic0", cxd90045_pbl_aic0_rules,
                         ARRAY_SIZE(cxd90045_pbl_aic0_rules));
    cxd90045_f292_create(sysmem, 0xF6000000ULL, 0x1000ULL,
                         "cxd90045.cal-nor", cxd90045_cal_nor_rules,
                         ARRAY_SIZE(cxd90045_cal_nor_rules));
    if (sony_a6400_peripherals) {
        MemoryRegion *cal_rom = g_new0(MemoryRegion, 1);
        memory_region_init_io(cal_rom, NULL, &cxd90045_asv_ops, NULL,
                              "cxd90045.cal-nor-rom", 0x10000);
        memory_region_add_subregion_overlap(sysmem, 0xF6000000ULL,
                                            cal_rom, -450);
    }

    if (sony_a6400_clkrst_model) {
        /* Verified stateful 0x10-stride STAT/SET/CLR clock/reset banks */
        cxd90045_create_clkrst_bank(sysmem, 0xF2900000ULL,
                                    "cxd90045.clkrst3-model",
                                    (1ULL << 0) | (1ULL << 2) | (1ULL << 3) |
                                    (1ULL << 4) | (1ULL << 6) | (1ULL << 10) |
                                    (1ULL << 12));
        cxd90045_create_clkrst_bank(sysmem, 0xF2A00000ULL,
                                    "cxd90045.f2a0-model",
                                    (1ULL << 0) | (1ULL << 2) | (1ULL << 3) |
                                    (1ULL << 5) | (1ULL << 10));
        cxd90045_create_clkrst_bank(sysmem, 0xF2A10000ULL,
                                    "cxd90045.f2a1-model",
                                    (1ULL << 0) | (1ULL << 2));
        cxd90045_create_clkrst_bank(sysmem, 0xF2A20000ULL,
                                    "cxd90045.f2a2-model",
                                    (1ULL << 0) | (1ULL << 2) | (1ULL << 8));
        cxd90045_create_clkrst_bank(sysmem, 0xF2A32000ULL,
                                    "cxd90045.f2a3-model",
                                    (1ULL << 3) | (1ULL << 26));

        Cxd90045ClkgenF28 *f28 = g_new0(Cxd90045ClkgenF28, 1);
        memory_region_init_io(&f28->mr, NULL, &cxd90045_clkgen_f28_ops, f28,
                              "cxd90045.clkgen-f28-model", 0x8000);
        memory_region_add_subregion_overlap(sysmem, 0xF2800000ULL, &f28->mr,
                                            -450);

        Cxd90045PblIp *zma0 = g_new0(Cxd90045PblIp, 1);
        zma0->name = "cxd90045.zma0-pbl";
        memory_region_init_io(&zma0->mr, NULL, &cxd90045_pbl_ip_ops, zma0,
                              zma0->name, 0x10000);
        memory_region_add_subregion_overlap(sysmem, 0xF3500000ULL, &zma0->mr,
                                            -450);

        Cxd90045PblIp *rc0 = g_new0(Cxd90045PblIp, 1);
        rc0->name = "cxd90045.rc0-pbl";
        memory_region_init_io(&rc0->mr, NULL, &cxd90045_pbl_ip_ops, rc0,
                              rc0->name, 0x10000);
        memory_region_add_subregion_overlap(sysmem, 0xF3880000ULL, &rc0->mr,
                                            -450);

        Cxd90045PblIp *rc1 = g_new0(Cxd90045PblIp, 1);
        rc1->name = "cxd90045.rc1-pbl";
        memory_region_init_io(&rc1->mr, NULL, &cxd90045_pbl_ip_ops, rc1,
                              rc1->name, 0x10000);
        memory_region_add_subregion_overlap(sysmem, 0xF3980000ULL, &rc1->mr,
                                            -450);

        DeviceState *sa4_dev = qdev_new("cxd90014-sa");
        qdev_prop_set_uint32(sa4_dev, "index", 4);
        qdev_prop_set_uint64(sa4_dev, "base", 0xF35D0000ULL);
        qdev_prop_set_string(sa4_dev, "core-id", "SA1_V1.0SA5_V1.0");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sa4_dev), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(sa4_dev), 0, 0xF35D0000ULL,
                                -450);
    }

    if (sony_a6400_clkrst_model) {
        Cxd90045Prc *prc = g_new0(Cxd90045Prc, 1);
        prc->irq = pic[73 - 32];
        prc->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                       cxd90045_prc_done_cb, prc);
        cxd90045_prc_reset(prc);
        memory_region_init_io(&prc->mr, NULL, &cxd90045_prc_ops, prc,
                              "cxd90045.prc", 0x300);
        memory_region_add_subregion_overlap(sysmem, 0xF3040000ULL, &prc->mr,
                                            -450);
        qemu_register_reset(cxd90045_prc_reset, prc);
        vmstate_register(NULL, VMSTATE_INSTANCE_ID_ANY, &vmstate_cxd_prc, prc);
    }

    /*
     * L0122: ZERO-only windows for four write-only pages the catch-all served (F-0115).
     * Priority -600 as in L0118; no page here overlaps an existing mapping.
     */
    cxd90045_f292_create(sysmem, 0xF2931000ULL, 0x1000ULL,
                         "cxd90045.f2931", cxd90045_f2931_rules,
                         ARRAY_SIZE(cxd90045_f2931_rules));
    cxd90045_f292_create(sysmem, 0xF3203000ULL, 0x1000ULL,
                         "cxd90045.f3203", cxd90045_f3203_rules,
                         ARRAY_SIZE(cxd90045_f3203_rules));
    cxd90045_f292_create(sysmem, 0xF3212000ULL, 0x1000ULL,
                         "cxd90045.f3212", cxd90045_f3212_rules,
                         ARRAY_SIZE(cxd90045_f3212_rules));
    cxd90045_f292_create(sysmem, 0xF3215000ULL, 0x1000ULL,
                         "cxd90045.f3215", cxd90045_f3215_rules,
                         ARRAY_SIZE(cxd90045_f3215_rules));

    /*
     * I2C controller channel 0 at 0xF2401000 (4 KiB, E0525: i2c-sony driver
     * /kmod/i2c.ko, channel 0/1 at 0xF2401000/0xF2402000, IRQ 199/200).
     * Only the driver-defined start/config handshake and the message-setup
     * writes are modelled (L0036); the addressed-slave phase is not, so no
     * IRQ is connected and nothing completes.  Mapped at -500, above the
     * cxd90045.unmodelled catch-all (-1000); nothing else maps this page.
     */
    {
        DeviceState *i2c = qdev_new("cxd90045-i2c");

        if (touch_on) {
            qdev_prop_set_uint64(i2c, "base", 0xF2401000ULL);
            qdev_prop_set_uint64(i2c, "size", 0x800);
            qdev_prop_set_bit(i2c, "complete-transfers", true);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(i2c), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(i2c), 0, 0xF2401000ULL, -500);
        if (touch_on) {
            sysbus_connect_irq(SYS_BUS_DEVICE(i2c), 0, pic[199 - 32]);

            DeviceState *i2c1 = qdev_new("cxd90045-i2c");
            qdev_prop_set_uint64(i2c1, "base", 0xF2401800ULL);
            qdev_prop_set_uint64(i2c1, "size", 0x800);
            qdev_prop_set_bit(i2c1, "complete-transfers", true);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(i2c1), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(i2c1), 0, 0xF2401800ULL, -500);
            sysbus_connect_irq(SYS_BUS_DEVICE(i2c1), 0, pic[200 - 32]);
        }
        i2c0_dev = i2c;
    }

    /*
     * TPU / jog-dial counter block at 0xF2404000 (4 KiB, E0573: the JogTpu
     * accessor reads the 16-bit counter at 0xF2404014 + (channel << 8)).
     * Three channels at 0x100 stride; driver-defined 16-bit registers at
     * +0x00..+0x34 store and read back, the counter holds the last write,
     * and +0x2c bit 0 is the run bit (L0038, cxd90045_tpu.c).  No IRQ is
     * connected: the driver polls +0x2c bit 0 / +0x10 bit 7 and names no
     * completion interrupt.  The opt-in rear-wheel counter (rear-controls=on)
     * maps its 2 bytes at 0xF2404014 with priority -500, so it overlays this
     * page's counter when enabled; this model is at -600, above the
     * cxd90045.unmodelled catch-all (-1000).  Nothing else maps this page.
     */
    {
        DeviceState *tpu = qdev_new("cxd90045-tpu");

        sysbus_realize_and_unref(SYS_BUS_DEVICE(tpu), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(tpu), 0, 0xF2404000ULL, -600);
    }

    /*
     * Imager / ComboPHY window (E0534).  av-cam keeps absolute pointers
     * here (Leo clk 0xFC021000, MIPI D-PHY register blocks, sensor tables
     * under 0xFC0Axxxx).  Reads of unassigned space are 0, so a
     * read-after-write such as set_mptx_fbmode (wants 0x7c back) fails.
     * Plain read-back, same device as the audio block.  The Leo page is
     * mapped on top because its lock bits are status, not a stored write.
     */
    {
        DeviceState *rf = qdev_new("cxd90014-regfile");
        CxdRegBlock400 *leo = g_new0(CxdRegBlock400, 1);
        MemoryRegion *leo_mmio = g_new(MemoryRegion, 1);

        qdev_prop_set_string(rf, "name", "cxd90045.imager");
        qdev_prop_set_uint64(rf, "size", 0x200000);
        qdev_prop_set_uint64(rf, "base", 0xFC000000ULL);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(rf), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(rf), 0, 0xFC000000ULL, -500);
        memory_region_init_io(leo_mmio, NULL, &cxd90045_leo_ops, leo->regs,
                              "cxd90045.leo_clk", 0x1000);
        memory_region_add_subregion_overlap(sysmem, 0xFC021000ULL,
                                            leo_mmio, 0);
        vmstate_register(NULL, 101, &vmstate_cxd_regblock400, leo);
    }

    /* GPIO p0..p17; pin IRQs p0.0-15 -> 121+, p0.16 -> 144, p1.0-6 -> 137+ */
    {
        DeviceState *gpio = qdev_new("cxd90014-gpio");
        bool evf_idle_high = sony_a6400_rear_controls || !body->has_evf;
        g_autoptr(GString) rst = g_string_new("");

        /* P0.2 is the active-low EVF eye contact input; EVF-less bodies
         * (ZV-E10) and rear-controls keep P0.2 high so rear LCD stays active.
         * P1.4 is active-low lens detect: high when mount is empty, low when
         * an E-mount lens is attached.  P5.9 is active-low touch INT (high). */
        if (evf_idle_high) {
            g_string_append(rst, "0.2,");
        }
        g_string_append(rst, lens_on ?
                        "0.1,0.3,0.4,0.7,0.10,0.11,0.13,1.1,1.5" :
                        CXD90045_GPIO_RESET_HIGH);
        if (touch_on) {
            g_string_append(rst, ",0.12,5.9");
        }
        if (sony_a6400_nfc_rfdet_idle) {
            g_string_append(rst, "," CXD90045_NFC_RFDET_PIN);
        }
        qdev_prop_set_string(gpio, "reset-high", rst->str);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(gpio), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(gpio), 0, CXD90045_GPIO_BASE);
        for (i = 0; i <= 16; i++) {
            if (sony_a6400_dfe_sensor && (i == 14 || i == 15)) {
                continue;
            }
            sysbus_connect_irq(SYS_BUS_DEVICE(gpio), i,
                               pic[(i < 16 ? 121 + i : 144) - 32]);
        }
        for (i = 0; i <= 6; i++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(gpio), 17 + i,
                               pic[137 + i - 32]);
        }
        sony_a6400_gpio = gpio;
        sony_a6400_sm_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                           sony_a6400_submicro_tick, NULL);
        timer_mod(sony_a6400_sm_timer, 50 * SCALE_MS);
    }

    /* ADC units 0/1: all channels start at 1023 (released). */
    for (i = 0; i < 2; i++) {
        DeviceState *adc = qdev_new("cxd90014-adc");

        if (i == CXD90045_IMAGER_THERM_UNIT && sony_a6400_imager_thermistor) {
            qdev_prop_set_int32(adc, "fixed-channel", CXD90045_IMAGER_THERM_CH);
            qdev_prop_set_uint32(adc, "fixed-level", CXD90045_IMAGER_THERM_25C);
        }
        if (i == 1 && sony_a6400_rear_controls && sony_body_is_a7c()) {
            qdev_prop_set_int32(adc, "fixed-channel", 4);
            qdev_prop_set_uint32(adc, "fixed-level", 45);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(adc), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(adc), 0, CXD90045_ADC_BASE + i * 0x1000);
        sysbus_connect_irq(SYS_BUS_DEVICE(adc), 0,
                           pic[CXD90045_ADC_IRQ0 + i - 32]);
        if (i == 1) {
            sony_a6400_rear_adc = adc;
        }
    }
    if (sony_a6400_rear_controls) {
        MemoryRegion *counter = g_new0(MemoryRegion, 1);
        memory_region_init_io(counter, OBJECT(machine), &sony_a6400_wheel_ops,
                              NULL, "a6400.rear-wheel-counter", 2);
        memory_region_add_subregion_overlap(sysmem, 0xF2404014, counter, -500);
        qemu_input_handler_activate(
            qemu_input_handler_register(NULL, &sony_a6400_rear_handler));
        qemu_register_reset(sony_a6400_rear_reset, NULL);
    }

    if (sony_a6400_sm_file && *sony_a6400_sm_file && sony_a6400_sm_synthetic) {
        error_report("sony-a6400: submicro-frames and submicro-synthetic "
                     "are mutually exclusive");
        exit(1);
    }
    if (sony_a6400_sm_file && *sony_a6400_sm_file) {
        gchar *data = NULL;
        gsize flen = 0;

        if (!g_file_get_contents(sony_a6400_sm_file, &data, &flen, NULL) ||
            flen != sizeof(sony_a6400_sm_frames)) {
            error_report("sony-a6400: submicro-frames %s: need a 384-byte "
                         "file (slot A, C, B)", sony_a6400_sm_file);
            exit(1);
        }
        memcpy(sony_a6400_sm_frames, data, sizeof(sony_a6400_sm_frames));
        g_free(data);
        sony_a6400_sm_loaded = true;
    } else if (sony_a6400_sm_synthetic) {
        sony_a6400_init_synthetic_submicro(sony_a6400_sm_frames);
        sony_a6400_sm_loaded = true;
    } else {
        sony_a6400_sm_loaded = false;

    }
    if (sony_a6400_sm_loaded) {
        sony_a6400_submicro_init_rail_state();
    }

    if (sony_a6400_pmic_reset) {
        Cxd90045RstMiscState *rst = g_new0(Cxd90045RstMiscState, 1);
        memory_region_init_io(&rst->mr, NULL, &cxd90045_rstmisc_ops, rst,
                              "cxd90045.rstmisc", 0x14);
        memory_region_add_subregion_overlap(sysmem, 0xF2915040ULL, &rst->mr,
                                            -450);
        qemu_register_reset(cxd90045_rstmisc_reset, rst);
        qdev_connect_gpio_out_named(
            sony_a6400_gpio, "out", 10 * 32 + 5,
            qemu_allocate_irq(cxd90045_poff_gpio_handler, rst, 0));
        cxd90045_create_ddrb_at(sysmem, 0xF0104000ULL, "cxd90045.ddra", true);
        if (!sony_a6400_ddrb_control) {
            cxd90045_create_ddrb_at(sysmem, CXD90045_DDRB_BASE,
                                    "cxd90045.ddrb", true);
        }
    }

    if (imola) {
        qdev_prop_set_bit(imola, "movie-60p-clock", sony_a6400_movie_60p_clock);
        if (sony_body_is_a7c() && g_strcmp0(sony_a6400_liveview_source, "bars") == 0) {
            qdev_prop_set_bit(imola, "color-bars", true);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(imola), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(imola), 0, 0xF4000000ULL, -450);
        sysbus_connect_irq(SYS_BUS_DEVICE(imola), 0, pic[58 - 32]);
    }

    if (sony_a6400_still_capture || sony_a6400_movie_codec_hle) {
        static const struct {
            const char *name;
            hwaddr base;
            int irq;
        } ccnr_units[] = {
            { "cxd90045-ccnr-0", 0xF3850000ULL, 74 },
            { "cxd90045-ccnr-1", 0xF3950000ULL, 75 },
        };
        for (size_t k = 0; k < ARRAY_SIZE(ccnr_units); k++) {
            DeviceState *ccnr = qdev_new(TYPE_CXD90045_CCNR);
            qdev_prop_set_uint64(ccnr, "mmio-base", ccnr_units[k].base);
            object_property_add_child(OBJECT(machine), ccnr_units[k].name,
                                      OBJECT(ccnr));
            sysbus_realize_and_unref(SYS_BUS_DEVICE(ccnr), &error_fatal);
            cxd90045_ccnr_set_source(ccnr, &sony_a6400_lv_src,
                                     sony_a6400_ccnr_movie_stripes);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(ccnr), 0,
                                    ccnr_units[k].base, -400);
            sysbus_connect_irq(SYS_BUS_DEVICE(ccnr), 0,
                               pic[ccnr_units[k].irq - 32]);
        }
    }

    if (sony_a6400_still_capture) {
        Cxd90045RcrawIdtState *idt = g_new0(Cxd90045RcrawIdtState, 1);
        for (unsigned i = 0; i < 7; i++) {
            idt->irqs[i] = pic[(88 + i) - 32];
        }
        idt->ch_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                     cxd90045_rcraw_idt_ch_cb, idt);
        memory_region_init_io(&idt->mr, NULL, &cxd90045_rcraw_idt_ops, idt,
                              "cxd90045.rcraw-idt-active", 0x10000);
        memory_region_add_subregion_overlap(sysmem, 0xF3030000ULL, &idt->mr,
                                            -450);
        qemu_register_reset(cxd90045_rcraw_idt_reset, idt);
        vmstate_register(NULL, VMSTATE_INSTANCE_ID_ANY,
                         &vmstate_cxd_rcraw_idt, idt);

        Cxd90045CaifState *caif = g_new0(Cxd90045CaifState, 1);
        caif->last_s2req = 0;
        caif->last_exp_ready[0] = 0;
        caif->last_exp_ready[1] = 0;
        caif->last_read_start[0] = 0;
        caif->last_read_start[1] = 0;
        caif->strobe_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, caif_strobe_tick,
                                          caif);
        caif->exp_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, caif_exp_tick, caif);
        sony_a6400_caif = caif;
        qemu_register_reset(cxd90045_caif_reset, caif);
        vmstate_register(NULL, VMSTATE_INSTANCE_ID_ANY, &vmstate_cxd_caif,
                         caif);
        qdev_connect_gpio_out_named(
            sony_a6400_gpio, "out", 7 * 32 + 15,
            qemu_allocate_irq(caif_on_s2req_gpio, caif, 0));
        qdev_connect_gpio_out_named(
            sony_a6400_gpio, "out", 7 * 32 + 14,
            qemu_allocate_irq(caif_on_exp_ready_gpio, caif, 0));
        qdev_connect_gpio_out_named(
            sony_a6400_gpio, "out", 7 * 32 + 13,
            qemu_allocate_irq(caif_on_read_start_gpio, caif, 0));

    }

    /*
     * Camera timing-event block (E0527): engine frame events (group A,
     * IRQ 83) and 1 MHz one-shot comparators (group B, IRQ 84).  The engine's
     * 1/8-frame "int_HS" comparator chain sets the sub-micro slot-A permit
     * flag (a5000 RE_ENGINE_TICK.md sections 1-2).
     */
    {
        /*
         * VPH display controller + SYSV frame timer (E0529, a5000 wiring):
         * SYSV 0xF3402000 = master V clock (IRQ 98 every engine frame,
         * V counter +0x98, phase +0x28), panel/line vsync IRQ 101/102 at
         * 60 Hz, VPH 0xF3440000.  SYSV's V output drives the engine frame
         * of the timing-event block (ext-vd), as on the a5000.  av-cam's
         * AudioIp position poll runs from this frame clock.
         */
        DeviceState *vph = qdev_new("cxd90014-vph");
        DeviceState *ev = qdev_new("cxd90014-evsel");
        uint32_t vph_aif_busy_us = sony_a6400_vph_aif_busy >= 0
            ? (sony_a6400_vph_aif_busy ? 2000u : 0u)
            : body->vph_aif_busy_us;
        qdev_prop_set_bit(vph, "sysv-cold", sony_a6400_sysv_cold);
        qdev_prop_set_bit(vph, "movie-60p-clock", sony_a6400_movie_60p_clock);
        qdev_prop_set_uint32(vph, "aif-busy-us", vph_aif_busy_us);
        qdev_set_id(vph, g_strdup("vph"), &error_fatal);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(vph), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(vph), 0, 0xF3440000ULL);
        sysbus_mmio_map(SYS_BUS_DEVICE(vph), 1, 0xF3402000ULL);
        sysbus_connect_irq(SYS_BUS_DEVICE(vph), 0, pic[98 - 32]);
        sysbus_connect_irq(SYS_BUS_DEVICE(vph), 1, pic[101 - 32]);
        sysbus_connect_irq(SYS_BUS_DEVICE(vph), 2, pic[102 - 32]);
        qdev_prop_set_bit(ev, "ext-vd", true);
        if (liveview) {
            qdev_prop_set_uint32(ev, "late-src2", 23);
            qdev_prop_set_uint32(ev, "late-us2", 250);
        }
        sysbus_realize_and_unref(SYS_BUS_DEVICE(ev), &error_fatal);
        qdev_connect_gpio_out(vph, 0, qdev_get_gpio_in(ev, 0));
        sysbus_mmio_map(SYS_BUS_DEVICE(ev), 0, 0xF3C30000ULL);
        sysbus_connect_irq(SYS_BUS_DEVICE(ev), 0, pic[83 - 32]);
        sysbus_connect_irq(SYS_BUS_DEVICE(ev), 1, pic[84 - 32]);
        vph_dev = vph;
    }

    if (touch_on) {
        cxd90045_touch_create(machine, i2c0_dev, sony_a6400_gpio, vph_dev);
    }
    if (hdmi_cec_on) {
        sony_a6400_hdmi_cec_dev =
            cxd90045_hdmi_cec_create(machine, sysmem, vph_dev);
        sony_a6400_hdmi_dev = sony_a6400_hdmi_cec_dev;
        object_property_set_bool(OBJECT(sony_a6400_hdmi_cec_dev), "hdmi-plugged",
                                 sony_a6400_hdmi_plugged, &error_fatal);
        object_property_set_bool(OBJECT(sony_a6400_hdmi_cec_dev),
                                 "lwaitstat-done", sony_a6400_hdmi_lwaitstat,
                                 &error_fatal);
    } else if (sony_a6400_hdmi_lwaitstat) {
        error_report("hdmi-lwaitstat=on needs hdmi-cec=on or peripherals=on "
                     "(0xF292C160 is the hdmi-cec hdmi-phy-wait region)");
        exit(1);
    }
    if (bcm4339_on) {
        cxd90045_bcm4339_sdio_create(sysmem, CXD90045_MMC1_BASE,
                                     pic[CXD90045_MMC1_SPI], sony_a6400_gpio);
    }
    if (lens_on) {
        cxd90045_emount_lens_create(machine, sysmem, pic[151 - 32],
                                    pic[174 - 32], sony_a6400_gpio, lens_cfg,
                                    sony_a6400_work_dma);
    }

    /* SIO: 5 channels, 0xF2405000 + 0x200 * ch, IRQ 201 + ch (E0526) */
    {
        DeviceState *sio = qdev_new("cxd90014-sio");
        bool imu_ch4 = body->has_ibis_imu || sony_a6400_peripherals;
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sio), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(sio), 0, CXD90045_SIO_BASE);
        for (i = 0; i < 5; i++) {
            CXDSioSlaveXferDir cb = sony_a6400_sio_log;
            if (i == 3) {
                cb = sony_a6400_submicro_xfer;
            } else if (i == 4 && imu_ch4) {
                cb = sony_cxd90045_imu_xfer;
            }
            sysbus_connect_irq(SYS_BUS_DEVICE(sio), i,
                               pic[CXD90045_SIO_IRQ0 + i - 32]);
            cxd90014_sio_attach_dir(sio, i, cb, NULL);
        }
    }

    if (sony_a6400_crcdc_model || sony_a6400_clkrst_model) {
        cxd90045_create_crcdc_model(sysmem, 0);
    } else {
        MemoryRegion *crcdc_mmio = g_new(MemoryRegion, 1);
        memory_region_init_io(crcdc_mmio, NULL, &cxd90045_crcdc_ops, NULL,
                              "cxd90045.crcdc", 0x1000);
        memory_region_add_subregion(sysmem, CXD90045_CRCDC_BASE, crcdc_mmio);
    }

    if (sony_a6400_pcie_rootport && !sony_a6400_pcie_linkup) {
        error_report("pcie-rootport=on requires pcie-linkup=on");
        exit(1);
    }
    if (sony_a6400_pcie_card_reader && !sony_a6400_pcie_rootport) {
        error_report("pcie-card-reader=on requires pcie-rootport=on");
        exit(1);
    }
    if (sony_a6400_pcie_linkup) {
        cxd90045_create_pcie_shells(sysmem, pic);
    }
    if (sony_a6400_dfe_path_end && !sony_a6400_dfe_sensor) {
        error_report("dfe-path-end=on requires dfe-sensor=on");
        exit(1);
    }
    if (sony_a6400_fe_dmac_poll) {
        /* Channel 5 only when the Front-End model owns channels 0..4. */
        cxd90045_create_fe_dmac_poll(sysmem, sony_a6400_still_capture ||
                                             sony_a6400_movie_codec_hle);
    }
    if (sony_a6400_dfe_ddr_ready) {
        cxd90045_create_dfe_ddr_ready_block(sysmem, "cxd90045.dfe-denali",
                                            CXD90045_DFE_DENALI_BASE, 0x1000,
                                            CXD90045_DFE_DENALI_INT,
                                            CXD90045_DFE_DENALI_DONE, 0,
                                            sony_a6400_dfe_ddr_lp,
                                            sony_a6400_dfe_dram_mr8);
        cxd90045_create_dfe_ddr_ready_block(sysmem, "cxd90045.dfe-ddyphy",
                                            CXD90045_DFE_DDYPHY_BASE, 0x100,
                                            CXD90045_DFE_DDYPHY_F20,
                                            0, CXD90045_DFE_DDYPHY_BUSY, false, 0);
    } else if (sony_a6400_dfe_ddr_lp) {
        error_report("dfe-ddr-lp=on requires dfe-ddr-ready=on");
        exit(1);
    } else if (sony_a6400_dfe_dram_mr8) {
        error_report("dfe-dram-mr8 requires dfe-ddr-ready=on");
        exit(1);
    }

    if (sony_a6400_pl310) {
        DeviceState *l2x0 = qdev_new("l2x0");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(l2x0), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(l2x0), 0, CXD90045_L2C_STUB_BASE);
        cxd90045_create_pl310_ext(sysmem);
    } else {
        MemoryRegion *l2c_mmio = g_new(MemoryRegion, 1);
        memory_region_init_io(l2c_mmio, NULL, &cxd90045_l2c_stub_ops, NULL,
                              "cxd90045.l2c_stub", 0x1000);
        memory_region_add_subregion(sysmem, CXD90045_L2C_STUB_BASE, l2c_mmio);
    }

    {
        DeviceState *gpu = qdev_new("dmp-smaph-s30");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(gpu), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(gpu), 0, CXD90045_GPES_BAR_BASE);
        sysbus_connect_irq(SYS_BUS_DEVICE(gpu), 0, pic[CXD90045_GPES_SPI]);
    }

    /*
     * SA DSP cores (a5000 null-SA model).  av-cam's imager start waits on
     * SA0 source A (IRQ 51) after ZIT ConvZ1C.  Without that completion the
     * mode sequencer never requests the YC output, so VPH 0x144 bit0 stays
     * clear.  The four ID strings are in this av-cam.bin.
     */
    {
        static const struct {
            hwaddr base;
            int irq[3];
            const char *id;
        } sa_cores[] = {
            { 0xF34A0000ULL, { 51, 52, 53 }, "ZMA0V1.0SA5_V1.0" },
            { 0xF34B0000ULL, { 54, 55, 56 }, "ZMA1V1.0SA5_V1.0" },
            { 0xF34C0000ULL, { 61, 62, 63 }, "SA0_V1.0SA5_V1.0" },
            { 0xF35C0000ULL, { 64, 65, 66 }, "SA1_V1.0SA5_V1.0" },
        };
        for (int n = 0; n < ARRAY_SIZE(sa_cores); n++) {
            DeviceState *sa = qdev_new("cxd90014-sa");
            qdev_prop_set_uint32(sa, "index", n);
            /* The machine owns this experiment, including the off case. */
            qdev_prop_set_bit(sa, "movie-60p-clock",
                              n == 3 && sony_a6400_movie_60p_clock);
            if (n == 3 && movie_clock) {
                object_property_set_link(OBJECT(sa), "movie-clock", OBJECT(movie_clock),
                                         &error_fatal);
                if (sony_a6400_movie_60p_clock) {
                    qdev_prop_set_bit(sa, "movie-codec-hle", true);
                    object_property_set_link(OBJECT(sa), "movie-audio",
                                             OBJECT(audio), &error_fatal);
                }
            }
            qdev_prop_set_uint64(sa, "base", sa_cores[n].base);
            qdev_prop_set_string(sa, "core-id", sa_cores[n].id);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(sa), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(sa), 0, sa_cores[n].base);
            for (int k = 0; k < 3; k++) {
                sysbus_connect_irq(SYS_BUS_DEVICE(sa), k,
                                   pic[sa_cores[n].irq[k] - 32]);
            }
        }
    }

    /*
     * L0137: ID-only window for SA core 4 (see cxd90045_sa4_id above).
     * Mapped at -600, above the cxd90045.unmodelled catch-all (-1000).
     */
    {
        MemoryRegion *sa4_id = g_new0(MemoryRegion, 1);

        memory_region_init_io(sa4_id, NULL, &cxd90045_sa4_id_ops, NULL,
                              "cxd90045.sa4-id", 0x10);
        memory_region_add_subregion_overlap(sysmem, 0xF35D00F0ULL, sa4_id,
                                            -600);
    }

    /*
     * Sensor register writer (a5000 P2S).  av-cam has the same unit-0
     * bases.  A transfer that never clears 0xF3C00908 bit0 is refused
     * forever after the first one (RE_SENSOR_ISP.md).  IRQ 38.
     */
    {
        bool p2s_mode2 = sony_a6400_still_capture || sony_a6400_movie_codec_hle;
        DeviceState *p2s = qdev_new("cxd90014-p2s");
        if (p2s_mode2) {
            qdev_prop_set_bit(p2s, "mode2-kick", true);
        }
        object_property_add_child(OBJECT(machine), "cxd90014-p2s-ch0",
                                  OBJECT(p2s));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(p2s), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(p2s), 0, 0xF3C00000ULL);

        /* CXD90045 P2S channel 1 (IMX284 4-wire sensor serializer @ 0xFC088000) */
        DeviceState *p2s1 = qdev_new("cxd90014-p2s");
        qdev_prop_set_uint64(p2s1, "base", 0xFC088000ULL);
        qdev_prop_set_uint32(p2s1, "channel-id", 1);
        if (p2s_mode2) {
            qdev_prop_set_bit(p2s1, "mode2-kick", true);
        }
        if (sony_a6400_dfe_sensor) {
            qdev_prop_set_bit(p2s1, "frame-sync-gated", true);
        }
        object_property_add_child(OBJECT(machine), "cxd90014-p2s-ch1",
                                  OBJECT(p2s1));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(p2s1), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(p2s1), 0, 0xFC088000ULL, -400);

        sysbus_connect_irq(SYS_BUS_DEVICE(p2s), 0, pic[38 - 32]);

        if (sony_a6400_dfe_sensor) {
            if (!liveview) {
                cxd90045_liveview_source_parse(&sony_a6400_lv_src,
                                               sony_a6400_liveview_source,
                                               &error_fatal);
            }
            DeviceState *dfe = cxd90045_dfe_create(machine, sysmem, p2s1,
                                                   vph_dev,
                                                   &sony_a6400_lv_src,
                                                   pic[CXD90045_DFE_IRQ_MAIN_GIC - 32],
                                                   pic[CXD90045_DFE_IRQ_ERR_GIC - 32]);
            cxd90045_dfe_set_path_end_hle(dfe, sony_a6400_dfe_path_end);
        } else if (sony_a6400_still_capture || sony_a6400_movie_codec_hle) {
            DeviceState *fe = qdev_new(TYPE_CXD90045_FE);
            SysBusDevice *fesbd = SYS_BUS_DEVICE(fe);
            static const struct {
                hwaddr base;
                int prio;
            } fe_mmios[11] = {
                { 0xFC01F000ULL, -400 }, /* 0: fe-intc */
                { 0xFC0AD000ULL, -400 }, /* 1: ofmt0 */
                { 0xFC01D000ULL, -400 }, /* 2: fe-dmac */
                { 0xFC098900ULL, -400 }, /* 3: fe-irq-bank0 */
                { 0xFC02BC00ULL, -400 }, /* 4: fe-irq-bank1 */
                { 0xFC0A0000ULL, -400 }, /* 5: fe-img-intc */
                { 0xF3020500ULL, -200 }, /* 6: fopd */
                { 0xFC0A1100ULL, -400 }, /* 7: fe-drv0 */
                { 0xFC0A1400ULL, -400 }, /* 8: fe-rcv0 */
                { 0xFC0A1900ULL, -400 }, /* 9: fe-lnk0 */
                { 0xFC099100ULL, -400 }, /* 10: fe-zpd */
            };
            object_property_add_child(OBJECT(machine), "cxd90045-fe",
                                      OBJECT(fe));
            sysbus_realize_and_unref(fesbd, &error_fatal);
            for (unsigned i = 0; i < ARRAY_SIZE(fe_mmios); i++) {
                sysbus_mmio_map_overlap(fesbd, i, fe_mmios[i].base,
                                        fe_mmios[i].prio);
            }
            sysbus_connect_irq(fesbd, 0, pic[136 - 32]);
            for (unsigned ch = 0; ch < 3; ch++) {
                sysbus_connect_irq(fesbd, 1 + ch, pic[(70 + ch) - 32]);
            }
            sysbus_connect_irq(SYS_BUS_DEVICE(p2s1), 0,
                               qdev_get_gpio_in_named(fe, "p2s1-irq", 0));
            sony_a6400_fe_dev = fe;
        }
    }

    /*
     * The 64 KiB window also covers SYSV at 0xF3402000.  Priority -1 lets
     * that device answer 0xF3402028.  At priority 0 the stub answered the
     * phase read with 0 (E0535).
     */
    sugi_clk = cxd90045_create_rw_stub(sysmem, "cxd90045.sugi_clk",
                                       CXD90045_SUGI_CLK_BASE, 0x10000, -1);
    /* sugilite_clock_up_internal expects 0x15 at 0xF3400080 */
    sugi_clk->regs[0x80 >> 2] = 0x15;

    if (sony_a6400_dfs_control) {
        cxd90045_create_dfs(sysmem);
    } else {
        cxd90045_create_rw_stub(sysmem, "cxd90045.dfs_ctrl",
                                CXD90045_DFS_CTRL_BASE, 0x1000, 0);
    }

    cxd90045_create_xdmac(sysmem, CXD90045_XDMAC0_BASE,
                          &pic[CXD90045_XDMAC0_SPI_BASE]);
    cxd90045_create_xdmac(sysmem, CXD90045_XDMAC1_BASE,
                          &pic[CXD90045_XDMAC1_SPI_BASE]);
    cxd90045_create_ldec(sysmem, CXD90045_LDEC_BASE,
                         pic[CXD90045_LDEC_SPI]);

    {
        static const hwaddr f2a_bases[] = {
            CXD90045_F2A01_BASE, 0xF2A11000ULL, 0xF2A12000ULL,
            0xF2A21000ULL, 0xF2A22000ULL, 0xF2A30000ULL
        };
        for (size_t k = 0; k < ARRAY_SIZE(f2a_bases); k++) {
            CxdRegBlock400 *blk = g_new0(CxdRegBlock400, 1);
            MemoryRegion *mmio = g_new(MemoryRegion, 1);
            memory_region_init_io(mmio, NULL, &cxd90045_f2a01_ops, blk->regs,
                                  "cxd90045.f2a_clk", 0x1000);
            memory_region_add_subregion(sysmem, f2a_bases[k], mmio);
            vmstate_register(NULL, (int)(102 + k), &vmstate_cxd_regblock400, blk);
        }
    }

    {
        DeviceState *sdhci = qdev_new(TYPE_SYSBUS_SDHCI);
        DriveInfo *di = drive_get(IF_SD, 0, 0);
        BlockBackend *blk = di ? blk_by_legacy_dinfo(di) : NULL;
        qdev_prop_set_uint8(sdhci, "sd-spec-version", 3);
        qdev_prop_set_uint64(sdhci, "capareg", 0x05e830b0);
        sbd = SYS_BUS_DEVICE(sdhci);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, CXD90045_EMMC0_BASE);
        sysbus_connect_irq(sbd, 0, pic[CXD90045_EMMC0_SPI]);
        if (blk) {
            DeviceState *card = qdev_new(TYPE_EMMC);
            qdev_prop_set_bit(card, "x-sony-legacy-backend", true);
            qdev_prop_set_uint64(card, "boot-partition-size", 4 * MiB);
            qdev_prop_set_uint8(card, "boot-config", 0x08);
            qdev_prop_set_drive_err(card, "drive", blk, &error_fatal);
            qdev_realize_and_unref(card, qdev_get_child_bus(sdhci, "sd-bus"),
                                   &error_fatal);
        }
    }

    /*
     * The captured UDIF mmc0 resource is the removable slot; mmc1 is SDIO
     * and emmc0 above is internal storage. An explicitly named backend
     * enables this experimental slot even when it contains no medium.
     */
    sd_blk = blk_by_name("a6400-sd");
    if (sd_blk) {
        DeviceState *sdhci = qdev_new(TYPE_SYSBUS_SDHCI);
        DeviceState *card = qdev_new(TYPE_SD_CARD);
        SDBus *bus = &SYSBUS_SDHCI(sdhci)->sdbus;

        qdev_prop_set_uint8(sdhci, "sd-spec-version", 3);
        if (sony_a6400_sd_uhs_u3) {
            qdev_prop_set_uint8(sdhci, "uhs", UHS_I);
            qdev_prop_set_uint64(sdhci, "capareg", 0x00000007056830b0ULL);
        } else {
            qdev_prop_set_uint64(sdhci, "capareg", 0x016830b0);
        }
        sbd = SYS_BUS_DEVICE(sdhci);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, CXD90045_MMC0_BASE);
        sysbus_connect_irq(sbd, 0, pic[CXD90045_MMC0_SPI]);
        {
            /* Sony SDHCI vendor PHY/DLL wrapper (+0x100..+0x4FF, mmc_drv.ko +0xbabc) */
            DeviceState *vrf = qdev_new("cxd90014-regfile");
            qdev_prop_set_string(vrf, "name", "cxd90045.mmc0-vendor");
            qdev_prop_set_uint64(vrf, "size", 0x400);
            qdev_prop_set_uint64(vrf, "base", CXD90045_MMC0_BASE + 0x100ULL);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(vrf), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(vrf), 0,
                                    CXD90045_MMC0_BASE + 0x100ULL, -500);
        }
        qdev_prop_set_drive_err(card, "drive", sd_blk, &error_fatal);
        if (sony_a6400_sd_uhs_u3) {
            qdev_prop_set_uint8(card, "speed-class", 10);
            qdev_prop_set_uint8(card, "uhs-speed-grade", 3);

        }
        qdev_realize_and_unref(card, BUS(bus), &error_fatal);
        sony_a6400_sd_bus = bus;

        if (!sony_a6400_miscreg) {
            MemoryRegion *mode_read = g_new(MemoryRegion, 1);

            /* mcmn_drv polls active-low card detect in MISCREG, not SDHCI. */
            memory_region_init_io(mode_read, OBJECT(machine),
                                  &sony_a6400_sd_mode_ops, bus,
                                  "cxd90045.sd-moderead", 4);
            memory_region_add_subregion(sysmem, CXD90045_SD_MODEREAD,
                                        mode_read);
        }
    }
    sd2_blk = blk_by_name("a6400-sd2");
    if (sd2_blk || (body->has_dual_sd && sony_a6400_peripherals)) {
        DeviceState *sdhci2 = qdev_new(TYPE_SYSBUS_SDHCI);
        SDBus *bus2 = &SYSBUS_SDHCI(sdhci2)->sdbus;

        qdev_prop_set_uint8(sdhci2, "sd-spec-version", 3);
        qdev_prop_set_uint64(sdhci2, "capareg", 0x016830b0);
        sbd = SYS_BUS_DEVICE(sdhci2);
        sysbus_realize_and_unref(sbd, &error_fatal);
        sysbus_mmio_map(sbd, 0, CXD90045_MMC2_BASE);
        sysbus_connect_irq(sbd, 0, pic[CXD90045_MMC2_SPI]);
        if (sd2_blk) {
            DeviceState *card2 = qdev_new(TYPE_SD_CARD);
            qdev_prop_set_drive_err(card2, "drive", sd2_blk, &error_fatal);
            if (sony_a6400_sd_uhs_u3) {
                qdev_prop_set_bit(card2, "x-sony-uhs-u3", true);
            }
            qdev_realize_and_unref(card2, BUS(bus2), &error_fatal);
        }
    }
    if (sony_a6400_pcie_sd_bus[0] && sony_a6400_sd_bus) {
        error_report("drives a6400-sd and pcie-sd0 both claim MODEREAD bit 24");
        exit(1);
    }
    if (sony_a6400_miscreg) {
        cxd90045_create_miscreg(sysmem);
    } else if (sony_a6400_pcie_sd_bus[0] || sony_a6400_pcie_sd_bus[1]) {
        MemoryRegion *mode_read = g_new(MemoryRegion, 1);

        memory_region_init_io(mode_read, OBJECT(machine),
                              &cxd90045_pcie_sd_mode_ops, NULL,
                              "cxd90045.pcie-sd-moderead", 4);
        memory_region_add_subregion(sysmem, CXD90045_SD_MODEREAD, mode_read);
    }

    sony_a6400_board_mig.sm_timer = sony_a6400_sm_timer;
    vmstate_register(NULL, 0, &vmstate_sony_a6400_board, &sony_a6400_board_mig);

    sony_a6400_load_boot_contract(machine, cpus, ncpu);
}

static void sony_cxd90045_common_machine_init(MachineClass *mc,
                                              const char *desc)
{
    mc->desc = desc;
    mc->init = sony_a6400_init;
    mc->max_cpus = CXD90045_MAX_CPUS;
    mc->default_cpus = CXD90045_MAX_CPUS;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a5");
    mc->default_ram_size = CXD90045_RAM0_SIZE;
    mc->ignore_memory_transaction_failures = true;
    object_class_property_add_str(OBJECT_CLASS(mc), "submicro-frames",
                                  sony_a6400_get_sm_file,
                                  sony_a6400_set_sm_file);
    object_class_property_set_description(OBJECT_CLASS(mc), "submicro-frames",
        "384-byte file: captured sub-micro RX slots A, C, B (E0527)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "submicro-synthetic",
                                   sony_a6400_get_sm_synthetic,
                                   sony_a6400_set_sm_synthetic);
    object_class_property_set_description(OBJECT_CLASS(mc), "submicro-synthetic",
        "Synthesize powered idle 384-byte sub-micro RX slots A, C, B without an "
        "external capture file (E0526, E0527, E0591)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "submicro-lens-power",
                                   sony_a6400_get_sm_lens_power,
                                   sony_a6400_set_sm_lens_power);
    object_class_property_set_description(OBJECT_CLASS(mc), "submicro-lens-power",
        "Model the sub-micro lens power rail status (no lens protocol)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "submicro-mem",
                                   sony_a6400_get_sm_mem,
                                   sony_a6400_set_sm_mem);
    object_class_property_set_description(OBJECT_CLASS(mc), "submicro-mem",
        "Answer sub-micro memory requests (CPU frame 0x41 -> type 0x40 in the "
        "next exchange) from zero-filled regions (sony-a6000/qemu-a7c contract)");
    object_class_property_add_str(OBJECT_CLASS(mc), "hostwin",
                                  sony_a6400_get_hostwin, sony_a6400_set_hostwin);
    object_class_property_set_description(OBJECT_CLASS(mc), "hostwin",
        "Developer option: host file mapped as shared RAM at PA 0x50000000 (16 MiB) for "
        "fast test-file transfer into a running guest; not a hardware model");
    object_class_property_add_bool(OBJECT_CLASS(mc), "campig-enable-readback",
                                   sony_a6400_get_campig_enable_readback,
                                   sony_a6400_set_campig_enable_readback);
    object_class_property_set_description(OBJECT_CLASS(mc),
        "campig-enable-readback", "Retain the CamPig IRQ enable word (E0566)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "sgc1-event-a",
                                   sony_a6400_get_sgc1_event_a,
                                   sony_a6400_set_sgc1_event_a);
    object_class_property_set_description(OBJECT_CLASS(mc), "sgc1-event-a",
        "Enable experimental Sgc1 input sync event A (E0568)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "gate-force-probe",
                                   sony_a6400_get_gate_force_probe,
                                   sony_a6400_set_gate_force_probe);
    object_class_property_set_description(OBJECT_CLASS(mc),
        "gate-force-probe", "Declared stimulus (cond. PROBE gate-force): patch "
        "the av-cam step-26 producer cbz to a NOP once; not a fix");
    object_class_property_add_bool(OBJECT_CLASS(mc), "entry-force-probe",
                                   sony_a6400_get_entry_force_probe,
                                   sony_a6400_set_entry_force_probe);
    object_class_property_set_description(OBJECT_CLASS(mc),
        "entry-force-probe", "Declared stimulus (cond. PROBE entry-force): "
        "while S is 240, make the first av-cam entry take the r0 = 1 path; "
        "not a fix");
    object_class_property_add_bool(OBJECT_CLASS(mc), "rear-controls",
                                   sony_a6400_get_rear_controls,
                                   sony_a6400_set_rear_controls);
    object_class_property_set_description(OBJECT_CLASS(mc), "rear-controls",
        "Connect host keys to a6400 ADC, GPIO and sub-micro inputs");
    object_class_property_add_bool(OBJECT_CLASS(mc), "shutter-edge-irq",
                                   sony_get_shutter_edge_irq,
                                   sony_set_shutter_edge_irq);
    object_class_property_set_description(OBJECT_CLASS(mc), "shutter-edge-irq",
        "Latch body shutter IRQs 122 and 142 as edge-triggered at boot");
    object_class_property_add_str(OBJECT_CLASS(mc), "liveview-source",
                                  sony_a6400_get_liveview_source,
                                  sony_a6400_set_liveview_source);
    object_class_property_set_description(OBJECT_CLASS(mc), "liveview-source",
        "Enable opt-in CXD90045 CamPig/PQD_Ydet/RC0 live-view pipeline "
        "(bars, ramp, none, or pgm:PATH)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "usb-vbus-test",
                                   sony_get_usb_vbus_test,
                                   sony_set_usb_vbus_test);
    object_class_property_set_description(OBJECT_CLASS(mc), "usb-vbus-test",
        "Enable the experimental FUSB cable status and IRQ 230 (E0580)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "usb-cid-high",
                                   sony_get_usb_cid_high,
                                   sony_set_usb_cid_high);
    object_class_property_set_description(OBJECT_CLASS(mc), "usb-cid-high",
        "Keep FUSB CID bit 1 high (floating / peripheral idle) at 0xF2920010 (E0587)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "dwc3-gadget",
                                   sony_get_dwc3_gadget,
                                   sony_set_dwc3_gadget);
    object_class_property_set_description(OBJECT_CLASS(mc), "dwc3-gadget",
        "Enable the CXD90045 DWC3 gadget controller at 0xF020C000 and IRQ 229 (E0590, default on)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "pl330-dma",
                                   sony_get_pl330_dma,
                                   sony_set_pl330_dma);
    object_class_property_set_description(OBJECT_CLASS(mc), "pl330-dma",
        "Enable the PL330 DMAC controller at 0xF0030000 and IRQs 115..119");
    object_class_property_add_bool(OBJECT_CLASS(mc), "watchdog",
                                   sony_get_watchdog, sony_set_watchdog);
    object_class_property_set_description(OBJECT_CLASS(mc), "watchdog",
        "Model the CXD4115 hardware watchdog at 0xF2402000 (default on); "
        "expiry follows -action watchdog=; watchdog=off drops the writes "
        "(E0636)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "work-dma",
                                   sony_get_work_dma, sony_set_work_dma);
    object_class_property_set_description(OBJECT_CLASS(mc), "work-dma",
        "Model the work DMA copy channel at 0xF0102000 (+0x1C0, mode "
        "0x1C491000 only; E0641)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "f30a-fill",
                                   sony_get_f30a_fill, sony_set_f30a_fill);
    object_class_property_set_description(OBJECT_CLASS(mc), "f30a-fill",
        "Model the 0xF30A memory-fill engine at +0x1280 (zero fill only; "
        "E0642)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "zve10-menu-boot",
                                   sony_get_zve10_menu_boot,
                                   sony_set_zve10_menu_boot);
    object_class_property_set_description(OBJECT_CLASS(mc), "zve10-menu-boot",
        "Opt in to the adapted ZV-E10 UI kernel layout (single CPU, "
        "kernel 0x138000, initrd 0x10000000, maximum 256 MiB)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "ddrb-control",
                                   sony_get_ddrb_control, sony_set_ddrb_control);
    object_class_property_set_description(OBJECT_CLASS(mc), "ddrb-control",
        "Model the DDR-B controller's initialized idle/active-mode sequence "
        "(on by default; ddrb-control=off disables it)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "dfs-control",
                                   sony_get_dfs_control, sony_set_dfs_control);
    object_class_property_set_description(OBJECT_CLASS(mc), "dfs-control",
        "Complete the observed DFS clock switch register sequence");
    object_class_property_add_bool(OBJECT_CLASS(mc), "lowmem-abort",
                                   sony_get_lowmem_abort, sony_set_lowmem_abort);
    object_class_property_set_description(OBJECT_CLASS(mc), "lowmem-abort",
        "Bus error (external abort) on PA 0x000F8000-0x000F8FFF in the reserved "
        "first megabyte, as observed on the ILCE-6400 (E0647)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "strict-bus-abort",
                                   sony_get_strict_bus_abort,
                                   sony_set_strict_bus_abort);
    object_class_property_set_description(OBJECT_CLASS(mc), "strict-bus-abort",
        "Raise synchronous external aborts (FSR 0x008) on PA 0x000F8000 and all "
        "unmapped physical address holes instead of returning 0 (E0647)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "pl310",
                                   sony_get_pl310, sony_set_pl310);
    object_class_property_set_description(OBJECT_CLASS(mc), "pl310",
        "Instantiate the ARM PL310 L2 cache controller (l2x0) at 0xF8002000 "
        "instead of the +0x77C read stub (E0416, E0655)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "pcie-linkup",
                                   sony_get_pcie_linkup, sony_set_pcie_linkup);
    object_class_property_set_description(OBJECT_CLASS(mc), "pcie-linkup",
        "Map plain-storage PCIe RC0/RC1 DBI shells at 0xF0140000/0xF0180000 "
        "whose control word +0x20000 reports link up (bit 30); empty bus, "
        "no root port or endpoint (ILCE-7M3 pcie_ctl_start contract)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "dfe-ddr-ready",
                                   sony_get_dfe_ddr_ready, sony_set_dfe_ddr_ready);
    object_class_property_set_description(OBJECT_CLASS(mc), "dfe-ddr-ready",
        "Map DFE DDR3 status blocks: Denali 0xFC01C000 +0x0E8 reads bits 16 "
        "and 3 set, DdyPhy 0xFC02CF00 +0x020 busy bit 0 reads clear (ILCE-7M3 av-cam "
        "DFE DDR3 Init; qemu-a7c Denali contract); DRAM not modelled");
    object_class_property_add_bool(OBJECT_CLASS(mc), "dfe-ddr-lp",
                                   sony_get_dfe_ddr_lp, sony_set_dfe_ddr_lp);
    object_class_property_set_description(OBJECT_CLASS(mc), "dfe-ddr-lp",
        "With dfe-ddr-ready: Denali 0xFC01C000 +0x060 reports low-power state "
        "0x24 / 0x33 in bits 21:16 at once after command 0x066 / 0x16E "
        "(ILCE-7M3 av-cam pollingWait_Denali_060 contract)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "idt-reg-readback",
                                   sony_get_idt_reg_readback,
                                   sony_set_idt_reg_readback);
    object_class_property_set_description(OBJECT_CLASS(mc), "idt-reg-readback",
        "RCRAW/IDT page 0xF3030000: words ruled write-only (read 0) return "
        "the value the guest last wrote (ILCE-7M3 av-cam reads +0x17C4 back "
        "at 0x63B3EB4E); never-written words still read 0");
    object_class_property_add_bool(OBJECT_CLASS(mc), "imager-thermistor",
                                   sony_get_imager_thermistor,
                                   sony_set_imager_thermistor);
    object_class_property_set_description(OBJECT_CLASS(mc), "imager-thermistor",
        "ADC unit 0 channel 1 reads 696 (25.0 C on the ILCE-7M3 av-cam NTC "
        "formula of C_Imager GetImagerTemperature) instead of full scale");
    object_class_property_add_bool(OBJECT_CLASS(mc), "hdmi-lwaitstat",
                                   sony_get_hdmi_lwaitstat,
                                   sony_set_hdmi_lwaitstat);
    object_class_property_set_description(OBJECT_CLASS(mc), "hdmi-lwaitstat",
        "With hdmi-cec: 0xF292C160 bit 0 (hdmi-phy-wait, oLWAITSTAT) reads 1 "
        "also with no HDMI sink, the value hdmi.ko's hdmi_core_check_oLWAITSTAT "
        "waits for (an assumption; avoids the 21-retry executor end that "
        "deadlocks the HDMI TX worker and a later warm suspend)");
    object_class_property_add_str(OBJECT_CLASS(mc), "dfe-dram-mr8",
                                  sony_get_dfe_dram_mr8, sony_set_dfe_dram_mr8);
    object_class_property_set_description(OBJECT_CLASS(mc), "dfe-dram-mr8",
        "With dfe-ddr-ready: Denali 0xFC01C084 answers mode-register reads "
        "of MR8 on both ranks with this byte (0x1F = the ILCE-7M3 av-cam "
        "compiled default, an assumption) and 0 for other registers");
    object_class_property_add_bool(OBJECT_CLASS(mc), "nfc-rfdet-idle",
                                   sony_get_nfc_rfdet_idle,
                                   sony_set_nfc_rfdet_idle);
    object_class_property_set_description(OBJECT_CLASS(mc), "nfc-rfdet-idle",
        "Hold the NFC RF-detect input P0.6 (Backup 0xF904DC/DD) at its idle "
        "level 1, no reader field, so nfc.ko does not start an NFC transfer "
        "that no modelled chip answers (nfc_event.c:319 BUG after 30 s); "
        "no NFC chip or SIO link is modelled");
    object_class_property_add_bool(OBJECT_CLASS(mc), "fe-dmac-poll",
                                   sony_get_fe_dmac_poll, sony_set_fe_dmac_poll);
    object_class_property_set_description(OBJECT_CLASS(mc), "fe-dmac-poll",
        "Map a polled Front-End DMAC at 0xFC01D000 (channels 0..5): starts "
        "without IRQ mode between FE-local addresses copy at once and report "
        "status 5 in +0x14 (ILCE-7M3 av-cam 0x637AB50C contract)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "pcie-card-reader",
                                   sony_get_pcie_card_reader,
                                   sony_set_pcie_card_reader);
    object_class_property_set_description(OBJECT_CLASS(mc), "pcie-card-reader",
        "With pcie-rootport=on, put an O2 Micro 1217:8520 SDHCI card reader "
        "(empty slot) behind PCIe RC1 on GIC 240 (qemu-a7c contract)");
    object_class_property_add_str(OBJECT_CLASS(mc), "pcie-card-reader-device",
                                  sony_get_pcie_card_reader_device,
                                  sony_set_pcie_card_reader_device);
    object_class_property_set_description(OBJECT_CLASS(mc),
        "pcie-card-reader-device",
        "PCI device id of the pcie-card-reader endpoint: 0x8520 (default, "
        "qemu-a7c / ILCE-7M3), 0x8750 / 0x8751 (the ids ILCE-7RM4A "
        "mmc_drv.ko maps to its first / second PCI-bus slot), or "
        "0x8750+0x8751 for one two-function device with both (E0813)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "pcie-rootport",
                                   sony_get_pcie_rootport, sony_set_pcie_rootport);
    object_class_property_set_description(OBJECT_CLASS(mc), "pcie-rootport",
        "With pcie-linkup=on, give PCIe RC1 a type-1 root-port header (slot 2 "
        "hot-plug, presence detected, power off) and an empty config window "
        "at 0xBFE00000 (qemu-a7c contract)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "crcdc-model",
                                   sony_get_crcdc_model, sony_set_crcdc_model);
    object_class_property_set_description(OBJECT_CLASS(mc), "crcdc-model",
        "Model the CRCDC clock block at 0xF2A31000 with self-clearing +0x30 "
        "bit 0 trigger (E0423)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "miscreg",
                                   sony_get_miscreg, sony_set_miscreg);
    object_class_property_set_description(OBJECT_CLASS(mc), "miscreg",
        "Model CXD90045 EFUSE_CHIPID (0xF2915000), MODEREAD (0xF2915010), and "
        "ASV (0xF2927000) registers (E0643)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "linux-boot",
                                   sony_get_linux_boot, sony_set_linux_boot);
    object_class_property_set_description(OBJECT_CLASS(mc), "linux-boot",
        "Boot standard ARMv7 Linux kernels / custom OS images (1..4 cores, "
        "ATAGS at 0x103000 or -dtb at 0x0FF00000, initrd at 0x10000000)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "usb-vbus",
                                   sony_get_usb_vbus, sony_set_usb_vbus);
    object_class_property_set_description(OBJECT_CLASS(mc), "usb-vbus",
        "Set virtual cable presence at runtime");
    object_class_property_add_str(OBJECT_CLASS(mc), "camera-model",
                                  sony_get_camera_model, sony_set_camera_model);
    object_class_property_set_description(OBJECT_CLASS(mc), "camera-model",
        "Select modeled CXD90045 camera body profile (ilce_6400, ilce_6400a, "
        "zv_e10, ilce_6100, ilce_6600, ilce_7c, ilce_7m3, ilce_7rm4a)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "peripherals",
                                   sony_get_peripherals, sony_set_peripherals);
    object_class_property_set_description(OBJECT_CLASS(mc), "peripherals",
        "Enable all modeled CXD90045 camera peripherals (touchscreen, bcm4339, "
        "hdmi-cec, audio-io, emount-lens, and 6-axis IMU)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "touchscreen",
                                   sony_get_touchscreen, sony_set_touchscreen);
    object_class_property_set_description(OBJECT_CLASS(mc), "touchscreen",
        "Enable virtual FocalTech 0x20 I2C capacitive touchscreen on i2c0 + "
        "P5.9 INT + VPH LCD pointer handler");
    object_class_property_add_bool(OBJECT_CLASS(mc), "bcm4339",
                                   sony_get_bcm4339, sony_set_bcm4339);
    object_class_property_set_description(OBJECT_CLASS(mc), "bcm4339",
        "Enable Broadcom BCM4339 SDIO Wi-Fi at mmc1 (0xF0301000, IRQ 221) and "
        "Bluetooth 4.1 H4 HCI + HCD firmware controller on uart3 (/dev/ttyBT)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "hdmi-cec",
                                   sony_get_hdmi_cec, sony_set_hdmi_cec);
    object_class_property_set_description(OBJECT_CLASS(mc), "hdmi-cec",
        "Enable CXD90045 HDMI TX (0xF2A40000, DDC EDID + HPD + VPH Console 1) "
        "and CEC (0xF3C10000, virtual TV responder)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "hdmi-plugged",
                                   sony_get_hdmi_plugged,
                                   sony_set_hdmi_plugged);
    object_class_property_set_description(OBJECT_CLASS(mc), "hdmi-plugged",
        "Set virtual HDMI sink HPD/RSEN cable state when hdmi-cec=on");
    object_class_property_add_bool(OBJECT_CLASS(mc), "audio-io",
                                   sony_get_audio_io, sony_set_audio_io);
    object_class_property_set_description(OBJECT_CLASS(mc), "audio-io",
        "Enable CXD90045 AudioIp (0xF3420000..0xF3428FFF) capture/playback DMA "
        "ring buffers, mic-jack detect, and synthetic PCM capture");
    object_class_property_add_str(OBJECT_CLASS(mc), "audio-input",
                                  sony_get_audio_input, sony_set_audio_input);
    object_class_property_set_description(OBJECT_CLASS(mc), "audio-input",
        "Synthetic PCM microphone source when audio-io=on (sine440, silence, "
        "or none)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "audio-mic-plugged",
                                   sony_get_audio_mic_plugged,
                                   sony_set_audio_mic_plugged);
    object_class_property_set_description(OBJECT_CLASS(mc), "audio-mic-plugged",
        "Report an external 3.5 mm microphone plugged into AudioIp");
    object_class_property_add_str(OBJECT_CLASS(mc), "emount-lens",
                                  sony_get_emount_lens, sony_set_emount_lens);
    object_class_property_set_description(OBJECT_CLASS(mc), "emount-lens",
        "Attach a physical E-mount lens model with focus/iris/zoom/OSS motors "
        "(selp1650, sigma1850, sel2470gm, fe50f18, or none)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "clkrst-model",
                                   sony_get_clkrst_model,
                                   sony_set_clkrst_model);
    object_class_property_set_description(OBJECT_CLASS(mc), "clkrst-model",
        "Enable verified stateful clock/reset banks (0xF280/0xF290/0xF2A0), "
        "ZMA0/RC0 PBL IP (0xF350/0xF388), and SA4 core (0xF35D0000)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "pmic-reset",
                                   sony_get_pmic_reset, sony_set_pmic_reset);
    object_class_property_set_description(OBJECT_CLASS(mc), "pmic-reset",
        "Model MISCREG SWRESET/XRSTREQ (0xF2915040) and GPIO P10.5 power-off "
        "(cfg.poff=10,5) with DDR-A/DDR-B self-refresh");
    object_class_property_add_bool(OBJECT_CLASS(mc), "sd-uhs-u3",
                                   sony_get_sd_uhs_u3, sony_set_sd_uhs_u3);
    object_class_property_set_description(OBJECT_CLASS(mc), "sd-uhs-u3",
        "Enable UHS-I 1.8V SDR104 + U3 speed-class reporting on MMC0 for "
        "XAVC S 4K 60M/100M qualification");
    object_class_property_add_bool(OBJECT_CLASS(mc), "power-off",
                                   sony_get_power_off, sony_set_power_off);
    object_class_property_set_description(OBJECT_CLASS(mc), "power-off",
        "Hold or release the sub-micro CAkey1 bit 0 power lever at runtime");
    object_class_property_add_bool(OBJECT_CLASS(mc), "remote-suspend-bypass",
                                   sony_get_remote_suspend_bypass,
                                   sony_set_remote_suspend_bypass);
    object_class_property_set_description(OBJECT_CLASS(mc),
        "remote-suspend-bypass",
        "Declared stimulus: allow normal Power OFF teardown in WBI boots");
    object_class_property_add_bool(OBJECT_CLASS(mc), "still-capture",
                                   sony_get_still_capture,
                                   sony_set_still_capture);
    object_class_property_set_description(OBJECT_CLASS(mc), "still-capture",
        "Enable post-boot Sub-Micro CAIF shutter/exposure link, active "
        "0xF3030000 IDT/RCRAW cRAW2 codec (IRQ 88), and FE-AIF IRQs 70..72");
    object_class_property_add_bool(OBJECT_CLASS(mc), "caif-capture-sync",
                                   sony_get_caif_capture_sync,
                                   sony_set_caif_capture_sync);
    object_class_property_set_description(OBJECT_CLASS(mc),
        "caif-capture-sync",
        "Sub-micro CAIF capture-frame recovery (ILCE-7RM4A still capture): "
        "body re-strobe, SM_REQ re-edge, EBC after 500 us, no heartbeat "
        "edge while CAIF is busy");
    object_class_property_add_bool(OBJECT_CLASS(mc), "caif-frame-pad",
                                   sony_get_caif_frame_pad,
                                   sony_set_caif_frame_pad);
    object_class_property_set_description(OBJECT_CLASS(mc), "caif-frame-pad",
        "Send the (3,0) and (3,12) sub-micro capture frames as 24 B, outside "
        "av-cam's osal_uipc receive overrun (length mod 32 in 13..20); "
        "default on, off reproduces the pool corruption");
    object_class_property_add_bool(OBJECT_CLASS(mc), "movie-codec-hle",
                                   sony_get_movie_codec_hle,
                                   sony_set_movie_codec_hle);
    object_class_property_set_description(OBJECT_CLASS(mc), "movie-codec-hle",
        "Enable opt-in IMOLA H.264 VCD HLE (0xF4000000 IRQ 58) and CCNR (0xF3850000/0xF3950000)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "movie-60p-clock",
                                   sony_get_movie_60p_clock,
                                   sony_set_movie_60p_clock);
    object_class_property_set_description(OBJECT_CLASS(mc), "movie-60p-clock",
        "ILCE-6400 XAVC S HD 60p experiment: link IMOLA to PCM and keep "
        "periodic SYSV and audio deadlines (default off)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "dfe-sensor",
                                   sony_get_dfe_sensor,
                                   sony_set_dfe_sensor);
    object_class_property_set_description(OBJECT_CLASS(mc), "dfe-sensor",
        "Enable stateful CXD90045 DFE sensor front-end (Leo CRG, DFE mailbox, "
        "DfeTop, SyncSeq, DrvSGC0/1, P2S frame-sync gate, SLVS-EC, RdcW0)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "ccnr-movie-stripes",
                                   sony_get_ccnr_movie_stripes,
                                   sony_set_ccnr_movie_stripes);
    object_class_property_set_description(OBJECT_CLASS(mc),
        "ccnr-movie-stripes",
        "ILCE-6400: place the two 4K CCNR outputs in separate columns "
        "of the test image (requires movie-codec-hle=on)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "dfe-path-end",
                                   sony_get_dfe_path_end,
                                   sony_set_dfe_path_end);
    object_class_property_set_description(OBJECT_CLASS(mc), "dfe-path-end",
        "With dfe-sensor: DfeTop +0x14/+0x20/+0x2C read as status and newly "
        "enabled path-end bits latch after 5 ms on VIC channel 23 (ILCE-7M3 "
        "DFECore complex-callback contract)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "sysv-cold",
                                   sony_get_sysv_cold,
                                   sony_set_sysv_cold);
    object_class_property_set_description(OBJECT_CLASS(mc), "sysv-cold",
        "Hold SYSV 0xF3402000 master V-clock stopped at cold reset until the "
        "guest writes non-zero to SYSV control (+0x010/+0x020/+0x02C/+0x030/+0x100)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "imola-static-luma",
                                   sony_get_imola_static_luma,
                                   sony_set_imola_static_luma);
    object_class_property_set_description(OBJECT_CLASS(mc), "imola-static-luma",
        "Encode a static ILCE-6400 test plane from the picture command "
        "(requires movie-codec-hle, codec-limits and gop-fidelity)");
    object_class_property_add(OBJECT_CLASS(mc), "sg-clock-hz", "uint64",
                              sony_get_sg_clock_hz, sony_set_sg_clock_hz,
                              NULL, NULL);
    object_class_property_set_description(OBJECT_CLASS(mc), "sg-clock-hz",
        "CamPig SG raster clock in Hz (0 = body profile default; "
        "43156837 for ILCE-7C per E9317, 36000000 for ILCE-6400)");
    object_class_property_add_bool(OBJECT_CLASS(mc), "vph-aif-busy",
                                   sony_get_vph_aif_busy,
                                   sony_set_vph_aif_busy);
    object_class_property_set_description(OBJECT_CLASS(mc), "vph-aif-busy",
        "Clear VPH AIF ch51..58 busy bit after 2 ms instead of waiting for "
        "the next vsync (E9317; default on for sony-a7c, off for others)");
}

#define DEFINE_SONY_CXD90045_BODY(fn_suffix, mname, mdesc)                  \
    static void sony_##fn_suffix##_machine_init(MachineClass *mc)           \
    {                                                                       \
        sony_cxd90045_common_machine_init(mc, mdesc);                       \
    }                                                                       \
    DEFINE_MACHINE_ARM(mname, sony_##fn_suffix##_machine_init)

DEFINE_SONY_CXD90045_BODY(a6400,  "sony-a6400",
    "Sony ILCE-6400 (BIONZ X / CXD90045)")
DEFINE_SONY_CXD90045_BODY(a6400a, "sony-a6400a",
    "Sony ILCE-6400A (BIONZ X / CXD90045, J3 panel)")
DEFINE_SONY_CXD90045_BODY(zve10,  "sony-zve10",
    "Sony ZV-E10 (BIONZ X / CXD90045, vari-angle, no EVF)")
DEFINE_SONY_CXD90045_BODY(a6100,  "sony-a6100",
    "Sony ILCE-6100 (BIONZ X / CXD90045)")
DEFINE_SONY_CXD90045_BODY(a6600,  "sony-a6600",
    "Sony ILCE-6600 (BIONZ X / CXD90045, IBIS)")
DEFINE_SONY_CXD90045_BODY(a7c,    "sony-a7c",
    "Sony ILCE-7C (BIONZ X / CXD90045, Full-Frame IBIS)")
DEFINE_SONY_CXD90045_BODY(a7m3,   "sony-a7m3",
    "Sony ILCE-7M3 (BIONZ X / CXD90045, Full-Frame IBIS, Dual SD)")
DEFINE_SONY_CXD90045_BODY(a7rm4a, "sony-a7rm4a",
    "Sony ILCE-7RM4A (BIONZ X / CXD90045, Full-Frame IBIS, Dual SD, J3)")
