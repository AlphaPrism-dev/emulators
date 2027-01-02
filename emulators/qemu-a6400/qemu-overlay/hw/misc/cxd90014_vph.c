/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * CXD90014 / CXD90045 video output: VPH display controller + SYSV frame timer.
 *
 * Adapted from Oein/a5000-emulator qemu-overlay/hw/display/cxd90014_vph.c
 * (GPL-2.0, Park SungHyun), unchanged except this header.  The a6400
 * av-cam references the same pages (SYSV 0xF3402000: 66 literals; VPH
 * 0xF3440000/0xF3445000/0xF3446000) and registers liro-98/101/102 (E0529).
 *
 * Original description (a5000):
 *
 *   VPH  PA 0xF3440000..0xF3446FFF  (docs/RE_DISPLAY_SCANOUT.md)
 *        0x028 = 0x111 clock enable (we start vsync once it is non-zero)
 *        0x140 bits 28-29 = panel input stage mode (observed 0x3 on a running
 *              A6400; see vph_write for the write semantics)
 *        0x144 bit0 panel YUV layer on, bit1 OSD layer on; 0x404 bit0 OSD 4 B/px
 *        AIF DMA ch51..58 @ 0xF3441200 + 0x80*k: +0x00 bit0 start/busy
 *        (cleared by hardware at end of frame), +0x04 bit31 running,
 *        +0x20 start address, +0x24 bytes per line, +0x2C lines-1,
 *        +0x48 signed pitch.  ch51 = panel YUV (live view), ch53 = panel OSD.
 *        IRQ 101 / 102 = output vsync (both pulsed; which one is the panel is
 *        unknown), IRQ 79 = status at +0xA0 (not raised).
 *   SYSV PA 0xF3402000 (docs/RE_AVCAM_IRQ_BOOT.md): +0x98 V counter,
 *        +0x28 bit0 V phase, +0x3C period (av-cam writes 64800); IRQ 98
 *        every V (33367 us, master clock, drives the evsel engine frame).
 *
 * Every 1/60 s: SYSV counter++ and IRQ 98 pulse; if VPH is clocked, IRQ
 * 101/102 pulses, AIF ch51..58 start bits cleared, and the panel is composed
 * (live-view luma plane under the OSD) into QEMU graphic console 0.
 * OSD at 16 bpp = RGBA4444 (A low nibble); ch51 = 8-bit luma plane.
 *
 * HDMI = the VPH line output (docs/RE_HDMI.md §2): while the HDMI TX model
 * reports TMDS active (GPIO in "hdmi-tmds"), the line layers ch52 (YUV,
 * enable +0x184 bit0) and ch54 (OSD, 4 B/px when +0x414 bit0) are composed
 * into QEMU graphic console 1, sized from +0x454 ([11:0] width, [27:16]
 * lines per field; doubled for the interlaced formats of +0x410 [18:16]).
 * Without a signal console 1 shows a dark "no signal" surface.
 *
 * Test images go through guest memory: -global cxd90014-aif.lv-source=...
 * fills the buffer at the resize output (hw/dma/cxd90014_aif.c).
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/misc/cxd90045_movie_clock.h"
#include "migration/vmstate.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "ui/console.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "qom/object.h"

#define TYPE_CXD_VPH "cxd90014-vph"
OBJECT_DECLARE_SIMPLE_TYPE(VphState, CXD_VPH)

#define VPH_SIZE  0x7000
#define AIF(k)    (0x1200 + 0x80 * (k))     /* k = 0 (ch51) .. 7 (ch58) */

struct VphState {
    SysBusDevice parent_obj;
    MemoryRegion vph_mr, sysv_mr;
    uint32_t vph[VPH_SIZE / 4];
    uint32_t sysv[0x1000 / 4];
    uint32_t frame;
    uint32_t aif_started;           /* bit k: AIF channel k was armed since the last vsync */
    uint32_t osd_visible;           /* ch53 was armed in the frame that just ended */
    uint32_t line_visible;          /* ch54 was armed in the frame that just ended */
    QEMUTimer *tick, *lower, *vtick, *vlower, *sysv_1v_timer;
    QEMUTimer *aif_done[8];
    uint32_t aif_busy_us;
    qemu_irq irq_sysv, irq_v101, irq_v102;
    qemu_irq vd_out;                /* -> evsel engine frame (source 29) */
    qemu_irq sysv_vd_out;           /* -> DFE SyncSeq 1V clock (60 Hz) */
    bool sysv_cold;
    bool sysv_running;
    bool movie_60p_clock;
    uint8_t sysv_field_phase;
    bool movie_24p_cadence;
    uint8_t cadence_phase;
    int64_t vd_due_ns; /* Derived from vtick after load. */
    QemuConsole *con;
    uint32_t w, h;
    QemuConsole *hdmi_con;          /* line output (HDMI) */
    bool hdmi_tmds;
};

#define R(o) (s->vph[(o) / 4])

/*
 * Panel input stage mode, VPH +0x140 bits 28-29.
 *
 * A physical ILCE-6400 reads 0x30000000 from +0x140 while the panel is scanning
 * ch53, and a guest write that clears the field does not stick: a guest
 * executed `0x140 &= ~0x30000000` and its next read was still 0x30000000.  The CXD90014
 * register reference describes +0x140 as the "panel input stage" whose bits 24+
 * are a mode field (voxivoid/a6000-qemu docs/reference/RE_DISPLAY_SCANOUT.md,
 * commit 3a039c5), so the bits are modelled as write-1-to-set and non-clearing:
 * a guest cannot switch the stage off by writing zeros.  Mode 3 is the value a
 * running camera shows, and the composition below treats it as "panel stage
 * running".  This is an inference for CXD90045 (no Sony document, no read-back
 * of the field before the guest's first write), not a decoded mute bit.
 */
#define VPH_140_PANEL_MODE 0x30000000u
#define VPH_140_STICKY     0xF0000000u

static bool vph_panel_stage_running(VphState *s)
{
    return (R(0x140) & VPH_140_PANEL_MODE) == VPH_140_PANEL_MODE;
}

/*
 * SYSV is the master V clock of the camera engine: one V per engine frame
 * (33367 us, av-cam constant 0x8257).  Per V, in this order: counter +0x98
 * increments (so +0x28 bit0, its parity, toggles), IRQ 98 pulses, then the
 * engine frame event (evsel source 29) fires.  av-cam's 2V mode checks the
 * phase bit against its own V counter every frame (VD_Pre 4376D904) and
 * VDF hands a YC pin to VPH only while +0x98 equals the pin's frame
 * (4367EC50); a 60 Hz SYSV drifted against the engine frame and both
 * failed every frame (docs/RE_LIVEVIEW_PIPELINE.md §5).  The panel vsync
 * (IRQ 101/102) keeps its own 60 Hz timer [?].
 */
#define V_US 33367
#define SYSV_1V_NS 16683333LL /* 1,201,200 ticks @ 72 MHz (0x00125430) */

static void vph_compose(VphState *s, uint32_t *dst, uint32_t W, uint32_t H,
                        bool yuv_on, int ky, int ko, unsigned bpp,
                        bool osd_scale, bool osd_armed);
static bool vph_update(void *opaque);

static void vph_sysv_1v_tick(void *opaque)
{
    VphState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (!s->sysv_running) {
        return;
    }
    qemu_irq_pulse(s->sysv_vd_out);
    timer_mod(s->sysv_1v_timer, now + SYSV_1V_NS);
}

static void vph_vlower(void *opaque)
{
    VphState *s = opaque;
    qemu_set_irq(s->irq_sysv, 0);
    qemu_set_irq(s->vd_out, 0);
}

static void vph_arm_vtick(VphState *s, int64_t now, bool continuing)
{
    int64_t due = s->movie_60p_clock && continuing ? s->vd_due_ns : 0;

    s->vd_due_ns = cxd90045_movie_deadline(now, due, V_US * SCALE_US,
                                           200 * SCALE_US);
    timer_mod(s->vtick, s->vd_due_ns);
}

static void vph_vtick(void *opaque)
{
    VphState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->frame++;
    qemu_set_irq(s->irq_sysv, 1);
    qemu_set_irq(s->vd_out, 1);
    timer_mod(s->vlower, now + 200 * SCALE_US);
    vph_arm_vtick(s, now, true);
}

static void vph_aif_done(VphState *s, unsigned k)
{
    R(AIF(k)) &= ~1u;
}
#define VPH_AIF_DONE_CB(k) \
    static void vph_aif_done##k(void *o) { vph_aif_done(o, k); }
VPH_AIF_DONE_CB(0) VPH_AIF_DONE_CB(1) VPH_AIF_DONE_CB(2) VPH_AIF_DONE_CB(3)
VPH_AIF_DONE_CB(4) VPH_AIF_DONE_CB(5) VPH_AIF_DONE_CB(6) VPH_AIF_DONE_CB(7)
static QEMUTimerCB *const vph_aif_done_cb[8] = {
    vph_aif_done0, vph_aif_done1, vph_aif_done2, vph_aif_done3,
    vph_aif_done4, vph_aif_done5, vph_aif_done6, vph_aif_done7,
};

static void vph_lower(void *opaque)
{
    VphState *s = opaque;
    qemu_set_irq(s->irq_v101, 0);
    qemu_set_irq(s->irq_v102, 0);
}

/*
 * ILCE-6400 v2.00, VPH mode 4 -> 6. The guest programs three matching
 * format words (enable and 9). On the reverse transition the original
 * code at 0x63a33066 samples +0x11c[2:0] and [11:8]. Model these as
 * counters with periods 8 and 10 on the output clock. Their common
 * phase, initial position and clock source are experimental. A read
 * never advances either counter. See prism-research #1660.
 */
#define VPH_CADENCE_PERIOD 40
#define VPH_CADENCE_MASK   0x0f07u

static bool vph_24p_active(const VphState *s)
{
    return s->movie_24p_cadence &&
           R(0x100) == 0x21010000 && R(0x108) == 0x10 &&
           R(0x1e4) == 0x10002 && R(0x15c) == 0x01090000 &&
           R(0x19c) == 0x01090000 && R(0x1ec) == 0x01090000;
}

static void vph_tick(void *opaque)
{
    VphState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    /* output vsync runs whether or not VPH is configured yet: the VDF task
     * waits for IRQ 101/102 before it programs anything */
    for (int k = 0; k < 8; k++) {
        R(AIF(k)) &= ~1u;
    }
    /* Hardware composes a channel only for the frame in which the guest armed its start bit
     * (E0639: +0x00 bit0 is start/busy, cleared at frame end). The previous model composed ch53
     * unconditionally, so a guest that never re-armed the OSD still got a picture in QEMU while
     * the camera panel stayed blank. Latch what was armed during the frame that just ended, then
     * consume the arm flags. */
    s->osd_visible = (s->aif_started >> 2) & 1u;
    s->line_visible = (s->aif_started >> 3) & 1u;
    /* Compose the frame now, with this frame's arm state, exactly like the hardware scanout.
     * Lazy composition on screendump would sample an arbitrary moment and could show a blank
     * surface for a frame the guest did arm. */
    if (s->con) {
        vph_update(s);
    }
    s->aif_started = 0;
    /*
     * Panel OSD is AIF ch53 (k = 2).  Log the first time it is programmed
     * and a few times while it stays at 0, so a black console can be told
     * apart from "VDF never pointed the DMA at a buffer".
     */
    {
        static unsigned vt, flips, yuv_logs;
        static uint32_t seen = 0xffffffffu, seen_y, seen_en = 0xffffffffu;
        uint32_t base = R(AIF(2) + 0x20);
        uint32_t ybase = R(AIF(0) + 0x20);
        uint32_t en = R(0x144);
        vt++;
        if (base != seen && flips < 4) {
            fprintf(stderr,
                    "[VPH] ch53 base=0x%08x ctrl=0x%x lb=0x%x lines=%u "
                    "en144=0x%x\n",
                    base, R(AIF(2)), R(AIF(2) + 0x24),
                    R(AIF(2) + 0x2C) + 1, en);
            seen = base;
            flips++;
        } else if (!base && (vt == 120 || vt == 600 || vt == 1800)) {
            fprintf(stderr, "[VPH] ch53 still 0 at vsync %u en144=0x%x\n",
                    vt, en);
        }
        /* ch51 is the panel YUV layer.  0x144 bit0 is its enable. */
        if ((ybase != seen_y || en != seen_en) && yuv_logs < 1000) {
            fprintf(stderr,
                    "[VPH] vsync=%u ch51 base=0x%08x lb=0x%x skip=0x%x lines=%u "
                    "en144=0x%x\n",
                    vt, ybase, R(AIF(0) + 0x24), R(AIF(0) + 0x28),
                    R(AIF(0) + 0x2C) + 1, en);
            seen_y = ybase;
            seen_en = en;
            yuv_logs++;
        } else if (!(en & 1) && (vt == 600 || vt == 3600)) {
            fprintf(stderr, "[VPH] YUV layer still off at vsync %u "
                    "en144=0x%x ch51=0x%08x\n", vt, en, ybase);
        }
    }
    if (vph_24p_active(s)) {
        s->cadence_phase = (s->cadence_phase + 1) % VPH_CADENCE_PERIOD;
    }
    qemu_set_irq(s->irq_v101, 1);
    qemu_set_irq(s->irq_v102, 1);
    timer_mod(s->lower, now + 200 * SCALE_US);  /* no ack register: pulse */
    timer_mod(s->tick, now + NANOSECONDS_PER_SECOND / 60);
}

/*
 * Compose one output: YUV layer from AIF channel ky (when yuv_on), OSD from
 * channel ko at bpp bytes per pixel.  The panel OSD is drawn 1:1; the line
 * OSD is scaled to the line size (osd_scale) [? the line resizer at +0x6500
 * is not decoded, nearest-neighbour full-frame here].
 */
static void vph_compose(VphState *s, uint32_t *dst, uint32_t W, uint32_t H,
                        bool yuv_on, int ky, int ko, unsigned bpp,
                        bool osd_scale, bool osd_armed)
{
    memset(dst, 0, (size_t)W * H * 4);

    /* YUV layer (ch51 panel / ch52 line) */
    if (yuv_on) {
        /*
         * ch51 as programmed for live view: one 8-bit luma plane, +0x24
         * bytes per line, +0x28 bytes skipped after each line, +0x2C
         * lines - 1 (1024 x 516, pitch 0x480); no C plane in the layer
         * descriptor (438F6CF4), shown as grey.  The YUV-layer scaler at
         * +0x300 maps it to the panel size; here nearest-neighbour
         * (docs/RE_LIVEVIEW_IMAGE.md).  hypothesis: full-range luma.
         */
        uint32_t base = R(AIF(ky) + 0x20), lb = R(AIF(ky) + 0x24);
        uint32_t pitch = lb + R(AIF(ky) + 0x28);
        uint32_t lines = R(AIF(ky) + 0x2C) + 1;
        uint32_t size_reg = R(0x1420 + 0x20 * ky);
        uint32_t yuv_w = size_reg & 0x1fffu;
        uint32_t yuv_h = (size_reg >> 16) & 0x1fffu;
        if (base && lb && lb <= 8192 && lines < 4096) {
            g_autofree uint8_t *row = g_malloc(lb);
            bool is_uyvy = (yuv_w >= 2 && lb >= yuv_w * 2) ||
                           (yuv_w == 0 && lb >= 1280 && (lb & 1u) == 0);
            uint32_t eff_w = yuv_w >= 2 ? yuv_w : (lb >> 1);
            uint32_t src_lines = (is_uyvy && yuv_h > 0 && yuv_h <= lines)
                                 ? yuv_h : lines;
            for (uint32_t y = 0; y < H; y++) {
                uint32_t sy = (uint64_t)y * src_lines / H;
                address_space_read(&address_space_memory,
                                   base + (uint64_t)sy * pitch,
                                   MEMTXATTRS_UNSPECIFIED, row, lb);
                if (is_uyvy) {
                    for (uint32_t x = 0; x < W; x++) {
                        uint32_t sx = (uint64_t)x * eff_w / W;
                        const uint8_t *p = &row[(sx & ~1u) * 2];
                        int cb = (int)p[0] - 128;
                        int yv = (int)p[(sx & 1u) ? 3 : 1];
                        int cr = (int)p[2] - 128;
                        int r = yv + ((359 * cr + 128) >> 8);
                        int g = yv - ((88 * cb + 183 * cr + 128) >> 8);
                        int b = yv + ((454 * cb + 128) >> 8);
                        uint8_t ru = r < 0 ? 0 : (r > 255 ? 255 : r);
                        uint8_t gu = g < 0 ? 0 : (g > 255 ? 255 : g);
                        uint8_t bu = b < 0 ? 0 : (b > 255 ? 255 : b);
                        dst[y * W + x] = 0xff000000u | (ru << 16) |
                                         (gu << 8) | bu;
                    }
                } else {
                    for (uint32_t x = 0; x < W; x++) {
                        uint8_t l = row[(uint64_t)x * lb / W];
                        dst[y * W + x] = 0xff000000u | l << 16 | l << 8 | l;
                    }
                }
            }
        }
    }
    /* OSD layer (ch53 panel / ch54 line) */
    uint32_t base = R(AIF(ko) + 0x20), lb = R(AIF(ko) + 0x24);
    uint32_t lines = R(AIF(ko) + 0x2C) + 1;
    int32_t pitch = (int16_t)R(AIF(ko) + 0x48);
    if (!pitch) {
        pitch = lb;
    }
    /* Same per-frame contract as hardware: no composition unless the guest armed the channel for
     * this frame (and left the enable bit set). */
    if (osd_armed && (R(AIF(ko)) & 2u) && base && lb && lb <= 16384 && lines < 4096) {
        g_autofree uint8_t *row = g_malloc(lb);
        uint32_t ow = lb / bpp;
        uint32_t oh = osd_scale ? H : MIN(lines, H);
        uint32_t dw = osd_scale ? W : MIN(ow, W);
        int64_t last = -1;
        for (uint32_t y = 0; y < oh; y++) {
            uint32_t sy = osd_scale ? (uint64_t)y * lines / H : y;
            if (sy != last) {
                address_space_read(&address_space_memory,
                                   base + (int64_t)sy * pitch,
                                   MEMTXATTRS_UNSPECIFIED, row, lb);
                last = sy;
            }
            for (uint32_t dx = 0; dx < dw; dx++) {
                uint32_t x = osd_scale ? (uint64_t)dx * ow / W : dx;
                uint8_t r, g, b, a;
                if (bpp == 4) {
                    r = row[4 * x]; g = row[4 * x + 1]; b = row[4 * x + 2];
                    a = row[4 * x + 3];
                } else {
                    /* RGBA4444, A in the low nibble: the UI renders with
                     * P3D colour format 4 and PPF in/out format 4 into
                     * the panel buffers (docs/RE_GPU_P3D_CMD.md) */
                    uint16_t v = row[2 * x] | row[2 * x + 1] << 8;
                    r = (v >> 12) * 17; g = ((v >> 8) & 15) * 17;
                    b = ((v >> 4) & 15) * 17; a = (v & 15) * 17;
                }
                uint32_t *d = &dst[y * W + dx];
                uint8_t dr = *d >> 16, dg = *d >> 8, db = *d;
                *d = 0xff000000u | ((r * a + dr * (255 - a)) / 255) << 16 |
                     ((g * a + dg * (255 - a)) / 255) << 8 |
                     ((b * a + db * (255 - a)) / 255);
            }
        }
    }
}

static bool vph_update(void *opaque)
{
    VphState *s = opaque;
    DisplaySurface *surf = qemu_console_surface(s->con);
    uint32_t W = s->w, H = s->h;
    /*
     * Layer enables.  +0x144 bit0 is the documented panel YUV enable and bit1
     * the OSD enable (RE_DISPLAY_SCANOUT.md §VPH; E0652 records the guest
     * clearing both bits to 0x3000230 when it blanks the panel).
     *
     * A physical A6400 keeps 0x144 = 0x01000232 (bit0 clear, bit1 set) and
     * still shows live view, while +0x140 = 0x30000000 marks the panel stage
     * as running.  Composition therefore follows either documented bit0 or
     * either documented bit0 or the observed panel stage.  Without that second
     * term the same guest image would show an OSD-only panel in QEMU but video
     * on the camera -- exactly the divergence this model exists to remove.
     */
    bool osd_on = (R(0x144) & 2u) != 0;
    bool yuv_on = (R(0x144) & 1u) != 0 || vph_panel_stage_running(s);
    /*
     * A channel armed between two vsyncs belongs to the frame being scanned, so
     * the pending arm composes as well as the arm latched at the last vsync.
     * This keeps the per-frame contract (a guest that stops re-arming loses the
     * OSD at the next vsync) while making a screendump taken right after an arm
     * deterministic instead of depending on where the sample lands.
     */
    bool osd_armed = s->osd_visible != 0 || ((s->aif_started >> 2) & 1u) != 0;
    if (!surf || surface_width(surf) != W || surface_height(surf) != H) {
        qemu_console_resize(s->con, W, H);
        surf = qemu_console_surface(s->con);
    }
    vph_compose(s, surface_data(surf), W, H, yuv_on, 0, 2,
                (R(0x404) & 1) ? 4 : 2, false, osd_on && osd_armed);
    qemu_console_update_full(s->con);
    return true;
}

/* HDMI: line output, console 1 (docs/RE_HDMI.md §2, §4.2) */
static bool vph_hdmi_update(void *opaque)
{
    VphState *s = opaque;
    uint32_t W = R(0x454) & 0xfff, H = (R(0x454) >> 16) & 0xfff;
    unsigned fmt = (R(0x410) >> 16) & 7;
    bool sig = s->hdmi_tmds && W >= 64 && H >= 64;

    if (sig && (fmt == 0 || fmt == 2 || fmt == 3)) {
        H *= 2;                         /* interlaced: two fields */
    }
    if (!sig) {
        W = 640;
        H = 480;
    }
    DisplaySurface *surf = qemu_console_surface(s->hdmi_con);
    if (!surf || surface_width(surf) != W || surface_height(surf) != H) {
        qemu_console_resize(s->hdmi_con, W, H);
        surf = qemu_console_surface(s->hdmi_con);
    }
    uint32_t *dst = surface_data(surf);
    if (!sig) {
        /* no signal: dark blue with a grey frame, like a TV's idle screen */
        for (uint32_t y = 0; y < H; y++) {
            for (uint32_t x = 0; x < W; x++) {
                bool edge = x < 8 || y < 8 || x >= W - 8 || y >= H - 8;
                dst[y * W + x] = edge ? 0xff404040u : 0xff000020u;
            }
        }
    } else {
        vph_compose(s, dst, W, H, R(0x184) & 1, 1, 3,
                    (R(0x414) & 1) ? 4 : 2, true,
                    s->line_visible != 0 || ((s->aif_started >> 3) & 1u) != 0);
    }
    qemu_console_update_full(s->hdmi_con);
    return true;
}

static void vph_hdmi_tmds(void *opaque, int n, int level)
{
    VphState *s = opaque;
    s->hdmi_tmds = level;
}

static void vph_invalidate(void *opaque)
{
}

static const GraphicHwOps vph_gfx_ops = {
    .invalidate = vph_invalidate,
    .gfx_update = vph_update,
};

static const GraphicHwOps vph_hdmi_ops = {
    .invalidate = vph_invalidate,
    .gfx_update = vph_hdmi_update,
};

static uint64_t vph_read(void *opaque, hwaddr off, unsigned size)
{
    VphState *s = opaque;
    if (off == 0x11c && vph_24p_active(s)) {
        return (R(off) & ~VPH_CADENCE_MASK) |
               ((s->cadence_phase % 10u) << 8) | (s->cadence_phase % 8u);
    }
    if (off >= AIF(0) && off < AIF(8) && (off & 0x7f) == 0x04) {
        return R(off) & ~0x80000000u;          /* never "still running" */
    }
    if (off == 0x1004 || off == 0x2004 || off == 0x3004) {
        return 0;                              /* error status */
    }
    return R(off);
}

static void vph_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    VphState *s = opaque;
    /* +0x140 bits 28-29: panel input stage mode.  Write-1-to-set only; see
     * VPH_140_PANEL_MODE.  A guest clear is accepted but does not take effect,
     * because the physical panel stage keeps running and the guest's read-back
     * is what its supervisor loop compares against. */
    if (off == 0x140) {
        uint32_t keep = R(0x140) & VPH_140_STICKY;
        uint32_t next = keep | (uint32_t)v;
        if (next != (uint32_t)v) {
            qemu_log_mask(LOG_UNIMP,
                          "vph: +0x140 panel-stage mode 0x%08x kept over write "
                          "0x%08x\n", keep, (unsigned)v);
        }
        R(0x140) = next;
        return;
    }
    /* Record the guest's per-frame start arm for every AIF channel (AIF(k)+0x00 bit0). */
    if (off >= AIF(0) && off < AIF(8) && (off & 0x7f) == 0x00 && (v & 1u)) {
        unsigned k = (unsigned)((off - AIF(0)) / 0x80);
        s->aif_started |= 1u << k;
        if (s->aif_busy_us > 0) {
            timer_mod(s->aif_done[k],
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                      (int64_t)s->aif_busy_us * SCALE_US);
        }
    }
    R(off) = v;
    if (s->cadence_phase && !vph_24p_active(s)) {
        s->cadence_phase = 0;
    }
}

static uint64_t sysv_read(void *opaque, hwaddr off, unsigned size)
{
    VphState *s = opaque;
    if (off == 0x98) {
        return s->frame;
    }
    if (off == 0x28) {
        /*
         * bit0 = frame phase, follows the frame counter parity.  In its 2V
         * frame mode av-cam's VD_Pre (4376CFDC, phase read by 43AB5486)
         * only hands out module requests on frames with bit0 = 1; a
         * constant 0 stalled the mode sequencer at step 12 whenever the
         * first mode request came after the 2V switch
         * (docs/RE_ENGINE_STABILITY.md §1).  hypothesis: polarity/phase
         * relative to the engine frame event.
         */
        uint32_t status = (s->sysv[off / 4] & ~1u) | (s->frame & 1);

        if (s->sysv_field_phase) {
            /*
             * E1300024: the field input is bit 1, distinct from phase.
             * The two experimental polarities both preserve frame parity.
             * Samples from a physical camera do not specify a waveform.
             */
            bool high = (s->frame & 1u) == s->sysv_field_phase - 1u;
            status = (status & ~2u) | (high ? 2u : 0u);
        }
        return status;
    }
    return s->sysv[off / 4];
}

static void sysv_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    VphState *s = opaque;
    s->sysv[off / 4] = v;
    if (!s->sysv_running && v != 0 &&
        (off == 0x010 || off == 0x020 || off == 0x02C ||
         off == 0x030 || off == 0x100)) {
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        s->sysv_running = true;
        vph_arm_vtick(s, now, false);
        if (s->sysv_vd_out) {
            timer_mod(s->sysv_1v_timer, now + SYSV_1V_NS);
        }
    }
}

static const MemoryRegionOps vph_ops = {
    .read = vph_read, .write = vph_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};
static const MemoryRegionOps sysv_ops = {
    .read = sysv_read, .write = sysv_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void vph_reset(DeviceState *dev)
{
    VphState *s = CXD_VPH(dev);
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    memset(s->vph, 0, sizeof(s->vph));
    memset(s->sysv, 0, sizeof(s->sysv));
    s->frame = 0;
    s->cadence_phase = 0;
    s->aif_started = 0;
    s->osd_visible = 0;
    s->line_visible = 0;
    for (int k = 0; k < 8; k++) {
        timer_del(s->aif_done[k]);
    }
    timer_mod(s->tick, now + NANOSECONDS_PER_SECOND / 60);
    timer_del(s->sysv_1v_timer);
    if (s->sysv_cold) {
        s->sysv_running = false;
        s->vd_due_ns = 0;
        timer_del(s->vtick);
        timer_del(s->vlower);
    } else {
        s->sysv_running = true;
        vph_arm_vtick(s, now, false);
        if (s->sysv_vd_out) {
            timer_mod(s->sysv_1v_timer, now + SYSV_1V_NS);
        }
    }
}

static void vph_realize(DeviceState *dev, Error **errp)
{
    VphState *s = CXD_VPH(dev);

    if (s->sysv_field_phase > 2 ||
        (s->sysv_field_phase && !s->movie_60p_clock)) {
        error_setg(errp, "sysv-field-phase needs the ILCE-6400 movie clock "
                   "and a phase of 0 (off), 1 (even) or 2 (odd)");
        return;
    }
    if (s->movie_24p_cadence && !s->movie_60p_clock) {
        error_setg(errp, "movie-24p-cadence needs the ILCE-6400 movie clock");
        return;
    }
    s->w = 640;
    s->h = 480;
    s->con = qemu_graphic_console_create(dev, 0, &vph_gfx_ops, s);
    qemu_console_resize(s->con, s->w, s->h);
    s->hdmi_con = qemu_graphic_console_create(dev, 1, &vph_hdmi_ops, s);
    qemu_console_resize(s->hdmi_con, 640, 480);
}

static void vph_init(Object *obj)
{
    VphState *s = CXD_VPH(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);
    memory_region_init_io(&s->vph_mr, obj, &vph_ops, s, "vph", VPH_SIZE);
    memory_region_init_io(&s->sysv_mr, obj, &sysv_ops, s, "sysv", 0x1000);
    sysbus_init_mmio(sbd, &s->vph_mr);
    sysbus_init_mmio(sbd, &s->sysv_mr);
    sysbus_init_irq(sbd, &s->irq_sysv);
    sysbus_init_irq(sbd, &s->irq_v101);
    sysbus_init_irq(sbd, &s->irq_v102);
    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_tick, s);
    s->lower = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_lower, s);
    s->vtick = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_vtick, s);
    s->vlower = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_vlower, s);
    s->sysv_1v_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_sysv_1v_tick, s);
    for (int k = 0; k < 8; k++) {
        s->aif_done[k] = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_aif_done_cb[k], s);
    }
    qdev_init_gpio_out(DEVICE(obj), &s->vd_out, 1);
    qdev_init_gpio_out_named(DEVICE(obj), &s->sysv_vd_out, "sysv-vd", 1);
    qdev_init_gpio_in_named(DEVICE(obj), vph_hdmi_tmds, "hdmi-tmds", 1);
}

static int vph_pre_load(void *opaque)
{
    VphState *s = opaque;

    /* A snapshot saved with the option off has no cadence subsection. */
    s->cadence_phase = 0;
    return 0;
}

static int vph_post_load(void *opaque, int version_id)
{
    VphState *s = opaque;

    if (s->cadence_phase >= VPH_CADENCE_PERIOD ||
        (s->cadence_phase && !vph_24p_active(s))) {
        return -EINVAL;
    }
    /* A cold SYSV may have been started by the guest before migration. */
    s->sysv_running = timer_pending(s->vtick);
    s->vd_due_ns = s->sysv_running ? timer_expire_time_ns(s->vtick) : 0;
    if (s->con && s->w && s->h) {
        qemu_console_resize(s->con, s->w, s->h);
    }
    return 0;
}

static bool vph_aif_busy_needed(void *opaque)
{
    VphState *s = opaque;
    return s->aif_busy_us > 0;
}

static bool vph_sysv_1v_needed(void *opaque)
{
    VphState *s = opaque;
    return s->sysv_1v_timer && timer_pending(s->sysv_1v_timer);
}

static const VMStateDescription vmstate_cxd_vph_sysv_1v = {
    .name = "cxd90014-vph/sysv-1v",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vph_sysv_1v_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR(sysv_1v_timer, VphState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_cxd_vph_aif_busy = {
    .name = "cxd90014-vph/aif-busy",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vph_aif_busy_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_TIMER_PTR_ARRAY(aif_done, VphState, 8),
        VMSTATE_END_OF_LIST()
    }
};

static bool vph_cadence_needed(void *opaque)
{
    VphState *s = opaque;

    return s->cadence_phase != 0;
}

static const VMStateDescription vmstate_cxd_vph_cadence = {
    .name = "cxd90014-vph/24p-cadence",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = vph_cadence_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8(cadence_phase, VphState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_cxd_vph = {
    .name = "cxd90014-vph",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = vph_pre_load,
    .post_load = vph_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(vph, VphState, VPH_SIZE / 4),
        VMSTATE_UINT32_ARRAY(sysv, VphState, 0x1000 / 4),
        VMSTATE_UINT32(frame, VphState),
        VMSTATE_UINT32(aif_started, VphState),
        VMSTATE_UINT32(osd_visible, VphState),
        VMSTATE_UINT32(line_visible, VphState),
        VMSTATE_TIMER_PTR(tick, VphState),
        VMSTATE_TIMER_PTR(lower, VphState),
        VMSTATE_TIMER_PTR(vtick, VphState),
        VMSTATE_TIMER_PTR(vlower, VphState),
        VMSTATE_UINT32(w, VphState),
        VMSTATE_UINT32(h, VphState),
        VMSTATE_BOOL(hdmi_tmds, VphState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxd_vph_aif_busy,
        &vmstate_cxd_vph_sysv_1v,
        &vmstate_cxd_vph_cadence,
        NULL
    }
};

static const Property vph_props[] = {
    DEFINE_PROP_BOOL("sysv-cold", VphState, sysv_cold, false),
    DEFINE_PROP_BOOL("movie-60p-clock", VphState, movie_60p_clock, false),
    DEFINE_PROP_BOOL("movie-24p-cadence", VphState, movie_24p_cadence, false),
    DEFINE_PROP_UINT8("sysv-field-phase", VphState, sysv_field_phase, 0),
    DEFINE_PROP_UINT32("aif-busy-us", VphState, aif_busy_us, 0),
};

static void vph_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = vph_realize;
    dc->vmsd = &vmstate_cxd_vph;
    device_class_set_props(dc, vph_props);
    device_class_set_legacy_reset(dc, vph_reset);
}

static const TypeInfo vph_info = {
    .name = TYPE_CXD_VPH,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(VphState),
    .instance_init = vph_init,
    .class_init = vph_class_init,
};

static void vph_register(void)
{
    type_register_static(&vph_info);
}
type_init(vph_register)
