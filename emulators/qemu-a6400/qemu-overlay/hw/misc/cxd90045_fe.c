/*
 * Sony CXD90045 Opt-In Front-End Capture & Timing Cluster
 *
 * Models the still-capture / movie-codec-hle front-end peripheral group:
 *   - MMIO 0: 0xFC01F000 (0x1000) FEINTC (GIC IRQ 136)
 *   - MMIO 1: 0xFC0AD000 (0x1000) ofmt0Block Vcount/status stub
 *   - MMIO 2: 0xFC01D000 (0x1000) Front-End DMAC (5 channels -> FEINTC bits 4..7,14)
 *   - MMIO 3: 0xFC098900 (0x0100) FE IRQ Bank 0 (FEINTC bit 21)
 *   - MMIO 4: 0xFC02BC00 (0x0100) FE IRQ Bank 1 (FEINTC bit 22)
 *   - MMIO 5: 0xFC0A0000 (0x0100) FE Image INTC (FEINTC bits 23, 24)
 *   - MMIO 6: 0xF3020500 (0x0B00) FOPD (GIC IRQs 70..72)
 *   - MMIO 7..10: 0xFC0A1100 (drv0), 0xFC0A1400 (rcv0), 0xFC0A1900 (lnk0),
 *                 0xFC099100 (zpd), 0x0100 each
 *
 * Copyright (c) 2026
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/address-spaces.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "hw/misc/cxd90045_fe.h"
#include "migration/vmstate.h"
#include "qapi/visitor.h"
#include "qemu/log.h"
#include "qemu/timer.h"

OBJECT_DECLARE_SIMPLE_TYPE(Cxd90045FeState, CXD90045_FE)

#define FE_DMAC_CHANS 5u
#define FE_FOPD_CHANS 3u
#define FE_SGC_COUNT  4u

#define FE_P2S1_BASE            0xFC088000ULL
#define FE_P2S_DATA_START       0x340u
#define FE_P2S_DATA_WORDS       0x100u
#define FE_SGC1_BASE            0xF3120000ULL
#define FE_SGC1_CLOCK_HZ        36000000ULL
#define FE_IMX284_WIN16_9_MAX_V 3445u
#define FE_IMX284_FULLGATE_V    4000u

static const unsigned fe_dmac_bits[FE_DMAC_CHANS] = { 4, 5, 6, 7, 14 };
static const unsigned fe_bank_bits[2] = { 21, 22 };
static const char *const fe_sgc_names[FE_SGC_COUNT] = {
    "drv0", "rcv0", "lnk0", "zpd",
};

typedef struct Cxd90045FeState Cxd90045FeState;

typedef struct FeChArg {
    Cxd90045FeState *parent;
    unsigned idx;
} FeChArg;

struct Cxd90045FeState {
    SysBusDevice parent_obj;

    MemoryRegion fe_intc_mr;
    MemoryRegion ofmt0_mr;
    MemoryRegion fe_dmac_mr;
    MemoryRegion fe_bank_mr[2];
    MemoryRegion fe_img_mr;
    MemoryRegion fopd_mr;
    MemoryRegion fe_sgc_mr[FE_SGC_COUNT];

    qemu_irq fe_gic_irq;
    qemu_irq fopd_irq[FE_FOPD_CHANS];

    /* FEINTC */
    uint32_t int_en;
    uint32_t int_pending;
    uint32_t intc_regs[0x200 >> 2];

    /* ofmt0Block */
    uint32_t ofmt0_regs[0x1000 >> 2];
    uint32_t ofmt0_vcount;

    /* FE-DMAC */
    uint32_t dmac_regs[0x100 >> 2];
    QEMUTimer *dmac_timer[FE_DMAC_CHANS];
    FeChArg dmac_arg[FE_DMAC_CHANS];
    uint32_t dmac_src[FE_DMAC_CHANS];
    uint32_t dmac_dst[FE_DMAC_CHANS];
    uint32_t dmac_cfg[FE_DMAC_CHANS];
    uint32_t dmac_ctrl[FE_DMAC_CHANS];

    /* FE IRQ banks (0: bit 21, 1: bit 22) */
    uint32_t bank_status[2];
    uint32_t bank_mask[2];
    uint32_t bank_regs[2][0x100 >> 2];

    /* FE Image INTC */
    QEMUTimer *img_kick_timer;
    uint32_t img_st[3];
    uint32_t img_en[3];
    uint32_t img_regs[0x100 >> 2];

    /* FOPD */
    QEMUTimer *fopd_timer[FE_FOPD_CHANS];
    FeChArg fopd_arg[FE_FOPD_CHANS];
    uint32_t fopd_status[FE_FOPD_CHANS];
    uint32_t fopd_en[FE_FOPD_CHANS];
    uint8_t fopd_phase[FE_FOPD_CHANS];
    uint32_t fopd_regs[0xB00 >> 2];

    /* FE-SGCs */
    QEMUTimer *sgc_timer[FE_SGC_COUNT];
    FeChArg sgc_arg[FE_SGC_COUNT];
    uint32_t sgc_regs[FE_SGC_COUNT][0x100 >> 2];
    uint32_t sgc_kicks[FE_SGC_COUNT];

    /* IMX284 P2S1 & Sgc1 timing / CAMOUT_V state */
    uint8_t imx_reg0000;
    uint8_t imx_reg0001;
    uint8_t imx_reg00b3;
    bool imx_reg0000_valid;
    bool imx_reg0001_valid;
    uint8_t imx_y_start_mask;
    uint8_t imx_y_size_mask;
    uint16_t imx_y_start;
    uint16_t imx_y_size;
    uint32_t p2s_frames;
    uint32_t sgc1_hmax;
    uint32_t sgc1_vmax;
    uint32_t fe_v_lines;
    uint32_t fe_hmax;
    uint32_t fe_vmax;
    bool lost_camout_v;
    uint32_t lost_camout_v_count;
};

static void fe_intc_update(Cxd90045FeState *s)
{
    qemu_set_irq(s->fe_gic_irq, (s->int_pending & s->int_en) != 0);
}

static void fe_intc_set_bit(Cxd90045FeState *s, unsigned bit, int level)
{
    if (bit >= 32u) {
        return;
    }
    if (level) {
        s->int_pending |= (1u << bit);
    } else {
        s->int_pending &= ~(1u << bit);
    }
    fe_intc_update(s);
}

static void fe_sync_p2s1_imx284(Cxd90045FeState *s)
{
    uint32_t words[FE_P2S_DATA_WORDS];
    uint8_t raw[FE_P2S_DATA_WORDS];
    unsigned pos = 0;
    unsigned writes = 0;

    if (address_space_read(&address_space_memory,
                           FE_P2S1_BASE + FE_P2S_DATA_START,
                           MEMTXATTRS_UNSPECIFIED,
                           words, sizeof(words)) != MEMTX_OK) {
        return;
    }
    for (unsigned i = 0; i < FE_P2S_DATA_WORDS; i++) {
        raw[i] = (uint8_t)(words[i] & 0xffu);
    }
    if (raw[0] != 0x81u) {
        return;
    }
    while (pos < FE_P2S_DATA_WORDS) {
        uint8_t sync = raw[pos];
        if (sync == 0x00u) {
            break;
        }
        if (sync != 0x81u || pos + 2u > FE_P2S_DATA_WORDS) {
            return;
        }
        uint8_t len = raw[pos + 1u];
        if (len < 4u || pos + 2u + len > FE_P2S_DATA_WORDS) {
            return;
        }
        uint8_t chip = raw[pos + 2u];
        uint16_t reg = ((uint16_t)raw[pos + 3u] << 8) | raw[pos + 4u];
        unsigned klen = len - 3u;
        if (chip == 0x81u) {
            for (unsigned k = 0; k < klen; k++) {
                uint16_t r = reg + (uint16_t)k;
                uint8_t val = raw[pos + 5u + k];
                writes++;
                switch (r) {
                case 0x0000:
                    s->imx_reg0000 = val;
                    s->imx_reg0000_valid = true;
                    break;
                case 0x0001:
                    s->imx_reg0001 = val;
                    s->imx_reg0001_valid = true;
                    break;
                case 0x000A:
                    s->imx_y_start = (s->imx_y_start & 0xFF00u) | val;
                    s->imx_y_start_mask |= 1u;
                    break;
                case 0x000B:
                    s->imx_y_start = (s->imx_y_start & 0x00FFu) |
                                     ((uint16_t)val << 8);
                    s->imx_y_start_mask |= 2u;
                    break;
                case 0x000C:
                    s->imx_y_size = (s->imx_y_size & 0xFF00u) | val;
                    s->imx_y_size_mask |= 1u;
                    break;
                case 0x000D:
                    s->imx_y_size = (s->imx_y_size & 0x00FFu) |
                                     ((uint16_t)val << 8);
                    s->imx_y_size_mask |= 2u;
                    break;
                case 0x00B3:
                    s->imx_reg00b3 = val;
                    break;
                default:
                    break;
                }
            }
        }
        pos += 2u + len;
    }
    if (writes > 0) {
        s->p2s_frames++;
    }
}

static void fe_sync_sgc1_timing(Cxd90045FeState *s)
{
    uint32_t vh = 0;

    if (address_space_read(&address_space_memory, FE_SGC1_BASE + 0x220u,
                           MEMTXATTRS_UNSPECIFIED, &vh, sizeof(vh)) != MEMTX_OK) {
        return;
    }
    if (vh != 0) {
        s->sgc1_hmax = (vh & 0x3fffu) + 1u;
        s->sgc1_vmax = ((vh >> 16) & 0x3fffu) + 1u;
    } else {
        s->sgc1_hmax = 0;
        s->sgc1_vmax = 0;
    }
}

static bool fe_check_camout_v(Cxd90045FeState *s)
{
    const char *mismatch = NULL;

    fe_sync_sgc1_timing(s);

    if (s->imx_reg0001_valid && s->fe_v_lines > 0) {
        if (s->imx_reg0001 == 0x41u) {
            if (s->fe_v_lines > FE_IMX284_WIN16_9_MAX_V) {
                mismatch = "16:9 window (reg 0x0001=0x41) FE max V > 3445";
            }
        } else if (s->imx_reg0001 == 0x40u) {
            if (s->fe_v_lines > FE_IMX284_WIN16_9_MAX_V &&
                (s->imx_y_size_mask != 3u ||
                 s->imx_y_size < FE_IMX284_FULLGATE_V ||
                 s->fe_v_lines > s->imx_y_size)) {
                mismatch = "full-gate 3:2 (reg 0x0001=0x40) Y_SIZE < FE V";
            }
        }
    }

    if (!mismatch && s->fe_hmax > 0 && s->fe_vmax > 0 &&
        s->sgc1_hmax > 0 && s->sgc1_vmax > 0) {
        uint64_t fe_ns = DIV_ROUND_UP((uint64_t)s->fe_hmax * s->fe_vmax *
                                      NANOSECONDS_PER_SECOND,
                                      FE_SGC1_CLOCK_HZ);
        uint64_t sgc_ns = DIV_ROUND_UP((uint64_t)s->sgc1_hmax * s->sgc1_vmax *
                                       NANOSECONDS_PER_SECOND,
                                       FE_SGC1_CLOCK_HZ);
        uint64_t diff = (fe_ns > sgc_ns) ? (fe_ns - sgc_ns) : (sgc_ns - fe_ns);
        if (diff > fe_ns / 100u) {
            mismatch = "frame-period mismatch";
        }
    }

    if (mismatch) {
        s->lost_camout_v = true;
        s->lost_camout_v_count++;
        qemu_log_mask(LOG_GUEST_ERROR,
                      "cxd90045.fe: Lost CAMOUT_V (%s: reg0000=0x%02x "
                      "reg0001=0x%02x y_start=%u y_size=%u fe_v=%u "
                      "sgc1=(%u,%u) fe=(%u,%u))\n",
                      mismatch, s->imx_reg0000, s->imx_reg0001,
                      s->imx_y_start, s->imx_y_size, s->fe_v_lines,
                      s->sgc1_hmax, s->sgc1_vmax, s->fe_hmax, s->fe_vmax);
        return false;
    }

    s->lost_camout_v = false;
    return true;
}

static void fe_on_p2s1_irq(void *opaque, int n, int level)
{
    Cxd90045FeState *s = opaque;

    (void)n;
    if (level) {
        fe_sync_p2s1_imx284(s);
    }
    qemu_log_mask(LOG_UNIMP, "cxd90045.fe-intc: p2s1_irq level=%d en=0x%08x\n",
                  level, s->int_en);
    fe_intc_set_bit(s, 18, level);
}

static uint64_t fe_intc_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045FeState *s = opaque;

    (void)size;
    if (off == 0x010) {
        return s->int_en;
    }
    if (off == 0x018) {
        return s->int_pending & s->int_en;
    }
    if (off == 0xF00) {
        uint32_t active = s->int_pending & s->int_en;
        uint32_t ret = 0xFFFFFFFFu;
        if (active) {
            unsigned bit = ctz32(active);
            if ((0x100u + bit * 4u) < 0x200u) {
                ret = s->intc_regs[(0x100u + bit * 4u) >> 2] & 0xFu;
            }
        }
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.fe-intc: rd +0xF00 active=0x%08x -> 0x%x\n",
                      active, ret);
        return ret;
    }
    if (off < 0x200) {
        return s->intc_regs[off >> 2];
    }
    return 0;
}

static void fe_intc_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045FeState *s = opaque;
    uint32_t v = (uint32_t)val;

    (void)size;
    if (off == 0x010) {
        s->int_en |= v;
        fe_intc_update(s);
    } else if (off == 0x014) {
        s->int_en &= ~v;
        fe_intc_update(s);
    } else if (off == 0x01C) {
        s->int_pending &= ~v;
        fe_intc_update(s);
    } else if (off == 0xF00) {
        fe_intc_update(s);
    } else if (off < 0x200) {
        s->intc_regs[off >> 2] = v;
    }
}

static const MemoryRegionOps fe_intc_ops = {
    .read = fe_intc_read,
    .write = fe_intc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

/*
 * Opt-in HLE stub for ofmt0Block Vcount/status bank at 0xFC0AD000.
 * Reads of +0x618 return advancing Vcount > 2 so Release ofmt0Block exits.
 */
static uint64_t ofmt0_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045FeState *s = opaque;

    (void)size;
    if (off == 0x618) {
        return (s->ofmt0_vcount++ % 1000u) + 3u;
    }
    if (off < 0x1000) {
        return s->ofmt0_regs[off >> 2];
    }
    return 0;
}

static void ofmt0_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045FeState *s = opaque;
    uint32_t v = (uint32_t)val;

    (void)size;
    if (off == 0x610 && (v & 1u)) {
        v &= ~1u;
    }
    if (off == 0x614 && (v & 1u)) {
        s->ofmt0_vcount = 4;
    }
    if (off < 0x1000) {
        s->ofmt0_regs[off >> 2] = v;
    }
}

static const MemoryRegionOps ofmt0_ops = {
    .read = ofmt0_read,
    .write = ofmt0_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static bool fe_dmac_is_fe_local(uint32_t pa, uint32_t len)
{
    return len > 0 && len <= 0x00100000u &&
           pa >= 0x01000000u && pa <= 0x01200000u - len;
}

static bool fe_dmac_addr_ok(uint32_t pa, uint32_t len)
{
    if (pa == 0 || len == 0 || len > (4u * 1024u * 1024u)) {
        return false;
    }
    if (pa >= 0x04000000u && pa <= 0x40000000u - len) {
        return true;
    }
    if (pa >= 0x80000000u && pa <= 0xBF800000u - len) {
        return true;
    }
    return false;
}

static void fe_dmac_done_cb(void *opaque)
{
    FeChArg *c = opaque;

    fe_intc_set_bit(c->parent, fe_dmac_bits[c->idx], 1);
}

static uint64_t fe_dmac_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045FeState *s = opaque;

    (void)size;
    if (off >= 0x10 && off < 0x60) {
        unsigned ch = (off - 0x10) >> 4;
        unsigned reg = off & 0xFu;
        if (reg == 0x00) {
            return s->dmac_ctrl[ch];
        } else if (reg == 0x04) {
            return s->dmac_cfg[ch];
        } else if (reg == 0x08) {
            return s->dmac_src[ch];
        } else if (reg == 0x0C) {
            return s->dmac_dst[ch];
        }
    }
    if (off < 0x100) {
        return s->dmac_regs[off >> 2];
    }
    return 0;
}

static void fe_dmac_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045FeState *s = opaque;
    uint32_t v = (uint32_t)val;

    (void)size;
    if (off >= 0x10 && off < 0x60) {
        unsigned ch = (off - 0x10) >> 4;
        unsigned reg = off & 0xFu;
        if (reg == 0x00) {
            if (v & 0x80000000u) {
                uint32_t bytes = ((v & 0xFFFFFu) + 1u) * 4u;
                uint32_t src = s->dmac_src[ch];
                uint32_t dst = s->dmac_dst[ch];
                qemu_log_mask(LOG_UNIMP,
                              "cxd90045.fe-dmac: ch=%u src=0x%08x dst=0x%08x "
                              "bytes=0x%x cfg=0x%08x\n",
                              ch, src, dst, bytes, s->dmac_cfg[ch]);
                if (fe_dmac_is_fe_local(src, bytes) &&
                    fe_dmac_is_fe_local(dst, bytes)) {
                    /*
                     * FE-local SRAM clear/copy (0x01000000..0x011FFFFF maps to
                     * Front-End local bus 0xFC000000..0xFC1FFFFF, e.g. av-cam
                     * boot ch=2 zero-fill 0x01017fd0 -> 0x01010000).
                     */
                    s->dmac_ctrl[ch] = v & ~0x80070000u;
                    if (s->dmac_cfg[ch] & 0x00180000u) {
                        timer_mod(s->dmac_timer[ch],
                                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                                  100 * SCALE_US);
                    }
                    return;
                }
                if (!fe_dmac_addr_ok(src, bytes) ||
                    !fe_dmac_addr_ok(dst, bytes)) {
                    qemu_log_mask(LOG_GUEST_ERROR,
                                  "cxd90045.fe-dmac: rejected ch=%u "
                                  "src=0x%08x dst=0x%08x bytes=0x%x\n",
                                  ch, src, dst, bytes);
                    s->dmac_ctrl[ch] = v & ~0x80000000u;
                    return;
                }
                uint8_t buf[4096];
                uint32_t rem = bytes;
                uint32_t pos = 0;
                while (rem > 0) {
                    uint32_t chunk = rem > sizeof(buf) ? sizeof(buf) : rem;
                    MemTxResult r1 = address_space_read(
                        &address_space_memory, src + pos,
                        MEMTXATTRS_UNSPECIFIED, buf, chunk);
                    MemTxResult r2 = (r1 == MEMTX_OK) ? address_space_write(
                        &address_space_memory, dst + pos,
                        MEMTXATTRS_UNSPECIFIED, buf, chunk) : r1;
                    if (r1 != MEMTX_OK || r2 != MEMTX_OK) {
                        qemu_log_mask(LOG_GUEST_ERROR,
                                      "cxd90045.fe-dmac: bus error ch=%u "
                                      "pos=0x%x r1=%d r2=%d\n",
                                      ch, pos, r1, r2);
                        s->dmac_ctrl[ch] = v & ~0x80000000u;
                        return;
                    }
                    pos += chunk;
                    rem -= chunk;
                }
                s->dmac_ctrl[ch] = v & ~0x80070000u;
                if (s->dmac_cfg[ch] & 0x00180000u) {
                    timer_mod(s->dmac_timer[ch],
                              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                              100 * SCALE_US);
                }
            } else {
                s->dmac_ctrl[ch] = v;
            }
        } else if (reg == 0x04) {
            s->dmac_cfg[ch] = v;
            if (v == 0) {
                timer_del(s->dmac_timer[ch]);
                fe_intc_set_bit(s, fe_dmac_bits[ch], 0);
            }
        } else if (reg == 0x08) {
            s->dmac_src[ch] = v;
        } else if (reg == 0x0C) {
            s->dmac_dst[ch] = v;
        }
        return;
    }
    if (off < 0x100) {
        s->dmac_regs[off >> 2] = v;
    }
}

static const MemoryRegionOps fe_dmac_ops = {
    .read = fe_dmac_read,
    .write = fe_dmac_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static uint64_t fe_bank_read(Cxd90045FeState *s, unsigned b, hwaddr off)
{
    if (off == 0x04) {
        return s->bank_status[b];
    }
    if (off == 0x08) {
        return s->bank_mask[b];
    }
    if (off < 0x100) {
        return s->bank_regs[b][off >> 2];
    }
    return 0;
}

static void fe_bank_write(Cxd90045FeState *s, unsigned b, hwaddr off, uint32_t v)
{
    if (off == 0x04) {
        s->bank_status[b] &= ~v;
        fe_intc_set_bit(s, fe_bank_bits[b],
                        (s->bank_status[b] & s->bank_mask[b]) != 0);
    } else if (off == 0x08) {
        s->bank_mask[b] = v;
        fe_intc_set_bit(s, fe_bank_bits[b],
                        (s->bank_status[b] & s->bank_mask[b]) != 0);
    } else if (off < 0x100) {
        s->bank_regs[b][off >> 2] = v;
    }
}

static uint64_t fe_bank0_read(void *opaque, hwaddr off, unsigned size)
{
    (void)size;
    return fe_bank_read(opaque, 0, off);
}

static void fe_bank0_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    (void)size;
    fe_bank_write(opaque, 0, off, (uint32_t)val);
}

static uint64_t fe_bank1_read(void *opaque, hwaddr off, unsigned size)
{
    (void)size;
    return fe_bank_read(opaque, 1, off);
}

static void fe_bank1_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    (void)size;
    fe_bank_write(opaque, 1, off, (uint32_t)val);
}

static const MemoryRegionOps fe_bank_ops[2] = {
    {
        .read = fe_bank0_read,
        .write = fe_bank0_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.min_access_size = 4,
        .valid.max_access_size = 4,
    },
    {
        .read = fe_bank1_read,
        .write = fe_bank1_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.min_access_size = 4,
        .valid.max_access_size = 4,
    },
};

static void fe_img_intc_update(Cxd90045FeState *s)
{
    fe_intc_set_bit(s, 23,
                    ((s->img_st[0] & s->img_en[0]) |
                     (s->img_st[2] & s->img_en[2])) != 0);
    fe_intc_set_bit(s, 24, (s->img_st[1] & s->img_en[1]) != 0);
}

/*
 * Opt-in HLE stub for the Front-End Image INTC (0xFC0A0000): timer-driven
 * completion latches enabled status bits (img_st |= img_en) so capture/movie
 * flows advance without full sensor timing hardware.
 */
static void fe_img_intc_fire(Cxd90045FeState *s, const char *src)
{
    if (s->img_en[0] == 0 && s->img_en[2] == 0) {
        return;
    }
    s->img_st[0] |= s->img_en[0];
    s->img_st[2] |= s->img_en[2];
    qemu_log_mask(LOG_UNIMP,
                  "cxd90045.fe-img-intc: %s en=[0x%08x, 0x%08x, 0x%08x]\n",
                  src, s->img_en[0], s->img_en[1], s->img_en[2]);
    fe_img_intc_update(s);
}

static void fe_img_intc_timer_cb(void *opaque)
{
    Cxd90045FeState *s = opaque;

    if (!fe_check_camout_v(s)) {
        return;
    }
    fe_img_intc_fire(s, "timer");
}

static uint64_t fe_img_intc_read(void *opaque, hwaddr offset, unsigned size)
{
    Cxd90045FeState *s = opaque;

    (void)size;
    switch (offset) {
    case 0x10:
    case 0x14:
        return s->img_st[0];
    case 0x18:
        return s->img_en[0];
    case 0x1C:
    case 0x20:
        return s->img_st[1];
    case 0x24:
        return s->img_en[1];
    case 0x28:
    case 0x2C:
        return s->img_st[2];
    case 0x30:
        return s->img_en[2];
    default:
        return (offset < 0x100) ? s->img_regs[offset >> 2] : 0;
    }
}

static void fe_img_intc_write(void *opaque, hwaddr offset, uint64_t value,
                              unsigned size)
{
    Cxd90045FeState *s = opaque;
    uint32_t v = (uint32_t)value;

    (void)size;
    switch (offset) {
    case 0x14:
        s->img_st[0] &= ~v;
        fe_img_intc_update(s);
        break;
    case 0x18: {
        uint32_t old = s->img_en[0];
        s->img_en[0] = v;
        fe_img_intc_update(s);
        if ((v & ~old) != 0) {
            timer_mod(s->img_kick_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * SCALE_MS);
        }
        break;
    }
    case 0x20:
        s->img_st[1] &= ~v;
        fe_img_intc_update(s);
        break;
    case 0x24:
        s->img_en[1] = v;
        fe_img_intc_update(s);
        break;
    case 0x2C:
        s->img_st[2] &= ~v;
        fe_img_intc_update(s);
        break;
    case 0x30: {
        uint32_t old = s->img_en[2];
        s->img_en[2] = v;
        fe_img_intc_update(s);
        if ((v & ~old) != 0) {
            timer_mod(s->img_kick_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5 * SCALE_MS);
        }
        break;
    }
    default:
        if (offset < 0x100) {
            s->img_regs[offset >> 2] = v;
        }
        break;
    }
    if (offset == 0x18 || offset == 0x30) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.fe-img-intc: wr +0x%02" HWADDR_PRIx " = 0x%08x "
                      "(en=[0x%08x,0x%08x,0x%08x])\n",
                      offset, v, s->img_en[0], s->img_en[1], s->img_en[2]);
    }
}

static const MemoryRegionOps fe_img_intc_ops = {
    .read = fe_img_intc_read,
    .write = fe_img_intc_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void fopd_update_irq(Cxd90045FeState *s, unsigned ch)
{
    if (ch < FE_FOPD_CHANS && s->fopd_irq[ch]) {
        qemu_set_irq(s->fopd_irq[ch],
                     (s->fopd_status[ch] & s->fopd_en[ch]) != 0);
    }
}

static void fopd_done_cb(void *opaque)
{
    FeChArg *c = opaque;
    Cxd90045FeState *s = c->parent;
    unsigned ch = c->idx;
    hwaddr trig_off = 0x1Cu + ch * 0x40u;

    if (s->fopd_phase[ch] == 0) {
        s->fopd_status[ch] |= 0x10000000u; /* SOF */
        s->fopd_phase[ch] = 1;
        fopd_update_irq(s, ch);
        timer_mod(s->fopd_timer[ch],
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500 * SCALE_US);
        return;
    }

    s->fopd_regs[trig_off >> 2] &= ~1u;
    s->fopd_status[ch] |= 0x20000000u; /* EOF/DONE */
    s->fopd_phase[ch] = 0;
    qemu_log_mask(LOG_UNIMP, "cxd90045.fopd: done ch=%u st=0x%08x en=0x%08x\n",
                  ch, s->fopd_status[ch], s->fopd_en[ch]);
    fopd_update_irq(s, ch);
}

static uint64_t fopd_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045FeState *s = opaque;

    (void)size;
    if (off == 0x250 || off == 0x260 || off == 0x270) {
        return s->fopd_status[(off - 0x250) >> 4];
    }
    if (off == 0x258 || off == 0x268 || off == 0x278) {
        return s->fopd_en[(off - 0x258) >> 4];
    }
    if (off == 0x110) {
        return s->fopd_regs[off >> 2] & ~0x10000u;
    }
    if (off < 0xB00) {
        return s->fopd_regs[off >> 2];
    }
    return 0;
}

static void fopd_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045FeState *s = opaque;
    uint32_t v = (uint32_t)val;

    (void)size;
    if (off == 0x254 || off == 0x264 || off == 0x274) {
        unsigned ch = (off - 0x254) >> 4;
        qemu_log_mask(LOG_UNIMP, "cxd90045.fopd: clr ch=%u val=0x%08x\n", ch, v);
        s->fopd_status[ch] &= ~v;
        fopd_update_irq(s, ch);
        return;
    }
    if (off < 0xB00) {
        s->fopd_regs[off >> 2] = v;
    }
    if (off == 0x1C || off == 0x5C || off == 0x9C) {
        unsigned ch = (off - 0x1C) / 0x40u;
        if (v & 1u) {
            hwaddr ch_base = ch * 0x10u;
            qemu_log_mask(LOG_UNIMP,
                          "cxd90045.fopd: kick ch=%u off=0x%02" HWADDR_PRIx
                          " val=0x%08x regs=[%08x %08x %08x %08x %08x %08x %08x %08x]\n",
                          ch, off, v,
                          s->fopd_regs[ch_base + 0], s->fopd_regs[ch_base + 1],
                          s->fopd_regs[ch_base + 2], s->fopd_regs[ch_base + 3],
                          s->fopd_regs[ch_base + 4], s->fopd_regs[ch_base + 5],
                          s->fopd_regs[ch_base + 6], s->fopd_regs[ch_base + 7]);
            s->fopd_phase[ch] = 0;
            timer_mod(s->fopd_timer[ch],
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500 * SCALE_US);
        } else {
            timer_del(s->fopd_timer[ch]);
            s->fopd_phase[ch] = 0;
        }
        return;
    }
    if (off == 0x258 || off == 0x268 || off == 0x278) {
        unsigned ch = (off - 0x258) >> 4;
        qemu_log_mask(LOG_UNIMP, "cxd90045.fopd: en ch=%u val=0x%08x\n", ch, v);
        s->fopd_en[ch] = v;
        fopd_update_irq(s, ch);
        return;
    }
    if (off >= 0x800) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.fopd: hi wr +0x%03" HWADDR_PRIx " = 0x%08x\n",
                      off, v);
    }
}

static const MemoryRegionOps fopd_ops = {
    .read = fopd_read,
    .write = fopd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 4,
    .valid.max_access_size = 4,
};

static void fe_sgc_done_cb(void *opaque)
{
    FeChArg *c = opaque;
    Cxd90045FeState *s = c->parent;
    unsigned idx = c->idx;

    s->sgc_regs[idx][0x10 >> 2] &= ~1u;
    s->sgc_regs[idx][0x18 >> 2] = 0x00800080u;
    s->sgc_regs[idx][0x20 >> 2] = 0x00800080u;
    qemu_log_mask(LOG_UNIMP, "cxd90045.fe-%s: done #%u\n",
                  fe_sgc_names[idx], s->sgc_kicks[idx]);
}

static uint64_t fe_sgc_read_idx(Cxd90045FeState *s, unsigned idx, hwaddr off)
{
    if (off < 0x100) {
        return s->sgc_regs[idx][off >> 2];
    }
    return 0;
}

static void fe_sgc_write_idx(Cxd90045FeState *s, unsigned idx, hwaddr off,
                             uint32_t v)
{
    if (off < 0x100) {
        s->sgc_regs[idx][off >> 2] = v;
    }
    if (off == 0x10) {
        if (v & 1u) {
            s->sgc_kicks[idx]++;
            qemu_log_mask(LOG_UNIMP, "cxd90045.fe-%s: kick #%u val=0x%08x\n",
                          fe_sgc_names[idx], s->sgc_kicks[idx], v);
            timer_mod(s->sgc_timer[idx],
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2 * SCALE_MS);
        } else {
            timer_del(s->sgc_timer[idx]);
        }
    }
}

#define DEFINE_FE_SGC_OPS(IDX)                                          \
    static uint64_t fe_sgc##IDX##_read(void *opaque, hwaddr off,        \
                                       unsigned size)                   \
    {                                                                   \
        (void)size;                                                     \
        return fe_sgc_read_idx(opaque, IDX, off);                       \
    }                                                                   \
    static void fe_sgc##IDX##_write(void *opaque, hwaddr off,           \
                                    uint64_t val, unsigned size)        \
    {                                                                   \
        (void)size;                                                     \
        fe_sgc_write_idx(opaque, IDX, off, (uint32_t)val);              \
    }

DEFINE_FE_SGC_OPS(0)
DEFINE_FE_SGC_OPS(1)
DEFINE_FE_SGC_OPS(2)
DEFINE_FE_SGC_OPS(3)

static const MemoryRegionOps fe_sgc_ops[FE_SGC_COUNT] = {
    {
        .read = fe_sgc0_read, .write = fe_sgc0_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.min_access_size = 1, .valid.max_access_size = 4,
        .impl.min_access_size = 4, .impl.max_access_size = 4,
    },
    {
        .read = fe_sgc1_read, .write = fe_sgc1_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.min_access_size = 1, .valid.max_access_size = 4,
        .impl.min_access_size = 4, .impl.max_access_size = 4,
    },
    {
        .read = fe_sgc2_read, .write = fe_sgc2_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.min_access_size = 1, .valid.max_access_size = 4,
        .impl.min_access_size = 4, .impl.max_access_size = 4,
    },
    {
        .read = fe_sgc3_read, .write = fe_sgc3_write,
        .endianness = DEVICE_LITTLE_ENDIAN,
        .valid.min_access_size = 1, .valid.max_access_size = 4,
        .impl.min_access_size = 4, .impl.max_access_size = 4,
    },
};

void cxd90045_fe_kick_irq_banks(DeviceState *dev)
{
    if (!dev) {
        return;
    }
    Cxd90045FeState *s = CXD90045_FE(dev);

    if (!fe_check_camout_v(s)) {
        return;
    }

    for (unsigned b = 0; b < 2; b++) {
        if (s->bank_mask[b] != 0) {
            s->bank_status[b] |= s->bank_mask[b];
            fe_intc_set_bit(s, fe_bank_bits[b], 1);
        }
    }
    fe_img_intc_fire(s, "read_start");
}

static void fe_on_frame_gpio(void *opaque, int n, int level)
{
    (void)n;
    if (level) {
        cxd90045_fe_kick_irq_banks(opaque);
    }
}

static void cxd90045_fe_reset(DeviceState *dev)
{
    Cxd90045FeState *s = CXD90045_FE(dev);

    s->int_en = 0;
    s->int_pending = 0;
    memset(s->intc_regs, 0, sizeof(s->intc_regs));
    fe_intc_update(s);

    memset(s->ofmt0_regs, 0, sizeof(s->ofmt0_regs));
    s->ofmt0_vcount = 3;

    for (unsigned ch = 0; ch < FE_DMAC_CHANS; ch++) {
        timer_del(s->dmac_timer[ch]);
    }
    memset(s->dmac_regs, 0, sizeof(s->dmac_regs));
    memset(s->dmac_src, 0, sizeof(s->dmac_src));
    memset(s->dmac_dst, 0, sizeof(s->dmac_dst));
    memset(s->dmac_cfg, 0, sizeof(s->dmac_cfg));
    memset(s->dmac_ctrl, 0, sizeof(s->dmac_ctrl));

    for (unsigned b = 0; b < 2; b++) {
        s->bank_status[b] = 0;
        s->bank_mask[b] = 0;
        memset(s->bank_regs[b], 0, sizeof(s->bank_regs[b]));
    }

    timer_del(s->img_kick_timer);
    memset(s->img_st, 0, sizeof(s->img_st));
    memset(s->img_en, 0, sizeof(s->img_en));
    memset(s->img_regs, 0, sizeof(s->img_regs));

    for (unsigned ch = 0; ch < FE_FOPD_CHANS; ch++) {
        timer_del(s->fopd_timer[ch]);
        s->fopd_status[ch] = 0;
        s->fopd_en[ch] = 0;
        s->fopd_phase[ch] = 0;
        fopd_update_irq(s, ch);
    }
    memset(s->fopd_regs, 0, sizeof(s->fopd_regs));

    for (unsigned i = 0; i < FE_SGC_COUNT; i++) {
        timer_del(s->sgc_timer[i]);
        memset(s->sgc_regs[i], 0, sizeof(s->sgc_regs[i]));
        s->sgc_kicks[i] = 0;
    }

    s->imx_reg0000 = 0;
    s->imx_reg0001 = 0;
    s->imx_reg00b3 = 0;
    s->imx_reg0000_valid = false;
    s->imx_reg0001_valid = false;
    s->imx_y_start_mask = 0;
    s->imx_y_size_mask = 0;
    s->imx_y_start = 0;
    s->imx_y_size = 0;
    s->p2s_frames = 0;
    s->sgc1_hmax = 0;
    s->sgc1_vmax = 0;
    s->lost_camout_v = false;
    s->lost_camout_v_count = 0;
}

static void cxd90045_fe_realize(DeviceState *dev, Error **errp)
{
    Cxd90045FeState *s = CXD90045_FE(dev);
    SysBusDevice *sbd = SYS_BUS_DEVICE(dev);

    (void)errp;
    sysbus_init_irq(sbd, &s->fe_gic_irq);
    for (unsigned ch = 0; ch < FE_FOPD_CHANS; ch++) {
        sysbus_init_irq(sbd, &s->fopd_irq[ch]);
    }

    memory_region_init_io(&s->fe_intc_mr, OBJECT(dev), &fe_intc_ops, s,
                          "cxd90045.fe-intc", 0x1000);
    sysbus_init_mmio(sbd, &s->fe_intc_mr);

    memory_region_init_io(&s->ofmt0_mr, OBJECT(dev), &ofmt0_ops, s,
                          "cxd90045.ofmt0", 0x1000);
    sysbus_init_mmio(sbd, &s->ofmt0_mr);

    memory_region_init_io(&s->fe_dmac_mr, OBJECT(dev), &fe_dmac_ops, s,
                          "cxd90045.fe-dmac", 0x1000);
    sysbus_init_mmio(sbd, &s->fe_dmac_mr);

    for (unsigned b = 0; b < 2; b++) {
        char mr_name[32];
        snprintf(mr_name, sizeof(mr_name), "cxd90045.fe-irq-bank%u", b);
        memory_region_init_io(&s->fe_bank_mr[b], OBJECT(dev), &fe_bank_ops[b],
                              s, mr_name, 0x100);
        sysbus_init_mmio(sbd, &s->fe_bank_mr[b]);
    }

    memory_region_init_io(&s->fe_img_mr, OBJECT(dev), &fe_img_intc_ops, s,
                          "cxd90045-fe-img-intc", 0x100);
    sysbus_init_mmio(sbd, &s->fe_img_mr);

    memory_region_init_io(&s->fopd_mr, OBJECT(dev), &fopd_ops, s,
                          "cxd90045.fopd", 0xB00);
    sysbus_init_mmio(sbd, &s->fopd_mr);

    for (unsigned i = 0; i < FE_SGC_COUNT; i++) {
        char mr_name[32];
        snprintf(mr_name, sizeof(mr_name), "cxd90045.fe-%s", fe_sgc_names[i]);
        memory_region_init_io(&s->fe_sgc_mr[i], OBJECT(dev), &fe_sgc_ops[i], s,
                              mr_name, 0x100);
        sysbus_init_mmio(sbd, &s->fe_sgc_mr[i]);
    }

    for (unsigned ch = 0; ch < FE_DMAC_CHANS; ch++) {
        s->dmac_arg[ch].parent = s;
        s->dmac_arg[ch].idx = ch;
        s->dmac_timer[ch] = timer_new_ns(QEMU_CLOCK_VIRTUAL, fe_dmac_done_cb,
                                         &s->dmac_arg[ch]);
    }
    s->img_kick_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL,
                                     fe_img_intc_timer_cb, s);
    for (unsigned ch = 0; ch < FE_FOPD_CHANS; ch++) {
        s->fopd_arg[ch].parent = s;
        s->fopd_arg[ch].idx = ch;
        s->fopd_timer[ch] = timer_new_ns(QEMU_CLOCK_VIRTUAL, fopd_done_cb,
                                         &s->fopd_arg[ch]);
    }
    for (unsigned i = 0; i < FE_SGC_COUNT; i++) {
        s->sgc_arg[i].parent = s;
        s->sgc_arg[i].idx = i;
        s->sgc_timer[i] = timer_new_ns(QEMU_CLOCK_VIRTUAL, fe_sgc_done_cb,
                                        &s->sgc_arg[i]);
    }

    qdev_init_gpio_in_named(dev, fe_on_p2s1_irq, "p2s1-irq", 1);
    qdev_init_gpio_in_named(dev, fe_on_frame_gpio, "fe-frame", 1);
}

static void cxd90045_fe_unrealize(DeviceState *dev)
{
    Cxd90045FeState *s = CXD90045_FE(dev);

    for (unsigned ch = 0; ch < FE_DMAC_CHANS; ch++) {
        timer_free(s->dmac_timer[ch]);
    }
    timer_free(s->img_kick_timer);
    for (unsigned ch = 0; ch < FE_FOPD_CHANS; ch++) {
        timer_free(s->fopd_timer[ch]);
    }
    for (unsigned i = 0; i < FE_SGC_COUNT; i++) {
        timer_free(s->sgc_timer[i]);
    }
}

static bool fe_sensor_timing_needed(void *opaque)
{
    Cxd90045FeState *s = opaque;

    return s->imx_reg0000_valid || s->imx_reg0001_valid ||
           s->imx_y_start_mask != 0 || s->imx_y_size_mask != 0 ||
           s->p2s_frames != 0 || s->sgc1_hmax != 0 || s->sgc1_vmax != 0 ||
           s->fe_v_lines != 0 || s->fe_hmax != 0 || s->fe_vmax != 0 ||
           s->lost_camout_v || s->lost_camout_v_count != 0;
}

static const VMStateDescription vmstate_cxd90045_fe_sensor_timing = {
    .name = "cxd90045-fe/sensor-timing",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = fe_sensor_timing_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(imx_reg0000, Cxd90045FeState),
        VMSTATE_UINT8(imx_reg0001, Cxd90045FeState),
        VMSTATE_UINT8(imx_reg00b3, Cxd90045FeState),
        VMSTATE_BOOL(imx_reg0000_valid, Cxd90045FeState),
        VMSTATE_BOOL(imx_reg0001_valid, Cxd90045FeState),
        VMSTATE_UINT8(imx_y_start_mask, Cxd90045FeState),
        VMSTATE_UINT8(imx_y_size_mask, Cxd90045FeState),
        VMSTATE_UINT16(imx_y_start, Cxd90045FeState),
        VMSTATE_UINT16(imx_y_size, Cxd90045FeState),
        VMSTATE_UINT32(p2s_frames, Cxd90045FeState),
        VMSTATE_UINT32(sgc1_hmax, Cxd90045FeState),
        VMSTATE_UINT32(sgc1_vmax, Cxd90045FeState),
        VMSTATE_UINT32(fe_v_lines, Cxd90045FeState),
        VMSTATE_UINT32(fe_hmax, Cxd90045FeState),
        VMSTATE_UINT32(fe_vmax, Cxd90045FeState),
        VMSTATE_BOOL(lost_camout_v, Cxd90045FeState),
        VMSTATE_UINT32(lost_camout_v_count, Cxd90045FeState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_cxd90045_fe = {
    .name = "cxd90045-fe",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(int_en, Cxd90045FeState),
        VMSTATE_UINT32(int_pending, Cxd90045FeState),
        VMSTATE_UINT32_ARRAY(intc_regs, Cxd90045FeState, 0x200 >> 2),
        VMSTATE_UINT32_ARRAY(ofmt0_regs, Cxd90045FeState, 0x1000 >> 2),
        VMSTATE_UINT32(ofmt0_vcount, Cxd90045FeState),
        VMSTATE_UINT32_ARRAY(dmac_regs, Cxd90045FeState, 0x100 >> 2),
        VMSTATE_TIMER_PTR_ARRAY(dmac_timer, Cxd90045FeState, FE_DMAC_CHANS),
        VMSTATE_UINT32_ARRAY(dmac_src, Cxd90045FeState, FE_DMAC_CHANS),
        VMSTATE_UINT32_ARRAY(dmac_dst, Cxd90045FeState, FE_DMAC_CHANS),
        VMSTATE_UINT32_ARRAY(dmac_cfg, Cxd90045FeState, FE_DMAC_CHANS),
        VMSTATE_UINT32_ARRAY(dmac_ctrl, Cxd90045FeState, FE_DMAC_CHANS),
        VMSTATE_UINT32_ARRAY(bank_status, Cxd90045FeState, 2),
        VMSTATE_UINT32_ARRAY(bank_mask, Cxd90045FeState, 2),
        VMSTATE_UINT32_2DARRAY(bank_regs, Cxd90045FeState, 2, 0x100 >> 2),
        VMSTATE_TIMER_PTR(img_kick_timer, Cxd90045FeState),
        VMSTATE_UINT32_ARRAY(img_st, Cxd90045FeState, 3),
        VMSTATE_UINT32_ARRAY(img_en, Cxd90045FeState, 3),
        VMSTATE_UINT32_ARRAY(img_regs, Cxd90045FeState, 0x100 >> 2),
        VMSTATE_TIMER_PTR_ARRAY(fopd_timer, Cxd90045FeState, FE_FOPD_CHANS),
        VMSTATE_UINT32_ARRAY(fopd_status, Cxd90045FeState, FE_FOPD_CHANS),
        VMSTATE_UINT32_ARRAY(fopd_en, Cxd90045FeState, FE_FOPD_CHANS),
        VMSTATE_UINT8_ARRAY(fopd_phase, Cxd90045FeState, FE_FOPD_CHANS),
        VMSTATE_UINT32_ARRAY(fopd_regs, Cxd90045FeState, 0xB00 >> 2),
        VMSTATE_TIMER_PTR_ARRAY(sgc_timer, Cxd90045FeState, FE_SGC_COUNT),
        VMSTATE_UINT32_2DARRAY(sgc_regs, Cxd90045FeState, FE_SGC_COUNT,
                               0x100 >> 2),
        VMSTATE_UINT32_ARRAY(sgc_kicks, Cxd90045FeState, FE_SGC_COUNT),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxd90045_fe_sensor_timing,
        NULL
    }
};

static const Property fe_props[] = {
    DEFINE_PROP_UINT32("fe-v-lines", Cxd90045FeState, fe_v_lines, 0),
    DEFINE_PROP_UINT32("fe-hmax", Cxd90045FeState, fe_hmax, 0),
    DEFINE_PROP_UINT32("fe-vmax", Cxd90045FeState, fe_vmax, 0),
};

static void fe_get_sensor_int(Object *obj, Visitor *v, const char *name,
                              void *opaque, Error **errp)
{
    Cxd90045FeState *s = CXD90045_FE(obj);
    int64_t val = -1;

    if (strcmp(name, "imx284-reg0000") == 0) {
        val = s->imx_reg0000_valid ? s->imx_reg0000 : -1;
    } else if (strcmp(name, "imx284-reg0001") == 0) {
        val = s->imx_reg0001_valid ? s->imx_reg0001 : -1;
    } else if (strcmp(name, "imx284-y-start") == 0) {
        val = (s->imx_y_start_mask == 3u) ? s->imx_y_start : -1;
    } else if (strcmp(name, "imx284-y-size") == 0) {
        val = (s->imx_y_size_mask == 3u) ? s->imx_y_size : -1;
    } else if (strcmp(name, "imx284-p2s-frames") == 0) {
        val = s->p2s_frames;
    } else if (strcmp(name, "sgc1-hmax") == 0) {
        val = s->sgc1_hmax;
    } else if (strcmp(name, "sgc1-vmax") == 0) {
        val = s->sgc1_vmax;
    } else if (strcmp(name, "lost-camout-v-count") == 0) {
        val = s->lost_camout_v_count;
    }
    visit_type_int64(v, name, &val, errp);
}

static bool fe_get_lost_camout_v(Object *obj, Error **errp)
{
    Cxd90045FeState *s = CXD90045_FE(obj);

    (void)errp;
    return s->lost_camout_v;
}

static void cxd90045_fe_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    (void)data;
    dc->realize = cxd90045_fe_realize;
    dc->unrealize = cxd90045_fe_unrealize;
    dc->vmsd = &vmstate_cxd90045_fe;
    device_class_set_legacy_reset(dc, cxd90045_fe_reset);
    device_class_set_props(dc, fe_props);
    object_class_property_add(oc, "imx284-reg0000", "int",
                              fe_get_sensor_int, NULL, NULL, NULL);
    object_class_property_add(oc, "imx284-reg0001", "int",
                              fe_get_sensor_int, NULL, NULL, NULL);
    object_class_property_add(oc, "imx284-y-start", "int",
                              fe_get_sensor_int, NULL, NULL, NULL);
    object_class_property_add(oc, "imx284-y-size", "int",
                              fe_get_sensor_int, NULL, NULL, NULL);
    object_class_property_add(oc, "imx284-p2s-frames", "int",
                              fe_get_sensor_int, NULL, NULL, NULL);
    object_class_property_add(oc, "sgc1-hmax", "int",
                              fe_get_sensor_int, NULL, NULL, NULL);
    object_class_property_add(oc, "sgc1-vmax", "int",
                              fe_get_sensor_int, NULL, NULL, NULL);
    object_class_property_add(oc, "lost-camout-v-count", "int",
                              fe_get_sensor_int, NULL, NULL, NULL);
    object_class_property_add_bool(oc, "lost-camout-v",
                                   fe_get_lost_camout_v, NULL);
}

static const TypeInfo cxd90045_fe_info = {
    .name = TYPE_CXD90045_FE,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Cxd90045FeState),
    .class_init = cxd90045_fe_class_init,
};

static void cxd90045_fe_register_types(void)
{
    type_register_static(&cxd90045_fe_info);
}

type_init(cxd90045_fe_register_types)
