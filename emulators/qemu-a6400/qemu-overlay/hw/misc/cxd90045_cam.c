/*
 * Sony CXD90045 (BIONZ X) Opt-In Live-View Front-End & AIF DMA Models
 *
 * Adapted in part from Oein/a5000-emulator hw/misc/cxd90014_campig.c and
 * hw/dma/cxd90014_aif.c (GPL-2.0, Park SungHyun), re-derived against the
 * ILCE-6400 CXD90045 av-cam.bin contracts:
 *   - Sgc1 + Iif at 0xF3120000..0xF3121FFF (IRQ 35): Event A (+0x48/+0x50),
 *     Event B (+0x4C/+0x54, ordered after Event A), 36 MHz sync generator
 *     (+0x210, +0x220, +0x224), and CXD90045 line latch (+0x214/+0x218).
 *   - CamPig front-end units at 0xF3000000 (IRQ 36) and 0xF3100000 (IRQ 37):
 *     Sgc1 frame end completes armed paths (+0x10 -> bits 24..27 at +0x48)
 *     after latching scene-derived PQD_Ydet 8x5 (40-word) luminance
 *     statistics at +0x15700..+0x1579C for the programmed window (+0x15848).
 *   - CXD90045 AIF DMA channel groups (IRQs 40..50): RC0 (0xF3881000,
 *     IRQs 40/41) completes asynchronously after both ch3 (DRAM writer)
 *     and ch0 (IIB reader) are armed. The test-source scaler writes Y8
 *     using the guest-programmed destination and stride, not VPH state.
 *
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "hw/misc/cxd90045_cam.h"
#include "hw/misc/cxd90045_dfe.h"
#include "hw/misc/cxd90045_jpeg.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qemu/ctype.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "system/address-spaces.h"
#include "system/memory.h"

/* -------------------------------------------------------------------------
 * Deterministic test-image source (bars, ramp, none, pgm:PATH)
 * ------------------------------------------------------------------------- */

static bool parse_pgm_token(const char **p, const char *end, uint32_t *out)
{
    const char *s = *p;
    uint64_t val = 0;
    bool digits = false;

    while (s < end) {
        if (*s == '#') {
            while (s < end && *s != '\n') {
                s++;
            }
        } else if (qemu_isspace((unsigned char)*s)) {
            s++;
        } else {
            break;
        }
    }
    while (s < end && qemu_isdigit((unsigned char)*s)) {
        digits = true;
        val = val * 10 + (*s - '0');
        if (val > 0xFFFFu) {
            return false;
        }
        s++;
    }
    if (!digits) {
        return false;
    }
    *p = s;
    *out = (uint32_t)val;
    return true;
}

bool cxd90045_liveview_source_parse(Cxd90045LiveViewSource *src,
                                    const char *spec, Error **errp)
{
    g_free(src->pixels);
    memset(src, 0, sizeof(*src));
    src->width = 1600;
    src->height = 570;

    if (!spec || !*spec || !strcmp(spec, "none")) {
        src->kind = CXD90045_LV_NONE;
        return true;
    }
    if (!strcmp(spec, "bars")) {
        src->kind = CXD90045_LV_BARS;
        return true;
    }
    if (!strcmp(spec, "ramp")) {
        src->kind = CXD90045_LV_RAMP;
        return true;
    }
    if (!strcmp(spec, "colorchecker")) {
        src->kind = CXD90045_LV_COLORCHECKER;
        return true;
    }
    if (g_str_has_prefix(spec, "pgm:")) {
        const char *path = spec + 4;
        g_autofree gchar *buf = NULL;
        gsize len = 0;
        GError *gerr = NULL;
        const char *p, *end;
        uint32_t w, h, maxv;
        size_t need;

        if (!g_file_get_contents(path, &buf, &len, &gerr)) {
            error_setg(errp, "liveview-source cannot read '%s': %s",
                       path, gerr->message);
            g_error_free(gerr);
            return false;
        }
        if (len < 7 || buf[0] != 'P' || buf[1] != '5' ||
            !qemu_isspace((unsigned char)buf[2])) {
            error_setg(errp, "liveview-source '%s' is not a binary P5 PGM",
                       path);
            return false;
        }
        p = buf + 2;
        end = buf + len;
        if (!parse_pgm_token(&p, end, &w) ||
            !parse_pgm_token(&p, end, &h) ||
            !parse_pgm_token(&p, end, &maxv) ||
            w == 0 || h == 0 || w > 8192 || h > 8192 ||
            maxv == 0 || maxv > 255 ||
            p >= end || !qemu_isspace((unsigned char)*p)) {
            error_setg(errp, "liveview-source '%s' has invalid PGM header",
                       path);
            return false;
        }
        p++; /* single whitespace byte after maxval */
        need = (size_t)w * h;
        if ((size_t)(end - p) < need) {
            error_setg(errp, "liveview-source '%s' is truncated", path);
            return false;
        }
        src->kind = CXD90045_LV_PGM;
        src->width = w;
        src->height = h;
        src->pixels = g_malloc(need);
        if (maxv == 255) {
            memcpy(src->pixels, p, need);
        } else {
            for (size_t i = 0; i < need; i++) {
                src->pixels[i] = ((uint32_t)(uint8_t)p[i] * 255u) / maxv;
            }
        }
        return true;
    }

    error_setg(errp, "unsupported liveview-source '%s' "
               "(expected bars, ramp, none, or pgm:PATH)", spec);
    return false;
}

uint8_t cxd90045_liveview_sample(const Cxd90045LiveViewSource *src,
                                 uint32_t x, uint32_t y,
                                 uint32_t w, uint32_t h)
{
    static const uint8_t smpte_luma[8] = {
        235, 210, 170, 145, 106, 81, 41, 16
    };

    if (!src || w == 0 || h == 0) {
        return 0;
    }
    if (x >= w) {
        x = w - 1;
    }
    if (y >= h) {
        y = h - 1;
    }

    switch (src->kind) {
    case CXD90045_LV_NONE:
        return 0;
    case CXD90045_LV_BARS:
        if (y < (h * 3u) / 4u) {
            return smpte_luma[((uint64_t)x * 8u) / w];
        }
        if (y < (h * 7u) / 8u) {
            return w > 1 ? (uint8_t)(((uint64_t)x * 255u) / (w - 1)) : 128;
        }
        return ((((uint64_t)x * 16u) / w) & 1u) ? 16 : 235;
    case CXD90045_LV_RAMP: {
        uint8_t v = (uint8_t)((((uint64_t)x * 192u) / w +
                               ((uint64_t)y * 63u) / h) & 0xffu);
        if (x >= (w * 3u) / 8u && x < (w * 5u) / 8u &&
            y >= (h * 3u) / 8u && y < (h * 5u) / 8u) {
            v = (uint8_t)(255u - v);
        }
        return v;
    }
    case CXD90045_LV_PGM: {
        uint32_t sx = (uint32_t)(((uint64_t)x * src->width) / w);
        uint32_t sy = (uint32_t)(((uint64_t)y * src->height) / h);
        return src->pixels[(size_t)sy * src->width + sx];
    }
    default:
        return 0;
    }
}

/* -------------------------------------------------------------------------
 * CXD90045 CamPig front-end & Sgc1/Iif input sync (IRQs 35, 36, 37)
 * ------------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(Cxd90045CamPigState, CXD90045_CAMPIG)

#define CAMPIG_MAX_WORDS   (0x20000 / 4)
#define SGC1_CLOCK_HZ      36000000ULL
#define CAMPIG_FRAME_NS    33366667ULL
#define YDET_STAT_OFF      0x15700
#define YDET_WIN_OFF       0x15848
#define YDET_COLS          8
#define YDET_ROWS          5
#define YDET_WORDS         (YDET_COLS * YDET_ROWS)

struct Cxd90045CamPigState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    QEMUTimer *timer;
    QEMUTimer *sgc2_timer;
    QEMUTimer *sgc3_timer;
    QEMUTimer *iif_timer;
    QEMUTimer *sub_sgc_timer;
    QEMUTimer *iif1_timer[3];
    qemu_irq irq;
    qemu_irq frame_done;

    uint32_t regs[CAMPIG_MAX_WORDS];
    uint32_t st48;
    uint32_t st4c;
    uint32_t armed;
    bool sg_cmp;
    bool sg_hold;
    int64_t sg_end_ns;
    bool ydet_dirty;
    uint32_t frames;
    uint32_t sgc1_hmax;
    uint32_t sgc1_vmax;
    uint64_t sgc1_frame_ns;

    /* properties */
    bool is_sg;
    bool still_capture;
    bool iif1_model;
    uint32_t mmio_size;
    uint64_t sg_clock_hz;
    const Cxd90045LiveViewSource *lv_src;
};

static void campig_update_irq(Cxd90045CamPigState *s)
{
    uint32_t p = (s->st48 & s->regs[0x50 >> 2]) |
                 (s->st4c & s->regs[0x54 >> 2]);
    qemu_set_irq(s->irq, p != 0);
}

static void campig_refresh_ydet(Cxd90045CamPigState *s)
{
    uint32_t x0 = s->regs[(YDET_WIN_OFF + 0x00) >> 2];
    uint32_t w  = s->regs[(YDET_WIN_OFF + 0x04) >> 2];
    uint32_t y0 = s->regs[(YDET_WIN_OFF + 0x08) >> 2];
    uint32_t h  = s->regs[(YDET_WIN_OFF + 0x0C) >> 2];
    uint32_t *dst = &s->regs[YDET_STAT_OFF >> 2];
    uint32_t total_w, total_h;

    if (!s->ydet_dirty) {
        return;
    }
    s->ydet_dirty = false;

    if (!s->lv_src || w == 0 || h == 0 || w > 4096 || h > 4096 ||
        x0 > UINT32_MAX - w || y0 > UINT32_MAX - h) {
        memset(dst, 0, YDET_WORDS * sizeof(uint32_t));
        return;
    }

    total_w = MAX(x0 + w, 1628u);
    total_h = MAX(y0 + h, 574u);
    for (uint32_t zy = 0; zy < YDET_ROWS; zy++) {
        uint32_t ys = y0 + (zy * h) / YDET_ROWS;
        uint32_t ye = y0 + ((zy + 1) * h) / YDET_ROWS;
        for (uint32_t zx = 0; zx < YDET_COLS; zx++) {
            uint32_t xs = x0 + (zx * w) / YDET_COLS;
            uint32_t xe = x0 + ((zx + 1) * w) / YDET_COLS;
            uint64_t sum = 0;

            for (uint32_t y = ys; y < ye; y++) {
                for (uint32_t x = xs; x < xe; x++) {
                    sum += cxd90045_liveview_sample(s->lv_src, x, y,
                                                    total_w, total_h);
                }
            }
            dst[zy * YDET_COLS + zx] = (uint32_t)MIN(sum, (uint64_t)UINT32_MAX);
        }
    }
}

static void sgc1_update_timing_cache(Cxd90045CamPigState *s)
{
    uint32_t vh = s->regs[0x220 >> 2];

    if (!s->is_sg || !vh) {
        s->sgc1_hmax = 0;
        s->sgc1_vmax = 0;
        s->sgc1_frame_ns = 0;
        return;
    }
    s->sgc1_hmax = (vh & 0x3fffu) + 1u;
    s->sgc1_vmax = ((vh >> 16) & 0x3fffu) + 1u;
    uint64_t clk = s->sg_clock_hz ? s->sg_clock_hz : SGC1_CLOCK_HZ;
    s->sgc1_frame_ns = DIV_ROUND_UP((uint64_t)s->sgc1_vmax * s->sgc1_hmax *
                                    NANOSECONDS_PER_SECOND, clk);
}

static void sgc1_start_frame(Cxd90045CamPigState *s, int64_t now)
{
    uint32_t vh = s->regs[0x220 >> 2];
    uint64_t lines = ((vh >> 16) & 0x3fff) + 1;
    uint64_t hclks = (vh & 0x3fff) + 1;
    uint64_t cmp = s->regs[0x224 >> 2] & 0x3fff;

    sgc1_update_timing_cache(s);
    if (!vh) {
        s->regs[0x210 >> 2] &= ~1u;
        s->regs[0x218 >> 2] = 0x3fff3fffu;
        return;
    }

    s->regs[0x218 >> 2] = 0x00800080u;
    uint64_t clk = s->sg_clock_hz ? s->sg_clock_hz : SGC1_CLOCK_HZ;
    s->sg_end_ns = now + DIV_ROUND_UP(lines * hclks * NANOSECONDS_PER_SECOND,
                                      clk);
    s->sg_cmp = cmp < lines;
    if (s->sg_cmp) {
        timer_mod(s->timer, now +
                  DIV_ROUND_UP(cmp * hclks * NANOSECONDS_PER_SECOND,
                               clk));
    } else {
        timer_mod(s->timer, s->sg_end_ns);
    }
}

static void iif_vd_tick(void *opaque)
{
    Cxd90045CamPigState *s = opaque;

    if (!s->still_capture && !(s->regs[0x210 >> 2] & 1u)) {
        s->regs[0x410 >> 2] &= ~1u;
    }
    timer_mod(s->iif_timer,
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CAMPIG_FRAME_NS);
}

static void sgc1_tick(void *opaque)
{
    Cxd90045CamPigState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (s->sg_cmp) {
        s->sg_cmp = false;
        s->st48 |= 1u;
        campig_update_irq(s);
        timer_mod(s->timer, s->sg_end_ns);
        return;
    }

    /* Latch B after A is acknowledged; the raster itself has ended. */
    if (!s->still_capture) {
        s->regs[0x410 >> 2] &= ~1u;
    }
    if (s->st48 & s->regs[0x50 >> 2] & 1u) {
        s->sg_hold = true;
    } else {
        s->st4c |= 1u;
    }
    campig_update_irq(s);
    qemu_irq_pulse(s->frame_done);
    if (s->regs[0x210 >> 2] & 0x100u) {
        sgc1_start_frame(s, now);
    } else {
        s->regs[0x210 >> 2] &= ~1u;
        s->regs[0x218 >> 2] = 0x3fff3fffu;
    }
}

static void sgc2_start_frame(Cxd90045CamPigState *s, int64_t now)
{
    uint32_t vh = s->regs[0x320 >> 2];
    uint64_t lines = ((vh >> 16) & 0x3fff) + 1;
    uint64_t hclks = (vh & 0x3fff) + 1;

    if (!vh) {
        s->regs[0x310 >> 2] &= ~1u;
        s->regs[0x318 >> 2] = 0x3fff3fffu;
        return;
    }

    s->regs[0x318 >> 2] = 0x00800080u;
    uint64_t clk = s->sg_clock_hz ? s->sg_clock_hz : SGC1_CLOCK_HZ;
    timer_mod(s->sgc2_timer, now +
              DIV_ROUND_UP(lines * hclks * NANOSECONDS_PER_SECOND, clk));
}

static void sgc2_tick(void *opaque)
{
    Cxd90045CamPigState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->st4c |= (s->regs[0x54 >> 2] & 0x7Eu);
    if (s->regs[0x50 >> 2] & 0x7Eu) {
        s->st48 |= (s->regs[0x50 >> 2] & 0x7Eu);
    }
    campig_update_irq(s);
    qemu_irq_pulse(s->frame_done);
    if (s->regs[0x310 >> 2] & 0x100u) {
        sgc2_start_frame(s, now);
    } else {
        s->regs[0x310 >> 2] &= ~1u;
        s->regs[0x318 >> 2] = 0x3fff3fffu;
    }
}

static void sgc3_start_frame(Cxd90045CamPigState *s, int64_t now)
{
    uint32_t vh = s->regs[0x420 >> 2];
    int64_t dur_ns = 5 * SCALE_MS;

    if (vh) {
        uint64_t lines = ((vh >> 16) & 0x3fff) + 1;
        uint64_t hclks = (vh & 0x3fff) + 1;
        uint64_t clk = s->sg_clock_hz ? s->sg_clock_hz : SGC1_CLOCK_HZ;
        int64_t calc = DIV_ROUND_UP(lines * hclks * NANOSECONDS_PER_SECOND,
                                    clk);
        dur_ns = MIN(calc, 5 * SCALE_MS);
    }

    s->regs[0x418 >> 2] = 0x00800080u;
    timer_mod(s->sgc3_timer, now + dur_ns);
}

static void sgc3_tick(void *opaque)
{
    Cxd90045CamPigState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->st4c |= (s->regs[0x54 >> 2] & ~1u);
    s->st48 |= (s->regs[0x50 >> 2] & ~1u);
    campig_update_irq(s);
    qemu_irq_pulse(s->frame_done);
    if (s->regs[0x410 >> 2] & 0x100u) {
        sgc3_start_frame(s, now);
    } else {
        s->regs[0x410 >> 2] &= ~1u;
        s->regs[0x418 >> 2] = 0x3fff3fffu;
    }
}

static void campig_maybe_cancel_sub_sgc_timer(Cxd90045CamPigState *s)
{
    if (!(s->regs[0x410 >> 2] & 1u) && !(s->regs[0x810 >> 2] & 1u) &&
        !(s->regs[0x910 >> 2] & 1u) && !(s->regs[0xC10 >> 2] & 1u)) {
        timer_del(s->sub_sgc_timer);
    }
}

/*
 * Opt-in still-capture HLE stub: complete sub-SGC timers and latch enabled
 * status bits into st48/st4c so capture pipelines advance without full sensor
 * timing hardware.
 */
static void campig_sub_sgc_tick(void *opaque)
{
    Cxd90045CamPigState *s = opaque;
    static const hwaddr sub_bases[4] = { 0x400, 0x800, 0x900, 0xC00 };
    bool any_active = false;

    for (unsigned i = 0; i < ARRAY_SIZE(sub_bases); i++) {
        hwaddr b = sub_bases[i];
        if (s->regs[(b + 0x10) >> 2] & 1u) {
            any_active = true;
            if (!(s->regs[(b + 0x10) >> 2] & 0x100u)) {
                s->regs[(b + 0x10) >> 2] &= ~1u;
                s->regs[(b + 0x18) >> 2] = 0x3fff3fffu;
            }
        }
    }
    if (!any_active) {
        return;
    }

    uint32_t m48 = s->regs[0x50 >> 2] & ~0x0F000001u;
    uint32_t m4c = s->regs[0x54 >> 2];
    if (m48 || m4c) {
        s->st48 |= m48;
        s->st4c |= m4c;
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.campig: sub_sgc tick st48=0x%08x st4c=0x%08x "
                      "en50=0x%08x en54=0x%08x\n",
                      s->st48, s->st4c,
                      s->regs[0x50 >> 2], s->regs[0x54 >> 2]);
        campig_update_irq(s);
    }
}

static void campig_input_frame(void *opaque, int n, int level)
{
    Cxd90045CamPigState *s = opaque;

    if (!level) {
        return;
    }

    if (s->armed) {
        campig_refresh_ydet(s);
        s->st48 |= s->armed;
        s->armed = 0;
        s->frames++;
        if (s->frames <= 8) {
            fprintf(stderr, "[CamPig] frame #%u st48=0x%08x en50=0x%08x "
                    "ydet0=0x%08x win=(%u,%u,%u,%u)\n",
                    s->frames, s->st48, s->regs[0x50 >> 2],
                    s->regs[YDET_STAT_OFF >> 2],
                    s->regs[(YDET_WIN_OFF + 0) >> 2],
                    s->regs[(YDET_WIN_OFF + 4) >> 2],
                    s->regs[(YDET_WIN_OFF + 8) >> 2],
                    s->regs[(YDET_WIN_OFF + 12) >> 2]);
        }
    }
    qemu_irq_pulse(s->frame_done);
    campig_update_irq(s);
}

/* IIF1 one-shot raster time from a +0x220-style VH word, capped like SGC3. */
static int64_t iif1_raster_ns(uint32_t vh, uint64_t sg_clock_hz)
{
    int64_t dur_ns = 5 * SCALE_MS;
    uint64_t clk = sg_clock_hz ? sg_clock_hz : SGC1_CLOCK_HZ;

    if (vh) {
        uint64_t lines = ((vh >> 16) & 0x3fff) + 1;
        uint64_t hclks = (vh & 0x3fff) + 1;
        dur_ns = MIN((int64_t)DIV_ROUND_UP(lines * hclks *
                                           NANOSECONDS_PER_SECOND, clk),
                     5 * SCALE_MS);
    }
    return dur_ns;
}

static void iif1_gen_done(Cxd90045CamPigState *s, unsigned g)
{
    hwaddr run = 0x1210 + (hwaddr)g * 0x100;

    s->regs[run >> 2] &= ~1u;
    s->regs[(run + 8) >> 2] = 0x3fff3fffu;
}

static void iif1_sgc1_tick(void *opaque) { iif1_gen_done(opaque, 0); }
static void iif1_sgc2_tick(void *opaque) { iif1_gen_done(opaque, 1); }
static void iif1_sgc3_tick(void *opaque) { iif1_gen_done(opaque, 2); }

static uint64_t campig_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045CamPigState *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t v = 0;

    if (w < s->mmio_size) {
        switch (w) {
        case 0x3C:
            v = s->regs[w >> 2] & ~3u;
            break;
        case 0x48:
            v = s->st48;
            break;
        case 0x4C:
            v = s->st4c;
            break;
        case 0x210:
        case 0x310:
            v = s->is_sg ? (s->regs[w >> 2] & ~0x10000u) : s->regs[w >> 2];
            break;
        case 0x410:
            v = (s->is_sg || s->still_capture)
                ? (s->regs[w >> 2] & ~0x10000u) : s->regs[w >> 2];
            break;
        case 0x810:
        case 0x910:
        case 0xC10:
            v = (!s->is_sg && s->still_capture)
                ? (s->regs[w >> 2] & ~0x10000u) : s->regs[w >> 2];
            break;
        case 0x214:
        case 0x314:
            v = s->is_sg ? 0 : s->regs[w >> 2];
            break;
        case 0x414:
        case 0x814:
        case 0x914:
        case 0xC14:
            v = (!s->is_sg && s->still_capture) ? 0 : s->regs[w >> 2];
            break;
        default:
            v = s->regs[w >> 2];
            break;
        }
    }
    return size == 4 ? v : (v >> sh) & ((1u << (size * 8)) - 1);
}

static void campig_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045CamPigState *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1) << sh;
    uint32_t v;

    if (w >= s->mmio_size) {
        return;
    }
    v = (s->regs[w >> 2] & ~m) | (((uint32_t)val << sh) & m);

    /*
     * Opt-in IIF1 (0xF3121000, the second bank of this 0x2000 window): the
     * same IIF register bank as IIF0 at +0x000 (av-cam drives both through
     * the accessors 0x63cc2c34..0x63cc2fae).  4K and 120p use IIF1, and
     * av-cam's CamCore start (vtable +0x14 -> 0x63cc2f64 -> 0x63cc2e60) fails
     * with 0x208 while IIF1 +0x410 bit 0 (SGC3 run/busy) is still set.  As on
     * IIF0 (sgc3_start_frame/sgc3_tick): a one-shot start (bit 0 without the
     * repeat bit 0x100) runs for one raster, capped at 5 ms, then the run bit
     * clears; clearing the enable (+0x200/+0x300/+0x400) or the run bit stops
     * the generator at once.  No interrupts: av-cam does not enable any on
     * IIF1.
     */
    if (s->is_sg && s->iif1_model && w >= 0x1000 && w < 0x2000) {
        s->regs[w >> 2] = v;
        if (w == 0x1210 || w == 0x1310 || w == 0x1410) {
            unsigned g = (w - 0x1210) >> 8;

            if ((v & 1u) && !(v & 0x100u)) {
                s->regs[(w + 8) >> 2] = 0x00800080u;
                timer_mod(s->iif1_timer[g],
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          iif1_raster_ns(s->regs[(w + 0x10) >> 2],
                                         s->sg_clock_hz));
            } else if (!(v & 1u)) {
                timer_del(s->iif1_timer[g]);
                s->regs[(w + 8) >> 2] = 0x3fff3fffu;
            }
        } else if ((w == 0x1200 || w == 0x1300 || w == 0x1400) && !(v & 1u)) {
            timer_del(s->iif1_timer[(w - 0x1200) >> 8]);
            s->regs[(w + 0x10) >> 2] &= ~1u;
            s->regs[(w + 0x18) >> 2] = 0x3fff3fffu;
        }
        return;
    }

    switch (w) {
    case 0x10:
        if (!s->is_sg) {
            s->armed |= (((uint32_t)val << sh) & m & 0xFu) << 24;
        }
        s->regs[w >> 2] = v;
        break;
    case 0x48:
        s->st48 &= ~(((uint32_t)val << sh) & m);
        if (s->is_sg && s->sg_hold && !(s->st48 & 1u)) {
            s->sg_hold = false;
            s->st4c |= 1u;
        }
        campig_update_irq(s);
        break;
    case 0x4C:
        s->st4c &= ~(((uint32_t)val << sh) & m);
        campig_update_irq(s);
        break;
    case 0x50:
    case 0x54: {
        uint32_t old = s->regs[w >> 2];
        s->regs[w >> 2] = v;
        if (s->still_capture && (v & 0x0F000000u)) {
            qemu_log_mask(LOG_UNIMP,
                          "cxd90045.campig: is_sg=%d wr +0x%02x = 0x%08x "
                          "(armed=0x%08x st48=0x%08x)\n",
                          s->is_sg, (unsigned)w, v, s->armed, s->st48);
        }
        campig_update_irq(s);
        if (!s->is_sg && s->still_capture &&
            ((w == 0x50 && (v & ~old & ~0x0F000000u)) ||
             (w == 0x54 && (v & ~old))) &&
            ((s->regs[0x410 >> 2] & 1u) || (s->regs[0x810 >> 2] & 1u) ||
             (s->regs[0x910 >> 2] & 1u) || (s->regs[0xC10 >> 2] & 1u))) {
            timer_mod(s->sub_sgc_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2 * SCALE_MS);
        }
        break;
    }
    case 0x200:
        s->regs[w >> 2] = v;
        if (s->is_sg && !(v & 1u)) {
            timer_del(s->timer);
            s->sg_cmp = false;
            s->sg_hold = false;
            s->regs[0x210 >> 2] &= ~1u;
            s->regs[0x218 >> 2] = 0x3fff3fffu;
        }
        break;
    case 0x210:
        if (s->is_sg) {
            bool was_running = (s->regs[w >> 2] & 1u) != 0;
            s->regs[w >> 2] = v & 0x101u;
            if (!(v & 1u)) {
                timer_del(s->timer);
                s->sg_cmp = false;
                s->sg_hold = false;
                s->regs[0x218 >> 2] = 0x3fff3fffu;
            } else if (!was_running) {
                sgc1_start_frame(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            }
        } else {
            s->regs[w >> 2] = v;
        }
        break;
    case 0x214:
    case 0x228:
        if (s->is_sg) {
            s->regs[w >> 2] = v & ~1u;
            s->regs[0x218 >> 2] = (s->regs[0x210 >> 2] & 1u) ?
                                  0x00800080u : 0x3fff3fffu;
        } else {
            s->regs[w >> 2] = v;
        }
        break;
    case 0x220:
        s->regs[w >> 2] = v;
        if (s->is_sg) {
            sgc1_update_timing_cache(s);
        }
        break;
    case 0x300:
        s->regs[w >> 2] = v;
        if (s->is_sg && !(v & 1u)) {
            timer_del(s->sgc2_timer);
            s->regs[0x310 >> 2] &= ~1u;
            s->regs[0x318 >> 2] = 0x3fff3fffu;
        }
        break;
    case 0x310:
        if (s->is_sg) {
            bool was_running = (s->regs[w >> 2] & 1u) != 0;
            s->regs[w >> 2] = v & 0x101u;
            if (!(v & 1u)) {
                timer_del(s->sgc2_timer);
                s->regs[0x318 >> 2] = 0x3fff3fffu;
            } else if (!was_running) {
                sgc2_start_frame(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            }
        } else {
            s->regs[w >> 2] = v;
        }
        break;
    case 0x314:
        if (s->is_sg) {
            s->regs[w >> 2] = v & ~1u;
            s->regs[0x318 >> 2] = (s->regs[0x310 >> 2] & 1u) ?
                                  0x00800080u : 0x3fff3fffu;
        } else {
            s->regs[w >> 2] = v;
        }
        break;
    case 0x400:
        s->regs[w >> 2] = v;
        if (s->is_sg && s->still_capture && !(v & 1u)) {
            timer_del(s->sgc3_timer);
            s->regs[0x410 >> 2] &= ~1u;
            s->regs[0x418 >> 2] = 0x3fff3fffu;
        } else if (!s->is_sg && s->still_capture && !(v & 1u)) {
            s->regs[0x410 >> 2] &= ~1u;
            s->regs[0x418 >> 2] = 0x3fff3fffu;
            campig_maybe_cancel_sub_sgc_timer(s);
        }
        break;
    case 0x800:
    case 0x900:
    case 0xC00:
        s->regs[w >> 2] = v;
        if (!s->is_sg && s->still_capture && !(v & 1u)) {
            s->regs[(w + 0x10) >> 2] &= ~1u;
            s->regs[(w + 0x18) >> 2] = 0x3fff3fffu;
            campig_maybe_cancel_sub_sgc_timer(s);
        }
        break;
    case 0x410:
        if (s->is_sg && s->still_capture) {
            bool was_running = (s->regs[w >> 2] & 1u) != 0;
            s->regs[w >> 2] = v & 0x101u;
            if (!(v & 1u)) {
                timer_del(s->sgc3_timer);
                s->regs[0x418 >> 2] = 0x3fff3fffu;
            } else if (!was_running) {
                sgc3_start_frame(s, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            }
        } else if (!s->is_sg && s->still_capture) {
            s->regs[w >> 2] = v & 0x101u;
            if (v & 1u) {
                s->regs[0x418 >> 2] = 0x00800080u;
                timer_mod(s->sub_sgc_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2 * SCALE_MS);
            } else {
                s->regs[0x418 >> 2] = 0x3fff3fffu;
                campig_maybe_cancel_sub_sgc_timer(s);
            }
        } else {
            s->regs[w >> 2] = v;
        }
        break;
    case 0x810:
    case 0x910:
    case 0xC10:
        if (!s->is_sg && s->still_capture) {
            s->regs[w >> 2] = v & 0x101u;
            if (v & 1u) {
                s->regs[(w + 8) >> 2] = 0x00800080u;
                timer_mod(s->sub_sgc_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 2 * SCALE_MS);
            } else {
                s->regs[(w + 8) >> 2] = 0x3fff3fffu;
                campig_maybe_cancel_sub_sgc_timer(s);
            }
        } else {
            s->regs[w >> 2] = v;
        }
        break;
    case 0x414:
    case 0x814:
    case 0x914:
    case 0xC14:
        if ((s->is_sg && w == 0x414 && s->still_capture) ||
            (!s->is_sg && s->still_capture)) {
            s->regs[w >> 2] = v & ~1u;
            s->regs[(w + 4) >> 2] = (s->regs[(w - 4) >> 2] & 1u) ?
                                    0x00800080u : 0x3fff3fffu;
        } else {
            s->regs[w >> 2] = v;
        }
        break;
    default:
        s->regs[w >> 2] = v;
        if (!s->is_sg && w >= 0x15800 && w <= 0x15854) {
            s->ydet_dirty = true;
        }
        if (!s->is_sg && w == 0x11210) {
            uint32_t in_h = (s->regs[0x11204 >> 2] >> 16) & 0xFFFFu;
            uint32_t out_h = (s->regs[0x1120C >> 2] >> 16) & 0xFFFFu;
            uint32_t v_step_q12 = (v >> 16) & 0xFFFFu;
            if (in_h > 0 && out_h > 0 && in_h > out_h) {
                uint32_t expected_q12 =
                    (uint32_t)(((uint64_t)in_h * 4096u) / out_h);
                if (v_step_q12 == 0 || v_step_q12 <= 0x1000u ||
                    (v_step_q12 + 128u < expected_q12)) {
                    qemu_log_mask(LOG_GUEST_ERROR | LOG_UNIMP,
                                  "cxd90045.campig: vertical geometry/"
                                  "wrap-around mismatch: in_h=%u out_h=%u "
                                  "v_step_q12=0x%04x (%u) expected~=%u\n",
                                  in_h, out_h, v_step_q12, v_step_q12,
                                  expected_q12);
                }
            }
        }
        break;
    }
}

static const MemoryRegionOps campig_ops = {
    .read = campig_read,
    .write = campig_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void campig_reset(DeviceState *dev)
{
    Cxd90045CamPigState *s = CXD90045_CAMPIG(dev);

    timer_del(s->timer);
    timer_del(s->sgc2_timer);
    timer_del(s->sgc3_timer);
    timer_del(s->iif_timer);
    timer_del(s->sub_sgc_timer);
    for (unsigned g = 0; g < 3; g++) {
        timer_del(s->iif1_timer[g]);
    }
    memset(s->regs, 0, sizeof(s->regs));
    s->st48 = 0;
    s->st4c = 0;
    s->armed = 0;
    s->sg_cmp = false;
    s->sg_hold = false;
    s->ydet_dirty = true;
    s->frames = 0;
    s->sgc1_hmax = 0;
    s->sgc1_vmax = 0;
    s->sgc1_frame_ns = 0;
    if (s->is_sg) {
        s->regs[0x218 >> 2] = 0x3fff3fffu;
        s->regs[0x318 >> 2] = 0x3fff3fffu;
        s->regs[0x418 >> 2] = 0x3fff3fffu;
        timer_mod(s->iif_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CAMPIG_FRAME_NS);
    } else if (s->still_capture) {
        s->regs[0x418 >> 2] = 0x3fff3fffu;
        s->regs[0x818 >> 2] = 0x3fff3fffu;
        s->regs[0x918 >> 2] = 0x3fff3fffu;
        s->regs[0xC18 >> 2] = 0x3fff3fffu;
    }
    campig_update_irq(s);
}

static void campig_realize(DeviceState *dev, Error **errp)
{
    Cxd90045CamPigState *s = CXD90045_CAMPIG(dev);

    if (s->mmio_size == 0 || s->mmio_size > sizeof(s->regs) ||
        (s->mmio_size & 0xfff)) {
        error_setg(errp, "cxd90045-campig: invalid mmio-size 0x%x",
                   s->mmio_size);
        return;
    }
    memory_region_init_io(&s->mr, OBJECT(dev), &campig_ops, s,
                          s->is_sg ? "cxd90045.sgc1" : "cxd90045.campig",
                          s->mmio_size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    qdev_init_gpio_out_named(dev, &s->frame_done, "frame", 1);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sgc1_tick, s);
    s->sgc2_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sgc2_tick, s);
    s->sgc3_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sgc3_tick, s);
    s->iif_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, iif_vd_tick, s);
    s->sub_sgc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, campig_sub_sgc_tick, s);
    s->iif1_timer[0] = timer_new_ns(QEMU_CLOCK_VIRTUAL, iif1_sgc1_tick, s);
    s->iif1_timer[1] = timer_new_ns(QEMU_CLOCK_VIRTUAL, iif1_sgc2_tick, s);
    s->iif1_timer[2] = timer_new_ns(QEMU_CLOCK_VIRTUAL, iif1_sgc3_tick, s);
    if (!s->is_sg) {
        qdev_init_gpio_in_named(dev, campig_input_frame, "input-frame", 1);
    }
}

static void campig_unrealize(DeviceState *dev)
{
    Cxd90045CamPigState *s = CXD90045_CAMPIG(dev);

    timer_free(s->timer);
    timer_free(s->sgc2_timer);
    timer_free(s->sgc3_timer);
    timer_free(s->iif_timer);
    timer_free(s->sub_sgc_timer);
    for (unsigned g = 0; g < 3; g++) {
        timer_free(s->iif1_timer[g]);
    }
}

void cxd90045_campig_set_source(DeviceState *dev,
                                const Cxd90045LiveViewSource *src)
{
    Cxd90045CamPigState *s = CXD90045_CAMPIG(dev);
    s->lv_src = src;
    s->ydet_dirty = true;
}

static const Property campig_props[] = {
    DEFINE_PROP_BOOL("is-sg", Cxd90045CamPigState, is_sg, false),
    DEFINE_PROP_BOOL("still-capture", Cxd90045CamPigState, still_capture, false),
    DEFINE_PROP_BOOL("iif1-model", Cxd90045CamPigState, iif1_model, false),
    DEFINE_PROP_UINT32("mmio-size", Cxd90045CamPigState, mmio_size, 0x20000),
    DEFINE_PROP_UINT64("sg-clock-hz", Cxd90045CamPigState, sg_clock_hz,
                       SGC1_CLOCK_HZ),
};

static bool campig_still_needed(void *opaque)
{
    Cxd90045CamPigState *s = opaque;
    return s->still_capture;
}

static const VMStateDescription vmstate_cxd90045_campig_still = {
    .name = "cxd90045-campig/still",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = campig_still_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(sgc2_timer, Cxd90045CamPigState),
        VMSTATE_TIMER_PTR(sgc3_timer, Cxd90045CamPigState),
        VMSTATE_TIMER_PTR(sub_sgc_timer, Cxd90045CamPigState),
        VMSTATE_END_OF_LIST()
    }
};

static bool campig_iif1_needed(void *opaque)
{
    Cxd90045CamPigState *s = opaque;
    return s->iif1_model;
}

static const VMStateDescription vmstate_cxd90045_campig_iif1 = {
    .name = "cxd90045-campig/iif1",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = campig_iif1_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR_ARRAY(iif1_timer, Cxd90045CamPigState, 3),
        VMSTATE_END_OF_LIST()
    }
};

static bool campig_sgc_extra_needed(void *opaque)
{
    Cxd90045CamPigState *s = opaque;
    if (s->still_capture) {
        return false;
    }
    return timer_pending(s->sgc2_timer) ||
           timer_pending(s->sgc3_timer) ||
           timer_pending(s->sub_sgc_timer);
}

static const VMStateDescription vmstate_cxd90045_campig_sgc_extra = {
    .name = "cxd90045-campig/sgc-extra",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = campig_sgc_extra_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(sgc2_timer, Cxd90045CamPigState),
        VMSTATE_TIMER_PTR(sgc3_timer, Cxd90045CamPigState),
        VMSTATE_TIMER_PTR(sub_sgc_timer, Cxd90045CamPigState),
        VMSTATE_END_OF_LIST()
    }
};

static int campig_post_load(void *opaque, int version_id)
{
    Cxd90045CamPigState *s = opaque;

    (void)version_id;
    sgc1_update_timing_cache(s);
    return 0;
}

static const VMStateDescription vmstate_cxd90045_campig = {
    .name = "cxd90045-campig",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = campig_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Cxd90045CamPigState, CAMPIG_MAX_WORDS),
        VMSTATE_UINT32(st48, Cxd90045CamPigState),
        VMSTATE_UINT32(st4c, Cxd90045CamPigState),
        VMSTATE_UINT32(armed, Cxd90045CamPigState),
        VMSTATE_BOOL(sg_cmp, Cxd90045CamPigState),
        VMSTATE_BOOL(sg_hold, Cxd90045CamPigState),
        VMSTATE_INT64(sg_end_ns, Cxd90045CamPigState),
        VMSTATE_BOOL(ydet_dirty, Cxd90045CamPigState),
        VMSTATE_UINT32(frames, Cxd90045CamPigState),
        VMSTATE_TIMER_PTR(timer, Cxd90045CamPigState),
        VMSTATE_TIMER_PTR(iif_timer, Cxd90045CamPigState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxd90045_campig_still,
        &vmstate_cxd90045_campig_iif1,
        &vmstate_cxd90045_campig_sgc_extra,
        NULL
    }
};

static void campig_get_timing_int(Object *obj, Visitor *v, const char *name,
                                  void *opaque, Error **errp)
{
    Cxd90045CamPigState *s = CXD90045_CAMPIG(obj);
    int64_t val = 0;

    if (strcmp(name, "sgc1-hmax") == 0) {
        val = s->sgc1_hmax;
    } else if (strcmp(name, "sgc1-vmax") == 0) {
        val = s->sgc1_vmax;
    } else if (strcmp(name, "sgc1-frame-ns") == 0) {
        val = (int64_t)s->sgc1_frame_ns;
    }
    visit_type_int64(v, name, &val, errp);
}

static void campig_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = campig_realize;
    dc->unrealize = campig_unrealize;
    dc->vmsd = &vmstate_cxd90045_campig;
    device_class_set_legacy_reset(dc, campig_reset);
    device_class_set_props(dc, campig_props);
    object_class_property_add(klass, "sgc1-hmax", "int",
                              campig_get_timing_int, NULL, NULL, NULL);
    object_class_property_add(klass, "sgc1-vmax", "int",
                              campig_get_timing_int, NULL, NULL, NULL);
    object_class_property_add(klass, "sgc1-frame-ns", "int",
                              campig_get_timing_int, NULL, NULL, NULL);
}

static const TypeInfo campig_info = {
    .name = TYPE_CXD90045_CAMPIG,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Cxd90045CamPigState),
    .class_init = campig_class_init,
};

/* -------------------------------------------------------------------------
 * CXD90045 AIF DMA channel group (0xF3881000 RC0, 0xF3501000, etc.)
 * ------------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(Cxd90045AifState, CXD90045_AIF)

#define AIF_MAX_CH       6
#define AIF_MAX_MMIO_SZ  0x2000
#define AIF_DONE_NS          2000000ULL /* Experimental virtual transfer time. */
#define AIF_VFX1_DONE_NS     (20ULL * SCALE_US) /* VFX1 drain stage. */
#define AIF_VFX_SRAM_DONE_NS (20ULL * SCALE_US) /* VFX-F380/F390 SRAM drain stage. */
#define AIF_CH_BIT(ch)   (1u << (4 * (ch)))
#define AIF_CRAW_FRAMES  4

struct Cxd90045AifState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    QEMUTimer *done_timer;
    qemu_irq irq[5]; /* 0..1 standard AIF, 2..4 RCRAW slice ch0..2 (70..72) */

    uint32_t regs[AIF_MAX_MMIO_SZ / 4];
    uint32_t st;
    uint32_t armed;
    uint32_t pending;
    uint32_t writes_logged;
    /*
     * Still cRAW2 frames seen by the FE AIF: 1 MiB-aligned buffer base,
     * row pitch (= RAW width in bytes, 1 B/px) and rows.
     */
    uint32_t craw_base[AIF_CRAW_FRAMES];
    uint32_t craw_w[AIF_CRAW_FRAMES];
    uint32_t craw_h[AIF_CRAW_FRAMES];
    uint32_t craw_next;

    /* properties */
    uint32_t nch;
    uint32_t mmio_size;
    bool frame_sync;
    bool vfx_box8;
    int32_t liveview_ch;
    uint32_t irq0_mask;
    uint32_t irq1_mask;
    uint64_t mmio_base;
    const Cxd90045LiveViewSource *lv_src;
};

static void aif_update_irq(Cxd90045AifState *s)
{
    uint32_t p = s->st & s->regs[0x08 >> 2];

    qemu_set_irq(s->irq[0], (p & s->irq0_mask) != 0);
    qemu_set_irq(s->irq[1], (p & s->irq1_mask) != 0);
}

static bool aif_dram_range_ok(uint32_t base, uint64_t span)
{
    if (span == 0) {
        return false;
    }
    if (base >= 0x04000000u && (uint64_t)base + span <= 0x40000000ULL) {
        return true;
    }
    if (base >= 0x80000000u && (uint64_t)base + span <= 0xBF800000ULL) {
        return true;
    }
    if (base >= 0xFE060000u && (uint64_t)base + span <= 0xFE800000ULL) {
        return true;
    }
    return false;
}

static bool aif_write_liveview_plane(Cxd90045AifState *s, unsigned ch)
{
    hwaddr cb = 0x200 + 0x80 * ch;
    uint32_t ctrl  = s->regs[(cb + 0x00) >> 2];
    uint32_t base  = s->regs[(cb + 0x20) >> 2];
    uint32_t lb    = s->regs[(cb + 0x24) >> 2];
    uint32_t skip  = s->regs[(cb + 0x28) >> 2];
    uint32_t lines = (s->regs[(cb + 0x2C) >> 2] & 0x3fffu) + 1u;
    uint64_t pitch = (uint64_t)lb + skip;
    uint64_t span;
    g_autofree uint8_t *row = NULL;

    if (!s->lv_src || (ctrl & 0x800u) || lb == 0 || lb > 8192 ||
        lines == 0 || lines > 4096 || pitch > 16384) {
        qemu_log_mask(LOG_GUEST_ERROR, "cxd90045-aif: unsupported Y8 layout "
                      "(ctrl=%#x, lb=%u, skip=%u, lines=%u)\n",
                      ctrl, lb, skip, lines);
        return false;
    }
    span = pitch * (lines - 1u) + lb;
    /* Restrict DMA writes strictly to guest heap/framebuffers in RAM0/RAM1. */
    if (base < 0x04800000u || !aif_dram_range_ok(base, span)) {
        qemu_log_mask(LOG_GUEST_ERROR, "cxd90045-aif: invalid Y8 PA %#x\n",
                      base);
        return false;
    }

    row = g_malloc(lb);
    for (uint32_t y = 0; y < lines; y++) {
        for (uint32_t x = 0; x < lb; x++) {
            row[x] = cxd90045_liveview_sample(s->lv_src, x, y, lb, lines);
        }
        if (address_space_write(&address_space_memory,
                                (hwaddr)base + (uint64_t)y * pitch,
                                MEMTXATTRS_UNSPECIFIED, row, lb) != MEMTX_OK) {
            qemu_log_mask(LOG_GUEST_ERROR, "cxd90045-aif: Y8 DMA failed "
                          "at PA %#x, row %u\n", base, y);
            return false;
        }
    }
    if (s->writes_logged < 8) {
        s->writes_logged++;
        fprintf(stderr, "[AIF-LV] t=%" PRId64 " ch+%#x -> PA 0x%08x lb=0x%x skip=0x%x "
                "lines=%u sample0=0x%02x\n",
                qemu_clock_get_ms(QEMU_CLOCK_VIRTUAL), (unsigned)cb, base, lb, skip, lines,
                row[0]);
    }
    return true;
}

/*
 * Distinguish RcDriver DRAM-to-DRAM resizer/copy (ExecCmd_SDF_CopyImage_Res2Buf
 * / Stage_Develop) from synthetic sensor live-view: when ch0 or ch1 is armed
 * as a DRAM-READ channel ((ctrl & 0x800) != 0) with a valid DRAM source PA,
 * resample/copy UYVY macropixels into every armed DRAM-WRITE channel instead
 * of stripping ch0 or overwriting with the live-view grayscale ramp.
 */

static int aif_find_dram_read_ch(const Cxd90045AifState *s, uint32_t mask)
{
    for (unsigned ch = 0; ch < s->nch; ch++) {
        if (!(mask & AIF_CH_BIT(ch))) {
            continue;
        }
        hwaddr cb = 0x200 + 0x80 * ch;
        uint32_t ctrl = s->regs[(cb + 0x00) >> 2];
        uint32_t base = s->regs[(cb + 0x20) >> 2];
        uint32_t lb = s->regs[(cb + 0x24) >> 2];
        if ((ctrl & 0x800u) && lb >= 4 && lb <= 32768 &&
            aif_dram_range_ok(base, lb)) {
            return (int)ch;
        }
    }
    /* 4-channel RC AIFs (e.g. RC1 0xF3981000): still develop ch0 -> ch1. */
    if (s->nch == 4 &&
        (mask & (AIF_CH_BIT(0) | AIF_CH_BIT(1))) == (AIF_CH_BIT(0) | AIF_CH_BIT(1)) &&
        !(mask & AIF_CH_BIT(3))) {
        uint32_t ctrl = s->regs[0x200 >> 2];
        uint32_t base = s->regs[0x220 >> 2];
        uint32_t lb = s->regs[0x224 >> 2];
        if (lb >= 4 && lb <= 32768 && aif_dram_range_ok(base, lb)) {
            qemu_log_mask(LOG_UNIMP,
                          "cxd90045.aif[0x%08" HWADDR_PRIx
                          "]: rc still ch0 ctrl=0x%x base=0x%08x lb=0x%x\n",
                          s->mmio_base, ctrl, base, lb);
            return 0;
        }
    }
    /* 2-channel VFX/resizer AIF (e.g. 0xF30A1000): ch0 is DRAM read, ch1 is DRAM write. */
    if (s->nch == 2 && (mask & AIF_CH_BIT(0))) {
        uint32_t base = s->regs[0x220 >> 2];
        uint32_t lb = s->regs[0x224 >> 2];
        if (lb >= 4 && lb <= 32768 && aif_dram_range_ok(base, lb)) {
            return 0;
        }
    }
    return -1;
}

/*
 * E6400005: a 1280x720 UYVY plane at pitch 1920 is reduced to 160x90.
 * The firmware programs a step of 8.0 and first centre of 3.5 in both
 * axes on VFX0 or VFX1. Match the AIF geometry only. The coefficients
 * and rounding of the physical resizer are unknown.
 */
static bool aif_vfx_box8_request(const Cxd90045AifState *s, uint32_t mask)
{
    return s->vfx_box8 && s->nch == 2 &&
           (s->mmio_base == 0xF30A1000 || s->mmio_base == 0xF30B1000) &&
           mask == (AIF_CH_BIT(0) | AIF_CH_BIT(1)) &&
           s->regs[0x200 >> 2] == 1 && s->regs[0x280 >> 2] == 1 &&
           s->regs[0x224 >> 2] == 2560 && s->regs[0x228 >> 2] == 1280 &&
           (s->regs[0x22c >> 2] & 0x3fff) == 719 &&
           s->regs[0x2a4 >> 2] == 320 && s->regs[0x2a8 >> 2] == 0 &&
           (s->regs[0x2ac >> 2] & 0x3fff) == 89;
}

static bool aif_vfx_ram(uint32_t addr, hwaddr size, bool write)
{
    hwaddr offset, span = size;
    MemoryRegion *mr;

    if (!aif_dram_range_ok(addr, size)) {
        return false;
    }
    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, addr, &offset, &span,
                                 write, MEMTXATTRS_UNSPECIFIED);
    return span >= size && memory_region_is_ram(mr) &&
           !memory_region_is_rom(mr) && !memory_region_is_ram_device(mr);
}

static bool aif_vfx_box8(Cxd90045AifState *s)
{
    uint32_t src = s->regs[0x220 >> 2], dst = s->regs[0x2a0 >> 2];
    g_autofree uint8_t *rows = NULL;
    g_autofree uint8_t *out = NULL;

    if (!aif_vfx_ram(src, 719 * 3840 + 2560, false) ||
        !aif_vfx_ram(dst, 90 * 320, true)) {
        return false;
    }
    /* Finish reading all input, even for overlapping buffers, before DMA. */
    rows = g_malloc(8 * 2560);
    out = g_malloc(90 * 320);
    for (unsigned y = 0; y < 90; y++) {
        for (unsigned row = 0; row < 8; row++) {
            if (address_space_read(&address_space_memory,
                                   src + (8 * y + row) * 3840,
                                   MEMTXATTRS_UNSPECIFIED, rows + row * 2560,
                                   2560) != MEMTX_OK) {
                return false;
            }
        }
        for (unsigned pair = 0; pair < 80; pair++) {
            /* Each Y covers eight pixels. Cb and Cr cover eight pairs. */
            unsigned sum[4] = { 0 };
            for (unsigned row = 0; row < 8; row++) {
                const uint8_t *p = rows + row * 2560 + pair * 32;
                for (unsigned i = 0; i < 8; i++, p += 4) {
                    sum[0] += p[0];
                    sum[2] += p[2];
                    sum[i < 4 ? 1 : 3] += p[1] + p[3];
                }
            }
            for (unsigned k = 0; k < 4; k++) {
                out[y * 320 + pair * 4 + k] = (sum[k] + 32) >> 6;
            }
        }
    }
    return address_space_write(&address_space_memory, dst,
                               MEMTXATTRS_UNSPECIFIED, out, 90 * 320) == MEMTX_OK;
}

static void aif_copy_dram_to_dram(Cxd90045AifState *s, unsigned src_ch,
                                  uint32_t mask)
{
    hwaddr src_cb = 0x200 + 0x80 * src_ch;
    uint32_t src_base = s->regs[(src_cb + 0x20) >> 2];
    uint32_t src_lb = s->regs[(src_cb + 0x24) >> 2];
    uint32_t src_skip = s->regs[(src_cb + 0x28) >> 2];
    uint32_t src_lines = (s->regs[(src_cb + 0x2C) >> 2] & 0x3fffu) + 1u;
    uint64_t src_pitch = (uint64_t)src_lb + src_skip;

    if (!src_lb || src_lb > 32768 || !src_lines || src_lines > 8192 ||
        src_pitch > 65536 ||
        !aif_dram_range_ok(src_base, src_pitch * (src_lines - 1) + src_lb)) {
        return;
    }

    g_autofree uint8_t *srow = g_malloc(src_lb);
    for (unsigned dst_ch = 0; dst_ch < s->nch; dst_ch++) {
        if (dst_ch == src_ch || !(mask & AIF_CH_BIT(dst_ch))) {
            continue;
        }
        hwaddr dst_cb = 0x200 + 0x80 * dst_ch;
        uint32_t dst_ctrl = s->regs[(dst_cb + 0x00) >> 2];
        uint32_t dst_base = s->regs[(dst_cb + 0x20) >> 2];
        uint32_t dst_lb = s->regs[(dst_cb + 0x24) >> 2];
        uint32_t dst_skip = s->regs[(dst_cb + 0x28) >> 2];
        uint32_t dst_lines = (s->regs[(dst_cb + 0x2C) >> 2] & 0x3fffu) + 1u;
        uint64_t dst_pitch = (uint64_t)dst_lb + dst_skip;

        if ((dst_ctrl & 0x800u) || !dst_lb || dst_lb > 32768 ||
            !dst_lines || dst_lines > 8192 || dst_pitch > 65536 ||
            !aif_dram_range_ok(dst_base, dst_pitch * (dst_lines - 1) + dst_lb)) {
            continue;
        }
        g_autofree uint8_t *drow = g_malloc(dst_lb);
        bool bayer_src = (src_lines >= 3000 && (src_lb & 3u) == 0 &&
                          (dst_lb & 3u) == 0 && src_lb >= 8 && dst_lb >= 4);
        bool uyvy_pair = (!bayer_src && (src_lb & 3u) == 0 &&
                          (dst_lb & 3u) == 0 && src_lb >= 4 && dst_lb >= 4);
        g_autofree uint8_t *srow_odd = bayer_src ? g_malloc(src_lb) : NULL;
        uint32_t src_mp = src_lb / 4;
        uint32_t dst_mp = dst_lb / 4;
        for (uint32_t dy = 0; dy < dst_lines; dy++) {
            uint32_t sy = (uint32_t)(((uint64_t)dy * src_lines) / dst_lines);
            if (bayer_src) {
                uint32_t sy_e = MIN(sy & ~1u, src_lines - 2);
                address_space_read(&address_space_memory,
                                   (hwaddr)src_base + (uint64_t)sy_e * src_pitch,
                                   MEMTXATTRS_UNSPECIFIED, srow, src_lb);
                address_space_read(&address_space_memory,
                                   (hwaddr)src_base + (uint64_t)(sy_e + 1) * src_pitch,
                                   MEMTXATTRS_UNSPECIFIED, srow_odd, src_lb);
                for (uint32_t dm = 0; dm < dst_mp; dm++) {
                    uint32_t sm = (uint32_t)(((uint64_t)dm * src_mp) / dst_mp);
                    int r8 = MIN(255, lduw_le_p(srow + sm * 4 + 0) >> 6);
                    int g8 = MIN(255, (lduw_le_p(srow + sm * 4 + 2) +
                                       lduw_le_p(srow_odd + sm * 4 + 0)) >> 7);
                    int b8 = MIN(255, lduw_le_p(srow_odd + sm * 4 + 2) >> 6);
                    uint8_t yv = MIN(255, MAX(0, (77 * r8 + 150 * g8 + 29 * b8 + 128) >> 8));
                    uint8_t cb = MIN(255, MAX(0, 128 + ((-43 * r8 - 85 * g8 + 128 * b8 + 128) >> 8)));
                    uint8_t cr = MIN(255, MAX(0, 128 + ((128 * r8 - 107 * g8 - 21 * b8 + 128) >> 8)));
                    drow[dm * 4 + 0] = cb;
                    drow[dm * 4 + 1] = yv;
                    drow[dm * 4 + 2] = cr;
                    drow[dm * 4 + 3] = yv;
                }
            } else {
                address_space_read(&address_space_memory,
                                   (hwaddr)src_base + (uint64_t)sy * src_pitch,
                                   MEMTXATTRS_UNSPECIFIED, srow, src_lb);
                if (uyvy_pair) {
                    for (uint32_t dm = 0; dm < dst_mp; dm++) {
                        uint32_t sm = (uint32_t)(((uint64_t)dm * src_mp) / dst_mp);
                        memcpy(drow + dm * 4, srow + sm * 4, 4);
                    }
                } else {
                    for (uint32_t dx = 0; dx < dst_lb; dx++) {
                        uint32_t sx = (uint32_t)(((uint64_t)dx * src_lb) / dst_lb);
                        drow[dx] = srow[sx];
                    }
                }
            }
            address_space_write(&address_space_memory,
                                (hwaddr)dst_base + (uint64_t)dy * dst_pitch,
                                MEMTXATTRS_UNSPECIFIED, drow, dst_lb);
        }
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.aif: copy ch%u(0x%08x %ux%u) -> ch%u(0x%08x %ux%u)\n",
                      src_ch, src_base, src_lb, src_lines,
                      dst_ch, dst_base, dst_lb, dst_lines);
    }
}

/*
 * Still capture through the FE AIF (E0822).  On ILCE-6400 2.00 and
 * ILCE-7RM4A 1.13 the RAW frame the firmware stores as the ARW strip is a
 * cRAW2 buffer (1 byte per pixel, row pitch = RAW width, 1 MiB-aligned
 * base): ILCE-6400 6048 x 4024 at 0x96000000, ILCE-7RM4A 9600 x 6376 at
 * 0x8EC00000.  The firmware arms several FE AIF channels on the same buffer
 * (the whole frame or half of it, vertical stripes, every m-th row).  Every
 * still channel that starts inside a recorded frame is filled from the same
 * image, byte by byte by address (frame offset F: row F / width, column
 * F % width), so the buffer holds eight cRAW2 colour bars whatever channels
 * run and in whatever order.
 *
 * Before any channel of a frame event is filled, the frame of each 1 MiB-
 * aligned buffer is (re)defined by the channels of the event that can define
 * one (pitch a multiple of 32 within 2048..16384 bytes, 1000..8192 lines of
 * at least 2048 bytes, each inside one pitch): the one with the most lines,
 * then the smallest pitch.  That is the whole frame (or a half of it) rather
 * than a channel that reads every m-th row.  A new frame drops older ones
 * that overlap it; otherwise a recorded frame stays until its buffer is
 * redefined or its slot is reused.
 */
static int aif_craw2_frame_at(Cxd90045AifState *s, uint32_t fb)
{
    for (unsigned i = 0; i < AIF_CRAW_FRAMES; i++) {
        if (s->craw_w[i] && s->craw_base[i] == fb) {
            return (int)i;
        }
    }
    return -1;
}

static int aif_craw2_frame_containing(Cxd90045AifState *s, uint32_t base)
{
    for (unsigned i = 0; i < AIF_CRAW_FRAMES; i++) {
        uint64_t size = (uint64_t)s->craw_w[i] * s->craw_h[i];

        if (s->craw_w[i] && base >= s->craw_base[i] &&
            (uint64_t)base < (uint64_t)s->craw_base[i] + size) {
            return (int)i;
        }
    }
    return -1;
}

static bool aif_craw2_can_define(uint32_t base, uint32_t lb, uint32_t skip,
                                 uint32_t lines)
{
    uint64_t pitch = (uint64_t)lb + skip;

    return !(pitch & 31u) && pitch >= 2048 && pitch <= 16384 &&
           lines >= 1000 && lines <= 8192 && lb >= 2048 &&
           (base & 0xFFFFFu) + (uint64_t)lb <= pitch;
}

static void aif_craw2_define_frames(Cxd90045AifState *s, uint32_t mask)
{
    for (unsigned ch = 0; ch < s->nch; ch++) {
        hwaddr cb = 0x200 + 0x80 * ch;
        uint32_t base = s->regs[(cb + 0x20) >> 2];
        uint32_t lb = s->regs[(cb + 0x24) >> 2];
        uint32_t skip = s->regs[(cb + 0x28) >> 2];
        uint32_t lines = (s->regs[(cb + 0x2C) >> 2] & 0x3fffu) + 1u;
        uint32_t fb = base & ~0xFFFFFu;
        bool best = true;

        if (!(mask & AIF_CH_BIT(ch)) || (s->regs[cb >> 2] & 0x800u) ||
            base < 0x04800000u || !aif_craw2_can_define(base, lb, skip, lines)) {
            continue;
        }
        /* Is another definer of this event on the same buffer better? */
        for (unsigned o = 0; o < s->nch && best; o++) {
            hwaddr ob = 0x200 + 0x80 * o;
            uint32_t obase = s->regs[(ob + 0x20) >> 2];
            uint32_t olb = s->regs[(ob + 0x24) >> 2];
            uint32_t oskip = s->regs[(ob + 0x28) >> 2];
            uint32_t olines = (s->regs[(ob + 0x2C) >> 2] & 0x3fffu) + 1u;

            if (o == ch || !(mask & AIF_CH_BIT(o)) ||
                (s->regs[ob >> 2] & 0x800u) || (obase & ~0xFFFFFu) != fb ||
                !aif_craw2_can_define(obase, olb, oskip, olines)) {
                continue;
            }
            if (olines > lines ||
                (olines == lines && (uint64_t)olb + oskip < (uint64_t)lb + skip) ||
                (olines == lines && (uint64_t)olb + oskip == (uint64_t)lb + skip &&
                 o < ch)) {
                best = false;
            }
        }
        if (!best) {
            continue;
        }
        int f = aif_craw2_frame_at(s, fb);
        if (f < 0) {
            f = (int)(s->craw_next++ % AIF_CRAW_FRAMES);
        }
        s->craw_base[f] = fb;
        s->craw_w[f] = lb + skip;
        s->craw_h[f] = lines;
        /* Drop older frames that overlap this one. */
        uint64_t end = (uint64_t)fb + (uint64_t)s->craw_w[f] * lines;
        for (unsigned i = 0; i < AIF_CRAW_FRAMES; i++) {
            uint64_t ib = s->craw_base[i];

            if (i != (unsigned)f && s->craw_w[i] && ib < end &&
                ib + (uint64_t)s->craw_w[i] * s->craw_h[i] > fb) {
                s->craw_w[i] = 0;
                s->craw_h[i] = 0;
                s->craw_base[i] = 0;
            }
        }
    }
}

static bool aif_fill_craw2_still(Cxd90045AifState *s, uint32_t base,
                                 uint32_t lb, uint32_t skip, uint32_t lines)
{
    uint64_t pitch = (uint64_t)lb + skip;
    int f = aif_craw2_frame_containing(s, base);

    if (f < 0 || lb == 0 || lines == 0) {
        return false;
    }

    uint32_t w = s->craw_w[f];
    uint64_t frame_end = (uint64_t)w * s->craw_h[f];
    uint64_t off = base - s->craw_base[f];
    if (!aif_dram_range_ok(base, pitch * (lines - 1) + lb)) {
        return false;
    }
    g_autofree uint8_t *rows = g_malloc(2 * (size_t)w);
    cxd90045_craw2_encode_bars_row(rows, w, w, 0);
    cxd90045_craw2_encode_bars_row(rows + w, w, w, 1);
    g_autofree uint8_t *line = g_malloc(MIN((uint64_t)lb, frame_end - off));
    for (uint32_t y = 0; y < lines; y++) {
        uint64_t f0 = off + (uint64_t)y * pitch;
        uint32_t n = 0;

        while (n < lb && f0 + n < frame_end) {
            uint64_t fo = f0 + n;
            uint32_t col = (uint32_t)(fo % w);
            uint32_t seg = MIN(lb - n, w - col);
            seg = (uint32_t)MIN((uint64_t)seg, frame_end - fo);
            memcpy(line + n, rows + ((fo / w) & 1) * w + col, seg);
            n += seg;
        }
        if (n == 0) {
            break;
        }
        address_space_write(&address_space_memory,
                            (hwaddr)base + (uint64_t)y * pitch,
                            MEMTXATTRS_UNSPECIFIED, line, n);
    }
    return true;
}

static void aif_fill_bayer_if_still(Cxd90045AifState *s, uint32_t mask)
{
    aif_craw2_define_frames(s, mask);
    for (unsigned ch = 0; ch < s->nch; ch++) {
        if (!(mask & AIF_CH_BIT(ch))) {
            continue;
        }
        hwaddr cb = 0x200 + 0x80 * ch;
        uint32_t ctrl = s->regs[(cb + 0x00) >> 2];
        uint32_t base = s->regs[(cb + 0x20) >> 2];
        uint32_t lb = s->regs[(cb + 0x24) >> 2];
        uint32_t skip = s->regs[(cb + 0x28) >> 2];
        uint32_t lines = (s->regs[(cb + 0x2C) >> 2] & 0x3fffu) + 1u;
        uint64_t pitch = (uint64_t)lb + skip;
        if (!(ctrl & 0x800u) && base >= 0x04800000u &&
            aif_fill_craw2_still(s, base, lb, skip, lines)) {
            continue;
        }
        if ((ctrl & 0x800u) || base < 0x04800000u || lb < 2048 || lb > 16384 ||
            lines < 512 || lines > 6000 ||
            !aif_dram_range_ok(base, pitch * (lines - 1) + lb)) {
            continue;
        }
        /* Populate 14-bit RGGB color-bar Bayer rows for still sensor readout */
        uint32_t npx = lb / 2;
        g_autofree uint16_t *brow = g_malloc(npx * sizeof(uint16_t));
        static const uint16_t bar_rgb[8][3] = {
            { 14800, 14800, 14800 }, { 14800, 14800,  1024 },
            {  1024, 14800, 14800 }, {  1024, 14800,  1024 },
            { 14800,  1024, 14800 }, { 14800,  1024,  1024 },
            {  1024,  1024, 14800 }, {  1024,  1024,  1024 },
        };
        for (uint32_t y = 0; y < lines; y++) {
            for (uint32_t x = 0; x < npx; x++) {
                unsigned bar = (x * 8) / npx;
                uint16_t v;
                if ((y & 1) == 0) {
                    v = (x & 1) ? bar_rgb[bar][1] : bar_rgb[bar][0]; /* R G */
                } else {
                    v = (x & 1) ? bar_rgb[bar][2] : bar_rgb[bar][1]; /* G B */
                }
                brow[x] = cpu_to_le16(v);
            }
            address_space_write(&address_space_memory,
                                (hwaddr)base + (uint64_t)y * pitch,
                                MEMTXATTRS_UNSPECIFIED, brow, npx * 2);
        }
    }
}

const uint8_t *cxd90045_bar_uyvy(unsigned x, unsigned width)
{
    /* ITU-R BT.601 8-bar SMPTE UYVY macropixels (Cb, Y0, Cr, Y1) */
    static const uint8_t bar_uyvy[8][4] = {
        { 128, 235, 128, 235 }, /* white */
        {  16, 210, 146, 210 }, /* yellow */
        { 166, 170,  16, 170 }, /* cyan */
        {  54, 145,  34, 145 }, /* green */
        { 202, 106, 222, 106 }, /* magenta */
        {  90,  81, 240,  81 }, /* red */
        { 240,  41, 110,  41 }, /* blue */
        { 128,  16, 128,  16 }, /* black */
    };

    return bar_uyvy[MIN(7u, (unsigned)((uint64_t)x * 8 / width))];
}

static void aif_fill_rc1_still_uyvy(Cxd90045AifState *s, uint32_t mask)
{
    for (unsigned ch = 0; ch < s->nch; ch++) {
        if (!(mask & AIF_CH_BIT(ch))) {
            continue;
        }
        hwaddr cb = 0x200 + 0x80 * ch;
        uint32_t ctrl = s->regs[(cb + 0x00) >> 2];
        uint32_t base = s->regs[(cb + 0x20) >> 2];
        uint32_t lb = s->regs[(cb + 0x24) >> 2];
        uint32_t skip = s->regs[(cb + 0x28) >> 2];
        uint32_t lines = (s->regs[(cb + 0x2C) >> 2] & 0x3fffu) + 1u;
        uint64_t pitch = (uint64_t)lb + skip;

        if ((ctrl & 0x800u) || lb < 256 || lb > 32768 || (lb & 3u) ||
            lines < 64 || lines > 8192 || pitch > 65536 ||
            !aif_dram_range_ok(base, pitch * (lines - 1u) + lb)) {
            continue;
        }

        uint32_t full_px = MAX((uint32_t)(pitch / 2u), lb / 2u);
        uint32_t x0_px = ((base & 0xFFFFFu) < pitch ? (base & 0xFFFFFu) : 0u) / 2u;
        uint32_t strip_mp = lb / 4u;
        g_autofree uint8_t *row = g_malloc(lb);
        Cxd90045DfeFrameInfo dfe_f;
        bool have_dfe = cxd90045_dfe_get_last_frame(&dfe_f);
        g_autofree uint16_t *bayer_even = have_dfe ? g_malloc(dfe_f.width * sizeof(uint16_t)) : NULL;
        g_autofree uint16_t *bayer_odd = have_dfe ? g_malloc(dfe_f.width * sizeof(uint16_t)) : NULL;
        uint32_t b_black = (have_dfe && dfe_f.max_val >= 0x3FFFu) ? 0x0200u : 0x0040u;
        uint32_t b_span = (have_dfe && dfe_f.max_val > b_black) ? (dfe_f.max_val - b_black) : 1u;

        for (uint32_t y = 0; y < lines; y++) {
            if (have_dfe) {
                uint32_t by = (((uint64_t)y * dfe_f.height) / lines) & ~1u;
                if (by + 1u >= dfe_f.height) {
                    by = (dfe_f.height >= 2u) ? (dfe_f.height - 2u) : 0u;
                }
                address_space_read(&address_space_memory,
                                   (hwaddr)dfe_f.pa + (hwaddr)by * dfe_f.stride_bytes,
                                   MEMTXATTRS_UNSPECIFIED, bayer_even,
                                   dfe_f.width * sizeof(uint16_t));
                address_space_read(&address_space_memory,
                                   (hwaddr)dfe_f.pa + (hwaddr)(by + 1u) * dfe_f.stride_bytes,
                                   MEMTXATTRS_UNSPECIFIED, bayer_odd,
                                   dfe_f.width * sizeof(uint16_t));
            }
            for (uint32_t m = 0; m < strip_mp; m++) {
                uint32_t gx = x0_px + m * 2u;
                if (have_dfe) {
                    uint32_t bx = (((uint64_t)gx * dfe_f.width) / full_px) & ~1u;
                    if (bx + 1u >= dfe_f.width) {
                        bx = (dfe_f.width >= 2u) ? (dfe_f.width - 2u) : 0u;
                    }
                    uint32_t r_raw = le16_to_cpu(bayer_even[bx]);
                    uint32_t gr_raw = le16_to_cpu(bayer_even[bx + 1u]);
                    uint32_t gb_raw = le16_to_cpu(bayer_odd[bx]);
                    uint32_t b_raw = le16_to_cpu(bayer_odd[bx + 1u]);
                    uint32_t g_raw = (gr_raw + gb_raw) / 2u;
                    int r8 = (int)(((r_raw > b_black ? r_raw - b_black : 0u) * 255u + b_span / 2u) / b_span);
                    int g8 = (int)(((g_raw > b_black ? g_raw - b_black : 0u) * 255u + b_span / 2u) / b_span);
                    int b8 = (int)(((b_raw > b_black ? b_raw - b_black : 0u) * 255u + b_span / 2u) / b_span);
                    if (r8 > 255) r8 = 255;
                    if (g8 > 255) g8 = 255;
                    if (b8 > 255) b8 = 255;
                    int yy = (66 * r8 + 129 * g8 + 25 * b8 + 128) >> 8;
                    int cb_val = (-38 * r8 - 74 * g8 + 112 * b8 + 128) >> 8;
                    int cr = (112 * r8 - 94 * g8 - 18 * b8 + 128) >> 8;
                    uint8_t yv = (uint8_t)MAX(16, MIN(235, yy + 16));
                    uint8_t cbv = (uint8_t)MAX(16, MIN(240, cb_val + 128));
                    uint8_t crv = (uint8_t)MAX(16, MIN(240, cr + 128));
                    row[m * 4 + 0] = cbv;
                    row[m * 4 + 1] = yv;
                    row[m * 4 + 2] = crv;
                    row[m * 4 + 3] = yv;
                } else if (s->lv_src && s->lv_src->kind == CXD90045_LV_PGM) {
                    uint8_t y0 = cxd90045_liveview_sample(s->lv_src, gx, y,
                                                          full_px, lines);
                    uint8_t y1 = cxd90045_liveview_sample(s->lv_src, gx + 1u, y,
                                                          full_px, lines);
                    row[m * 4 + 0] = 128;
                    row[m * 4 + 1] = y0;
                    row[m * 4 + 2] = 128;
                    row[m * 4 + 3] = y1;
                } else {
                    memcpy(row + m * 4, cxd90045_bar_uyvy(gx, full_px), 4);
                }
            }
            address_space_write(&address_space_memory,
                                (hwaddr)base + (uint64_t)y * pitch,
                                MEMTXATTRS_UNSPECIFIED, row, lb);
        }
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.aif[0xf3981000]: fill still uyvy ch%u "
                      "base=0x%08x lb=0x%x skip=0x%x lines=%u x0=%u\n",
                      ch, base, lb, skip, lines, x0_px);
    }
}

static uint32_t aif_ready_mask(Cxd90045AifState *s)
{
    uint32_t en = s->regs[0x08 >> 2];
    int src_ch = aif_find_dram_read_ch(s, s->pending);
    if (src_ch >= 0) {
        /* DRAM-to-DRAM RcDriver copy/resize: wait until at least one write ch is armed */
        for (unsigned ch = 0; ch < s->nch; ch++) {
            if ((int)ch != src_ch && (s->pending & AIF_CH_BIT(ch)) &&
                !(s->regs[(0x200 + 0x80 * ch) >> 2] & 0x800u)) {
                return s->pending;
            }
        }
        return 0;
    }
    if (s->liveview_ch >= 0) {
        if (s->nch >= 4 && (en & 0x0FF0u)) {
            uint32_t ready = s->pending;
            if (en & 0x00F0u) {
                uint32_t pair0 = AIF_CH_BIT(0) | AIF_CH_BIT(1);
                if ((ready & pair0) != pair0) {
                    ready &= ~pair0;
                }
            }
            if (en & 0x0F00u) {
                uint32_t pair1 = AIF_CH_BIT(2) | AIF_CH_BIT(3);
                if ((ready & pair1) != pair1) {
                    ready &= ~pair1;
                }
            }
            return ready;
        }
        uint32_t pair = AIF_CH_BIT(0) | AIF_CH_BIT(s->liveview_ch);
        return (s->pending & pair) == pair ? s->pending : (s->pending & ~pair);
    }
    if (s->mmio_base == 0xF3501000ULL && s->nch >= 4) {
        uint32_t ready = s->pending;
        if ((en & 0x00FFu) == 0x00FFu) {
            uint32_t pair0 = AIF_CH_BIT(0) | AIF_CH_BIT(1);
            if ((ready & pair0) != pair0) {
                ready &= ~pair0;
            }
        }
        if ((en & 0xFF00u) == 0xFF00u) {
            uint32_t pair1 = AIF_CH_BIT(2) | AIF_CH_BIT(3);
            if ((ready & pair1) != pair1) {
                ready &= ~pair1;
            }
        }
        return ready;
    }
    if (s->mmio_base == 0xF3981000ULL && s->nch >= 4) {
        uint32_t ready = s->pending;
        if (en & 0x00F0u) {
            uint32_t pair0 = AIF_CH_BIT(0) | AIF_CH_BIT(1);
            if ((ready & pair0) != pair0) {
                ready &= ~pair0;
            }
        }
        if (en & 0xF000u) {
            uint32_t pair1 = AIF_CH_BIT(2) | AIF_CH_BIT(3);
            if ((ready & pair1) != pair1) {
                ready &= ~pair1;
            }
        }
        return ready;
    }
    if (s->mmio_base == 0xF30B1000ULL && s->nch >= 2 && (en & 0x00F0u)) {
        uint32_t pair0 = AIF_CH_BIT(0) | AIF_CH_BIT(1);
        return (s->pending & pair0) == pair0 ? s->pending : 0;
    }
    if (s->mmio_base == 0xF3800000ULL || s->mmio_base == 0xF3900000ULL) {
        uint32_t req = en & 0x00011111u;
        if (req && (s->pending & req) != req) {
            return 0;
        }
    }
    return s->pending;
}

static void aif_schedule(Cxd90045AifState *s)
{
    uint64_t delay_ns = AIF_DONE_NS;

    if (s->mmio_base == 0xF30B1000ULL) {
        delay_ns = AIF_VFX1_DONE_NS;
    } else if (s->mmio_base == 0xF3800000ULL ||
               s->mmio_base == 0xF3900000ULL) {
        delay_ns = AIF_VFX_SRAM_DONE_NS;
    }

    if (aif_ready_mask(s)) {
        timer_mod(s->done_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + delay_ns);
    } else {
        timer_del(s->done_timer);
    }
}

static void aif_complete_mask(Cxd90045AifState *s, uint32_t mask)
{
    int src_ch = aif_find_dram_read_ch(s, mask);
    bool box8 = aif_vfx_box8_request(s, mask);
    uint32_t en = s->regs[0x08 >> 2];
    uint32_t lv_bits = 0;
    if (s->liveview_ch >= 0) {
        lv_bits = AIF_CH_BIT(0) | AIF_CH_BIT(s->liveview_ch);
        if (s->nch >= 4 && (en & 0x0FF0u)) {
            lv_bits = 0;
            if (en & 0x00F0u) {
                lv_bits |= AIF_CH_BIT(0) | AIF_CH_BIT(1);
            }
            if (en & 0x0F00u) {
                lv_bits |= AIF_CH_BIT(2) | AIF_CH_BIT(3);
            }
        }
    }

    if (src_ch >= 0 || box8) {
        if (box8) {
            if (!aif_vfx_box8(s)) {
                qemu_log_mask(LOG_GUEST_ERROR,
                              "cxd90045.aif: VFX box8 transfer failed\n");
                return;
            }
            qemu_log_mask(LOG_UNIMP,
                          "cxd90045.aif: VFX box8 0x%08x -> 0x%08x\n",
                          s->regs[0x220 >> 2], s->regs[0x2a0 >> 2]);
        } else {
            aif_copy_dram_to_dram(s, (unsigned)src_ch, mask);
        }
        if (s->nch == 2 && src_ch == 0 && (mask & 0x11u) == 0x11u &&
            s->mmio_base != 0) {
            uint32_t lli = 0;
            if (cxd90045_gpdmac1_consume_pbl_lli(s->mmio_base & ~0xFFFFULL,
                                                 &lli)) {
                uint32_t lli_dst =
                    (uint32_t)((s->mmio_base & ~0xFFFFULL) + 0x9000ULL);
                for (unsigned node = 0;
                     node < 16 && lli >= 0x04000000u &&
                     lli <= 0x40000000u - 16u;
                     node++) {
                    uint32_t l[4];
                    if (address_space_read(&address_space_memory, lli,
                                           MEMTXATTRS_UNSPECIFIED, l,
                                           sizeof(l)) != MEMTX_OK) {
                        break;
                    }
                    uint32_t l_src = le32_to_cpu(l[0]);
                    uint32_t l_dst = le32_to_cpu(l[1]);
                    uint32_t l_next = le32_to_cpu(l[2]);
                    uint32_t l_ctrl = le32_to_cpu(l[3]);
                    if (l_dst == lli_dst && (l_ctrl & 0xFFFu) >= 10u &&
                        l_src >= 0x04000000u &&
                        l_src <= 0x40000000u - 40u) {
                        uint32_t w[10];
                        if (address_space_read(&address_space_memory, l_src,
                                               MEMTXATTRS_UNSPECIFIED, w,
                                               sizeof(w)) == MEMTX_OK) {
                            uint32_t sb = le32_to_cpu(w[1]);
                            uint32_t slb = le32_to_cpu(w[2]);
                            uint32_t db = le32_to_cpu(w[6]);
                            uint32_t dlb = le32_to_cpu(w[7]);
                            if (sb >= 0x04000000u && sb < 0x40000000u &&
                                slb >= 4u && slb <= 32768u &&
                                db >= 0x04000000u && db < 0x40000000u &&
                                dlb >= 4u && dlb <= 32768u) {
                                s->regs[0x220 >> 2] = sb;
                                s->regs[0x224 >> 2] = slb;
                                s->regs[0x228 >> 2] = le32_to_cpu(w[3]);
                                s->regs[0x22C >> 2] = le32_to_cpu(w[4]);
                                s->regs[0x2A0 >> 2] = db;
                                s->regs[0x2A4 >> 2] = dlb;
                                s->regs[0x2A8 >> 2] = le32_to_cpu(w[8]);
                                s->regs[0x2AC >> 2] = le32_to_cpu(w[9]);
                                aif_copy_dram_to_dram(s, 0, 0x11u);
                            }
                        }
                    }
                    if (l_next == 0) {
                        break;
                    }
                    lli = l_next;
                }
            }
        }
    } else if (lv_bits && (mask & lv_bits)) {
        if ((mask & AIF_CH_BIT(s->liveview_ch)) &&
            !aif_write_liveview_plane(s, (unsigned)s->liveview_ch) &&
            !(s->nch >= 4 && (en & 0x0F00u))) {
            mask &= ~(AIF_CH_BIT(0) | AIF_CH_BIT(s->liveview_ch));
        }
        if (s->nch >= 2 && (en & 0x00F0u) && (mask & AIF_CH_BIT(1))) {
            (void)aif_write_liveview_plane(s, 1);
        }
    } else if (s->frame_sync) {
        aif_fill_bayer_if_still(s, mask);
    } else if (s->mmio_base == 0xF3981000ULL && !(mask & lv_bits)) {
        aif_fill_rc1_still_uyvy(s, mask);
    }
    for (unsigned ch = 0; ch < s->nch; ch++) {
        uint32_t bit = AIF_CH_BIT(ch);
        if (mask & bit) {
            hwaddr cb = 0x200 + 0x80 * ch;
            uint32_t ctrl = s->regs[(cb + 0x00) >> 2];
            uint32_t base = s->regs[(cb + 0x20) >> 2];
            uint32_t lb = s->regs[(cb + 0x24) >> 2];
            uint32_t skip = s->regs[(cb + 0x28) >> 2];
            uint32_t lines = (s->regs[(cb + 0x2C) >> 2] & 0x3fffu) + 1u;
            if ((!(ctrl & 0x800u) && base >= 0x04000000u) ||
                s->mmio_base == 0xF3981000ULL ||
                s->mmio_base == 0xF3800000ULL ||
                s->mmio_base == 0xF3900000ULL) {
                qemu_log_mask(LOG_UNIMP,
                              "cxd90045.aif[0x%08" HWADDR_PRIx
                              "]: %s ch%u ctrl=0x%x base=0x%08x lb=0x%x skip=0x%x lines=%u st=0x%x en=0x%x\n",
                              s->mmio_base, (ctrl & 0x800u) ? "rd" : "wr",
                              ch, ctrl, base, lb, skip, lines, s->st | mask,
                              s->regs[0x08 >> 2]);
            }
            s->regs[cb >> 2] &= ~1u;
            s->regs[(cb + 4) >> 2] &= ~0x80000000u;
        }
    }
    s->st |= mask;
    aif_update_irq(s);
}

static void aif_done_tick(void *opaque)
{
    Cxd90045AifState *s = opaque;
    uint32_t done = aif_ready_mask(s);

    s->pending &= ~done;
    if (done) {
        aif_complete_mask(s, done);
    }
}

static void aif_frame_in(void *opaque, int n, int level)
{
    Cxd90045AifState *s = opaque;
    uint32_t done = s->armed;

    if (level && done) {
        s->armed = 0;
        aif_complete_mask(s, done);
    }
}

static uint64_t aif_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045AifState *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t v = 0;

    if (w < s->mmio_size) {
        if (w == 0x00) {
            v = s->st;
        } else if (w == 0x04) {
            v = 0;
        } else {
            v = s->regs[w >> 2];
        }
    }
    return size == 4 ? v : (v >> sh) & ((1u << (size * 8)) - 1);
}

static void aif_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045AifState *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1) << sh;
    uint32_t v;

    if (w >= s->mmio_size) {
        return;
    }
    v = (s->regs[w >> 2] & ~m) | (((uint32_t)val << sh) & m);

    if (w == 0x00) {
        s->st &= ~(((uint32_t)val << sh) & m);
        aif_update_irq(s);
        return;
    }
    if (w == 0x08 || w == 0x0C) {
        s->regs[w >> 2] = v;
        aif_update_irq(s);
        if (w == 0x08 && !s->frame_sync && s->pending != 0) {
            aif_schedule(s);
        }
        return;
    }
    /* FE-AIF RCRAW slice channels ch0..2 (0x750..0x774, IRQs 70..72) */
    if (w == 0x754 || w == 0x764 || w == 0x774) {
        unsigned rch = (w - 0x754) >> 4;
        hwaddr st_off = 0x750 + 0x10 * rch;
        s->regs[st_off >> 2] &= ~v;
        qemu_set_irq(s->irq[2 + rch], (s->regs[st_off >> 2] & 0x20000000u) != 0);
        return;
    }
    if ((w == 0x700 || w == 0x718 || w == 0x750 || w == 0x760 || w == 0x770) &&
        s->mmio_size > 0x800) {
        s->regs[w >> 2] = v;
        if (v != 0) {
            for (unsigned rch = 0; rch < 3; rch++) {
                hwaddr st_off = 0x750 + 0x10 * rch;
                hwaddr sub_off = 0x724 + 8 * rch;
                if ((w == st_off && (v & 0x10000000u)) || w == 0x700 || w == 0x718) {
                    s->regs[sub_off >> 2] |= 0x200u;
                    s->regs[st_off >> 2] = (s->regs[st_off >> 2] & ~0x10000000u) |
                                           0x20000000u;
                    qemu_set_irq(s->irq[2 + rch], 1);
                }
            }
        }
        return;
    }
    if (w >= 0x200 && w < 0x200 + 0x80 * s->nch) {
        unsigned ch = (w - 0x200) >> 7;
        uint32_t bit = AIF_CH_BIT(ch);
        hwaddr reg = (w - 0x200) & 0x7f;

        if (reg == 0x00) {
            bool was = (s->regs[w >> 2] & 1u) != 0;
            s->regs[w >> 2] = v;
            if ((v & 1u) && !was) {
                s->regs[(w + 4) >> 2] |= 0x80000000u;
                if (s->frame_sync) {
                    s->armed |= bit;
                } else {
                    s->pending |= bit;
                    if (s->mmio_base == 0xF3881000ULL ||
                        s->mmio_base == 0xF3501000ULL ||
                        s->mmio_base == 0xF3981000ULL ||
                        s->mmio_base == 0xF30B1000ULL ||
                        s->mmio_base == 0xF3800000ULL ||
                        s->mmio_base == 0xF3900000ULL) {
                        qemu_log_mask(LOG_UNIMP,
                                      "cxd90045.aif[0x%08" HWADDR_PRIx
                                      "]: arm ch%u ctrl=0x%x base=0x%08x lb=0x%x lines=%u "
                                      "pending=0x%x\n",
                                      s->mmio_base, ch, v, s->regs[(w + 0x20) >> 2],
                                      s->regs[(w + 0x24) >> 2],
                                      (s->regs[(w + 0x2c) >> 2] & 0x3fffu) + 1u,
                                      s->pending);
                    }
                    aif_schedule(s);
                }
            } else if (!(v & 1u) && was) {
                s->armed &= ~bit;
                s->pending &= ~bit;
                s->regs[(w + 4) >> 2] &= ~0x80000000u;
                if (!s->frame_sync) {
                    aif_schedule(s);
                }
            }
            return;
        }
        if (reg == 0x04) {
            s->regs[w >> 2] = (v & ~0x80000000u) |
                              (s->regs[w >> 2] & 0x80000000u);
            return;
        }
    }
    s->regs[w >> 2] = v;
}

static const MemoryRegionOps aif_ops = {
    .read = aif_read,
    .write = aif_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void aif_reset(DeviceState *dev)
{
    Cxd90045AifState *s = CXD90045_AIF(dev);

    timer_del(s->done_timer);
    memset(s->regs, 0, sizeof(s->regs));
    s->st = 0;
    s->armed = 0;
    s->pending = 0;
    s->writes_logged = 0;
    memset(s->craw_base, 0, sizeof(s->craw_base));
    memset(s->craw_w, 0, sizeof(s->craw_w));
    memset(s->craw_h, 0, sizeof(s->craw_h));
    s->craw_next = 0;
    aif_update_irq(s);
}

static void aif_realize(DeviceState *dev, Error **errp)
{
    Cxd90045AifState *s = CXD90045_AIF(dev);

    if (s->nch == 0 || s->nch > AIF_MAX_CH) {
        error_setg(errp, "cxd90045-aif: invalid nch %u", s->nch);
        return;
    }
    if (s->liveview_ch < -1 || s->liveview_ch == 0 ||
        s->liveview_ch >= (int32_t)s->nch ||
        (s->liveview_ch > 0 && s->frame_sync)) {
        error_setg(errp, "cxd90045-aif: invalid liveview-ch %d",
                   s->liveview_ch);
        return;
    }
    if (s->mmio_size == 0 || s->mmio_size > AIF_MAX_MMIO_SZ ||
        (s->mmio_size & 3u)) {
        error_setg(errp, "cxd90045-aif: invalid mmio-size 0x%x", s->mmio_size);
        return;
    }
    memory_region_init_io(&s->mr, OBJECT(dev), &aif_ops, s,
                          "cxd90045.aif", s->mmio_size);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    for (int k = 0; k < 5; k++) {
        sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq[k]);
    }
    qdev_init_gpio_in_named(dev, aif_frame_in, "frame", 1);
    s->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, aif_done_tick, s);
}

void cxd90045_aif_set_source(DeviceState *dev,
                             const Cxd90045LiveViewSource *src)
{
    Cxd90045AifState *s = CXD90045_AIF(dev);
    s->lv_src = src;
}

void cxd90045_aif_trigger_pipe1(DeviceState *dev)
{
    Cxd90045AifState *s = CXD90045_AIF(dev);
    uint32_t en = s->regs[0x08 >> 2];

    if (s->nch < 4 || (en & 0xFF00u) != 0xFF00u ||
        (s->st & 0x1100u) != 0 || (s->pending & 0x1100u) != 0) {
        return;
    }
    s->pending |= AIF_CH_BIT(2) | AIF_CH_BIT(3);
    aif_schedule(s);
}

static const Property aif_props[] = {
    DEFINE_PROP_UINT32("nch", Cxd90045AifState, nch, 4),
    DEFINE_PROP_UINT32("mmio-size", Cxd90045AifState, mmio_size, 0x800),
    DEFINE_PROP_BOOL("frame-sync", Cxd90045AifState, frame_sync, false),
    DEFINE_PROP_BOOL("vfx-box8", Cxd90045AifState, vfx_box8, false),
    DEFINE_PROP_INT32("liveview-ch", Cxd90045AifState, liveview_ch, -1),
    DEFINE_PROP_UINT32("irq0-mask", Cxd90045AifState, irq0_mask, 0x000000F0u),
    DEFINE_PROP_UINT32("irq1-mask", Cxd90045AifState, irq1_mask, 0x0000F000u),
    DEFINE_PROP_UINT64("mmio-base", Cxd90045AifState, mmio_base, 0),
};

static const VMStateDescription vmstate_cxd90045_aif = {
    .name = "cxd90045-aif",
    .version_id = 2,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Cxd90045AifState, AIF_MAX_MMIO_SZ / 4),
        VMSTATE_UINT32(st, Cxd90045AifState),
        VMSTATE_UINT32(armed, Cxd90045AifState),
        VMSTATE_UINT32(pending, Cxd90045AifState),
        VMSTATE_UINT32(writes_logged, Cxd90045AifState),
        VMSTATE_TIMER_PTR(done_timer, Cxd90045AifState),
        VMSTATE_UINT32_ARRAY_V(craw_base, Cxd90045AifState, AIF_CRAW_FRAMES, 2),
        VMSTATE_UINT32_ARRAY_V(craw_w, Cxd90045AifState, AIF_CRAW_FRAMES, 2),
        VMSTATE_UINT32_ARRAY_V(craw_h, Cxd90045AifState, AIF_CRAW_FRAMES, 2),
        VMSTATE_UINT32_V(craw_next, Cxd90045AifState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static void aif_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = aif_realize;
    dc->vmsd = &vmstate_cxd90045_aif;
    device_class_set_legacy_reset(dc, aif_reset);
    device_class_set_props(dc, aif_props);
}

static const TypeInfo aif_info = {
    .name = TYPE_CXD90045_AIF,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Cxd90045AifState),
    .class_init = aif_class_init,
};

/* -------------------------------------------------------------------------
 * Opt-in still-capture F381/F391 post-processor engine (0xF3810000 / 0xF3910000,
 * GIC 81 / 82)
 * ------------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(Cxd90045F381State, CXD90045_F381)

#define F381_MMIO_SZ 0x1000

struct Cxd90045F381State {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    QEMUTimer *done_timer;
    qemu_irq irq;

    uint32_t regs[F381_MMIO_SZ / 4];
    uint32_t irq_st;
    uint32_t irq_en;
    uint64_t mmio_base;
};

static void f381_update_irq(Cxd90045F381State *s)
{
    qemu_set_irq(s->irq, (s->irq_st & s->irq_en) != 0);
}

static void f381_done_cb(void *opaque)
{
    Cxd90045F381State *s = opaque;
    uint32_t bits = s->irq_en & 0x00011010u;

    s->regs[0x20 >> 2] &= ~1u;
    if (!bits) {
        bits = 0x00011010u;
    }
    s->irq_st |= bits;
    f381_update_irq(s);
    qemu_log_mask(LOG_UNIMP,
                  "cxd90045.f381[0x%08" HWADDR_PRIx
                  "]: done st=0x%08x en=0x%08x\n",
                  s->mmio_base, s->irq_st, s->irq_en);
}

static uint64_t f381_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045F381State *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t v = 0;

    if (w < F381_MMIO_SZ) {
        if (w == 0x10) {
            v = s->irq_st;
            qemu_log_mask(LOG_UNIMP,
                          "cxd90045.f381[0x%08" HWADDR_PRIx "]: rd st=0x%08x\n",
                          s->mmio_base, v);
        } else if (w == 0x14) {
            v = 0;
        } else if (w == 0x18) {
            v = s->irq_en;
        } else {
            v = s->regs[w >> 2];
        }
    }
    return size == 4 ? v : (v >> sh) & ((1u << (size * 8)) - 1);
}

static void f381_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045F381State *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1) << sh;
    uint32_t v;

    if (w >= F381_MMIO_SZ) {
        return;
    }
    v = (s->regs[w >> 2] & ~m) | (((uint32_t)val << sh) & m);

    if (w == 0x14) {
        s->irq_st &= ~(((uint32_t)val << sh) & m);
        f381_update_irq(s);
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.f381[0x%08" HWADDR_PRIx "]: wr +0x%02" HWADDR_PRIx
                      " = 0x%08x (st=0x%08x en=0x%08x)\n",
                      s->mmio_base, w, v, s->irq_st, s->irq_en);
        return;
    }
    if (w == 0x18) {
        s->irq_en = v;
        f381_update_irq(s);
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.f381[0x%08" HWADDR_PRIx "]: wr +0x%02" HWADDR_PRIx
                      " = 0x%08x (st=0x%08x en=0x%08x)\n",
                      s->mmio_base, w, v, s->irq_st, s->irq_en);
        return;
    }
    s->regs[w >> 2] = v;
    if (w == 0x20 && (v & 1u)) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.f381[0x%08" HWADDR_PRIx "]: wr +0x%02" HWADDR_PRIx
                      " = 0x%08x (st=0x%08x en=0x%08x)\n",
                      s->mmio_base, w, v, s->irq_st, s->irq_en);
        timer_mod(s->done_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 200 * SCALE_US);
    }
}

static const MemoryRegionOps f381_ops = {
    .read = f381_read,
    .write = f381_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 4, .max_access_size = 4 },
};

static void f381_reset(DeviceState *dev)
{
    Cxd90045F381State *s = CXD90045_F381(dev);

    timer_del(s->done_timer);
    memset(s->regs, 0, sizeof(s->regs));
    s->irq_st = 0;
    s->irq_en = 0;
    f381_update_irq(s);
}

static void f381_realize(DeviceState *dev, Error **errp)
{
    Cxd90045F381State *s = CXD90045_F381(dev);

    memory_region_init_io(&s->mr, OBJECT(dev), &f381_ops, s,
                          "cxd90045.f381", F381_MMIO_SZ);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    s->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, f381_done_cb, s);
}

static void f381_unrealize(DeviceState *dev)
{
    Cxd90045F381State *s = CXD90045_F381(dev);

    timer_free(s->done_timer);
}

static const Property f381_props[] = {
    DEFINE_PROP_UINT64("mmio-base", Cxd90045F381State, mmio_base, 0),
};

static const VMStateDescription vmstate_cxd90045_f381 = {
    .name = "cxd90045-f381",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Cxd90045F381State, F381_MMIO_SZ / 4),
        VMSTATE_UINT32(irq_st, Cxd90045F381State),
        VMSTATE_UINT32(irq_en, Cxd90045F381State),
        VMSTATE_TIMER_PTR(done_timer, Cxd90045F381State),
        VMSTATE_END_OF_LIST()
    }
};

static void f381_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = f381_realize;
    dc->unrealize = f381_unrealize;
    dc->vmsd = &vmstate_cxd90045_f381;
    device_class_set_legacy_reset(dc, f381_reset);
    device_class_set_props(dc, f381_props);
}

static const TypeInfo f381_info = {
    .name = TYPE_CXD90045_F381,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Cxd90045F381State),
    .class_init = f381_class_init,
};

/* -------------------------------------------------------------------------
 * Opt-in CXD90045 CCNR engine (0xF3850000 GIC 74 / 0xF3950000 GIC 75)
 * ------------------------------------------------------------------------- */

OBJECT_DECLARE_SIMPLE_TYPE(Cxd90045CcnrState, CXD90045_CCNR)

#define CCNR_MMIO_SZ 0x5000u

struct Cxd90045CcnrState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    QEMUTimer *done_timer;
    qemu_irq irq;

    uint32_t regs[CCNR_MMIO_SZ / 4];
    uint32_t irq_st;
    uint32_t irq_en;
    uint64_t mmio_base;

    /* Test-image output (liveview-source), see ccnr_fill_output() */
    const Cxd90045LiveViewSource *lv_src;
    uint8_t *lv_cache;
    uint32_t lv_cache_w, lv_cache_h;
    uint32_t lv_cache_frame_w, lv_cache_x;
    bool movie_stripes;
    uint32_t kicks_logged;
};

static bool ccnr_is_idle_poll_reg(hwaddr w)
{
    return w == 0x0700 || w == 0x07C8 || w == 0x07CC || w == 0x07D0 ||
           w == 0x07D4 || w == 0x07E8 || w == 0x07EC;
}

/*
 * Output written by a kick, as av-cam programs it while a movie records on ILCE-7RM4A 1.13
 * (QMP register dump, E0825): +0x24 width, +0x28 height, +0x2C pitch (1920, 1080, 1920) and
 * +0x4A4 the luma plane, cycling over the frames the panel shows (VPH ch51) and, presumably,
 * the encoder reads.  The engine's input (SRAM strips at +0x418/+0x428) and the two frames
 * that alternate at +0x420/+0x42C/+0x450 (probably the NR reference) are not modelled.  With a
 * liveview-source the kick writes the test image's luma into that plane, the way the AIF model
 * fills the live-view buffer; without one the engine still writes nothing.  Still capture
 * kicks the same engine with pitch 0 and an SRAM output (0xFF020020); the checks below leave
 * that layout alone.
 */
#define CCNR_OUT_W     0x0024u
#define CCNR_OUT_H     0x0028u
#define CCNR_OUT_PITCH 0x002Cu
#define CCNR_OUT_Y     0x04A4u

/*
 * E1300028: the two ILCE-6400 outputs are 1920 bytes apart, but the
 * local working widths include a 64-column margin. Treat the two
 * programmed 1920-wide active rectangles as adjacent luma columns.
 * This is a layout hypothesis for test images. It does not model
 * the physical filter, the input margin or the reference surfaces.
 */
static bool ccnr_movie_stripe(const Cxd90045CcnrState *s, uint32_t base)
{
    const uint32_t *r = s->regs;
    unsigned side;
    uint32_t first;

    if (!s->movie_stripes || (s->mmio_base != 0xf3850000 &&
                             s->mmio_base != 0xf3950000)) {
        return false;
    }
    side = s->mmio_base == 0xf3950000;
    first = 0x27000000 + 1920 * side;
    if (base < first || (base - first) % (3840 * 2160) ||
        (base - first) / (3840 * 2160) >= 6) {
        return false;
    }
    return r[CCNR_OUT_W / 4] == 1984 && r[CCNR_OUT_H / 4] == 2160 &&
           r[CCNR_OUT_PITCH / 4] == 1984 && r[0x30 / 4] == 540 &&
           r[0xa0 / 4] == side && r[0xf8 / 4] == 1856 * side &&
           r[0x46c / 4] == 7680 && r[0x4b0 / 4] == 64 * (1 + side) &&
           r[0x1c00 / 4] == 1 && r[0x1c04 / 4] == 2 - side &&
           r[0x1c30 / 4] == side &&
           r[0x2028 / 4] == 1920 && r[0x202c / 4] == 540 &&
           r[0x3028 / 4] == 1920 && r[0x302c / 4] == 2160;
}

static void ccnr_fill_output(Cxd90045CcnrState *s)
{
    uint32_t w = s->regs[CCNR_OUT_W >> 2], h = s->regs[CCNR_OUT_H >> 2];
    uint32_t pitch = s->regs[CCNR_OUT_PITCH >> 2], base = s->regs[CCNR_OUT_Y >> 2];
    uint32_t x0 = 0, frame_w = w;

    if (s->kicks_logged < 16) {
        s->kicks_logged++;
        fprintf(stderr, "[CCNR] 0x%08" HWADDR_PRIx " kick out w=%u h=%u pitch=%u y=0x%08x\n",
                s->mmio_base, w, h, pitch, base);
    }
    if (ccnr_movie_stripe(s, base)) {
        w = s->regs[0x3028 / 4];
        x0 = s->regs[0xa0 / 4] * w;
        frame_w = pitch = 2 * w;
    }
    if (!s->lv_src || s->lv_src->kind == CXD90045_LV_NONE ||
        w < 16 || w > 4096 || h < 16 || h > 4096 || pitch < w ||
        pitch > 16384 || base < 0x04800000u ||
        (uint64_t)base + (uint64_t)pitch * (h - 1) + w > 0x40000000ULL) {
        return;
    }
    if (!s->lv_cache || s->lv_cache_w != w || s->lv_cache_h != h ||
        s->lv_cache_frame_w != frame_w || s->lv_cache_x != x0) {
        g_free(s->lv_cache);
        s->lv_cache = g_malloc((size_t)w * h);
        for (uint32_t y = 0; y < h; y++) {
            for (uint32_t x = 0; x < w; x++) {
                s->lv_cache[(size_t)y * w + x] =
                    cxd90045_liveview_sample(s->lv_src, x0 + x, y, frame_w, h);
            }
        }
        s->lv_cache_w = w;
        s->lv_cache_h = h;
        s->lv_cache_frame_w = frame_w;
        s->lv_cache_x = x0;
    }
    if (pitch == w) {
        address_space_write(&address_space_memory, base, MEMTXATTRS_UNSPECIFIED,
                            s->lv_cache, (size_t)w * h);
    } else {
        for (uint32_t y = 0; y < h; y++) {
            address_space_write(&address_space_memory, (hwaddr)base + (uint64_t)y * pitch,
                                MEMTXATTRS_UNSPECIFIED, s->lv_cache + (size_t)y * w, w);
        }
    }
}

void cxd90045_ccnr_set_source(DeviceState *dev,
                             const Cxd90045LiveViewSource *src,
                             bool movie_stripes)
{
    Cxd90045CcnrState *s = CXD90045_CCNR(dev);

    s->lv_src = src;
    s->movie_stripes = movie_stripes;
}

static void ccnr_update_irq(Cxd90045CcnrState *s)
{
    qemu_set_irq(s->irq, (s->irq_st & s->irq_en) != 0);
}

static void ccnr_done_cb(void *opaque)
{
    Cxd90045CcnrState *s = opaque;

    s->regs[0x0500 >> 2] &= ~1u;
    s->irq_st |= 1u;
    ccnr_update_irq(s);
    qemu_log_mask(LOG_UNIMP,
                  "cxd90045.ccnr[0x%08" HWADDR_PRIx
                  "]: done st=0x%08x en=0x%08x\n",
                  s->mmio_base, s->irq_st, s->irq_en);
}

static uint64_t ccnr_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045CcnrState *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t v = 0;

    if (w < CCNR_MMIO_SZ) {
        if (w == 0x0604 || w == 0x0610) {
            v = s->irq_st;
        } else if (w == 0x0614) {
            v = s->irq_en;
        } else if (ccnr_is_idle_poll_reg(w)) {
            v = 0;
        } else {
            v = s->regs[w >> 2];
        }
    }
    return size == 4 ? v : (v >> sh) & ((1u << (size * 8)) - 1);
}

static void ccnr_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045CcnrState *s = opaque;
    hwaddr w = off & ~3ULL;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1) << sh;
    uint32_t prev;
    uint32_t v;

    if (w >= CCNR_MMIO_SZ) {
        return;
    }
    prev = s->regs[w >> 2];
    v = (prev & ~m) | (((uint32_t)val << sh) & m);

    if (w == 0x0610) {
        s->irq_st &= ~(((uint32_t)val << sh) & m);
        ccnr_update_irq(s);
        return;
    }
    if (w == 0x0614) {
        s->irq_en = (s->irq_en & ~m) | (((uint32_t)val << sh) & m);
        ccnr_update_irq(s);
        return;
    }
    if (ccnr_is_idle_poll_reg(w)) {
        return;
    }
    s->regs[w >> 2] = v;
    if (w == 0x0500 && (v & 1u) && !(prev & 1u)) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.ccnr[0x%08" HWADDR_PRIx
                      "]: kick val=0x%08x en=0x%08x\n",
                      s->mmio_base, v, s->irq_en);
        ccnr_fill_output(s);
        timer_mod(s->done_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 200 * SCALE_US);
    }
}

static const MemoryRegionOps ccnr_ops = {
    .read = ccnr_read,
    .write = ccnr_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void ccnr_reset(DeviceState *dev)
{
    Cxd90045CcnrState *s = CXD90045_CCNR(dev);

    timer_del(s->done_timer);
    memset(s->regs, 0, sizeof(s->regs));
    s->irq_st = 0;
    s->irq_en = 0;
    ccnr_update_irq(s);
}

static void ccnr_realize(DeviceState *dev, Error **errp)
{
    Cxd90045CcnrState *s = CXD90045_CCNR(dev);

    memory_region_init_io(&s->mr, OBJECT(dev), &ccnr_ops, s,
                          "cxd90045.ccnr", CCNR_MMIO_SZ);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->mr);
    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    s->done_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ccnr_done_cb, s);
    (void)errp;
}

static void ccnr_unrealize(DeviceState *dev)
{
    Cxd90045CcnrState *s = CXD90045_CCNR(dev);

    timer_free(s->done_timer);
    g_free(s->lv_cache);
    s->lv_cache = NULL;
}

static const Property ccnr_props[] = {
    DEFINE_PROP_UINT64("mmio-base", Cxd90045CcnrState, mmio_base, 0),
};

static const VMStateDescription vmstate_cxd90045_ccnr = {
    .name = "cxd90045-ccnr",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Cxd90045CcnrState, CCNR_MMIO_SZ / 4),
        VMSTATE_UINT32(irq_st, Cxd90045CcnrState),
        VMSTATE_UINT32(irq_en, Cxd90045CcnrState),
        VMSTATE_TIMER_PTR(done_timer, Cxd90045CcnrState),
        VMSTATE_END_OF_LIST()
    }
};

static void ccnr_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = ccnr_realize;
    dc->unrealize = ccnr_unrealize;
    dc->vmsd = &vmstate_cxd90045_ccnr;
    device_class_set_legacy_reset(dc, ccnr_reset);
    device_class_set_props(dc, ccnr_props);
}

static const TypeInfo ccnr_info = {
    .name = TYPE_CXD90045_CCNR,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Cxd90045CcnrState),
    .class_init = ccnr_class_init,
};

static void cxd90045_cam_register_types(void)
{
    type_register_static(&campig_info);
    type_register_static(&aif_info);
    type_register_static(&f381_info);
    type_register_static(&ccnr_info);
}

type_init(cxd90045_cam_register_types)
