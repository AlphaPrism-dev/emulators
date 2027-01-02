/*
 * CXD90014 video output: VPH display controller + SYSV frame timer (a5000).
 *
 *   VPH  PA 0xF3440000..0xF3446FFF  (docs/RE_DISPLAY_SCANOUT.md)
 *        0x028 = 0x111 clock enable (we start vsync once it is non-zero)
 *        0x144 bit0 panel YUV layer on, bit1 OSD [?]; 0x404 bit0 OSD 4 B/px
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
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "chardev/char-fe.h"
#include "hw/display/cxd90014_movie.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "ui/console.h"
#include "system/address-spaces.h"
#include "qom/object.h"
#include "qemu/timer.h"
#include "hw/core/cpu.h"
#include "trace.h"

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
    bool pal_timing;
    bool syshs_frame_pulse;
    bool sysv_subcount;
    bool field_bit;
    int64_t last_v_ns;
    QEMUTimer *tick, *lower, *vtick, *vlower;
    qemu_irq irq_sysv, irq_v101, irq_v102;
    qemu_irq irq_syshs;
    qemu_irq vd_out;                /* -> evsel engine frame (source 29) */
    QemuConsole *con;
    uint32_t w, h;
    QemuConsole *hdmi_con;          /* line output (HDMI) */
    bool hdmi_tmds;
    char *osd;                      /* HLE panel OSD "addr:stride:w:h" */
    uint32_t osd_addr, osd_stride, osd_w, osd_h;
    /* engine frame CPU barrier (docs/RE_ENGINE_OOPS.md §5.1) */
    bool cpu_sync;
    bool uyvy_by_shape;
    CharBackend movie;
    uint8_t *movie_rx, *movie_panel;
    size_t movie_used;
    uint8_t movie_tx[1024];
    size_t movie_pending;
    bool movie_visible;
    uint32_t gate_gen;
    int gate_pending;
};

#define R(o) (s->vph[(o) / 4])

/* Optional host codec link, separate from the firmware's OSD and DDR.
 * The front end can replace only the displayed 640x480 surface. No guest
 * pointers, paths, commands or dimensions are accepted on this channel.
 * 0 = return to native display, 1 = one complete BGRX frame follows. */
#define MOVIE_BYTES (640 * 480 * 4)
static int movie_can_read(void *opaque)
{
    VphState *s = opaque;
    return MOVIE_BYTES + 1 - s->movie_used;
}

static void movie_rx(void *opaque, const uint8_t *data, int len)
{
    VphState *s = opaque;

    while (len > 0) {
        if (!s->movie_used && *data != 1) {
            s->movie_visible = false;
            data++;
            len--;
            continue;
        }
        int n = MIN(len, movie_can_read(s));
        memcpy(s->movie_rx + s->movie_used, data, n);
        s->movie_used += n;
        data += n;
        len -= n;
        if (s->movie_used == MOVIE_BYTES + 1) {
            memcpy(s->movie_panel, s->movie_rx + 1, MOVIE_BYTES);
            s->movie_visible = true;
            s->movie_used = 0;
        }
    }
}

static void movie_event(void *opaque, QEMUChrEvent event)
{
    VphState *s = opaque;

    if (event == CHR_EVENT_CLOSED || event == CHR_EVENT_OPENED) {
        s->movie_visible = false;
        s->movie_used = 0;
        s->movie_pending = 0;
    }
}

static void movie_send(VphState *s, char key, int64_t now)
{
    int n;
    size_t room = sizeof(s->movie_tx) - s->movie_pending;

    if (!qemu_chr_fe_backend_open(&s->movie)) {
        return;
    }
    /* Never wait for the encoder under the BQL. Keep a partial line and
     * prioritize button edges over ticks. Times are absolute nanoseconds. */
    if (room >= 96 && (key != 'V' || !s->movie_pending)) {
        s->movie_pending += g_snprintf(
            (char *)s->movie_tx + s->movie_pending, room,
            "%c %u %" PRId64 " %u %u %u %u\n", key, s->frame, now,
            s->sysv[0x2c / 4], R(AIF(0) + 0x24),
            R(AIF(0) + 0x28), R(AIF(0) + 0x2c));
    }
    n = qemu_chr_fe_write(&s->movie, s->movie_tx, s->movie_pending);
    if (n > 0) {
        s->movie_pending -= n;
        memmove(s->movie_tx, s->movie_tx + n, s->movie_pending);
    }
}

bool cxd90014_movie_key(DeviceState *dev, char key)
{
    if (!dev || !qemu_chr_fe_backend_open(&CXD_VPH(dev)->movie)) {
        return false;
    }
    movie_send(CXD_VPH(dev), key, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    return true;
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

static int64_t vph_period_ns(const VphState *s)
{
    /* The 4.01 PAL profile programs +0x2c=216000 for 40000 event ticks. */
    return (s->pal_timing && s->sysv[0x2c / 4] == 216000 ?
            40000 : V_US) * SCALE_US;
}

static void vph_vlower(void *opaque)
{
    VphState *s = opaque;
    qemu_set_irq(s->irq_sysv, 0);
    qemu_set_irq(s->irq_syshs, 0);
    qemu_set_irq(s->vd_out, 0);
}

/*
 * Engine frame CPU barrier (docs/RE_ENGINE_OOPS.md §5.1): the firmware's
 * task 113 (Sync_Kick_IDT, CPU0, RT pri 12) must run within one engine frame
 * of its post; if the host starves vCPU0 while the other vCPUs and the engine
 * clock keep running, a stale kick dereferences a NULL pointer (the A6000
 * oops PC 0x4394aa4c; the A7R2 equivalent is the storage/display error path).
 * Deliver each V edge only after every running vCPU has gone through its main
 * loop since the previous edge, so a starved vCPU delays the frame instead of
 * falling behind it.
 */
typedef struct VphGateAck {
    VphState *s;
    uint32_t gen;
} VphGateAck;

static void vph_gate_fire(VphState *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    s->frame++;
    s->last_v_ns = now;
    movie_send(s, 'V', now);
    qemu_set_irq(s->irq_sysv, 1);
    /* A5000 movie experiments use one SYSHS event per armed V.
     * The hardware line compare phase is still unknown on the 7RM2. */
    if (s->syshs_frame_pulse && (s->sysv[0x4c / 4] & 1)) {
        qemu_set_irq(s->irq_syshs, 1);
    }
    qemu_set_irq(s->vd_out, 1);
    timer_mod(s->vlower, now + 200 * SCALE_US);
    timer_mod(s->vtick, now + vph_period_ns(s));
}

static void vph_gate_ack(CPUState *cs, run_on_cpu_data data)
{
    VphGateAck *a = data.host_ptr;
    VphState *s = a->s;

    if (a->gen == s->gate_gen) {
        s->gate_pending--;
        if (s->gate_pending == 0) {
            vph_gate_fire(s);
        }
    }
    g_free(a);
}

static void vph_vtick(void *opaque)
{
    VphState *s = opaque;
    CPUState *cs;

    if (!s->cpu_sync) {
        vph_gate_fire(s);
        return;
    }
    s->gate_gen++;
    s->gate_pending = 0;
    CPU_FOREACH(cs) {
        VphGateAck *a;

        if (cs->stopped) {
            continue;
        }
        a = g_new0(VphGateAck, 1);
        a->s = s;
        a->gen = s->gate_gen;
        s->gate_pending++;
        async_run_on_cpu(cs, vph_gate_ack, RUN_ON_CPU_HOST_PTR(a));
    }
    if (s->gate_pending == 0) {
        vph_gate_fire(s);
    }
}

static void vph_lower(void *opaque)
{
    VphState *s = opaque;
    qemu_set_irq(s->irq_v101, 0);
    qemu_set_irq(s->irq_v102, 0);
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
                        bool osd_scale)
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
        if (base && lb && lb <= 8192 && lines && lines < 4096) {
            /* Packed playback, following Kagander's A6000 shape test
             * (AlphaPrism-dev/emulators 397cf29f). Keep luma-only live
             * view unchanged. Require a complete UYVY pixel pair. */
            /* 7RM2 4.01 full-screen playback: ch51 describes a 896-pixel
             * window on the 1920-pixel surface. ZIMA writes a 1616x1080
             * screennail into it. Approximate the panel scaler by fitting
             * the active image to the panel, preserving its aspect ratio. */
            bool preview = s->uyvy_by_shape && ky == 0 && pitch == 3840 &&
                           lb == 1792 && lines == 1080 && R(0x420) == 0x04380380;
            bool packed = s->uyvy_by_shape && !(lb & 3) && lb * 5 > lines * 12;
            /* Split APL monitor, two 0x780-byte halves per line. */
            bool movie = s->uyvy_by_shape && ky == 0 && pitch == 3840 &&
                         lb == 1984 && lines == 540 && R(0x420) == 0x021c07c0;
            uint32_t height = H;
            if (movie) {
                lb = pitch;
                height = MIN(H, W * 9 / 16);
            } else if (packed && ky == 0 && pitch == 2048 &&
                       lb == pitch && lines == 576) {
                /* 4.01 movie playback after the split resize. */
                height = MIN(H, W * 9 / 16);
            } else if (preview) {
                lb = 1616 * 2;
                packed = true;
                height = MIN(H, (W * lines + lb / 4) / (lb / 2));
            }
            g_autofree uint8_t *row = g_malloc(lb);
            for (uint32_t dy = 0; dy < height; dy++) {
                uint32_t y = dy + (H - height) / 2;
                uint32_t sy = (uint64_t)dy * lines / height;
                address_space_read(&address_space_memory,
                                   base + (uint64_t)sy * pitch,
                                   MEMTXATTRS_UNSPECIFIED, row, lb);
                for (uint32_t x = 0; x < W; x++) {
                    if (packed) {
                        uint32_t sx = (uint64_t)x * (lb / 2) / W;
                        const uint8_t *p = row + (sx & ~1u) * 2;
                        int cb = p[0] - 128, cr = p[2] - 128;
                        int luma = p[(sx & 1) ? 3 : 1];
                        int r = CLAMP(luma + ((359 * cr) >> 8), 0, 255);
                        int g = CLAMP(luma - ((88 * cb + 183 * cr) >> 8), 0, 255);
                        int b = CLAMP(luma + ((454 * cb) >> 8), 0, 255);

                        dst[y * W + x] = (p[0] | p[1] | p[2] | p[3]) ?
                            0xff000000u | (r << 16) | (g << 8) | b : 0xff000000u;
                        continue;
                    }
                    uint8_t l = row[(uint64_t)x * lb / W];
                    dst[y * W + x] = 0xff000000u | l << 16 | l << 8 | l;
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
    if (base && lb && lb <= 16384 && lines < 4096) {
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

/*
 * Optional early-boot overlay for debugging without an AIF ch53 record.
 * In normal operation 4.01 supplies both the luma and OSD addresses.
 */
static void vph_osd_hle(VphState *s, uint32_t *dst, uint32_t W, uint32_t H)
{
    if (!s->osd_addr || !s->osd_stride || !s->osd_w || !s->osd_h) {
        return;
    }
    g_autofree uint8_t *row = g_malloc(s->osd_stride);
    for (uint32_t y = 0; y < H; y++) {
        uint32_t sy = (uint64_t)y * s->osd_h / H;
        address_space_read(&address_space_memory,
                           s->osd_addr + (uint64_t)sy * s->osd_stride,
                           MEMTXATTRS_UNSPECIFIED, row, s->osd_stride);
        for (uint32_t x = 0; x < W; x++) {
            uint32_t sx = (uint64_t)x * s->osd_w / W;
            uint16_t v = row[2 * sx] | row[2 * sx + 1] << 8;
            uint8_t r = (v >> 12) * 17, g = ((v >> 8) & 15) * 17;
            uint8_t b = ((v >> 4) & 15) * 17, a = (v & 15) * 17;
            uint32_t *d = &dst[y * W + x];
            uint8_t dr = *d >> 16, dg = *d >> 8, db = *d;
            *d = 0xff000000u | ((r * a + dr * (255 - a)) / 255) << 16 |
                 ((g * a + dg * (255 - a)) / 255) << 8 |
                 ((b * a + db * (255 - a)) / 255);
        }
    }
}

static void vph_update(void *opaque)
{
    VphState *s = opaque;
    DisplaySurface *surf = qemu_console_surface(s->con);
    uint32_t W = s->w, H = s->h;
    if (!surf || surface_width(surf) != W || surface_height(surf) != H) {
        qemu_console_resize(s->con, W, H);
        surf = qemu_console_surface(s->con);
    }
    vph_compose(s, surface_data(surf), W, H, R(0x144) & 1, 0, 2,
                (R(0x404) & 1) ? 4 : 2, false);
    vph_osd_hle(s, surface_data(surf), W, H);
    if (s->movie_visible && W == 640 && H == 480) {
        for (unsigned y = 0; y < H; y++) {
            memcpy((uint8_t *)surface_data(surf) + y * surface_stride(surf),
                   s->movie_panel + y * W * 4, W * 4);
        }
    }
    dpy_gfx_update_full(s->con);
}

/* HDMI: line output, console 1 (docs/RE_HDMI.md §2, §4.2) */
static void vph_hdmi_update(void *opaque)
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
                    (R(0x414) & 1) ? 4 : 2, true);
    }
    dpy_gfx_update_full(s->hdmi_con);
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
    trace_cxd_vph_wr(off, v);
    R(off) = v;
}

static uint64_t sysv_read(void *opaque, hwaddr off, unsigned size)
{
    VphState *s = opaque;
    if (off == 0x94 && s->sysv_subcount) {
        /* Hypothesis from the A5000. Freeze at one period during a CPU gate. */
        int64_t delta = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) - s->last_v_ns;
        return muldiv64(CLAMP(delta, 0, vph_period_ns(s)), 180, SCALE_MS);
    }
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
        /* Oein/a5000-emulator, playback 0006. The display samples
         * field parity at start. Keep its inferred polarity opt-in. */
        uint32_t phase = (s->sysv[off / 4] & ~1u) | (s->frame & 1);
        if (s->field_bit) {
            phase = (phase & ~2u) | ((s->frame & 1) ? 0 : 2);
        }
        return phase;
    }
    return s->sysv[off / 4];
}

static void sysv_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    VphState *s = opaque;
    s->sysv[off / 4] = v;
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
    memset(s->vph, 0, sizeof(s->vph));
    memset(s->sysv, 0, sizeof(s->sysv));
    s->frame = 0;
    s->last_v_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    qemu_set_irq(s->irq_syshs, 0);
    s->movie_visible = false;
    movie_send(s, 'X', qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    s->gate_gen++;              /* drop pending gate acks */
    s->gate_pending = 0;
    timer_mod(s->tick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              NANOSECONDS_PER_SECOND / 60);
    timer_mod(s->vtick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              V_US * SCALE_US);
}

static void vph_realize(DeviceState *dev, Error **errp)
{
    VphState *s = CXD_VPH(dev);
    s->w = 640;
    s->h = 480;
    if (qemu_chr_fe_backend_connected(&s->movie)) {
        s->movie_rx = g_malloc(MOVIE_BYTES + 1);
        s->movie_panel = g_malloc(MOVIE_BYTES);
        qemu_chr_fe_set_handlers(&s->movie, movie_can_read, movie_rx,
                                 movie_event, NULL, s, NULL, true);
    }
    s->con = graphic_console_init(dev, 0, &vph_gfx_ops, s);
    qemu_console_resize(s->con, s->w, s->h);
    s->hdmi_con = graphic_console_init(dev, 1, &vph_hdmi_ops, s);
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
    sysbus_init_irq(sbd, &s->irq_syshs);
    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_tick, s);
    s->lower = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_lower, s);
    s->vtick = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_vtick, s);
    s->vlower = timer_new_ns(QEMU_CLOCK_VIRTUAL, vph_vlower, s);
    qdev_init_gpio_out(DEVICE(obj), &s->vd_out, 1);
    qdev_init_gpio_in_named(DEVICE(obj), vph_hdmi_tmds, "hdmi-tmds", 1);
}

static char *vph_get_osd(Object *o, Error **errp)
{
    return g_strdup(CXD_VPH(o)->osd);
}

static void vph_set_osd(Object *o, const char *v, Error **errp)
{
    VphState *s = CXD_VPH(o);
    unsigned long long addr;
    unsigned stride, w, h;

    g_free(s->osd);
    s->osd = g_strdup(v);
    s->osd_addr = s->osd_stride = s->osd_w = s->osd_h = 0;
    if (v && *v && sscanf(v, "%lli:%u:%u:%u", &addr, &stride, &w, &h) == 4) {
        s->osd_addr = addr;
        s->osd_stride = stride;
        s->osd_w = w;
        s->osd_h = h;
    }
}

static const Property vph_properties[] = {
    DEFINE_PROP_CHR("movie-link", VphState, movie),
    DEFINE_PROP_BOOL("cpu-sync", VphState, cpu_sync, true),
    DEFINE_PROP_BOOL("pal-timing", VphState, pal_timing, false),
    DEFINE_PROP_BOOL("syshs-frame-pulse", VphState, syshs_frame_pulse, false),
    DEFINE_PROP_BOOL("sysv-subcount", VphState, sysv_subcount, false),
    DEFINE_PROP_BOOL("field-bit", VphState, field_bit, false),
    DEFINE_PROP_BOOL("uyvy-by-shape", VphState, uyvy_by_shape, false),
};

static void vph_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);
    dc->realize = vph_realize;
    device_class_set_legacy_reset(dc, vph_reset);
    device_class_set_props(dc, vph_properties);
    object_class_property_add_str(klass, "osd", vph_get_osd, vph_set_osd);
}

static void vph_finalize(Object *obj)
{
    VphState *s = CXD_VPH(obj);
    g_free(s->movie_rx);
    g_free(s->movie_panel);
}

static const TypeInfo vph_info = {
    .name = TYPE_CXD_VPH,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(VphState),
    .instance_init = vph_init,
    .instance_finalize = vph_finalize,
    .class_init = vph_class_init,
};

static void vph_register(void)
{
    type_register_static(&vph_info);
}
type_init(vph_register)
