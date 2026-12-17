/*
 * Sony ILCE-7M4 (A7 IV, CXD90057 / BIONZ XR) AP machine and board peripherals.
 *
 * Included at the end of hw/arm/sony-a6700.c (via patches/a6700-a7m4-hooks.patch)
 * so that ../qemu-a6700/ stays untouched while all A7 IV AP-side logic lives in
 * this file:
 *   - sony-a7m4 machine subtype (4 CPUs / 4 GiB default RAM, parent sony-a6700)
 *   - CXD90057 live hardware models (aligned with upstream emulators#9):
 *     scu-seed, scu-size-2k, gpio-absent-fault, pl330-abort-line, gic-live-targets,
 *     pcie-iatu-unrolled, pcie-rc-caps-live, pcie-ep-caps-live, pcie-phy-size-256k
 *   - SCU 0xF1388F50/F5C/F60 upm.ko DFS handshake hook
 *   - Live scanout console blit after frame file limit
 *   - Generic PCIe DMA cp-link copier (cp-link-generic) for A7 IV ring geometry
 *   - Broadcom BCM4339 SDIO Wi-Fi + SDHCI host (sdio-host, 0xF10D8000, SPI 178)
 *   - Dual UHS-I / SSR SD slots (sd-slots: mmc0 0xF10D2000 SPI 180, mmc1 0xF10D4000 SPI 182)
 *   - DesignWare PCIe RC + MSI controller for CFexpress Type A (pcie-m0) and pcie-n
 *   - DesignWare I2C0/I2C1 (dw-i2c, 0xF1012000/0xF1013000, SPI 216/217) + I2C probe
 *   - AP PL022 SPI0..4, DW-APB watchdog (0xF1052000), Elliptic SPAcc v5 (0xF7FC0000)
 *   - AP pbl_tpu rear dial counter (jog ch 4, 0xF100B000)
 *   - A7 IV Backup.bin map A joystick keys + runtime HMP `key` property
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

/* ---- SCU read/write hooks (card detect + upm.ko DFS handshake) ---- */
static bool a7m4_ap_machine;
static bool a7m4_sd_slots;
static SDBus *a7m4_sd_bus[2];
static DeviceState *a7m4_ap_gpio_dev;

/* ---- CXD90057 live hardware models (aligned with upstream emulators#9) ---- */
static bool a7m4_pl330_abort_line;
static bool a7m4_gpio_absent_fault;
static bool a7m4_scu_seed;
static bool a7m4_scu_size_2k;
static bool a7m4_gic_live_targets;
static bool a7m4_pcie_iatu_unrolled;
static bool a7m4_pcie_rc_caps_live;
static bool a7m4_pcie_ep_caps_live;
static bool a7m4_pcie_phy_size_256k;
static A6700Regs *a7m4_pcie_iatu;

/* AP-04: PL330 abort lines on dedicated SPI 0x70/0x91 (INTID 144/177 = spi0 + 32). */
static unsigned a7m4_pl330_abort_spi(unsigned spi0)
{
    return (a7m4_ap_machine && a7m4_pl330_abort_line) ? (spi0 + 32) : spi0;
}

/*
 * AP-03: CXD90057 has 15 GPIO ports (0-8, 10-13, 17, 18). Ports 9, 14, 15, 16
 * bus-fault on live hardware; refuse access fail-closed when enabled.
 */
static bool a7m4_gpio_accepts(void *opaque, hwaddr off, unsigned size,
                              bool is_write, MemTxAttrs attrs)
{
    static const uint8_t absent[] = { 9, 14, 15, 16 };
    static bool logged[4];
    unsigned p = off / A6700_GPIO_STRIDE;

    if (!a7m4_ap_machine || !a7m4_gpio_absent_fault || p >= A6700_GPIO_NPORT) {
        return true;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(absent); i++) {
        if (absent[i] == p) {
            if (!logged[i]) {
                logged[i] = true;
                qemu_log_mask(LOG_UNIMP, "a6700-gpio%u: port absent on CXD90057, "
                              "access refused as a bus error\n", p);
            }
            return false;
        }
    }
    return true;
}

/*
 * AP-05: Live CXD90057 GICD ITARGETSR routes enabled SPIs across all 4 CPUs
 * (CPU1: 34-39, 41-57, 61-65, 67, 233; CPU2: 183, 234; CPU3: 198, 235; CPU0: rest).
 */
static uint8_t a7m4_gic_spi_target(unsigned intid)
{
    if (!a7m4_ap_machine || !a7m4_gic_live_targets) {
        return 1;
    }
    if ((intid >= 34 && intid <= 39) || (intid >= 41 && intid <= 57) ||
        (intid >= 61 && intid <= 65) || intid == 67 || intid == 233) {
        return 2;
    }
    if (intid == 183 || intid == 234) {
        return 4;
    }
    if (intid == 198 || intid == 235) {
        return 8;
    }
    return 1;
}

/*
 * AP-02: Seed the 91 live CXD90057 non-zero SCU clock/PLL words below +0x1000
 * (BOOTMODE +0xF10 excluded, owned by ap-bootmode; SCU +0xF44 bits 24..27 remain
 * dynamically driven by a7m4_scu_read_hook).
 */
static void a7m4_scu_init_hook(A6700Regs *scu)
{
    static const struct { uint16_t off; uint32_t val; } scu_seed[] = {
        {0x0000, 0x00000FC7U}, {0x0010, 0x030FFFFFU}, {0x0020, 0x00000B0FU},
        {0x0030, 0x306F010EU}, {0x0040, 0x013FFFFFU}, {0x0050, 0x000007C7U},
        {0x0060, 0x0071EFFBU}, {0x0070, 0x01800001U}, {0x0080, 0x0000003EU},
        {0x0100, 0x00176B00U}, {0x0104, 0x03006200U}, {0x0108, 0x01017F00U},
        {0x010C, 0x0000000FU}, {0x0110, 0x00000007U}, {0x0114, 0x00000007U},
        {0x0118, 0x00000025U}, {0x011C, 0x0000005FU}, {0x0120, 0x00002DE1U},
        {0x0124, 0x00002DE1U}, {0x0128, 0x00002E65U}, {0x0200, 0x00000010U},
        {0x0210, 0x1E000000U}, {0x0220, 0x00000111U}, {0x0240, 0x00000010U},
        {0x0300, 0x01001FC0U}, {0x0310, 0x00077770U}, {0x0330, 0x0000003CU},
        {0x0400, 0x00000401U}, {0x0410, 0x0007E000U}, {0x0430, 0x167AF030U},
        {0x0440, 0x3FFFFFFFU}, {0x0450, 0x00000038U}, {0x04A0, 0x00000003U},
        {0x04B0, 0x0000000FU}, {0x04E0, 0x00000001U}, {0x0500, 0x00000718U},
        {0x0510, 0x167AF030U}, {0x0520, 0x3FFFFFFFU}, {0x05B0, 0x000007FEU},
        {0x05F0, 0x000004B0U}, {0x0600, 0x00010000U}, {0x0780, 0x001FF3BEU},
        {0x0790, 0x07FBEC1FU}, {0x07A0, 0x00000718U}, {0x07B0, 0x3B85FC00U},
        {0x07C0, 0x1FB840F0U}, {0x07E0, 0x00000047U}, {0x07F0, 0x0000000FU},
        {0x0800, 0x0000000FU}, {0x0840, 0x0000000FU}, {0x0850, 0x0000000FU},
        {0x0860, 0x000003FCU}, {0x0870, 0x000002FFU}, {0x0880, 0x000002FFU},
        {0x0890, 0x0000001FU}, {0x08A0, 0x0000001FU}, {0x08B0, 0x001DFAFBU},
        {0x08C0, 0x07FFE080U}, {0x08D0, 0x0001E718U}, {0x08E0, 0x2381CC00U},
        {0x08F0, 0x07690000U}, {0x0910, 0x00000044U}, {0x0920, 0x0000000FU},
        {0x0930, 0x0000000FU}, {0x0970, 0x0000000FU}, {0x0980, 0x0000000FU},
        {0x09A0, 0x000002FFU}, {0x09B0, 0x000002FFU}, {0x09C0, 0x0000001FU},
        {0x09D0, 0x0000001FU}, {0x09E0, 0x004FFFFFU}, {0x09F0, 0x07FFE1FFU},
        {0x0A00, 0x001FFF18U}, {0x0A10, 0x20000C00U}, {0x0A20, 0x3FFFFFFFU},
        {0x0A40, 0x00000001U}, {0x0A50, 0x0000000FU}, {0x0A60, 0x0000000FU},
        {0x0A70, 0x0000000FU}, {0x0A80, 0x00000003U}, {0x0A90, 0x00000003U},
        {0x0AA0, 0x0000000FU}, {0x0AB0, 0x0000000FU}, {0x0B10, 0x00000720U},
        {0x0F1C, 0x00000001U}, {0x0F40, 0x00000800U}, {0x0F44, 0x0C010000U},
        {0x0F48, 0x00000005U}, {0x0F54, 0x00000101U}, {0x0F64, 0x00000001U},
        {0x0F6C, 0x00000001U},
    };

    if (!a7m4_ap_machine || !a7m4_scu_seed) {
        return;
    }
    for (size_t i = 0; i < G_N_ELEMENTS(scu_seed); i++) {
        scu->r[scu_seed[i].off >> 2] = scu_seed[i].val;
    }
    error_printf("a7m4-scu: scu-seed: %u live CXD90057 words seeded (AP-02)\n",
                 (unsigned)G_N_ELEMENTS(scu_seed));
}

/* AP-01: DBI +0x900..0xFFF reads 0xFFFFFFFF (except +0xB40/+0xB44) for unrolled iATU. */
static bool a7m4_pcie_dbi_read_override(hwaddr abs, uint32_t *out)
{
    if (!a7m4_ap_machine || !a7m4_pcie_iatu_unrolled || !a7m4_pcie_iatu ||
        abs < 0xF7000900ULL || abs >= 0xF7001000ULL) {
        return false;
    }
    if (abs == 0xF7000B40ULL) {
        *out = 0x1U;
    } else if (abs == 0xF7000B44ULL) {
        *out = 0xD2U;
    } else {
        *out = 0xFFFFFFFFU;
    }
    return true;
}

static bool a7m4_pcie_iatu_unrolled_enabled(void)
{
    return a7m4_ap_machine && a7m4_pcie_iatu_unrolled && a7m4_pcie_iatu != NULL;
}

static bool a7m4_pcie_ep_owns_unrolled(hwaddr off)
{
    A6700Regs *itu = a7m4_pcie_iatu;
    uint32_t ctrl2 = a6700_regs_word(itu, 0x204);
    uint32_t base_lo = a6700_regs_word(itu, 0x208);
    uint32_t base_hi = a6700_regs_word(itu, 0x20C);
    uint32_t tgt_lo = a6700_regs_word(itu, 0x214);
    uint32_t tgt_hi = a6700_regs_word(itu, 0x218);
    hwaddr uwhere;

    if (!(ctrl2 & BIT(31)) || tgt_lo != 0x01000000U || tgt_hi != 0 || base_hi != 0) {
        return false;
    }
    if (base_lo == (uint32_t)A6700_PCIE_I_CFG_BASE) {
        uwhere = off;
    } else if (base_lo == (uint32_t)(A6700_PCIE_I_CFG_BASE + A6700_PCIE_I_CFG_HALF)) {
        if (off < A6700_PCIE_I_CFG_HALF) {
            return false;
        }
        uwhere = off - A6700_PCIE_I_CFG_HALF;
    } else {
        return false;
    }
    return uwhere < 0x1000;
}

static bool a7m4_pcie_ep_caps_live_enabled(void)
{
    return a7m4_ap_machine && a7m4_pcie_ep_caps_live;
}

static uint16_t a7m4_pcie_ep_lnksta_live(A6700PcieEp *s)
{
    uint16_t cls = 1;

    if (s->link_gen3 && s->dbi) {
        uint16_t dbi_cls = (s->dbi->r[0x80 / 4] >> 16) & 0xF;

        if (dbi_cls) {
            cls = dbi_cls;
        }
    }
    /* AP-08: live endpoint LnkSta is 0x1041 (x4, 2.5 GT/s) and tracks Gen3 CLS. */
    return (s->phy && !s->phy->l0) ? 0x0800 : (0x1040 | cls);
}

static uint32_t a7m4_pcie_ep_cap_read_live(A6700PcieEp *s, hwaddr reg)
{
    switch (reg) {
    case 0x40: return 0x5FC35001U;  /* PM cap: id 0x01, next 0x50 */
    case 0x44: return 0x00000008U;  /* PM cap: PMC */
    case 0x50: return 0x01807005U;  /* MSI cap: id 0x05, next 0x70 */
    case 0x70: return 0x0002B010U;  /* PCIe cap: id 0x10, next 0xB0, v2, endpoint */
    case 0x74: return 0x00C08FE1U;  /* device capabilities */
    case 0x78: return ((uint32_t)s->dev_status << 16) | s->dev_ctl;
    case 0x7C: return 0x00466C43U;  /* link cap: 8 GT/s x4 */
    case 0x80: return ((uint32_t)a7m4_pcie_ep_lnksta_live(s) << 16) | s->lnk_ctl;
    case 0x94: return 0x0008081FU;  /* device capabilities 2 */
    case 0x98: return s->dev_ctl2;
    case 0x9C: return 0x0000000EU;  /* link capabilities 2 */
    case 0xA0: return s->lnk_ctl2;
    case 0xB0: return 0x00200011U;  /* MSI-X cap: id 0x11, next 0x00 */
    case 0xB8: return 0x00001800U;  /* MSI-X PBA region */
    case 0x100: return 0x14820001U; /* AER ext cap, next 0x148 */
    case 0x108: return 0x00400000U; /* AER uncorrectable mask */
    case 0x10C: return 0x00462030U; /* AER uncorrectable severity */
    case 0x114: return 0x0000E000U; /* AER correctable mask */
    case 0x118: return 0x000000A0U; /* AER correctable severity */
    case 0x148: return 0x17810002U; /* VC ext cap, next 0x178 */
    case 0x14C: return 0x00000001U; /* VC arbitration burst */
    case 0x15C: return 0x800000FFU; /* VC resource */
    case 0x178: return 0x18810003U; /* DSN ext cap, next 0x188 */
    case 0x188: return 0x19810004U; /* ext cap 0x004, next 0x198 */
    case 0x190: return 0x00038000U;
    case 0x194: return 0x00000001U;
    case 0x198: return 0x1B810019U; /* ext cap 0x019, next 0x1B8 */
    case 0x1A4: return 0x7F007F00U;
    case 0x1A8: return 0x7F007F00U;
    case 0x1B8: return 0x1C010018U; /* ext cap 0x018, next 0x1C0 */
    case 0x1C0: return 0x1D01001EU; /* L1SS ext cap 0x01E, next 0x1D0 */
    case 0x1C4: return 0x00280A1FU;
    case 0x1C8: return 0x4019000FU;
    case 0x1CC: return 0x00000028U;
    case 0x1D0: return 0x0001000BU; /* VSEC ext cap 0x00B, next 0x000 */
    case 0x1D4: return 0x10040002U; /* VSEC vendor header */
    case 0x1E0: return 0x00000100U;
    case 0x1E4: return 0x000003E8U;
    default: return 0;
    }
}

static uint32_t a7m4_pcie_ep_cfg_read_live(A6700PcieEp *s, hwaddr reg)
{
    if (reg < 0x40) {
        switch (reg & ~3ULL) {
        case 0x08: return 0x10000000U;
        case 0x18: return 0x00000004U;
        case 0x3C: return 0x000000FFU;
        default: return a6700_pcie_ep_cfg[reg >> 2];
        }
    }
    return a7m4_pcie_ep_cap_read_live(s, reg & ~3ULL);
}

static void a7m4_pcie_ep_cfg_write_live(A6700PcieEp *s, hwaddr off,
                                        uint64_t val, unsigned size)
{
    hwaddr r = (off & 0xFFF) & ~3ULL;
    uint32_t old = a7m4_pcie_ep_cap_read_live(s, r);
    unsigned shift = (off & 3) * 8;
    uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;
    uint32_t nv = (old & ~mask) | (((uint32_t)val << shift) & mask);

    if (r == 0x78) {
        s->dev_ctl = nv & 0xFFFF;
        s->dev_status &= ~((nv >> 16) & 0xF);
    } else if (r == 0x80) {
        s->lnk_ctl = (nv & 0x0FFF) & ~BIT(5);
        if (!s->lnk_ctl_logged) {
            s->lnk_ctl_logged = true;
            error_printf("a6700-pcie-ep: LNKCTL <- 0x%04x (ASPM L0s %u, L1 %u)\n",
                         s->lnk_ctl, s->lnk_ctl & BIT(0) ? 1 : 0,
                         s->lnk_ctl & BIT(1) ? 1 : 0);
        }
    } else if (r == 0x98) {
        s->dev_ctl2 = nv & 0xFFFF;
    } else if (r == 0xA0) {
        s->lnk_ctl2 = nv & 0xFFFF;
    } else {
        s->unimpl_writes++;
        if (s->unimpl_writes == 1 || s->unimpl_writes % 1000 == 0) {
            error_printf("a6700-pcie-ep: undecoded config write +0x%x <- "
                         "0x%x (count %u); ignored\n",
                         (unsigned)r, nv, s->unimpl_writes);
        }
    }
}

static hwaddr a7m4_pcie_phy_size(void)
{
    return (a7m4_ap_machine && a7m4_pcie_phy_size_256k) ? 0x40000ULL : A6700_PCIE_I_PHY_SIZE;
}

static void a7m4_pcie_ep_init_hook(MemoryRegion *sysmem, A6700Regs *dbi)
{
    if (!a7m4_ap_machine) {
        return;
    }
    if (a7m4_pcie_rc_caps_live) {
        /* AP-07: live CXD90057 RC capability chain (PM 0x40 -> MSI 0x50 -> PCIe 0x70 -> MSI-X 0xB0). */
        dbi->r[0x34 / 4] = 0x40U;
        dbi->r[0x40 / 4] = 0x5FC35001U;
        dbi->r[0x44 / 4] = 0x00000008U;
        dbi->r[0x50 / 4] = 0x01807005U;
        dbi->r[0x70 / 4] = 0x0142B010U;
        dbi->r[0x74 / 4] = 0x00008021U;
        dbi->r[0x7C / 4] = 0x007A6C43U;
        dbi->r[0x80 / 4] = 0xF0410000U;
        dbi->r[0xB0 / 4] = 0x00200011U;
        dbi->r[0xB8 / 4] = 0x00001800U;
        dbi->r[0x100 / 4] = 0x14820001U;
        dbi->r[0x148 / 4] = 0x17810002U;
        dbi->r[0x178 / 4] = 0x18810003U;
        dbi->r[0x188 / 4] = 0x19810004U;
        dbi->r[0x198 / 4] = 0x1C010019U;
        dbi->r[0x1C0 / 4] = 0x1D01001EU;
        dbi->r[0x1D0 / 4] = 0x0001000BU;
        dbi->r[0x1D4 / 4] = 0x10040002U;
    }
    dbi->r[0xB40 / 4] = 0x1U;
    dbi->r[0xB44 / 4] = 0xD2U;
    if (a7m4_pcie_iatu_unrolled) {
        static const struct { uint16_t off; uint32_t val; } iatu_preload[] = {
            {0x004, 0x80000000U}, {0x008, 0xDFFE0000U}, {0x010, 0xDFFEFFFFU},
            {0x014, 0xDFFE0000U}, {0x110, 0x0000FFFFU},
            {0x200, 0x00000004U}, {0x204, 0x80000000U}, {0x208, 0xDFFC0000U},
            {0x210, 0xDFFCFFFFU}, {0x214, 0x01000000U},
            {0x308, 0xD8000000U}, {0x310, 0xDFFFFFFFU}, {0x314, 0x00100000U},
            {0x318, 0x00000008U},
            {0x410, 0x0000FFFFU}, {0x510, 0x0000FFFFU}, {0x610, 0x0000FFFFU},
            {0x710, 0x0000FFFFU}, {0x810, 0x0000FFFFU}, {0x910, 0x0000FFFFU},
            {0xA10, 0x0000FFFFU}, {0xB10, 0x0000FFFFU}, {0xC10, 0x0000FFFFU},
            {0xD10, 0x0000FFFFU}, {0xE10, 0x0000FFFFU}, {0xF10, 0x0000FFFFU},
        };

        a7m4_pcie_iatu = a6700_create_regs(sysmem, "a7m4-pcie-i-iatu", 0xF7300000ULL,
                                           0x4000, false);
        for (size_t i = 0; i < G_N_ELEMENTS(iatu_preload); i++) {
            a7m4_pcie_iatu->r[iatu_preload[i].off >> 2] = iatu_preload[i].val;
        }
        error_printf("a7m4-pcie-ep: pcie-iatu-unrolled: unrolled iATU at "
                     "0xF7300000 +0x4000, %u live words preloaded (AP-01)\n",
                     (unsigned)G_N_ELEMENTS(iatu_preload));
    }
}

static void a7m4_scu_read_hook(A6700Regs *s, hwaddr abs, uint32_t *v)
{
    if (a7m4_ap_machine && !a6700_sd_detect && abs == A6700_SCU_MEDIA_DETECT) {
        /*
         * Dual-slot SD card detect in SCU 0xF1388F44 (active low, ported from sony-fx2):
         *   bit 24 = mmc0 / Slot 2 CD (0 = inserted, 1 = empty), bit 25 = mmc0 WP (0 = rw)
         *   bit 26 = mmc1 / Slot 1 CD (0 = inserted, 1 = empty), bit 27 = mmc1 WP (0 = rw)
         * Queried live from SDBus so runtime eject/insert updates immediately;
         * always driven on sony-a7m4 (even when sd-slots=off) so zeroed SCU RAM
         * never reports phantom SD cards.
         */
        bool ins0 = a7m4_sd_bus[0] && sdbus_get_inserted(a7m4_sd_bus[0]);
        bool ro0 = ins0 && sdbus_get_readonly(a7m4_sd_bus[0]);
        bool ins1 = a7m4_sd_bus[1] && sdbus_get_inserted(a7m4_sd_bus[1]);
        bool ro1 = ins1 && sdbus_get_readonly(a7m4_sd_bus[1]);

        *v &= ~(BIT(24) | BIT(25) | BIT(26) | BIT(27));
        if (!ins0) {
            *v |= BIT(24);
        }
        if (ro0) {
            *v |= BIT(25);
        }
        if (!ins1) {
            *v |= BIT(26);
        }
        if (ro1) {
            *v |= BIT(27);
        }
    }
}

/* ---- SCU DFS handshake (upm.ko 0xabf0) ---- */
static void a7m4_scu_write_hook(A6700Regs *s, hwaddr word, uint32_t v, bool is_default)
{
    if (!a7m4_ap_machine || s->base != A6700_SCU_BASE) {
        return;
    }
    if (is_default) {
        /* a7m4: 0xF1388F5C is the upm.ko DFS request word (plain register). */
        if (word == 0xF5C) {
            s->r[word >> 2] = v;
        }
        return;
    }
    /*
     * a7m4 M4 [O]: SCU group 0xF1388F50 is the upm.ko DFS handshake (upm.ko 0xabf0):
     * DATA <- 0x101, poll 0xF1388F60 bit 8 clear, request word -> +0xF5C, CLR <- 1
     * (DATA 0x100), then UPM_DFS (SCHED_FIFO) loops until (DATA & 0x101) == 1.
     * Under default scu-decode=on, a6700_scu_aliased(word) is false for word >= 0x800,
     * so +0xF54 (SET) and +0xF58 (CLR) must apply SET/CLR onto +0xF50 here as well.
     */
    if (s->setclr && !a6700_scu_aliased(word)) {
        if (word == 0xF54) {
            s->r[0xF50 >> 2] |= v;
        } else if (word == 0xF58) {
            s->r[0xF50 >> 2] &= ~v;
        }
    }
    if (s->setclr && word == 0xF58 && (v & 1)) {
        s->r[0xF50 >> 2] = (s->r[0xF50 >> 2] & ~0x100u) | 1u;
        s->r[0xF60 >> 2] = s->r[0xF5C >> 2] & 0xFFu;
    }
}

/* ---- Live OSD scanout console blit past max_frames ---- */
static void a7m4_scanout_console_blit(A6700Scanout *tap, unsigned idx)
{
    /* a7m4 M3: keep the console live after the file limit (viewer only). */
    if (a7m4_ap_machine && tap->console && tap->con) {
        g_autofree uint8_t *buf = g_try_malloc(tap->surf[idx].bytes);

        if (buf && a6700_scanout_read(tap, &tap->surf[idx], buf)) {
            a6700_scanout_blit(tap, &tap->surf[idx], buf);
        }
    }
}

/*
 * ---- Generic PCIe DMA cp-link copier (cp-link-generic=on, default off) ----
 * The ILCE-7M4 pcie-if uses a different ring geometry (64-byte slots, u64 tail/flag
 * at +0xFFF0/+0xFFE0 of 0x10000 pages, AP 0x4_04C00000, CP 0x04C80000) than the a6700
 * shapes the base route accepts. In this mode every bank-A list entry is copied from
 * AP DRAM to the CP as CP_DRAM WRITE frames, and a bank-B entry is pulled from the CP
 * with READ_REQ CP_DRAM chunks; the done bit is raised after the last byte. Inbound
 * WRITE space AP and READ_REQ space AP_DRAM are served for any AP DRAM address.
 */
#define A7M4_GEN_LIST_MAX 16
#define A7M4_GEN_PULL_MAX 16
#define A7M4_GEN_WCHUNK   0xF00U
#define A7M4_GEN_RCHUNK   (A6700_LINK_MAX_PAYLOAD - 8U)

typedef struct A7m4GenPull {
    bool used;
    unsigned q;
    uint32_t id, len, off;
    uint64_t pa, dst;
} A7m4GenPull;

static bool a7m4_link_generic;
static bool a7m4_link_bell0_seen;
static struct {
    A7m4GenPull pulls[A7M4_GEN_PULL_MAX];
    unsigned issues[2], aborts;
} a7m4_gen;

static bool a7m4_link_generic_enabled(void)
{
    return a7m4_link_generic;
}

static void a7m4_link_bell0(A6700CpStub *stub)
{
    if (!a7m4_link_bell0_seen) {
        /*
         * First ch-0 BELL is real CP boot asserting P18.3 -> 1. Hold P17.4 high
         * so AP pcie-if observes ready whether it probes before or after CP
         * boot (and fires a 0->1 rising edge on INTID 92 if already registered).
         */
        a7m4_link_bell0_seen = true;
        qemu_set_irq(stub->p17_4, 1);
        a6700_cp_bell_line_edges++;
        error_printf("a7m4-cp-link: boot BELL ch 0 -> P17.4 high (n %u)\n",
                     a6700_cp_bell_line_edges);
        return;
    }
    a6700_cp_bell_line_edge(stub);
    if (a6700_cp_bell_line_edges <= 32 || a6700_cp_bell_line_edges % 100 == 0) {
        error_printf("a7m4-cp-link: bell-line edge P17.4 (n %u)\n",
                     a6700_cp_bell_line_edges);
    }
}

static bool a7m4_link_generic_get(Object *obj, Error **errp)
{
    return a7m4_link_generic;
}

static void a7m4_link_generic_set(Object *obj, bool v, Error **errp)
{
    a7m4_link_generic = v;
}

static bool a7m4_gen_cp_pa(uint64_t a, uint32_t len, uint64_t *pa)
{
    /* the PCIe windows (0, 0x4_, 0x8_ prefixes) all land in the 32-bit CP space */
    *pa = a & 0xFFFFFFFFULL;
    return len <= 0x40000000U && *pa + len <= 0x100000000ULL;
}

static bool a7m4_gen_read_req(A6700Pciedma *s, A7m4GenPull *pull)
{
    A6700LinkBackend *link = s->link;

    pull->id = ++s->link_read_id;
    return link->ops->read_req(link->opaque, pull->id,
                               A6700_LINK_SPACE_CP_DRAM,
                               pull->pa + pull->off,
                               MIN(pull->len - pull->off,
                                   A7M4_GEN_RCHUNK));
}

static bool a7m4_link_apply_write(A6700LinkChardev *l, A6700CpStub *stub,
                                  unsigned n, const uint64_t *pa,
                                  const uint32_t *len, const uint8_t *data)
{
    unsigned i;

    for (i = 0; i < n; i++) {
        if (!a6700_cp_ap_ram(stub, pa[i], len[i])) {
            a6700_link_fail(l, "generic WRITE is outside AP DRAM");
            return false;
        }
    }
    for (i = 0; i < n; i++) {
        address_space_rw(&address_space_memory, pa[i],
                         MEMTXATTRS_UNSPECIFIED, (void *)data, len[i], true);
        data += len[i];
    }
    smp_wmb();
    l->writes_in++;
    if (l->writes_in <= 32 || l->writes_in % 256 == 0) {
        error_printf("a7m4-cp-link: generic WRITE #%u space AP PA 0x%" PRIx64
                     " len %u (parts %u)\n", l->writes_in, pa[0], len[0], n);
    }
    return true;
}

static bool a7m4_link_handle_read_req(A6700LinkChardev *l, A6700CpStub *stub,
                                      const uint8_t *p, size_t plen)
{
    uint8_t body[8 + A6700_LINK_MAX_PAYLOAD];
    uint32_t id, len;
    uint64_t pa;

    if (!a7m4_link_generic || plen != A6700_LINK_READ_REQ_SIZE ||
        p[4] != A6700_LINK_SPACE_AP_DRAM) {
        return false;
    }
    id = ldl_le_p(p);
    pa = ldq_le_p(p + 8);
    len = ldl_le_p(p + 16);
    stl_le_p(body, id);
    if (len == 0 || len > A6700_LINK_MAX_PAYLOAD - 8 ||
        !a6700_cp_ap_ram(stub, pa, len)) {
        stw_le_p(body + 4, 1);
        stw_le_p(body + 6, 0);
        error_printf("a7m4-cp-link: READ_REQ id %u AP_DRAM 0x%" PRIx64
                     " len 0x%x refused\n", id, pa, len);
        a6700_link_send(l, A6700_LINK_F_READ_RESP, body, 8);
        return true;
    }
    address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                     body + 8, len, false);
    stw_le_p(body + 4, 0);
    stw_le_p(body + 6, len);
    a6700_link_send(l, A6700_LINK_F_READ_RESP, body, 8 + len);
    return true;
}

static bool a7m4_pciedma_generic_issue(A6700Pciedma *s, unsigned bank,
                                       uint32_t q, hwaddr base, uint32_t cmd)
{
    A6700LinkBackend *link = s->link;
    uint64_t list = a6700_pciedma_reg64(s, base + 0x1C);
    uint32_t kind[A7M4_GEN_LIST_MAX], len[A7M4_GEN_LIST_MAX];
    uint64_t src[A7M4_GEN_LIST_MAX], dst[A7M4_GEN_LIST_MAX];
    uint8_t buf[A7M4_GEN_WCHUNK];
    const char *why = NULL;
    unsigned n, i;

    a7m4_gen.issues[bank]++;
    if (cmd != A6700_PCIEDMA_CMD_LIST) {
        why = "not a list command";
        goto abort;
    }
    for (n = 0; n < A7M4_GEN_LIST_MAX; n++) {
        uint64_t e = list + (uint64_t)n * A6700_PCIEDMA_LIST_ENTRY;

        if (!a6700_pciedma_in_ram(s, e, A6700_PCIEDMA_LIST_ENTRY)) {
            why = "list outside AP DRAM";
            goto abort;
        }
        kind[n] = a6700_pciedma_ld32(e);
        len[n] = a6700_pciedma_ld32(e + 4);
        src[n] = a6700_pciedma_ld64(e + 8);
        dst[n] = a6700_pciedma_ld64(e + 0x10);
        if (kind[n] == A6700_PCIEDMA_KIND_END) {
            break;
        }
    }
    if (n == 0 || n == A7M4_GEN_LIST_MAX) {
        why = "empty or unterminated list";
        goto abort;
    }
    if (a7m4_gen.issues[bank] <= 24 || a7m4_gen.issues[bank] % 500 == 0) {
        error_printf("a7m4-pciedma: generic issue #%u bank %c q=%u:",
                     a7m4_gen.issues[bank], bank ? 'B' : 'A', q);
        for (i = 0; i < n; i++) {
            error_printf(" [kind %u len 0x%x src 0x%" PRIx64 " dst 0x%" PRIx64
                         "]", kind[i], len[i], src[i], dst[i]);
        }
        error_printf("\n");
    }
    for (i = 0; i < n; i++) {
        uint64_t pa;
        uint32_t off;

        if (len[i] == 0) {
            continue;
        }
        if (bank == 1) {
            A7m4GenPull *pull;

            if (i != n - 1 || q >= A7M4_GEN_PULL_MAX || a7m4_gen.pulls[q].used ||
                !a7m4_gen_cp_pa(src[i], len[i], &pa) ||
                !a6700_pciedma_in_ram(s, dst[i], len[i])) {
                why = "bank B entry: not last, busy, src not CP or dst not AP DRAM";
                goto abort;
            }
            pull = &a7m4_gen.pulls[q];
            pull->used = true;
            pull->q = q;
            pull->pa = pa;
            pull->dst = dst[i];
            pull->len = len[i];
            pull->off = 0;
            if (!a7m4_gen_read_req(s, pull)) {
                pull->used = false;
                why = "READ_REQ refused";
                goto abort;
            }
            s->pull_defer_issue = true;     /* done bit after the last chunk */
            return true;
        }
        if (!a6700_pciedma_in_ram(s, src[i], len[i]) ||
            !a7m4_gen_cp_pa(dst[i], len[i], &pa)) {
            why = "bank A entry: src not AP DRAM or dst not CP";
            goto abort;
        }
        for (off = 0; off < len[i]; off += A7M4_GEN_WCHUNK) {
            uint32_t c = MIN(A7M4_GEN_WCHUNK, len[i] - off);

            address_space_rw(&address_space_memory, src[i] + off,
                             MEMTXATTRS_UNSPECIFIED, buf, c, false);
            if (!link->ops->write(link->opaque, A6700_LINK_SPACE_CP_DRAM,
                                  pa + off, c, buf) ||
                !link->ops->flush(link->opaque)) {
                why = "WRITE refused by the link";
                goto abort;
            }
        }
    }
    return true;

abort:
    a7m4_gen.aborts++;
    error_printf("a7m4-pciedma: generic bank %c q=%u cmd=0x%x ABORT: %s "
                 "(abort %u)\n", bank ? 'B' : 'A', q, cmd, why, a7m4_gen.aborts);
    return false;
}

static void a7m4_pciedma_generic_resp(A6700Pciedma *s, uint32_t id,
                                      uint16_t status, const uint8_t *data,
                                      size_t len)
{
    A7m4GenPull *pull = NULL;
    unsigned i, q;

    for (i = 0; i < A7M4_GEN_PULL_MAX; i++) {
        if (a7m4_gen.pulls[i].used && a7m4_gen.pulls[i].id == id) {
            pull = &a7m4_gen.pulls[i];
            break;
        }
    }
    if (!pull) {
        error_printf("a7m4-pciedma: READ_RESP id %u matches no pull; ignored\n",
                     id);
        return;
    }
    q = pull->q;
    if (status != 0 ||
        len != MIN(pull->len - pull->off, A7M4_GEN_RCHUNK)) {
        pull->used = false;
        error_printf("a7m4-pciedma: READ_RESP id %u refused (status %u "
                     "len %zu); error bit %u\n", id, status, len, 16 + q);
        a6700_pciedma_complete(s, 1, BIT(16 + q));
        return;
    }
    address_space_rw(&address_space_memory, pull->dst + pull->off,
                     MEMTXATTRS_UNSPECIFIED, (void *)data, len, true);
    pull->off += len;
    if (pull->off < pull->len) {
        if (!a7m4_gen_read_req(s, pull)) {
            pull->used = false;
            a6700_pciedma_complete(s, 1, BIT(16 + q));
        }
        return;
    }
    smp_wmb();
    pull->used = false;
    a6700_pciedma_complete(s, 1, BIT(q));
}

/* ---- Diagnostic I2C probe slave (dw-i2c-probe=on) ---- */
#define TYPE_A7M4_I2C_PROBE "a7m4-i2c-probe"
OBJECT_DECLARE_SIMPLE_TYPE(A7m4I2cProbe, A7M4_I2C_PROBE)
struct A7m4I2cProbe {
    I2CSlave parent_obj;
    uint8_t bus;
    unsigned seen;
};

static int a7m4_i2c_probe_event(I2CSlave *i2c, enum i2c_event event)
{
    A7m4I2cProbe *p = A7M4_I2C_PROBE(i2c);

    if ((event == I2C_START_SEND || event == I2C_START_RECV) && p->seen++ < 8) {
        error_printf("a7m4-i2c-probe: i2c%u addr 0x%02x %s (#%u) -> NACK\n",
                     p->bus, i2c->address,
                     event == I2C_START_SEND ? "write" : "read", p->seen);
    }
    return -1;
}

static void a7m4_i2c_probe_class_init(ObjectClass *oc, const void *data)
{
    I2C_SLAVE_CLASS(oc)->event = a7m4_i2c_probe_event;
}

static const TypeInfo a7m4_i2c_probe_info = {
    .name = TYPE_A7M4_I2C_PROBE,
    .parent = TYPE_I2C_SLAVE,
    .instance_size = sizeof(A7m4I2cProbe),
    .class_init = a7m4_i2c_probe_class_init,
};

/* ---- A7 IV board options & AP peripherals ---- */
static bool a7m4_sdio_host;
static bool a7m4_dw_i2c;
static bool a7m4_dw_i2c_probe;
static bool a7m4_pcie_m0;
static bool a7m4_pcie_n;
static DeviceState *a7m4_dw_i2c_dev[2];
static A6700Regs *a7m4_ap_tpu;

static bool sony_a7m4_get_sd_slots(Object *obj, Error **errp)
{
    return a7m4_sd_slots;
}

static void sony_a7m4_set_sd_slots(Object *obj, bool value, Error **errp)
{
    a7m4_sd_slots = value;
}

static bool sony_a7m4_get_pcie_m0(Object *obj, Error **errp)
{
    return a7m4_pcie_m0;
}

static void sony_a7m4_set_pcie_m0(Object *obj, bool value, Error **errp)
{
    a7m4_pcie_m0 = value;
}

static bool sony_a7m4_get_pcie_n(Object *obj, Error **errp)
{
    return a7m4_pcie_n;
}

static void sony_a7m4_set_pcie_n(Object *obj, bool value, Error **errp)
{
    a7m4_pcie_n = value;
}

static bool sony_a7m4_get_sdio_host(Object *obj, Error **errp)
{
    return a7m4_sdio_host;
}

static void sony_a7m4_set_sdio_host(Object *obj, bool value, Error **errp)
{
    a7m4_sdio_host = value;
}

static bool sony_a7m4_get_dw_i2c(Object *obj, Error **errp)
{
    return a7m4_dw_i2c;
}

static void sony_a7m4_set_dw_i2c(Object *obj, bool value, Error **errp)
{
    a7m4_dw_i2c = value;
}

static bool sony_a7m4_get_dw_i2c_probe(Object *obj, Error **errp)
{
    return a7m4_dw_i2c_probe;
}

static void sony_a7m4_set_dw_i2c_probe(Object *obj, bool value, Error **errp)
{
    a7m4_dw_i2c_probe = value;
}

#define A7M4_DEFINE_BOOL_PROP(fname, var) \
    static bool sony_a7m4_get_##fname(Object *obj, Error **errp) { return var; } \
    static void sony_a7m4_set_##fname(Object *obj, bool value, Error **errp) { var = value; }

A7M4_DEFINE_BOOL_PROP(pl330_abort_line, a7m4_pl330_abort_line)
A7M4_DEFINE_BOOL_PROP(gpio_absent_fault, a7m4_gpio_absent_fault)
A7M4_DEFINE_BOOL_PROP(scu_seed, a7m4_scu_seed)
A7M4_DEFINE_BOOL_PROP(scu_size_2k, a7m4_scu_size_2k)
A7M4_DEFINE_BOOL_PROP(gic_live_targets, a7m4_gic_live_targets)
A7M4_DEFINE_BOOL_PROP(pcie_iatu_unrolled, a7m4_pcie_iatu_unrolled)
A7M4_DEFINE_BOOL_PROP(pcie_rc_caps_live, a7m4_pcie_rc_caps_live)
A7M4_DEFINE_BOOL_PROP(pcie_ep_caps_live, a7m4_pcie_ep_caps_live)
A7M4_DEFINE_BOOL_PROP(pcie_phy_size_256k, a7m4_pcie_phy_size_256k)
#undef A7M4_DEFINE_BOOL_PROP

/*
 * a7m4 M4 AP pbl_tpu (with dw-i2c=on): av-cam polls ch 4 (0xF100F014) for the
 * rear dial (0x13); "jog <ch> <delta>" adds to the 16-bit counter at +0x14.
 */
static char *sony_a7m4_get_jog(Object *obj, Error **errp)
{
    return g_strdup("");
}

static void sony_a7m4_set_jog(Object *obj, const char *value, Error **errp)
{
    unsigned ch;
    int delta;
    uint32_t *w;

    if (!a7m4_ap_tpu) {
        error_setg(errp, "jog needs dw-i2c=on (a7m4 board) and a realized machine");
        return;
    }
    if (sscanf(value, "%u %d", &ch, &delta) != 2 || ch >= 6) {
        error_setg(errp, "jog: expected '<ch 0..5> <delta>'");
        return;
    }
    w = &a7m4_ap_tpu->r[(ch * 0x1000 + 0x14) / 4];
    *w = (*w & ~0xFFFFu) | ((*w + (uint32_t)delta) & 0xFFFFu);
    error_printf("a7m4-tpu: jog ch %u %+d -> counter 0x%04x\n", ch, delta, *w & 0xFFFF);
}

/*
 * a7m4 M4: ILCE-7M4 Backup.bin map A joystick keys (ADC 0.4/0.5/0.6) and
 * runtime HMP `key` property (`qom-set /machine key "<key> press|release"`).
 */
static const struct {
    const char *name;
    bool adc;
    unsigned a, b, level;
} a7m4_ap_key_names[] = {
    { "js-left",  true,  0, 4, (0x000 + 0x05B) / 2 },
    { "js-right", true,  0, 4, (0x1D6 + 0x228) / 2 },
    { "js-down",  true,  0, 5, (0x000 + 0x05B) / 2 },
    { "js-up",    true,  0, 5, (0x1D6 + 0x228) / 2 },
    { "js-push",  true,  0, 6, (0x000 + 0x05B) / 2 },
};

static void a7m4_ap_key_apply(SonyA6700MachineState *ms, A6700ApKeyEv *e,
                              unsigned no, uint64_t now)
{
    if (e->front_bit >= 0) {
        A6700CpStub *cp = ms->front_cp;

        cp->front_word = (cp->front_word & ~(1U << e->front_bit)) |
                         ((uint32_t)e->level << e->front_bit);
        error_printf("a7m4-keys: #%u guest %.3f s %s -> cp-front-key LOOKAHEAD "
                     "word 0x6000 bit %d = %d (word 0x%03x)\n", no, now / 1e9,
                     e->text, e->front_bit, e->level, cp->front_word);
    } else if (e->adc) {
        a6700_adc_set_key_level(ms->adc_dev, e->unit_or_port, e->port_or_pin,
                                e->level);
        error_printf("a7m4-keys: #%u guest %.3f s %s -> ADC unit %u port %u "
                     "level %s0x%03x\n", no, now / 1e9, e->text,
                     e->unit_or_port, e->port_or_pin,
                     e->level < 0 ? "released " : "",
                     e->level < 0 ? ms->adc_released : (unsigned)e->level);
    } else {
        qemu_set_irq(qdev_get_gpio_in(ms->gpio_dev,
                                      e->unit_or_port * A6700_GPIO_NPIN +
                                      e->port_or_pin), e->level);
        error_printf("a7m4-keys: #%u guest %.3f s %s -> GPIO %u.%u level %d\n",
                     no, now / 1e9, e->text, e->unit_or_port, e->port_or_pin,
                     e->level);
    }
}

static const char *a7m4_ap_key_parse(SonyA6700MachineState *ms, const char *key,
                                     bool press, A6700ApKeyEv *e)
{
    unsigned a, b, lv = 0, j;
    bool ok = false;

    e->front_bit = -1;
    for (j = 0; j < ARRAY_SIZE(a6700_ap_front_names); j++) {
        if (!strcmp(key, a6700_ap_front_names[j].name)) {
            if (!ms->front_cp) {
                return "front key needs cp-front-key=on";
            }
            e->front_bit = a6700_ap_front_names[j].bit;
            e->level = press ? (int32_t)a6700_ap_front_names[j].pressed :
                       (int32_t)!a6700_ap_front_names[j].pressed;
            return NULL;
        }
    }
    for (j = 0; j < ARRAY_SIZE(a6700_ap_key_names); j++) {
        if (!strcmp(key, a6700_ap_key_names[j].name)) {
            e->adc = a6700_ap_key_names[j].adc;
            e->unit_or_port = a6700_ap_key_names[j].a;
            e->port_or_pin = a6700_ap_key_names[j].b;
            lv = a6700_ap_key_names[j].level;
            ok = true;
        }
    }
    for (j = 0; !ok && j < ARRAY_SIZE(a7m4_ap_key_names); j++) {
        if (!strcmp(key, a7m4_ap_key_names[j].name)) {
            e->adc = a7m4_ap_key_names[j].adc;
            e->unit_or_port = a7m4_ap_key_names[j].a;
            e->port_or_pin = a7m4_ap_key_names[j].b;
            lv = a7m4_ap_key_names[j].level;
            ok = true;
        }
    }
    if (!ok && sscanf(key, "adc%u.%u=%i", &a, &b, (int *)&lv) == 3) {
        e->adc = true;
        e->unit_or_port = a;
        e->port_or_pin = b;
        ok = a < A6700_ADC_NCH && b < A6700_ADC_NPORT && lv <= 0xFFFF;
    } else if (!ok && sscanf(key, "gpio%u.%u=%u", &a, &b, &lv) == 3) {
        e->adc = false;
        e->unit_or_port = a;
        e->port_or_pin = b;
        ok = a < A6700_GPIO_NPORT && b < A6700_GPIO_NPIN && lv <= 1;
    }
    if (!ok) {
        return "unknown key";
    }
    if (e->adc) {
        e->level = press ? (int32_t)lv : -1;
        if (!ms->adc_dev) {
            return "ADC key needs adc-complete=on";
        }
    } else {
        e->level = press ? (int32_t)lv : (int32_t)!lv;
        if (!ms->gpio_dev) {
            return "GPIO key needs gpio-model=on";
        }
    }
    return NULL;
}

static char *sony_a7m4_get_key(Object *obj, Error **errp)
{
    return g_strdup("");
}

static void sony_a7m4_set_key(Object *obj, const char *value, Error **errp)
{
    SonyA6700MachineState *ms = (SonyA6700MachineState *)obj;
    static unsigned no;
    A6700ApKeyEv e = { 0 };
    char key[40], act[16];
    const char *why;

    if (!phase_check(PHASE_MACHINE_READY)) {
        error_setg(errp, "key: machine not running yet");
        return;
    }
    if (sscanf(value, "%39s %15s", key, act) != 2 ||
        (strcmp(act, "press") && strcmp(act, "release"))) {
        error_setg(errp, "key: expected '<key> press|release'");
        return;
    }
    why = a7m4_ap_key_parse(ms, key, !strcmp(act, "press"), &e);
    if (why) {
        error_setg(errp, "key '%s': %s", key, why);
        return;
    }
    g_strlcpy(e.text, value, sizeof(e.text));
    e.t_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    a7m4_ap_key_apply(ms, &e, ++no, e.t_ns);
}

/*
 * ---- DesignWare PCIe RC + MSI controller (ported from sony-fx2, PR #8) ----
 * A7 IV DTB (inputs/cxd90057.dtb) and camera dmesg/proc_interrupts match FX2:
 *   - pcie_m0 (CFexpress Type A, Slot 1): DBI 0xF6800000/0x380000, cfg 0xC8010000/0x20000,
 *     PHY link 0xF11601B8 (bit 1), SPI 0xA8 (INTID 200), domain 0001:00, plain MSI.
 *   - pcie_n: DBI 0xF6400000/0x380000, cfg 0xC0000000/0x20000,
 *     PHY link 0xF11201B8 (bit 1), SPI 0xAE (INTID 206), domain 0004:00.
 */
typedef struct A7m4PcieParams {
    const char *name, *bus, *path;
    hwaddr dbi, dbi_size, cfg, cfg_size, phy_base;
    int spi;
    unsigned num_lanes;
    bool msi;
} A7m4PcieParams;

static const A7m4PcieParams a7m4_pcie_n_params = {
    "a7m4-pcie-n", "pcie-n", "0004:00", 0xF6400000ULL, 0x380000, 0xC0000000ULL, 0x20000,
    0xF1100000ULL, 0xae, 1, true,
};

static const A7m4PcieParams a7m4_pcie_m0_params = {
    "a7m4-pcie-m0", "pcie-m0", "0001:00", 0xF6800000ULL, 0x380000, 0xC8010000ULL, 0x20000,
    0xF1140000ULL, 0xa8, 2, true,
};

#define TYPE_A7M4_PCIE         "a7m4-pcie"
#define A7M4_PCIE_MSI_ADDR_LO  0x820
#define A7M4_PCIE_MSI_ADDR_HI  0x824
#define A7M4_PCIE_MSI_ENABLE   0x828
#define A7M4_PCIE_MSI_MASK     0x82c
#define A7M4_PCIE_MSI_STATUS   0x830
#define A7M4_PCIE_DBI_RO_WR_EN 0x8bc
#define A7M4_PCIE_EXP_CAP      0x70
#define A7M4_PCIE_PHY_WRAP_OFF 0x20000ULL
#define A7M4_PCIE_PHY_OVRD_OFF 0x0003CULL

typedef struct A7m4PcieState {
    PCIHostState parent_obj;
    const A7m4PcieParams *p;
    MemoryRegion dbi, cfg, io, msi_trap, dma_mr, dma_alias, phy_wrap, phy_ovrd;
    AddressSpace dma_as;
    uint8_t own[0x1000];
    uint32_t viewport;
    uint32_t atu[8][7];        /* outbound: ctrl1 ctrl2 lbase ubase limit ltarget utarget */
    uint32_t atu_in[8][7];     /* inbound (viewport bit 31 = 1) */
    qemu_irq irq;
    int level[4];
    uint32_t msi_status;
    bool msi_warned;
    /* Synopsys PCIe PHY + Sony glue wrapper state */
    uint32_t phy_ovrd_in;      /* +0x0003C SUP_DIG_LVL_OVRD_IN (reset 0x10 -> 0x310 w/ vboost=4) */
    uint32_t phy_rst;          /* +0x20018 bit 29: PHY reset */
    uint32_t phy_sram;         /* +0x200AC bit 0: sram_bypass, bit 1: ext_ld_done */
    uint32_t phy_app_ctl;      /* +0x201AC bit 2: app_ltssm_enable, [7:4] dev_type, bit 10 Gen3 */
    uint32_t phy_irq[4];       /* +0x2026C..+0x20278 wrapper IRQ status/clear/masks */
    uint32_t phy_misc;         /* +0x20380 bit 1: PERSTN_MASK, bit 4: CLKREQ_FW, bit 6: RO dis */
} A7m4PcieState;

OBJECT_DECLARE_SIMPLE_TYPE(A7m4PcieState, A7M4_PCIE)

static uint64_t a7m4_le_get(const uint8_t *p, unsigned size)
{
    uint64_t v = 0;

    for (unsigned i = 0; i < size; i++) {
        v |= (uint64_t)p[i] << (8 * i);
    }
    return v;
}

static void a7m4_le_put(uint8_t *p, uint64_t v, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        p[i] = v >> (8 * i);
    }
}

static PCIDevice *a7m4_pcie_endpoint(const A7m4PcieState *s)
{
    return s->parent_obj.bus ? pci_find_device(s->parent_obj.bus, 0, 0) : NULL;
}

static bool a7m4_pcie_link_up(const A7m4PcieState *s)
{
    if (!a7m4_pcie_endpoint(s)) {
        return false;
    }
    return (s->phy_app_ctl & BIT(2)) &&  /* app_ltssm_enable */
           (s->phy_misc & BIT(1)) &&     /* PERSTN_MASK */
           !(s->phy_misc & BIT(4)) &&    /* !CLKREQ_FW */
           !(s->phy_rst & BIT(29));      /* !PHY_POWERDOWN */
}

static uint16_t a7m4_pcie_lnksta_ro(const A7m4PcieState *s)
{
    PCIDevice *ep = a7m4_pcie_endpoint(s);
    uint32_t rc_cap, ep_cap;
    uint16_t speed, width;

    if (!ep || !a7m4_pcie_link_up(s)) {
        return 0;
    }
    rc_cap = a7m4_le_get(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_LNKCAP], 4);
    speed = rc_cap & PCI_EXP_LNKCAP_SLS;
    width = (rc_cap & PCI_EXP_LNKCAP_MLW) >> 4;
    if (ep->exp.exp_cap) {
        ep_cap = pci_get_long(ep->config + ep->exp.exp_cap + PCI_EXP_LNKCAP);
        speed = MIN(speed, (uint16_t)(ep_cap & PCI_EXP_LNKCAP_SLS));
        width = MIN(width, (uint16_t)((ep_cap & PCI_EXP_LNKCAP_MLW) >> 4));
    }
    return PCI_EXP_LNKSTA_DLLLA | (width << 4) | speed;
}

static bool a7m4_pcie_ro_wr_en(const A7m4PcieState *s)
{
    return ((a7m4_le_get(&s->own[A7M4_PCIE_DBI_RO_WR_EN], 4) & BIT(0)) != 0) &&
           ((s->phy_misc & BIT(6)) == 0);
}

static void a7m4_pcie_update_irq(A7m4PcieState *s)
{
    uint32_t mask = a7m4_le_get(&s->own[A7M4_PCIE_MSI_MASK], 4);

    qemu_set_irq(s->irq, s->level[0] | s->level[1] | s->level[2] | s->level[3] |
                 !!(s->msi_status & ~mask));
}

static void a7m4_pcie_msi_trap_write(void *opaque, hwaddr off, uint64_t val,
                                     unsigned size)
{
    A7m4PcieState *s = opaque;
    uint32_t bit = 1u << (val & 31);
    uint32_t enable = a7m4_le_get(&s->own[A7M4_PCIE_MSI_ENABLE], 4);

    if (val >= 32) {
        qemu_log_mask(LOG_GUEST_ERROR, "%s: msi data 0x%" PRIx64 " >= 32 dropped\n",
                      s->p->name, val);
        return;
    }
    qemu_log_mask(LOG_UNIMP, "%s: msi write data 0x%" PRIx64 " (enable 0x%x mask 0x%x)\n",
                  s->p->name, val, enable,
                  (uint32_t)a7m4_le_get(&s->own[A7M4_PCIE_MSI_MASK], 4));
    if (!(enable & bit) && !s->msi_warned) {
        s->msi_warned = true;
        qemu_log_mask(LOG_GUEST_ERROR, "%s: msi vector %u with enable (0x828) bit clear\n",
                      s->p->name, (unsigned)(val & 31));
    }
    s->msi_status |= bit & enable;
    a7m4_pcie_update_irq(s);
}

static uint64_t a7m4_pcie_msi_trap_read(void *opaque, hwaddr off, unsigned size)
{
    return 0;
}

static const MemoryRegionOps a7m4_pcie_msi_trap_ops = {
    .read = a7m4_pcie_msi_trap_read,
    .write = a7m4_pcie_msi_trap_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void a7m4_pcie_msi_remap(A7m4PcieState *s)
{
    uint64_t base = a7m4_le_get(&s->own[A7M4_PCIE_MSI_ADDR_LO], 4) |
                    a7m4_le_get(&s->own[A7M4_PCIE_MSI_ADDR_HI], 4) << 32;
    uint32_t enable = a7m4_le_get(&s->own[A7M4_PCIE_MSI_ENABLE], 4);

    memory_region_set_address(&s->msi_trap, base);
    memory_region_set_enabled(&s->msi_trap, base != 0 && enable != 0);
}

static uint64_t a7m4_pcie_dbi_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4PcieState *s = opaque;

    if (off == 0x72c) {
        return a7m4_pcie_link_up(s) ? 0x10u : 0x0u;
    }
    if (off == 0x900) {
        return s->viewport;
    }
    if (off >= 0x904 && off < 0x920 && size == 4) {
        uint32_t (*tbl)[7] = (s->viewport & BIT(31)) ? s->atu_in : s->atu;
        return tbl[s->viewport & 7][(off - 0x904) / 4];
    }
    if ((off >= 0x10 && off < 0x18) || (off >= 0x38 && off < 0x3c)) {
        return 0;
    }
    if (s->p->msi && off == A7M4_PCIE_MSI_STATUS && size == 4) {
        if (s->msi_status) {
            qemu_log_mask(LOG_UNIMP, "%s: msi status read 0x%x\n", s->p->name,
                          s->msi_status);
        }
        return s->msi_status;
    }
    if (off + size <= sizeof(s->own)) {
        if (off < A7M4_PCIE_EXP_CAP + PCI_EXP_LNKSTA + 2 &&
            off + size > A7M4_PCIE_EXP_CAP + PCI_EXP_LNKSTA) {
            uint16_t cur = a7m4_le_get(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_LNKSTA], 2);
            uint16_t live = (cur & 0xC000u) | a7m4_pcie_lnksta_ro(s);
            a7m4_le_put(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_LNKSTA], live, 2);
        }
        return a7m4_le_get(&s->own[off], size);
    }
    qemu_log_mask(LOG_UNIMP, "%s: dbi read 0x%" HWADDR_PRIx "\n", s->p->name, off);
    return 0;
}

static void a7m4_pcie_cfg_byte_write(A7m4PcieState *s, hwaddr addr, uint8_t val,
                                     bool ro_wr)
{
    uint8_t wmask = 0xFF, w1cmask = 0x00;

    if (!ro_wr) {
        switch (addr) {
        case PCI_VENDOR_ID ... PCI_DEVICE_ID + 1:
        case PCI_REVISION_ID ... PCI_CLASS_DEVICE + 1:
        case PCI_HEADER_TYPE:
        case PCI_CAPABILITY_LIST:
        case A7M4_PCIE_EXP_CAP ... A7M4_PCIE_EXP_CAP + PCI_EXP_DEVCAP + 3:
        case A7M4_PCIE_EXP_CAP + PCI_EXP_LNKCAP ... A7M4_PCIE_EXP_CAP + PCI_EXP_LNKCAP + 3:
        case A7M4_PCIE_EXP_CAP + PCI_EXP_SLTCAP ... A7M4_PCIE_EXP_CAP + PCI_EXP_SLTCAP + 3:
        case A7M4_PCIE_EXP_CAP + PCI_EXP_DEVCAP2 ... A7M4_PCIE_EXP_CAP + PCI_EXP_DEVCAP2 + 3:
        case A7M4_PCIE_EXP_CAP + PCI_EXP_LNKCAP2 ... A7M4_PCIE_EXP_CAP + PCI_EXP_LNKCAP2 + 3:
            wmask = 0x00;
            break;
        case PCI_STATUS:
            wmask = 0x00;
            break;
        case PCI_STATUS + 1:
            wmask = 0x00;
            w1cmask = 0xF9; /* Parity/Abort/SERR W1C */
            break;
        case A7M4_PCIE_EXP_CAP + PCI_EXP_DEVSTA:
            wmask = 0x00;
            w1cmask = 0x0F; /* CED/NFED/FED/URD */
            break;
        case A7M4_PCIE_EXP_CAP + PCI_EXP_DEVSTA + 1:
            wmask = 0x00;
            break;
        case A7M4_PCIE_EXP_CAP + PCI_EXP_LNKSTA:
            wmask = 0x00;
            break;
        case A7M4_PCIE_EXP_CAP + PCI_EXP_LNKSTA + 1:
            wmask = 0x00;
            w1cmask = 0xC0; /* LBMS/LABS W1C; DLLLA & lower bits RO */
            break;
        case A7M4_PCIE_EXP_CAP + PCI_EXP_SLTSTA:
            wmask = 0x00;
            w1cmask = 0x1F;
            break;
        case A7M4_PCIE_EXP_CAP + PCI_EXP_SLTSTA + 1:
            wmask = 0x00;
            w1cmask = 0x01;
            break;
        default:
            break;
        }
    }
    s->own[addr] = (s->own[addr] & ~(wmask | (val & w1cmask))) | (val & wmask);
}

static void a7m4_pcie_dbi_write(void *opaque, hwaddr off, uint64_t val,
                                unsigned size)
{
    A7m4PcieState *s = opaque;

    if (off == 0x900) {
        s->viewport = val;
    } else if (off >= 0x104 && off < 0x108) {
        /* error status, write-1-to-clear: nothing is ever latched, so it stays 0 */
    } else if (off >= 0x904 && off < 0x920 && size == 4) {
        uint32_t (*tbl)[7] = (s->viewport & BIT(31)) ? s->atu_in : s->atu;
        tbl[s->viewport & 7][(off - 0x904) / 4] = val;
    } else if (s->p->msi && off == A7M4_PCIE_MSI_STATUS && size == 4) {
        qemu_log_mask(LOG_UNIMP, "%s: msi status write 0x%" PRIx64 "\n", s->p->name,
                      val);
        s->msi_status &= ~val;
        a7m4_pcie_update_irq(s);
    } else if (off + size <= sizeof(s->own)) {
        bool ro_wr = a7m4_pcie_ro_wr_en(s);
        for (unsigned i = 0; i < size; i++) {
            a7m4_pcie_cfg_byte_write(s, off + i, (uint8_t)(val >> (8 * i)), ro_wr);
        }
        if (s->p->msi && off >= A7M4_PCIE_MSI_ADDR_LO &&
            off < A7M4_PCIE_MSI_MASK + 4) {
            qemu_log_mask(LOG_UNIMP, "%s: msi reg 0x%" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                          s->p->name, off, val);
            a7m4_pcie_msi_remap(s);
            a7m4_pcie_update_irq(s);
        }
    } else {
        qemu_log_mask(LOG_UNIMP, "%s: dbi write 0x%" HWADDR_PRIx " = 0x%" PRIx64 "\n",
                      s->p->name, off, val);
    }
}

static const MemoryRegionOps a7m4_pcie_dbi_ops = {
    .read = a7m4_pcie_dbi_read,
    .write = a7m4_pcie_dbi_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static PCIDevice *a7m4_pcie_cfg_target(A7m4PcieState *s, hwaddr off, uint32_t *reg)
{
    hwaddr cpu = s->p->cfg + off;

    if (!a7m4_pcie_link_up(s)) {
        return NULL;
    }
    for (int i = 0; i < 8; i++) {
        uint32_t *r = s->atu[i];
        uint64_t base = r[2] | (uint64_t)r[3] << 32;
        uint64_t limit = r[4] | (uint64_t)r[3] << 32;
        unsigned type = r[0] & 0x1f;

        if ((r[1] & (1u << 31)) && (type == 4 || type == 5) &&
            cpu >= base && cpu <= limit) {
            unsigned bus = r[5] >> 24, devfn = (r[5] >> 16) & 0xff;

            *reg = cpu - base;
            if (bus == s->own[PCI_SECONDARY_BUS] && devfn == 0) {
                return a7m4_pcie_endpoint(s);
            }
            qemu_log_mask(LOG_GUEST_ERROR, "%s: config bus %u devfn 0x%x reg 0x%x: "
                          "no device (secondary bus %u)\n", s->p->name, bus, devfn,
                          *reg, s->own[PCI_SECONDARY_BUS]);
            return NULL;
        }
    }
    qemu_log_mask(LOG_GUEST_ERROR, "%s: config access 0x%" HWADDR_PRIx
                  " with no CFG iATU region\n", s->p->name, off);
    return NULL;
}

static uint64_t a7m4_pcie_cfg_read(void *opaque, hwaddr off, unsigned size)
{
    uint32_t reg;
    PCIDevice *d = a7m4_pcie_cfg_target(opaque, off, &reg);

    if (!d) {
        return size == 4 ? 0xffffffffu : (1u << (8 * size)) - 1;
    }
    return pci_host_config_read_common(d, reg, pci_config_size(d), size);
}

static void a7m4_pcie_cfg_write(void *opaque, hwaddr off, uint64_t val,
                                unsigned size)
{
    uint32_t reg;
    PCIDevice *d = a7m4_pcie_cfg_target(opaque, off, &reg);

    if (d) {
        pci_host_config_write_common(d, reg, pci_config_size(d), val, size);
    }
}

static const MemoryRegionOps a7m4_pcie_cfg_ops = {
    .read = a7m4_pcie_cfg_read,
    .write = a7m4_pcie_cfg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t a7m4_pcie_phy_ovrd_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4PcieState *s = opaque;

    return (s->phy_ovrd_in >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a7m4_pcie_phy_ovrd_write(void *opaque, hwaddr off, uint64_t val,
                                     unsigned size)
{
    A7m4PcieState *s = opaque;
    unsigned shift = (off & 3) * 8;
    uint32_t mask = (size == 4) ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1u) << shift;

    s->phy_ovrd_in = (s->phy_ovrd_in & ~mask) | (((uint32_t)val << shift) & mask);
}

static const MemoryRegionOps a7m4_pcie_phy_ovrd_ops = {
    .read = a7m4_pcie_phy_ovrd_read,
    .write = a7m4_pcie_phy_ovrd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t a7m4_pcie_phy_wrap_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4PcieState *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = 0;

    switch (word) {
    case 0x018:
        v = s->phy_rst;
        break;
    case 0x0AC:
        /* bit 2 (sram_init_done, RO) asserts once sram_bypass (bit 0) is clear */
        v = (s->phy_sram & 0x3u) | ((s->phy_sram & BIT(0)) ? 0u : BIT(2));
        break;
    case 0x1AC:
        v = s->phy_app_ctl;
        break;
    case 0x1B8:
        v = a7m4_pcie_link_up(s) ? BIT(1) : 0u;
        break;
    case 0x268:
        /* PM_LTSSM_STATE [20:15]: 0x11 = S_L0 when link up, 0x00 = S_DETECT_QUIET */
        v = a7m4_pcie_link_up(s) ? (0x11u << 15) : 0u;
        break;
    case 0x26C ... 0x278:
        v = s->phy_irq[(word - 0x26C) >> 2];
        break;
    case 0x380:
        v = s->phy_misc;
        break;
    case 0x38C:
        /* Lane busy status: 0 once PHY is out of reset and isolation */
        v = ((s->phy_rst & BIT(29)) || (s->phy_misc & BIT(4)))
            ? ((1u << s->p->num_lanes) - 1u) : 0u;
        break;
    default:
        break;
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a7m4_pcie_phy_wrap_write(void *opaque, hwaddr off, uint64_t val,
                                     unsigned size)
{
    A7m4PcieState *s = opaque;
    hwaddr word = off & ~3ULL;
    unsigned shift = (off & 3) * 8;
    uint32_t mask = (size == 4) ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1u) << shift;
    uint32_t v = ((uint32_t)val << shift) & mask;
    uint32_t *reg = NULL;

    switch (word) {
    case 0x018:
        reg = &s->phy_rst;
        break;
    case 0x0AC:
        s->phy_sram = ((s->phy_sram & ~mask) | v) & 0x3u;
        return;
    case 0x1AC:
        reg = &s->phy_app_ctl;
        break;
    case 0x26C:
    case 0x270:
        s->phy_irq[(word - 0x26C) >> 2] &= ~v; /* INTERRUPT0/1_STATUS W1C */
        return;
    case 0x274:
    case 0x278:
        reg = &s->phy_irq[(word - 0x26C) >> 2];
        break;
    case 0x380:
        reg = &s->phy_misc;
        break;
    default:
        return;
    }
    *reg = (*reg & ~mask) | v;
}

static const MemoryRegionOps a7m4_pcie_phy_wrap_ops = {
    .read = a7m4_pcie_phy_wrap_read,
    .write = a7m4_pcie_phy_wrap_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void a7m4_cfx_update_prsnt(bool present)
{
    if (!a7m4_ap_gpio_dev) {
        return;
    }
    A6700GpioState *g = A6700_GPIO(a7m4_ap_gpio_dev);

    /*
     * GPIO 17.20 = /PRSNT for Slot 1 CFexpress (Backup 0xF90853=17, 0xF90854=20;
     * active low: 0 = present, 1 = absent). Update ext_reset[17] so level persists
     * across a6700_gpio_reset().
     */
    if (present) {
        g->ext_reset[17] &= ~BIT(20);
    } else {
        g->ext_reset[17] |= BIT(20);
    }
    qemu_set_irq(qdev_get_gpio_in(a7m4_ap_gpio_dev, 17 * 32 + 20), !present);
    error_printf("a7m4-media: CFexpress %s (GPIO 17.20=%d)\n",
                 present ? "present (Gen3 x1)" : "absent", !present);
}

static void a7m4_pcie_hotplug_pre_plug(HotplugHandler *plug_handler,
                                       DeviceState *plugged_dev, Error **errp)
{
    A7m4PcieState *s = A7M4_PCIE(plug_handler);

    if (s->p == &a7m4_pcie_m0_params &&
        a7m4_sd_bus[1] && sdbus_get_inserted(a7m4_sd_bus[1])) {
        error_setg(errp, "sony-a7m4: Combo Slot 1 already holds an SD card "
                         "(mmc1); CFexpress cannot be plugged simultaneously");
    }
}

static void a7m4_pcie_hotplug_plug(HotplugHandler *plug_handler,
                                   DeviceState *plugged_dev, Error **errp)
{
    A7m4PcieState *s = A7M4_PCIE(plug_handler);
    PCIDevice *ep = PCI_DEVICE(plugged_dev);

    if (s->p == &a7m4_pcie_m0_params) {
        if (ep->exp.exp_cap) {
            /* Match CFexpress Type A (PCIe Gen3 x1 = 8 Gbps) so VPG4 checks pass. */
            pcie_cap_fill_link_ep_usp(ep, QEMU_PCI_EXP_LNK_X1,
                                      QEMU_PCI_EXP_LNK_8GT, false);
        }
        a7m4_cfx_update_prsnt(true);
    }
}

static void a7m4_pcie_hotplug_unplug(HotplugHandler *plug_handler,
                                     DeviceState *plugged_dev, Error **errp)
{
    A7m4PcieState *s = A7M4_PCIE(plug_handler);

    qdev_unrealize(plugged_dev);
    if (s->p == &a7m4_pcie_m0_params) {
        a7m4_cfx_update_prsnt(false);
    }
}

static void a7m4_pcie_set_irq(void *opaque, int pin, int level)
{
    A7m4PcieState *s = opaque;

    s->level[pin] = level;
    a7m4_pcie_update_irq(s);
}

static int a7m4_pcie_map_irq(PCIDevice *d, int pin)
{
    return pin;
}

static const char *a7m4_pcie_root_bus_path(PCIHostState *h, PCIBus *rootbus)
{
    return A7M4_PCIE(h)->p->path;
}

static int a7m4_pcie_post_load(void *opaque, int version_id)
{
    a7m4_pcie_msi_remap(opaque);
    return 0;
}

static AddressSpace *a7m4_pcie_iommu_as(PCIBus *bus, void *opaque, int devfn)
{
    return &A7M4_PCIE(opaque)->dma_as;
}

static const PCIIOMMUOps a7m4_pcie_iommu_ops = {
    .get_address_space = a7m4_pcie_iommu_as,
};

static const VMStateDescription vmstate_a7m4_pcie = {
    .name = "a7m4-pcie",
    .version_id = 3,
    .minimum_version_id = 3,
    .post_load = a7m4_pcie_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(own, A7m4PcieState, 0x1000),
        VMSTATE_UINT32(viewport, A7m4PcieState),
        VMSTATE_UINT32_2DARRAY(atu, A7m4PcieState, 8, 7),
        VMSTATE_UINT32_2DARRAY(atu_in, A7m4PcieState, 8, 7),
        VMSTATE_INT32_ARRAY(level, A7m4PcieState, 4),
        VMSTATE_UINT32(msi_status, A7m4PcieState),
        VMSTATE_BOOL(msi_warned, A7m4PcieState),
        VMSTATE_UINT32(phy_ovrd_in, A7m4PcieState),
        VMSTATE_UINT32(phy_rst, A7m4PcieState),
        VMSTATE_UINT32(phy_sram, A7m4PcieState),
        VMSTATE_UINT32(phy_app_ctl, A7m4PcieState),
        VMSTATE_UINT32_ARRAY(phy_irq, A7m4PcieState, 4),
        VMSTATE_UINT32(phy_misc, A7m4PcieState),
        VMSTATE_END_OF_LIST()
    }
};

static void a7m4_pcie_class_init(ObjectClass *oc, const void *data)
{
    HotplugHandlerClass *hc = HOTPLUG_HANDLER_CLASS(oc);

    PCI_HOST_BRIDGE_CLASS(oc)->root_bus_path = a7m4_pcie_root_bus_path;
    DEVICE_CLASS(oc)->vmsd = &vmstate_a7m4_pcie;
    hc->pre_plug = a7m4_pcie_hotplug_pre_plug;
    hc->plug = a7m4_pcie_hotplug_plug;
    hc->unplug = a7m4_pcie_hotplug_unplug;
}

static const TypeInfo a7m4_pcie_type = {
    .name = TYPE_A7M4_PCIE,
    .parent = TYPE_PCI_HOST_BRIDGE,
    .instance_size = sizeof(A7m4PcieState),
    .class_init = a7m4_pcie_class_init,
    .interfaces = (InterfaceInfo[]) {
        { TYPE_HOTPLUG_HANDLER },
        { }
    },
};

static void a7m4_create_pcie(MemoryRegion *sysmem, DeviceState *gic,
                             const A7m4PcieParams *p)
{
    DeviceState *host = qdev_new(TYPE_A7M4_PCIE);
    A7m4PcieState *s = A7M4_PCIE(host);
    PCIBus *bus;
    g_autofree char *dbi = g_strdup_printf("%s-dbi", p->name);
    g_autofree char *cfg = g_strdup_printf("%s-cfg", p->name);
    g_autofree char *phy = g_strdup_printf("%s-phy-wrap", p->name);
    g_autofree char *ovrd = g_strdup_printf("%s-phy-ovrd", p->name);
    g_autofree char *io = g_strdup_printf("%s-io", p->name);

    s->p = p;
    s->phy_ovrd_in = 0x10;           /* real A7 IV reset base -> 0x310 with vboost=4 */
    s->phy_rst = BIT(29);            /* PHY held in reset until probe deasserts bit 29 */
    s->phy_sram = BIT(0);            /* sram_bypass=1 until probe clears bit 0 */
    s->phy_misc = BIT(4) | BIT(6);   /* PHY isolated + DBI RO locked on reset */

    s->own[PCI_VENDOR_ID] = 0xc3;
    s->own[PCI_VENDOR_ID + 1] = 0x16;
    s->own[PCI_DEVICE_ID] = 0xcd;
    s->own[PCI_DEVICE_ID + 1] = 0xab;
    s->own[PCI_CLASS_DEVICE] = 0x04;
    s->own[PCI_CLASS_DEVICE + 1] = 0x06;
    s->own[PCI_HEADER_TYPE] = PCI_HEADER_TYPE_BRIDGE;
    a7m4_le_put(&s->own[PCI_STATUS], PCI_STATUS_CAP_LIST, 2);
    s->own[PCI_CAPABILITY_LIST] = A7M4_PCIE_EXP_CAP;

    /* PCIe Capability v2 (Root Port) at 0x70; LNKSTA RO bits are computed dynamically */
    s->own[A7M4_PCIE_EXP_CAP + PCI_CAP_LIST_ID] = PCI_CAP_ID_EXP;
    s->own[A7M4_PCIE_EXP_CAP + PCI_CAP_LIST_NEXT] = 0x00;
    a7m4_le_put(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_FLAGS],
                2u | (PCI_EXP_TYPE_ROOT_PORT << 4), 2);     /* 0x0042 */
    a7m4_le_put(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_DEVCAP],
                0x00008001u, 4);                            /* 256B MPS, RBER */
    a7m4_le_put(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_LNKCAP],
                0x00100003u | (p->num_lanes << 4), 4);      /* Gen3, x{1,2}, DLLLARC */
    a7m4_le_put(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_LNKSTA], 0, 2);
    a7m4_le_put(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_DEVCAP2],
                0x0000001fu, 4);                            /* Comp TMO Ranges A-D + disable */
    a7m4_le_put(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_LNKCAP2],
                0x0000000eu, 4);                            /* 2.5 / 5.0 / 8.0 GT/s */
    a7m4_le_put(&s->own[A7M4_PCIE_EXP_CAP + PCI_EXP_LNKCTL2],
                0x0003u, 2);                                /* Target speed Gen3 */

    s->irq = qdev_get_gpio_in(gic, p->spi);
    memory_region_init_io(&s->dbi, OBJECT(host), &a7m4_pcie_dbi_ops, s, dbi,
                          p->dbi_size);
    memory_region_add_subregion_overlap(sysmem, p->dbi, &s->dbi, 1);
    memory_region_init_io(&s->cfg, OBJECT(host), &a7m4_pcie_cfg_ops, s, cfg,
                          p->cfg_size);
    memory_region_add_subregion_overlap(sysmem, p->cfg, &s->cfg, 1);
    memory_region_init_io(&s->phy_wrap, OBJECT(host), &a7m4_pcie_phy_wrap_ops, s,
                          phy, 0x1000);
    memory_region_add_subregion_overlap(sysmem, p->phy_base + A7M4_PCIE_PHY_WRAP_OFF,
                                        &s->phy_wrap, 1);
    memory_region_init_io(&s->phy_ovrd, OBJECT(host), &a7m4_pcie_phy_ovrd_ops, s,
                          ovrd, 4);
    memory_region_add_subregion_overlap(sysmem, p->phy_base + A7M4_PCIE_PHY_OVRD_OFF,
                                        &s->phy_ovrd, 1);
    memory_region_init(&s->io, OBJECT(host), io, 0x10000);
    bus = pci_root_bus_new(host, p->bus, sysmem, &s->io, 0, TYPE_PCI_BUS);
    s->parent_obj.bus = bus;
    if (p->msi) {
        g_autofree char *trap = g_strdup_printf("%s-msi-trap", p->name);
        g_autofree char *dma_name = g_strdup_printf("%s-dma", p->name);
        g_autofree char *alias_name = g_strdup_printf("%s-dma-sysmem", p->name);

        /*
         * Route inbound PCIe DMA through a per-RC AddressSpace aliasing sysmem,
         * and map msi_trap ONLY inside dma_mr so CPU reads/writes to the guest's
         * coherent MSI target page still hit real DRAM.
         */
        memory_region_init(&s->dma_mr, OBJECT(host), dma_name, UINT64_MAX);
        memory_region_init_alias(&s->dma_alias, OBJECT(host), alias_name,
                                 sysmem, 0, UINT64_MAX);
        memory_region_add_subregion_overlap(&s->dma_mr, 0, &s->dma_alias, 0);
        memory_region_init_io(&s->msi_trap, OBJECT(host), &a7m4_pcie_msi_trap_ops,
                              s, trap, 4);
        memory_region_set_enabled(&s->msi_trap, false);
        memory_region_add_subregion_overlap(&s->dma_mr, 0, &s->msi_trap, 10);
        address_space_init(&s->dma_as, &s->dma_mr, dma_name);
        pci_setup_iommu(bus, &a7m4_pcie_iommu_ops, s);
        msi_nonbroken = true;
    }
    pci_bus_irqs(bus, a7m4_pcie_set_irq, s, 4);
    pci_bus_map_irqs(bus, a7m4_pcie_map_irq);
    /* Realize host first so it has a canonical QOM path before setting the link. */
    sysbus_realize(SYS_BUS_DEVICE(host), &error_fatal);
    qbus_set_hotplug_handler(BUS(bus), OBJECT(host));
    object_unref(OBJECT(host));
    error_printf("%s: DesignWare RC DBI 0x%" HWADDR_PRIx " cfg 0x%" HWADDR_PRIx
                 " PHY 0x%" HWADDR_PRIx " (%uL) SPI %d bus=%s%s\n",
                 p->name, p->dbi, p->cfg, p->phy_base + A7M4_PCIE_PHY_WRAP_OFF,
                 p->num_lanes, p->spi, p->bus, p->msi ? " (MSI enabled)" : "");
}

/*
 * ---- Dual UHS-I / SSR SD slots (sd-slots=on, ported from sony-fx2) ----
 *   ch 0 (mmc0 / mmca, A7 IV Slot 2): 0xF10D2000, SPI 180, -drive if=sd,index=1
 *   ch 1 (mmc1 / mmcb, A7 IV Slot 1): 0xF10D4000, SPI 182, -drive if=sd,index=2
 */
static const hwaddr a7m4_sd_base[2] = { 0xF10D2000ULL, 0xF10D4000ULL };
static const int a7m4_sd_spi[2] = { 180, 182 };

static void a7m4_create_sd_slot(DeviceState *gic, MemoryRegion *dma, int ch)
{
    DeviceState *sdhci = qdev_new("generic-sdhci");
    DriveInfo *di = drive_get(IF_SD, 0, 1 + ch);

    object_property_set_link(OBJECT(sdhci), "dma", OBJECT(dma), &error_fatal);
    qdev_prop_set_uint8(sdhci, "sd-spec-version", 3);
    qdev_prop_set_uint64(sdhci, "capareg", 0x057834b4ULL | (1ULL << 28));
    qdev_prop_set_bit(sdhci, "adma64-16byte", true);
    qdev_prop_set_bit(sdhci, "v4-blkcnt32", true);
    qdev_prop_set_uint8(sdhci, "uhs", UHS_I);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(sdhci), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(sdhci), 0, a7m4_sd_base[ch], 1);
    sysbus_connect_irq(SYS_BUS_DEVICE(sdhci), 0, qdev_get_gpio_in(gic, a7m4_sd_spi[ch]));
    a7m4_sd_bus[ch] = SD_BUS(qdev_get_child_bus(sdhci, "sd-bus"));
    if (di) {
        DeviceState *card = qdev_new("sd-card");

        qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(di), &error_fatal);
        qdev_prop_set_uint8(card, "ssr-speed-class", 4);   /* Class 10 */
        qdev_prop_set_uint8(card, "ssr-uhs-grade", 3);     /* U3 */
        qdev_prop_set_uint8(card, "ssr-video-class", 30);  /* V30 */
        qdev_prop_set_bit(card, "uhs-i", true);
        qdev_realize_and_unref(card, BUS(a7m4_sd_bus[ch]), &error_fatal);
    }
    error_printf("a7m4-sd: mmc%d 0x%" HWADDR_PRIx " SPI %d UHS-I, card %s\n",
                 ch, a7m4_sd_base[ch], a7m4_sd_spi[ch],
                 di ? "inserted (Class 10/U3/V30)" : "absent");
}

/*
 * ---- AP Watchdog (Synopsys DW-APB WDT, 0xF1052000, INTID 230/231) ----
 * Matches Sony linux-oss drivers/misc/wdt.c and include/linux/wdt.h:
 *   WDT_CR   (+0x00): bit 0 WDT_EN, bit 1 WDT_RMOD_INT, bits 4:2 WDT_RPL
 *   WDT_TORR (+0x04): bits 3:0 TOP -> timeout = 2^(16 + TOP) ticks @ 4 MHz
 *   WDT_CCVR (+0x08): RO current down-counter value
 *   WDT_CRR  (+0x0C): WO restart key 0x76 reloads counter and clears status
 *   WDT_STAT (+0x10): RO bit 0 WDT_INTSTAT
 *   WDT_EOI  (+0x14): RO reading clears WDT_INTSTAT and deasserts INTID 230
 *   WDT_MISC (SCU+0x3A0 = 0xF13883A0): bit 0 WDT_RST_OUT gates guest reset
 */
#define TYPE_A7M4_WDT      "a7m4-wdt"
OBJECT_DECLARE_SIMPLE_TYPE(A7m4WdtState, A7M4_WDT)

#define A7M4_WDT_BASE      0xF1052000ULL
#define A7M4_WDT_SIZE      0x1000ULL
#define A7M4_WDT_MISC_PA   0xF13883A0ULL
#define A7M4_WDT_CLK_HZ    4000000ULL
#define A7M4_WDT_INT_SPI   (230 - 32)  /* IRQ_WDOG_INT = 230 */
#define A7M4_WDT_RST_SPI   (231 - 32)  /* IRQ_WDOG     = 231 */
#define A7M4_WDT_RESTART   0x76u

struct A7m4WdtState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    qemu_irq irq_int;
    qemu_irq irq_rst;
    QEMUTimer *timer;
    uint32_t cr;
    uint32_t torr;
    uint32_t int_stat;
    int64_t start_ns;
    int64_t expire_ns;
};

static uint64_t a7m4_wdt_period_ticks(const A7m4WdtState *s)
{
    return 1ULL << (16 + (s->torr & 0xFu));
}

static uint64_t a7m4_wdt_period_ns(const A7m4WdtState *s)
{
    return muldiv64(a7m4_wdt_period_ticks(s), NANOSECONDS_PER_SECOND,
                    A7M4_WDT_CLK_HZ);
}

static void a7m4_wdt_reload(A7m4WdtState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->start_ns = now;
    if (s->cr & 1u) {
        s->expire_ns = now + (int64_t)a7m4_wdt_period_ns(s);
        timer_mod(s->timer, s->expire_ns);
    } else {
        s->expire_ns = 0;
        timer_del(s->timer);
    }
}

static void a7m4_wdt_expire(void *opaque)
{
    A7m4WdtState *s = opaque;

    if (!(s->cr & 1u)) {
        return;
    }
    if ((s->cr & 2u) && !s->int_stat) {
        /* WDT_RMOD_INT: first timeout asserts pre-timeout IRQ (INTID 230) */
        s->int_stat = 1;
        qemu_set_irq(s->irq_int, 1);
        a7m4_wdt_reload(s);
        return;
    }
    qemu_set_irq(s->irq_rst, 1);
    if (address_space_ldl_le(&address_space_memory, A7M4_WDT_MISC_PA,
                             MEMTXATTRS_UNSPECIFIED, NULL) & 1u) {
        error_printf("a7m4-wdt: timeout with WDT_RST_OUT=1 -> guest reset\n");
        qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
        return;
    }
    /* WDT_RST_OUT disconnected (watchdog_stop): keep counting without reset */
    a7m4_wdt_reload(s);
}

static uint64_t a7m4_wdt_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4WdtState *s = opaque;

    switch (off & ~3ULL) {
    case 0x00:
        return s->cr;
    case 0x04:
        return s->torr;
    case 0x08: {
        uint64_t total = a7m4_wdt_period_ticks(s);

        if (!(s->cr & 1u)) {
            return total & 0xFFFFFFFFu;
        }
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        int64_t elapsed_ns = MAX(0, now - s->start_ns);
        uint64_t elapsed_ticks = muldiv64((uint64_t)elapsed_ns, A7M4_WDT_CLK_HZ,
                                          NANOSECONDS_PER_SECOND);
        return (elapsed_ticks >= total ? 0 : total - elapsed_ticks) & 0xFFFFFFFFu;
    }
    case 0x10:
        return s->int_stat & 1u;
    case 0x14:
        if (s->int_stat) {
            s->int_stat = 0;
            qemu_set_irq(s->irq_int, 0);
        }
        return 0;
    case 0xF8:
        return 0x3130392Au;     /* DW-WDT component version 1.09* */
    case 0xFC:
        return 0x44570120u;     /* DW-WDT component type */
    default:
        return 0;
    }
}

static void a7m4_wdt_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A7m4WdtState *s = opaque;
    uint32_t v = (uint32_t)val;

    switch (off & ~3ULL) {
    case 0x00: {
        bool was_en = (s->cr & 1u) != 0;

        /* DW-WDT: WDT_EN is sticky once enabled until hardware reset */
        s->cr = (v & 0x1Fu) | (was_en ? 1u : 0u);
        if (!was_en && (s->cr & 1u)) {
            a7m4_wdt_reload(s);
        }
        break;
    }
    case 0x04:
        s->torr = v & 0xFu;
        break;
    case 0x0C:
        if ((v & 0xFFu) == A7M4_WDT_RESTART) {
            s->int_stat = 0;
            qemu_set_irq(s->irq_int, 0);
            qemu_set_irq(s->irq_rst, 0);
            a7m4_wdt_reload(s);
        }
        break;
    default:
        break;
    }
}

static const MemoryRegionOps a7m4_wdt_ops = {
    .read = a7m4_wdt_read,
    .write = a7m4_wdt_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const VMStateDescription vmstate_a7m4_wdt = {
    .name = TYPE_A7M4_WDT,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cr, A7m4WdtState),
        VMSTATE_UINT32(torr, A7m4WdtState),
        VMSTATE_UINT32(int_stat, A7m4WdtState),
        VMSTATE_INT64(start_ns, A7m4WdtState),
        VMSTATE_INT64(expire_ns, A7m4WdtState),
        VMSTATE_TIMER_PTR(timer, A7m4WdtState),
        VMSTATE_END_OF_LIST()
    }
};

static void a7m4_wdt_reset(DeviceState *dev)
{
    A7m4WdtState *s = A7M4_WDT(dev);

    timer_del(s->timer);
    s->cr = 0;
    s->torr = 0;
    s->int_stat = 0;
    s->start_ns = 0;
    s->expire_ns = 0;
    qemu_set_irq(s->irq_int, 0);
    qemu_set_irq(s->irq_rst, 0);
}

static void a7m4_wdt_realize(DeviceState *dev, Error **errp)
{
    A7m4WdtState *s = A7M4_WDT(dev);

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7m4_wdt_expire, s);
}

static void a7m4_wdt_init(Object *obj)
{
    A7m4WdtState *s = A7M4_WDT(obj);

    memory_region_init_io(&s->iomem, obj, &a7m4_wdt_ops, s, TYPE_A7M4_WDT,
                          A7M4_WDT_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq_int);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq_rst);
}

static void a7m4_wdt_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Sony CXD90057 DesignWare APB Watchdog (0xF1052000)";
    dc->realize = a7m4_wdt_realize;
    dc->vmsd = &vmstate_a7m4_wdt;
    device_class_set_legacy_reset(dc, a7m4_wdt_reset);
}

static const TypeInfo a7m4_wdt_type = {
    .name = TYPE_A7M4_WDT,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A7m4WdtState),
    .instance_init = a7m4_wdt_init,
    .class_init = a7m4_wdt_class_init,
};

/*
 * ---- General Elliptic SPAcc v5 engine (0xF7FC0000, SPI 0xBD / INTID 221) ----
 * Matches linux-oss/elpspacc/export/elpspacchw.h and DTB spacc@F7FC0000:
 *   - ID 0x00010850 (major 5 -> 4.15+ CTRL bit layout), CONFIG 0x16710080
 *     (128 contexts, 128B cipher ctx @ +0x4000, 64B hash ctx @ +0x8000, DDT DMA)
 *   - Supports AES-128/192/256 (ECB, CBC, CTR, XTS) and MD5/SHA-1/224/256/384/512
 *     (RAW and HMAC), combined AEAD/ICV verify, scatter-gather DDT over a6700
 *     32-bit DMA view, and real level GIC INTID 221 (SPI 0xBD).
 */
#define TYPE_A7M4_SPACC        "a7m4-spacc"
OBJECT_DECLARE_SIMPLE_TYPE(A7m4SpaccState, A7M4_SPACC)

#define A7M4_SPACC_BASE        0xF7FC0000ULL
#define A7M4_SPACC_SIZE        0x40000ULL
#define A7M4_SPACC_SPI         0xBD
#define A7M4_SPACC_REGS        0x200U
#define A7M4_SPACC_NCTX        128U
#define A7M4_SPACC_CIPH_BASE   0x04000U
#define A7M4_SPACC_CIPH_STRIDE 128U
#define A7M4_SPACC_CIPH_SIZE   (A7M4_SPACC_NCTX * A7M4_SPACC_CIPH_STRIDE)
#define A7M4_SPACC_HASH_BASE   0x08000U
#define A7M4_SPACC_HASH_STRIDE 64U
#define A7M4_SPACC_HASH_SIZE   (A7M4_SPACC_NCTX * A7M4_SPACC_HASH_STRIDE)
#define A7M4_SPACC_STAT_CAP    256U
#define A7M4_SPACC_DDT_MAX     64U
#define A7M4_SPACC_MAX_LEN     (16U * 1024U * 1024U)

#define A7M4_SPACC_IRQ_CMD0    BIT(0)
#define A7M4_SPACC_IRQ_STAT    BIT(4)
#define A7M4_SPACC_IRQ_STAT_WD BIT(12)
#define A7M4_SPACC_IRQ_GLBL    BIT(31)

#define A7M4_SPACC_OK          0U
#define A7M4_SPACC_ICVFAIL     1U
#define A7M4_SPACC_MEMERR      2U
#define A7M4_SPACC_BLOCKERR    3U

struct A7m4SpaccState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    AddressSpace dma_as;
    qemu_irq irq;

    uint32_t reg[A7M4_SPACC_REGS / 4];
    uint32_t irq_stat;
    uint32_t ciph_keysz[A7M4_SPACC_NCTX];
    uint32_t hash_keysz[A7M4_SPACC_NCTX];
    uint8_t ciph_ctx[A7M4_SPACC_CIPH_SIZE];
    uint8_t hash_ctx[A7M4_SPACC_HASH_SIZE];
    uint32_t stat_fifo[A7M4_SPACC_STAT_CAP];
    uint32_t stat_head;
    uint32_t stat_cnt;
    uint32_t status;
    uint64_t jobs;
    uint64_t bytes;
};

static void a7m4_spacc_update_irq(A7m4SpaccState *s)
{
    uint32_t en = s->reg[0x00 >> 2];
    bool level = (en & A7M4_SPACC_IRQ_GLBL) &&
                 ((s->irq_stat & en & 0x7FFFFFFFu) != 0);

    qemu_set_irq(s->irq, level);
}

static void a7m4_spacc_push_status(A7m4SpaccState *s, uint32_t ret_code,
                                   uint32_t sw_id)
{
    uint32_t idx;
    uint32_t stat_thresh = (s->reg[0x08 >> 2] >> 16) & 0x1FFu;

    if (s->stat_cnt < A7M4_SPACC_STAT_CAP) {
        idx = (s->stat_head + s->stat_cnt) % A7M4_SPACC_STAT_CAP;
        s->stat_fifo[idx] = ((ret_code & 0x7u) << 24) | (sw_id & 0xFFu);
        s->stat_cnt++;
    }
    if (stat_thresh == 0) {
        stat_thresh = 1;
    }
    if (s->stat_cnt >= stat_thresh) {
        s->irq_stat |= A7M4_SPACC_IRQ_STAT;
    }
    if (s->reg[0x00 >> 2] & A7M4_SPACC_IRQ_STAT_WD) {
        s->irq_stat |= A7M4_SPACC_IRQ_STAT_WD;
    }
    if (s->reg[0x00 >> 2] & A7M4_SPACC_IRQ_CMD0) {
        s->irq_stat |= A7M4_SPACC_IRQ_CMD0;
    }
    a7m4_spacc_update_irq(s);
}

static int a7m4_spacc_read_ddt(A7m4SpaccState *s, uint32_t ptr,
                               uint32_t *addrs, uint32_t *lens,
                               uint64_t *total_out)
{
    uint64_t sum = 0;
    unsigned n;

    if (!ptr) {
        *total_out = 0;
        return 0;
    }
    for (n = 0; n < A7M4_SPACC_DDT_MAX; n++) {
        uint8_t e[8];
        uint32_t a, l;

        if (address_space_read(&s->dma_as, (hwaddr)ptr + 8ULL * n,
                               MEMTXATTRS_UNSPECIFIED, e, sizeof(e)) != MEMTX_OK) {
            return -1;
        }
        a = ldl_le_p(e);
        l = ldl_le_p(e + 4);
        if (l == 0) {
            break;
        }
        if (l > A7M4_SPACC_MAX_LEN || sum + l > A7M4_SPACC_MAX_LEN) {
            return -1;
        }
        addrs[n] = a;
        lens[n] = l;
        sum += l;
    }
    *total_out = sum;
    return (int)n;
}

static bool a7m4_spacc_gather(A7m4SpaccState *s, const uint32_t *addrs,
                              const uint32_t *lens, int n, uint8_t *buf,
                              size_t cap)
{
    size_t off = 0;

    for (int i = 0; i < n && off < cap; i++) {
        size_t chunk = MIN((size_t)lens[i], cap - off);

        if (address_space_read(&s->dma_as, addrs[i], MEMTXATTRS_UNSPECIFIED,
                               buf + off, chunk) != MEMTX_OK) {
            return false;
        }
        off += chunk;
    }
    return true;
}

static bool a7m4_spacc_scatter(A7m4SpaccState *s, const uint32_t *addrs,
                               const uint32_t *lens, int n, const uint8_t *buf,
                               size_t len)
{
    size_t off = 0;

    for (int i = 0; i < n && off < len; i++) {
        size_t chunk = MIN((size_t)lens[i], len - off);

        if (address_space_write(&s->dma_as, addrs[i], MEMTXATTRS_UNSPECIFIED,
                                buf + off, chunk) != MEMTX_OK) {
            return false;
        }
        off += chunk;
    }
    return true;
}

static bool a7m4_spacc_map_hash(uint32_t halg, QCryptoHashAlgo *out)
{
    switch (halg) {
    case 1: *out = QCRYPTO_HASH_ALGO_MD5; return true;
    case 2: *out = QCRYPTO_HASH_ALGO_SHA1; return true;
    case 3: *out = QCRYPTO_HASH_ALGO_SHA224; return true;
    case 4: *out = QCRYPTO_HASH_ALGO_SHA256; return true;
    case 5: *out = QCRYPTO_HASH_ALGO_SHA384; return true;
    case 6: *out = QCRYPTO_HASH_ALGO_SHA512; return true;
    default: return false;
    }
}

static void a7m4_spacc_inc_ctr(uint8_t iv[16], size_t blocks)
{
    uint64_t lo = ldq_be_p(iv + 8);
    uint64_t hi = ldq_be_p(iv);
    uint64_t nlo = lo + blocks;

    if (nlo < lo) {
        hi++;
    }
    stq_be_p(iv, hi);
    stq_be_p(iv + 8, nlo);
}

static void a7m4_spacc_exec_job(A7m4SpaccState *s)
{
    uint32_t ctrl = s->reg[0x4C >> 2];
    uint32_t sw_id = s->reg[0x44 >> 2] & 0xFFu;
    uint32_t ciph_alg = ctrl & 0x7u;
    uint32_t hash_alg = (ctrl >> 3) & 0x1Fu;
    uint32_t ciph_mode = (ctrl >> 8) & 0xFu;
    uint32_t hash_mode = (ctrl >> 12) & 0x3u;
    uint32_t ctx = (ctrl >> 16) & 0xFFu;
    bool encrypt = !!(ctrl & BIT(24));
    bool aad_copy = !!(ctrl & BIT(25));
    bool icv_pt = !!(ctrl & BIT(26));
    bool icv_append = !!(ctrl & BIT(28));

    uint32_t src_off = s->reg[0x28 >> 2] & 0xFFFFu;
    uint32_t dst_off = (s->reg[0x28 >> 2] >> 16) & 0xFFFFu;
    uint32_t pre_aad = s->reg[0x2C >> 2];
    uint32_t post_aad = s->reg[0x30 >> 2];
    uint32_t proc_len = s->reg[0x34 >> 2];
    uint32_t icv_len = s->reg[0x38 >> 2];
    uint32_t icv_off = s->reg[0x3C >> 2];
    uint32_t iv_off_reg = s->reg[0x40 >> 2];

    uint32_t sa[A7M4_SPACC_DDT_MAX], sl[A7M4_SPACC_DDT_MAX];
    uint32_t da[A7M4_SPACC_DDT_MAX], dl[A7M4_SPACC_DDT_MAX];
    uint64_t src_total = 0, dst_total = 0;
    int ns, nd;
    g_autofree uint8_t *sbuf = NULL;
    g_autofree uint8_t *dbuf = NULL;
    uint32_t ret_code = A7M4_SPACC_OK;

    if (ctx >= A7M4_SPACC_NCTX || proc_len > A7M4_SPACC_MAX_LEN) {
        a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
        return;
    }
    ns = a7m4_spacc_read_ddt(s, s->reg[0x20 >> 2], sa, sl, &src_total);
    nd = a7m4_spacc_read_ddt(s, s->reg[0x24 >> 2], da, dl, &dst_total);
    if (ns < 0 || nd < 0 || (uint64_t)src_off + proc_len > src_total) {
        a7m4_spacc_push_status(s, A7M4_SPACC_MEMERR, sw_id);
        return;
    }

    sbuf = g_malloc0(MAX(src_total, 1ULL));
    dbuf = g_malloc0(MAX(dst_total, 1ULL));
    if (src_total && !a7m4_spacc_gather(s, sa, sl, ns, sbuf, src_total)) {
        a7m4_spacc_push_status(s, A7M4_SPACC_MEMERR, sw_id);
        return;
    }
    if (dst_total && dst_off) {
        /* Preserve prefix bytes before dst_off if caller placed a header there */
        a7m4_spacc_gather(s, da, dl, nd, dbuf, MIN((size_t)dst_off, (size_t)dst_total));
    }

    uint8_t *in_p = sbuf + src_off;
    uint32_t crypto_len = proc_len;
    if (pre_aad + post_aad > proc_len) {
        a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
        return;
    }
    crypto_len = proc_len - pre_aad - post_aad;

    /* Working buffer for cipher output */
    g_autofree uint8_t *work = g_malloc0(MAX((size_t)proc_len, 1U));
    if (proc_len) {
        memcpy(work, in_p, proc_len);
    }

    /* 1. Cipher stage (AES-128/192/256: ECB, CBC, CTR, XTS) */
    if (ciph_alg != 0) {
        if (ciph_alg != 2) {
            qemu_log_mask(LOG_UNIMP, "a7m4-spacc: unsupported ciph_alg %u (CTRL 0x%x)\n",
                          ciph_alg, ctrl);
            a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
            return;
        }
        uint8_t *cpage = s->ciph_ctx + ctx * A7M4_SPACC_CIPH_STRIDE;
        uint32_t ksz = s->ciph_keysz[ctx];
        QCryptoCipherAlgo algo;
        QCryptoCipherMode mode;
        uint8_t keybuf[64];
        size_t nkey = ksz;
        uint8_t iv[16];
        Error *err = NULL;
        QCryptoCipher *cipher;

        switch (ksz) {
        case 16: algo = QCRYPTO_CIPHER_ALGO_AES_128; break;
        case 24: algo = QCRYPTO_CIPHER_ALGO_AES_192; break;
        case 32: algo = QCRYPTO_CIPHER_ALGO_AES_256; break;
        default:
            a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
            return;
        }
        switch (ciph_mode) {
        case 0: mode = QCRYPTO_CIPHER_MODE_ECB; break;
        case 1: mode = QCRYPTO_CIPHER_MODE_CBC; break;
        case 2: mode = QCRYPTO_CIPHER_MODE_CTR; break;
        case 10:
            mode = QCRYPTO_CIPHER_MODE_XTS;
            if (ksz != 16 && ksz != 32) {
                a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
                return;
            }
            memcpy(keybuf, cpage, ksz);
            memcpy(keybuf + ksz, cpage + 0x30, ksz);
            nkey = ksz * 2;
            break;
        default:
            qemu_log_mask(LOG_UNIMP, "a7m4-spacc: unsupported ciph_mode %u (CTRL 0x%x)\n",
                          ciph_mode, ctrl);
            a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
            return;
        }
        if (ciph_mode != 10) {
            memcpy(keybuf, cpage, ksz);
        }
        if ((iv_off_reg & BIT(31)) &&
            (uint64_t)(iv_off_reg & 0x7FFFFFFFu) + 16 <= src_total) {
            memcpy(iv, sbuf + (iv_off_reg & 0x7FFFFFFFu), 16);
        } else {
            memcpy(iv, cpage + 0x20, 16);
        }

        if (crypto_len > 0) {
            uint8_t last_ct[16] = { 0 };

            if (ciph_mode == 1 && !encrypt && crypto_len >= 16) {
                memcpy(last_ct, work + pre_aad + crypto_len - 16, 16);
            }
            cipher = qcrypto_cipher_new(algo, mode, keybuf, nkey, &err);
            memset(keybuf, 0, sizeof(keybuf));
            if (!cipher) {
                error_free(err);
                a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
                return;
            }
            int rc = 0;
            if (mode != QCRYPTO_CIPHER_MODE_ECB) {
                rc = qcrypto_cipher_setiv(cipher, iv, 16, &err);
            }
            if (rc == 0) {
                rc = encrypt ? qcrypto_cipher_encrypt(cipher, work + pre_aad,
                                                      work + pre_aad, crypto_len, &err)
                             : qcrypto_cipher_decrypt(cipher, work + pre_aad,
                                                      work + pre_aad, crypto_len, &err);
            }
            qcrypto_cipher_free(cipher);
            if (rc < 0) {
                error_free(err);
                a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
                return;
            }
            /* Update chained IV in cipher context for CBC and CTR */
            if (ciph_mode == 1 && crypto_len >= 16) {
                memcpy(cpage + 0x20,
                       encrypt ? (work + pre_aad + crypto_len - 16) : last_ct, 16);
            } else if (ciph_mode == 2) {
                a7m4_spacc_inc_ctr(iv, (crypto_len + 15) / 16);
                memcpy(cpage + 0x20, iv, 16);
            }
        } else {
            memset(keybuf, 0, sizeof(keybuf));
        }
    }

    /* Copy transformed payload to dst buffer */
    size_t dst_written = 0;
    if (ciph_alg != 0) {
        size_t copy_off = aad_copy ? 0 : pre_aad;
        size_t copy_len = aad_copy ? proc_len : crypto_len;

        if ((uint64_t)dst_off + copy_len > dst_total) {
            a7m4_spacc_push_status(s, A7M4_SPACC_MEMERR, sw_id);
            return;
        }
        if (copy_len) {
            memcpy(dbuf + dst_off, work + copy_off, copy_len);
        }
        dst_written = dst_off + copy_len;
    }

    /* 2. Hash / HMAC stage */
    if (hash_alg != 0) {
        QCryptoHashAlgo halgo;
        g_autofree uint8_t *digest = NULL;
        size_t dlen = 0;
        Error *err = NULL;
        const uint8_t *h_in = (ciph_alg != 0 && !icv_pt && encrypt) ? work : in_p;
        int rc;

        if (!a7m4_spacc_map_hash(hash_alg, &halgo)) {
            qemu_log_mask(LOG_UNIMP, "a7m4-spacc: unsupported hash_alg %u (CTRL 0x%x)\n",
                          hash_alg, ctrl);
            a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
            return;
        }
        if (hash_mode == 2) {
            /* HM_HMAC */
            uint8_t *hpage = s->hash_ctx + ctx * A7M4_SPACC_HASH_STRIDE;
            size_t hksz = MIN((size_t)s->hash_keysz[ctx], (size_t)A7M4_SPACC_HASH_STRIDE);
            QCryptoHmac *hmac = qcrypto_hmac_new(halgo, hpage, hksz, &err);

            if (!hmac) {
                error_free(err);
                a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
                return;
            }
            rc = qcrypto_hmac_bytes(hmac, (const char *)h_in, proc_len,
                                    &digest, &dlen, &err);
            qcrypto_hmac_free(hmac);
        } else {
            /* HM_RAW */
            rc = qcrypto_hash_bytes(halgo, (const char *)h_in, proc_len,
                                    &digest, &dlen, &err);
        }
        if (rc < 0) {
            error_free(err);
            a7m4_spacc_push_status(s, A7M4_SPACC_BLOCKERR, sw_id);
            return;
        }
        size_t use_icv = (icv_len && icv_len < dlen) ? icv_len : dlen;

        if (!encrypt && ciph_alg != 0 && icv_len > 0) {
            /* Combined decrypt + ICV verification */
            uint64_t exp_off = icv_append ? ((uint64_t)src_off + proc_len)
                                          : (uint64_t)icv_off;
            if (exp_off + use_icv <= src_total &&
                memcmp(sbuf + exp_off, digest, use_icv) != 0) {
                ret_code = A7M4_SPACC_ICVFAIL;
            }
        } else {
            /* Write digest / ICV into destination */
            uint64_t out_pos = (ciph_alg == 0) ? (uint64_t)dst_off
                               : (icv_append ? (uint64_t)dst_written
                                             : (uint64_t)icv_off);
            if (out_pos + use_icv > dst_total) {
                a7m4_spacc_push_status(s, A7M4_SPACC_MEMERR, sw_id);
                return;
            }
            memcpy(dbuf + out_pos, digest, use_icv);
            dst_written = MAX(dst_written, (size_t)(out_pos + use_icv));
        }
    }

    if (dst_written && !a7m4_spacc_scatter(s, da, dl, nd, dbuf, dst_written)) {
        a7m4_spacc_push_status(s, A7M4_SPACC_MEMERR, sw_id);
        return;
    }

    s->jobs++;
    s->bytes += proc_len;
    if (s->jobs <= 8 || !(s->jobs & (s->jobs - 1))) {
        error_printf("a7m4-spacc: job #%" PRIu64 " ctrl=0x%08x ctx=%u len=0x%x ret=%u\n",
                     s->jobs, ctrl, ctx, proc_len, ret_code);
    }
    a7m4_spacc_push_status(s, ret_code, sw_id);
}

static uint64_t a7m4_spacc_read(void *opaque, hwaddr off, unsigned size)
{
    A7m4SpaccState *s = opaque;

    if (off >= A7M4_SPACC_CIPH_BASE &&
        off + size <= A7M4_SPACC_CIPH_BASE + A7M4_SPACC_CIPH_SIZE) {
        return ldn_le_p(s->ciph_ctx + (off - A7M4_SPACC_CIPH_BASE), size);
    }
    if (off >= A7M4_SPACC_HASH_BASE &&
        off + size <= A7M4_SPACC_HASH_BASE + A7M4_SPACC_HASH_SIZE) {
        return ldn_le_p(s->hash_ctx + (off - A7M4_SPACC_HASH_BASE), size);
    }
    if (off >= A7M4_SPACC_REGS) {
        return 0;
    }
    hwaddr word = off & ~3ULL;
    uint32_t v;

    switch (word) {
    case 0x04:
        v = s->irq_stat;
        break;
    case 0x0C:
        v = (s->stat_cnt << 16) | (s->stat_cnt == 0 ? BIT(31) : 0u);
        break;
    case 0x54:
        v = s->status;
        break;
    case 0x144:
        v = BIT(31) | (s->reg[0x140 >> 2] & 0xFFu);
        break;
    case 0x180:
        v = A6700_SPACC_ID;         /* 0x00010850 (major 5, aux, DDT) */
        break;
    case 0x184:
        v = A6700_SPACC_CONFIG;     /* 0x16710080 (128 ctx, 128B ciph, 64B hash) */
        break;
    case 0x190:
        v = 0x00100010u;            /* CONFIG2: cmd0 depth 16, stat depth 16 */
        break;
    default:
        v = s->reg[word >> 2];
        break;
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void a7m4_spacc_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A7m4SpaccState *s = opaque;

    if (off >= A7M4_SPACC_CIPH_BASE &&
        off + size <= A7M4_SPACC_CIPH_BASE + A7M4_SPACC_CIPH_SIZE) {
        stn_le_p(s->ciph_ctx + (off - A7M4_SPACC_CIPH_BASE), size, val);
        return;
    }
    if (off >= A7M4_SPACC_HASH_BASE &&
        off + size <= A7M4_SPACC_HASH_BASE + A7M4_SPACC_HASH_SIZE) {
        stn_le_p(s->hash_ctx + (off - A7M4_SPACC_HASH_BASE), size, val);
        return;
    }
    if (off >= A7M4_SPACC_REGS) {
        return;
    }
    hwaddr word = off & ~3ULL;
    uint32_t v = (uint32_t)val;

    switch (word) {
    case 0x00:
        s->reg[0x00 >> 2] = v;
        a7m4_spacc_update_irq(s);
        return;
    case 0x04:
        s->irq_stat &= ~v;
        a7m4_spacc_update_irq(s);
        return;
    case 0x20:
    case 0x24:
        v &= ~7u;                   /* 8-byte aligned DDT pointer */
        break;
    case 0x50:
        if (s->stat_cnt > 0) {
            s->status = s->stat_fifo[s->stat_head];
            s->stat_head = (s->stat_head + 1) % A7M4_SPACC_STAT_CAP;
            s->stat_cnt--;
            if (s->stat_cnt == 0) {
                s->irq_stat &= ~(A7M4_SPACC_IRQ_STAT | A7M4_SPACC_IRQ_STAT_WD);
                a7m4_spacc_update_irq(s);
            }
        }
        return;
    case 0x100: {
        uint32_t ctx = (v >> 8) & 0xFFu;
        uint32_t sz = v & 0xFFu;

        if (ctx < A7M4_SPACC_NCTX) {
            if (v & BIT(31)) {
                s->ciph_keysz[ctx] = sz;
            } else {
                s->hash_keysz[ctx] = sz;
            }
        }
        break;
    }
    case 0x180:
    case 0x184:
    case 0x190:
        return;                     /* read-only identity/config registers */
    default:
        break;
    }
    s->reg[word >> 2] = v;
    if (word == 0x4C) {
        a7m4_spacc_exec_job(s);
    }
}

static const MemoryRegionOps a7m4_spacc_ops = {
    .read = a7m4_spacc_read,
    .write = a7m4_spacc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

static const VMStateDescription vmstate_a7m4_spacc = {
    .name = TYPE_A7M4_SPACC,
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(reg, A7m4SpaccState, A7M4_SPACC_REGS / 4),
        VMSTATE_UINT32(irq_stat, A7m4SpaccState),
        VMSTATE_UINT32_ARRAY(ciph_keysz, A7m4SpaccState, A7M4_SPACC_NCTX),
        VMSTATE_UINT32_ARRAY(hash_keysz, A7m4SpaccState, A7M4_SPACC_NCTX),
        VMSTATE_UINT8_ARRAY(ciph_ctx, A7m4SpaccState, A7M4_SPACC_CIPH_SIZE),
        VMSTATE_UINT8_ARRAY(hash_ctx, A7m4SpaccState, A7M4_SPACC_HASH_SIZE),
        VMSTATE_UINT32_ARRAY(stat_fifo, A7m4SpaccState, A7M4_SPACC_STAT_CAP),
        VMSTATE_UINT32(stat_head, A7m4SpaccState),
        VMSTATE_UINT32(stat_cnt, A7m4SpaccState),
        VMSTATE_UINT32(status, A7m4SpaccState),
        VMSTATE_UINT64(jobs, A7m4SpaccState),
        VMSTATE_UINT64(bytes, A7m4SpaccState),
        VMSTATE_END_OF_LIST()
    }
};

static void a7m4_spacc_reset(DeviceState *dev)
{
    A7m4SpaccState *s = A7M4_SPACC(dev);

    memset(s->reg, 0, sizeof(s->reg));
    s->irq_stat = 0;
    memset(s->ciph_keysz, 0, sizeof(s->ciph_keysz));
    memset(s->hash_keysz, 0, sizeof(s->hash_keysz));
    memset(s->ciph_ctx, 0, sizeof(s->ciph_ctx));
    memset(s->hash_ctx, 0, sizeof(s->hash_ctx));
    memset(s->stat_fifo, 0, sizeof(s->stat_fifo));
    s->stat_head = 0;
    s->stat_cnt = 0;
    s->status = 0;
    qemu_set_irq(s->irq, 0);
}

static void a7m4_spacc_init(Object *obj)
{
    A7m4SpaccState *s = A7M4_SPACC(obj);

    memory_region_init_io(&s->iomem, obj, &a7m4_spacc_ops, s, TYPE_A7M4_SPACC,
                          A7M4_SPACC_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->iomem);
    sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq);
}

static void a7m4_spacc_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->desc = "Sony CXD90057 Elliptic SPAcc v5 general crypto engine (0xF7FC0000)";
    dc->vmsd = &vmstate_a7m4_spacc;
    device_class_set_legacy_reset(dc, a7m4_spacc_reset);
}

static const TypeInfo a7m4_spacc_type = {
    .name = TYPE_A7M4_SPACC,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A7m4SpaccState),
    .instance_init = a7m4_spacc_init,
    .class_init = a7m4_spacc_class_init,
};

static void a7m4_ap_init_peripherals(SonyA6700MachineState *ms,
                                     MemoryRegion *sysmem,
                                     DeviceState *gic,
                                     MemoryRegion *dma)
{
    if (a7m4_ap_machine) {
        a7m4_ap_gpio_dev = ms->gpio_dev;
        /* Default /PRSNT high (absent) until a CFexpress EP plugs into pcie-m0 */
        a7m4_cfx_update_prsnt(false);
        /* DTB scu@F1388000 spans 0x2000; map upper 4 KiB without touching a6700-scu vmstate */
        if (a7m4_scu_size_2k) {
            a6700_create_regs(sysmem, "a7m4-scu-hi", A6700_SCU_BASE + 0x1000, 0x1000, false);
        }
        /* AP pbl_tpu (0xF100B000, ch 4 = rear dial) is independent of I2C */
        a7m4_ap_tpu = a6700_create_regs(sysmem, "a7m4-tpu", 0xF100B000ULL,
                                        6 * 0x1000, false);
        /* AP Watchdog (0xF1052000, IRQ_WDOG_INT=230 / IRQ_WDOG=231) */
        {
            DeviceState *wdt = qdev_new(TYPE_A7M4_WDT);

            sysbus_realize_and_unref(SYS_BUS_DEVICE(wdt), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(wdt), 0, A7M4_WDT_BASE, 1);
            sysbus_connect_irq(SYS_BUS_DEVICE(wdt), 0,
                               qdev_get_gpio_in(gic, A7M4_WDT_INT_SPI));
            sysbus_connect_irq(SYS_BUS_DEVICE(wdt), 1,
                               qdev_get_gpio_in(gic, A7M4_WDT_RST_SPI));
            error_printf("a7m4-wdt: DW-APB watchdog at 0x%" HWADDR_PRIx
                         " INTID 230/231\n", A7M4_WDT_BASE);
        }
        /* General SPAcc v5 crypto engine (0xF7FC0000, SPI 0xBD / INTID 221) */
        if (!ms->spacc_engine) {
            DeviceState *spacc = qdev_new(TYPE_A7M4_SPACC);
            A7m4SpaccState *sp = A7M4_SPACC(spacc);

            address_space_init(&sp->dma_as, ms->ap_rom_boot ? sysmem : dma,
                               "a7m4-spacc-dma");
            sysbus_realize_and_unref(SYS_BUS_DEVICE(spacc), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(spacc), 0, A7M4_SPACC_BASE, 1);
            sysbus_connect_irq(SYS_BUS_DEVICE(spacc), 0,
                               qdev_get_gpio_in(gic, A7M4_SPACC_SPI));
            error_printf("a7m4-spacc: SPAcc v5 general engine at 0x%" HWADDR_PRIx
                         " SPI 0x%x (INTID %u)\n",
                         A7M4_SPACC_BASE, A7M4_SPACC_SPI, A7M4_SPACC_SPI + 32);
        }
        /*
         * DTB spi0..spi4 (arm,pl022, 0xF1017000..0xF101B000, SPI 193..197).
         * Keep spi0 owned by a6700-spi0 when spi0-link is configured.
         */
        for (unsigned n = 0; n < 5; n++) {
            if (n == 0 && ms->spi0_link && *ms->spi0_link) {
                continue;
            }
            DeviceState *spi = qdev_new("pl022");

            sysbus_realize_and_unref(SYS_BUS_DEVICE(spi), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(spi), 0,
                                    0xF1017000ULL + n * 0x1000, 1);
            sysbus_connect_irq(SYS_BUS_DEVICE(spi), 0,
                               qdev_get_gpio_in(gic, 193 + n));
        }
        error_printf("a7m4-spi: pl022 spi%u..spi4 at 0x%" HWADDR_PRIx "..0xF101B000 "
                     "(SPI %u..197)\n",
                     (ms->spi0_link && *ms->spi0_link) ? 1u : 0u,
                     (ms->spi0_link && *ms->spi0_link) ? 0xF1018000ULL : 0xF1017000ULL,
                     (ms->spi0_link && *ms->spi0_link) ? 194u : 193u);
    }
    if (a7m4_sd_slots) {
        if (ms->sd_slot) {
            error_report("sony-a7m4: sd-slots=on cannot be combined with legacy sd-slot=on");
            exit(1);
        }
        a7m4_create_sd_slot(gic, dma, 0);
        a7m4_create_sd_slot(gic, dma, 1);
    }

    if (a7m4_pcie_n) {
        a7m4_create_pcie(sysmem, gic, &a7m4_pcie_n_params);
    }
    if (a7m4_pcie_m0) {
        a7m4_create_pcie(sysmem, gic, &a7m4_pcie_m0_params);
    }

    if (a7m4_sdio_host) {
        /*
         * a7m4: Broadcom BCM4339 SDIO Wi-Fi + SDHCI v3.0/v4 host at mmc2
         * (0xF10D8000, SPI 178 / INTID 210), answering mmcioWrapper.ko and
         * bcmdhd.ko (0x02D0:0x4339, ChipCommon 0x10044339, 768 KiB TCM,
         * Fn2 SDPCM/BCDC) so libWlanResource loads cleanly without FLTA=1.
         */
        a7m4_bcm4339_sdio_create(sysmem, dma, 0xF10D8000ULL,
                                 qdev_get_gpio_in(gic, 178), ms->gpio_dev);
        error_printf("a7m4-sdio: BCM4339 SDIO Wi-Fi host 0xF10D8000 SPI 178\n");
    }

    if (a7m4_dw_i2c) {
        /*
         * a7m4 M4: DT i2c0/i2c1 (snps,designware-i2c, 0xF1012000/0xF1013000,
         * SPI 216/217) + AP pbl_tpu (0xF100B000, ch 4 = rear dial).
         */
        static const hwaddr base[2] = { 0xF1012000ULL, 0xF1013000ULL };
        unsigned n;

        for (n = 0; n < 2; n++) {
            DeviceState *i2c = qdev_new("designware-i2c");

            sysbus_realize_and_unref(SYS_BUS_DEVICE(i2c), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(i2c), 0, base[n], 1);
            sysbus_connect_irq(SYS_BUS_DEVICE(i2c), 0, qdev_get_gpio_in(gic, 0xD8 + n));
            a7m4_dw_i2c_dev[n] = i2c;
            if (a7m4_dw_i2c_probe) {
                I2CBus *bus = I2C_BUS(qdev_get_child_bus(i2c, "i2c-bus"));
                unsigned a;

                for (a = 0x08; a < 0x78; a++) {
                    I2CSlave *sl = i2c_slave_new(TYPE_A7M4_I2C_PROBE, a);

                    A7M4_I2C_PROBE(sl)->bus = n;
                    i2c_slave_realize_and_unref(sl, bus, &error_fatal);
                }
            }
        }
        error_printf("a7m4-i2c: designware-i2c i2c0 0xF1012000 SPI 216, "
                     "i2c1 0xF1013000 SPI 217\n");
    }
}

/* ---- sony-a7m4 machine subtype registration ---- */
static void sony_a7m4_machine_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Sony ILCE-7M4 / A7 IV (CXD90057) AP machine (sony-a6700 subtype)";
    mc->default_cpus = 4;
    mc->default_ram_id = "a7m4.ram";
    /* kemco limits the kernel to mem=4G; the DTB declares 8 GiB at 0x4_0000_0000. */
    mc->default_ram_size = 4 * GiB;

    object_class_property_add_bool(oc, "pl330-abort-line", sony_a7m4_get_pl330_abort_line,
                                   sony_a7m4_set_pl330_abort_line);
    object_class_property_set_description(oc, "pl330-abort-line",
                                          "[model] AP-04: route PL330 abort IRQs to dedicated SPI "
                                          "0x70/0x91 (INTID 144/177; default: on)");
    object_class_property_add_bool(oc, "gpio-absent-fault", sony_a7m4_get_gpio_absent_fault,
                                   sony_a7m4_set_gpio_absent_fault);
    object_class_property_set_description(oc, "gpio-absent-fault",
                                          "[model] AP-03: absent CXD90057 GPIO ports 9/14/15/16 "
                                          "refuse access as bus errors (default: on)");
    object_class_property_add_bool(oc, "scu-seed", sony_a7m4_get_scu_seed,
                                   sony_a7m4_set_scu_seed);
    object_class_property_set_description(oc, "scu-seed",
                                          "[model] AP-02: seed 91 live CXD90057 SCU words below "
                                          "+0x1000 excluding BOOTMODE (default: on)");
    object_class_property_add_bool(oc, "scu-size-2k", sony_a7m4_get_scu_size_2k,
                                   sony_a7m4_set_scu_size_2k);
    object_class_property_set_description(oc, "scu-size-2k",
                                          "[model] AP-02: decode full 0x2000 DTB SCU window at "
                                          "0xF1388000 (default: on)");
    object_class_property_add_bool(oc, "gic-live-targets", sony_a7m4_get_gic_live_targets,
                                   sony_a7m4_set_gic_live_targets);
    object_class_property_set_description(oc, "gic-live-targets",
                                          "[model] AP-05: route SPIs across CPUs 0..3 per live "
                                          "CXD90057 GICD ITARGETSR (default: on)");
    object_class_property_add_bool(oc, "pcie-iatu-unrolled", sony_a7m4_get_pcie_iatu_unrolled,
                                   sony_a7m4_set_pcie_iatu_unrolled);
    object_class_property_set_description(oc, "pcie-iatu-unrolled",
                                          "[model] AP-01: pcie_i unrolled iATU at 0xF7300000+0x4000 "
                                          "and DBI +0x900..0xFFF live read override (default: on)");
    object_class_property_add_bool(oc, "pcie-rc-caps-live", sony_a7m4_get_pcie_rc_caps_live,
                                   sony_a7m4_set_pcie_rc_caps_live);
    object_class_property_set_description(oc, "pcie-rc-caps-live",
                                          "[model] AP-07: live pcie_i RC cap chain and 8 GT/s x4 "
                                          "link capabilities in DBI (default: on)");
    object_class_property_add_bool(oc, "pcie-ep-caps-live", sony_a7m4_get_pcie_ep_caps_live,
                                   sony_a7m4_set_pcie_ep_caps_live);
    object_class_property_set_description(oc, "pcie-ep-caps-live",
                                          "[model] AP-08: live pcie_i EP cap chain (PCIe cap at "
                                          "0x70, LNKCTL2 at 0xA0, x4 link; default: on)");
    object_class_property_add_bool(oc, "pcie-phy-size-256k", sony_a7m4_get_pcie_phy_size_256k,
                                   sony_a7m4_set_pcie_phy_size_256k);
    object_class_property_set_description(oc, "pcie-phy-size-256k",
                                          "[model] AP-15: map pcie_i PHY window at 0xF11E0000 "
                                          "with live 0x40000 size (default: on)");

    object_class_property_add_str(oc, "key", sony_a7m4_get_key, sony_a7m4_set_key);
    object_class_property_set_description(oc, "key",
                                          "[input] runtime '<key> press|release' (ap-keys "
                                          "grammar + A7 IV joystick), via qom-set /machine key ...");
    object_class_property_add_bool(oc, "cp-link-generic",
                                   a7m4_link_generic_get, a7m4_link_generic_set);
    object_class_property_set_description(oc, "cp-link-generic",
                                          "[a7m4] address-translating pciedma list copier over "
                                          "cp-link for the ILCE-7M4 ring geometry (default off)");
    object_class_property_add_bool(oc, "dw-i2c", sony_a7m4_get_dw_i2c,
                                   sony_a7m4_set_dw_i2c);
    object_class_property_set_description(oc, "dw-i2c",
                                          "[model] a7m4: DesignWare I2C controllers i2c0/i2c1 at "
                                          "0xF1012000/0xF1013000, SPI 216/217 (default: off)");
    object_class_property_add_bool(oc, "dw-i2c-probe", sony_a7m4_get_dw_i2c_probe,
                                   sony_a7m4_set_dw_i2c_probe);
    object_class_property_set_description(oc, "dw-i2c-probe",
                                          "[diagnostic] a7m4: log-and-NACK slaves on every address "
                                          "of i2c0/i2c1 (needs dw-i2c=on; default: off)");
    object_class_property_add_str(oc, "jog", sony_a7m4_get_jog, sony_a7m4_set_jog);
    object_class_property_set_description(oc, "jog",
                                          "runtime (qom-set): '<ch> <delta>' adds to the AP pbl_tpu "
                                          "counter 0xF100B014 + ch * 0x1000 (ch 4 = rear dial [I])");
    object_class_property_add_bool(oc, "sdio-host", sony_a7m4_get_sdio_host,
                                   sony_a7m4_set_sdio_host);
    object_class_property_set_description(oc, "sdio-host",
                                          "[model] a7m4: Broadcom BCM4339 SDIO Wi-Fi + SDHCI "
                                          "at 0xF10D8000, SPI 178 (default: off)");
    object_class_property_add_bool(oc, "sd-slots", sony_a7m4_get_sd_slots,
                                   sony_a7m4_set_sd_slots);
    object_class_property_set_description(oc, "sd-slots",
                                          "[model] a7m4: dual UHS-I/SSR SD slots (mmc0 0xF10D2000 "
                                          "IF_SD index=1, mmc1 0xF10D4000 IF_SD index=2) + SCU "
                                          "0xF1388F44 card detect (default: off)");
    object_class_property_add_bool(oc, "pcie-m0", sony_a7m4_get_pcie_m0,
                                   sony_a7m4_set_pcie_m0);
    object_class_property_set_description(oc, "pcie-m0",
                                          "[model] a7m4: DesignWare PCIe RC + MSI for CFexpress "
                                          "Type A (0xF6800000, SPI 0xA8, bus=pcie-m0; default: off)");
    object_class_property_add_bool(oc, "pcie-n", sony_a7m4_get_pcie_n,
                                   sony_a7m4_set_pcie_n);
    object_class_property_set_description(oc, "pcie-n",
                                          "[model] a7m4: DesignWare PCIe RC pcie_n "
                                          "(0xF6400000, SPI 0xAE, bus=pcie-n; default: off)");
}

static void sony_a7m4_machine_instance_init(Object *obj)
{
    a7m4_ap_machine = true;
    a7m4_pl330_abort_line = true;
    a7m4_gpio_absent_fault = true;
    a7m4_scu_seed = true;
    a7m4_scu_size_2k = true;
    a7m4_gic_live_targets = true;
    a7m4_pcie_iatu_unrolled = true;
    a7m4_pcie_rc_caps_live = true;
    a7m4_pcie_ep_caps_live = true;
    a7m4_pcie_phy_size_256k = true;
}

static const TypeInfo sony_a7m4_machine_type = {
    .name          = MACHINE_TYPE_NAME("sony-a7m4"),
    .parent        = MACHINE_TYPE_NAME("sony-a6700"),
    .instance_init = sony_a7m4_machine_instance_init,
    .class_init    = sony_a7m4_machine_class_init,
};

static void sony_a7m4_machine_register(void)
{
    type_register_static(&a7m4_i2c_probe_info);
    type_register_static(&a7m4_pcie_type);
    type_register_static(&a7m4_wdt_type);
    type_register_static(&a7m4_spacc_type);
    type_register_static(&sony_a7m4_machine_type);
}

type_init(sony_a7m4_machine_register)
