/*
 * CXD90014 SA DSP core, "null SA" model (a5000, fw 1.10).
 *
 * Spec: docs/RE_SA_DSP.md §5 (context: RE_LIVEVIEW_REQUEST.md §3-§4,
 * RE_SD_MEDIA_SERVICE.md §3.3 / §7.2).  Addresses below are av-cam.bin
 * VAs (load address 0x43541000).
 *
 * Four instances, one per core (av-cam accessors 43923E74..43924660):
 *   core 0  0xF34A0000  IRQ A/B/C = GIC 51 / 52 / 53  ID "ZMA0V1.0SA5_V1.0"
 *   core 1  0xF34B0000  IRQ A/B/C = GIC 54 / 55 / 56  ID "ZMA1V1.0SA5_V1.0"
 *   core 2  0xF34C0000  IRQ A/B/C = GIC 61 / 62 / 63  ID "SA0_V1.0SA5_V1.0"
 *   core 3  0xF35C0000  IRQ A/B/C = GIC 64 / 65 / 66  ID "SA1_V1.0SA5_V1.0"
 * Region size 0x1000 (hypothesis: the highest offset av-cam uses is +0x22C).
 * The clock/reset block 0xF3400000 stays on the catch-all register file and
 * does not gate this model (RE_SA_DSP §5.1, [?] which register gates).
 *
 * Registers (per core):
 *   +0x000         RW latch, bit0 = run enable (43923E74)
 *   +0x004         RW latch, bit0 = GO (43923EE0).  Writing bit0 = 1 while
 *                  +0x000 bit0 = 1 starts a "function" (below).  Bit0 reads
 *                  1 while running and 0 after completion (hypothesis: the
 *                  read site 43923EAC was not traced; 0 after completion is
 *                  the safe choice, RE_SA_DSP §5.2)
 *   +0x008 +0x00C  RW latches (+0x008 = 0x80000000 for DRAM programs,
 *   +0x01C +0x030  43923F18; +0x030 = program entry PA, 43924070)
 *   +0x084 +0x088  read 0 (only printed with the result, 439240A0/D4)
 *   +0x0F0..+0x0FF read-only 16-byte core ID, compared at task-44 init
 *                  (4391B334); 4 little-endian words of the ASCII string
 *   +0x100/140/200 source A/B/C status byte: read 0 (ISR 4391A4C4 copies it
 *                  into the event)
 *   +0x104/144/204 source A/B/C interrupt factor (byte).  Write = clear the
 *                  written bits (W1C): the ISR writes back the value it read,
 *                  the arm step 43925FB4 writes 0xFF.  The 0xFF must not read
 *                  back, or the 0x41 result carries int_fact 0xFF and ZIT
 *                  rejects it (RE_SA_DSP §5.2 pitfall)
 *   +0x108/148/208 source A/B/C factor enable mask (byte), RW latch.  Arming
 *                  writes 0xFF, the ISR writes 0 (43924214)
 *   +0x110..+0x11C, +0x150..+0x15C, +0x210..+0x21C
 *                  host->SA mailboxes A/B/C, RW latches (43924284)
 *   +0x120..+0x12C, +0x160..+0x16C, +0x220..+0x22C
 *                  SA->host mailboxes A/B/C: read 0 (copied into the 0x41
 *                  result by 43AC864E, only printed on error)
 *   anything else  RW latch + LOG_UNIMP
 * IRQ line X = (factor_X & mask_X & 0xFF) != 0, level (RE_SA_DSP §1.3).
 *
 * Start behaviour (HLE, AI_WORKFLOW §1.5: the SA program ISA is unknown):
 * a GO write logs the entry PA, +0x008 and the source-A host->SA mailbox
 * (trace event cxd_sa_start plus a LOG_UNIMP line, so later SA clients can
 * be identified), then arms a one-shot timer.  The completion cannot happen
 * inside the MMIO write: the ISR posts to SA manager task 44, which is the
 * task doing the write.  On expiry factor A |= 0x01 ("finished": int_fact 1,
 * SDF WrapSaCalcBase 436532D0, ZIT 4398EA3C) and GO bit0 clears.  +0x000 is
 * left as written (hypothesis, RE_SA_DSP §5.3 [?]).  Sources B and C are
 * unused by default. The optional ZIMA handler for stills can use all
 * three sources and reads and writes the guest's image buffers.
 *
 * Open questions (RE_SA_DSP §7): real run time (the 100 us default is a
 * placeholder), semantics of +0x004 read-back, +0x008/+0x00C/+0x01C,
 * +0x084/+0x088 and the status bytes; which clients use sources B/C.
 */

#include "qemu/osdep.h"
#include "system/address-spaces.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "hw/misc/cxd90014_sa.h"
#include "qapi/error.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qom/object.h"
#include "trace.h"

#define TYPE_CXD_SA "cxd90014-sa"
OBJECT_DECLARE_SIMPLE_TYPE(CxdSaState, CXD_SA)

#define SA_SIZE     0x1000
#define SA_NSRC     3               /* sources A, B, C */
#define SA_IDLEN    16

#define SA_RUN      0x000
#define SA_GO       0x004
#define SA_PROG     0x008
#define SA_ENTRY    0x030
#define SA_ID       0x0F0
#define SA_MBOX_A   0x110

/* per-source register block: A = +0x100, B = +0x140, C = +0x200 */
static const hwaddr sa_src_base[SA_NSRC] = { 0x100, 0x140, 0x200 };

struct CxdSaState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    QEMUTimer *done;
    qemu_irq irq[SA_NSRC];

    uint32_t r[SA_SIZE / 4];        /* latches */
    uint8_t factor[SA_NSRC];
    uint8_t mask[SA_NSRC];
    bool running;
    uint32_t starts;
    QEMUTimer *cmd_done;
    QEMUTimer *zoom_poll;
    uint32_t zoom_bank;
    CxdSaCommandFn cmd_hle;
    void *cmd_opaque;
    uint32_t cmd_pending;
    uint32_t cmd_op[SA_NSRC], cmd_desc[SA_NSRC];

    /* properties */
    uint32_t index;
    uint64_t base;                  /* log only */
    char *core_id;
    uint32_t delay_us;
    bool audio_boot;
    bool zoom_idle;
    uint8_t id[SA_IDLEN];
};

#define R(o) (s->r[(o) / 4])

static void sa_update(CxdSaState *s)
{
    for (int i = 0; i < SA_NSRC; i++) {
        qemu_set_irq(s->irq[i], (s->factor[i] & s->mask[i]) != 0);
    }
}

/* Classify a word offset: source index and register within it, or -1. */
static int sa_src_reg(hwaddr w, hwaddr *reg)
{
    for (int i = 0; i < SA_NSRC; i++) {
        if (w >= sa_src_base[i] && w < sa_src_base[i] + 0x30) {
            *reg = w - sa_src_base[i];
            return i;
        }
    }
    return -1;
}

/* Adapted from Kagander's SA command hook in AlphaPrism-dev/emulators
 * 397cf29f, emulators/a6000/patches/qemu-v11.1.3-sony-a6000.patch,
 * GPL-2.0-or-later. Capture mailbox words when the send bit is written. */
static const uint32_t sa_send_bit[SA_NSRC] = { 1, 1u << 16, 2 };

static void sa_command_done(void *opaque)
{
    CxdSaState *s = opaque;

    for (int i = 0; i < SA_NSRC; i++) {
        if (s->cmd_pending & (1u << i)) {
            s->cmd_pending &= ~(1u << i);
            R(0x00c) &= ~sa_send_bit[i];
            s->cmd_hle(s->cmd_opaque, s->index, i, s->cmd_op[i],
                       s->cmd_desc[i]);
            s->factor[i] |= 1;
        }
    }
    sa_update(s);
}

void cxd90014_sa_set_command_hle(DeviceState *dev, CxdSaCommandFn fn,
                                 void *opaque)
{
    CxdSaState *s = CXD_SA(dev);

    s->cmd_hle = fn;
    s->cmd_opaque = opaque;
}

/*
 * 7RM2 4.01 PAL 4K25, SA3 Minna1 + integrated encoder + Zoom NR.
 * See tools/a7r2_zoom_replay.py and AlphaPrism E3600028. The startup
 * payload is in DDR. Both loader entries refer to IRAM at file +512.
 * Require complete matching programs before offering idle service.
 */
#define ZOOM_SHARE 0x83e81a00u
#define ZOOM_TABLE 0x83e81d00u
#define ZOOM_NS    16666667

static bool zoom_programs_match(void)
{
    static const struct {
        uint32_t addr, bytes;
        const char *sha256;
    } programs[] = {
        { 0x905e8000, 3204,
          "bdfbebe617c6a6c3ae070ad7ed0c57af8ad64b749da36dc6cd031d995f0b7c38" },
        { 0xc0500000, 393988,
          "435d09bc99bb0e32b4a20248e480dd5b842ca42aa92cc52a3c510f2700d5ad01" },
        { 0xc0399500, 94212,
          "768a7744970941a1ae8e425ac16cf9a491d58e453c729d3f9123ec42a1644a1a" },
    };

    for (size_t i = 0; i < ARRAY_SIZE(programs); i++) {
        g_autofree uint8_t *data = g_malloc(programs[i].bytes);
        g_autofree char *digest = NULL;

        if (address_space_read(&address_space_memory, programs[i].addr,
                               MEMTXATTRS_UNSPECIFIED, data,
                               programs[i].bytes) != MEMTX_OK) {
            return false;
        }
        digest = g_compute_checksum_for_data(G_CHECKSUM_SHA256, data,
                                             programs[i].bytes);
        if (g_strcmp0(digest, programs[i].sha256)) {
            return false;
        }
    }
    return true;
}

static bool zoom_can_poll(CxdSaState *s)
{
    uint8_t table[8], control[0x38];

    return (R(SA_RUN) & 1) && R(SA_ENTRY) == 0x105e8200 &&
           R(SA_PROG) == 0x80000000 && R(SA_MBOX_A) == ZOOM_SHARE &&
           R(0x150) == (ZOOM_TABLE & 0x7fffffff) &&
           !R(0x210) && !R(0x214) &&
           address_space_read(&address_space_memory, ZOOM_TABLE + 0x2c,
                              MEMTXATTRS_UNSPECIFIED, table,
                              sizeof(table)) == MEMTX_OK &&
           ldl_le_p(table) == 0x40500200 && ldl_le_p(table + 4) == 0x40399700 &&
           address_space_read(&address_space_memory, ZOOM_SHARE + 0x1c8,
                              MEMTXATTRS_UNSPECIFIED, control,
                              sizeof(control)) == MEMTX_OK &&
           !ldl_le_p(control) && ldl_le_p(control + 4) == s->zoom_bank &&
           !ldl_le_p(control + 0x30) && !ldl_le_p(control + 0x34);
}

static void zoom_idle_poll(void *opaque)
{
    CxdSaState *s = opaque;
    uint8_t value[4];

    /* A pending start, stop, error or changed owner ends this model.
     * Only the bank selector is published. ARM owns the PCM cursors.
     * The 60 Hz scheduling opportunity is a hypothesis from PR #23. */
    if (!(R(SA_GO) & 1) || !zoom_can_poll(s)) {
        return;
    }
    s->zoom_bank ^= 1;
    stl_le_p(value, s->zoom_bank);
    if (address_space_write(&address_space_memory, ZOOM_SHARE + 0x1cc,
                            MEMTXATTRS_UNSPECIFIED, value,
                            sizeof(value)) == MEMTX_OK) {
        timer_mod(s->zoom_poll, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ZOOM_NS);
    }
}

static void sa_done(void *opaque)
{
    CxdSaState *s = opaque;
    bool zoom_requested = s->zoom_idle && (R(SA_GO) & 1);

    s->running = false;
    R(SA_GO) &= ~1u;
    /* 4.01 ZMA1 arms only bit 7 at program start (0x105e8200). */
    bool audio = s->audio_boot && s->index == 3 && R(SA_PROG) == 0x80000000 &&
                 s->mask[0] == 0x80;
    s->factor[0] |= (s->cmd_hle && s->mask[0] == 0x80) || audio ? 0x80 : 1;
    /* Oein/a5000-emulator 05742f1, cxd90014_sa.c: source C completes
     * installation only when both audio bootstrap mailboxes are armed. */
    if (audio && s->mask[2] == 0x80 && R(0x150) && R(0x210) && R(0x214)) {
        s->factor[2] |= 0x80;
    }
    if (audio && zoom_requested && s->mask[2] == 0x80 &&
        zoom_can_poll(s) && zoom_programs_match()) {
        /* 4.01 loads both programs from the B table with empty C words.
         * Like the A5000 dual install, C also signals boot completion.
         * This lets the stock Zoom NR driver deliver OpenConfigCb 0x15.
         * The start / stop requests in shared RAM remain DSP work. */
        s->factor[2] |= 0x80;
        R(SA_GO) |= 1;
        timer_mod(s->zoom_poll, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + ZOOM_NS);
    }
    trace_cxd_sa_done(s->index, s->factor[0], s->mask[0]);
    sa_update(s);
}

static void sa_start(CxdSaState *s)
{
    timer_del(s->zoom_poll);
    s->zoom_bank = 0;
    s->starts++;
    trace_cxd_sa_start(s->index, s->starts, R(SA_ENTRY), R(SA_PROG),
                       R(SA_MBOX_A), R(SA_MBOX_A + 4), R(SA_MBOX_A + 8),
                       R(SA_MBOX_A + 12));
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: start #%u entry 0x%08x "
                  "+0x008 0x%08x mbox %08x %08x %08x %08x (null SA: "
                  "completes with factor A 0x01, no data)\n",
                  s->index, s->starts, R(SA_ENTRY), R(SA_PROG),
                  R(SA_MBOX_A), R(SA_MBOX_A + 4), R(SA_MBOX_A + 8),
                  R(SA_MBOX_A + 12));
    s->running = true;
    timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)s->delay_us * SCALE_US);
}

static uint32_t sa_read_word(CxdSaState *s, hwaddr w)
{
    hwaddr reg;
    int src;

    switch (w) {
    case SA_RUN:
    case SA_GO:
    case SA_PROG:
    case 0x00C:
    case 0x01C:
    case SA_ENTRY:
        return R(w);
    case 0x084:
    case 0x088:
        return 0;
    case SA_ID ... SA_ID + 0xC:
        return ldl_le_p(&s->id[w - SA_ID]);
    }
    src = sa_src_reg(w, &reg);
    if (src >= 0) {
        switch (reg) {
        case 0x00:                  /* status byte */
            return 0;
        case 0x04:
            return s->factor[src];
        case 0x08:
            return s->mask[src];
        case 0x10 ... 0x1C:         /* host->SA mailbox */
            return R(w);
        case 0x20 ... 0x2C:         /* SA->host mailbox */
            return 0;
        }
    }
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: rd 0x%08" HWADDR_PRIx
                  " -> 0x%x\n", s->index, s->base + w, R(w));
    return R(w);
}

static void sa_write_word(CxdSaState *s, hwaddr w, uint32_t v, uint32_t m)
{
    hwaddr reg;
    int src;

    switch (w) {
    case SA_GO:
        R(w) = (R(w) & ~m) | (v & m);
        if (!(R(w) & 1)) {
            timer_del(s->zoom_poll);
        }
        if ((m & 1) && (v & 1) && !s->running) {
            if (R(SA_RUN) & 1) {
                sa_start(s);
            } else {
                qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: GO while +0x000 "
                              "bit0 = 0 (ignored)\n", s->index);
            }
        }
        return;
    case 0x00C:
        R(w) = (R(w) & ~m) | (v & m);
        if (s->cmd_hle) {
            for (int i = 0; i < SA_NSRC; i++) {
                hwaddr mb = sa_src_base[i] + 0x10;

                if ((m & v & sa_send_bit[i]) &&
                    !(s->cmd_pending & (1u << i))) {
                    s->cmd_pending |= 1u << i;
                    s->cmd_op[i] = R(mb);
                    s->cmd_desc[i] = R(mb + 4);
                }
            }
            if (s->cmd_pending && !timer_pending(s->cmd_done)) {
                timer_mod(s->cmd_done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          (int64_t)s->delay_us * SCALE_US);
            }
        }
        return;
    case SA_RUN:
    case SA_PROG:
    case 0x01C:
    case SA_ENTRY:
        R(w) = (R(w) & ~m) | (v & m);
        if (w == SA_RUN && !(R(w) & 1)) {
            timer_del(s->zoom_poll);
        }
        return;
    }
    src = sa_src_reg(w, &reg);
    if (src >= 0) {
        switch (reg) {
        case 0x04:                  /* factor: W1C of the low byte */
            s->factor[src] &= ~(v & m & 0xFF);
            sa_update(s);
            return;
        case 0x08:
            s->mask[src] = (s->mask[src] & ~(m & 0xFF)) | (v & m & 0xFF);
            sa_update(s);
            return;
        case 0x10 ... 0x1C:
            R(w) = (R(w) & ~m) | (v & m);
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: wr 0x%08" HWADDR_PRIx
                  " = 0x%x (mask 0x%x)\n", s->index, s->base + w, v, m);
    R(w) = (R(w) & ~m) | (v & m);
}

static uint64_t sa_read(void *opaque, hwaddr off, unsigned size)
{
    CxdSaState *s = opaque;
    unsigned sh = (off & 3) * 8;
    uint32_t v = sa_read_word(s, off & ~3);

    return size == 4 ? v : (v >> sh) & ((1u << (size * 8)) - 1);
}

static void sa_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    CxdSaState *s = opaque;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1) << sh;

    sa_write_word(s, off & ~3, (uint32_t)v << sh, m);
}

static const MemoryRegionOps sa_ops = {
    .read = sa_read, .write = sa_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void sa_reset(DeviceState *dev)
{
    CxdSaState *s = CXD_SA(dev);

    timer_del(s->done);
    timer_del(s->cmd_done);
    timer_del(s->zoom_poll);
    s->zoom_bank = 0;
    s->cmd_pending = 0;
    memset(s->r, 0, sizeof(s->r));
    memset(s->factor, 0, sizeof(s->factor));
    memset(s->mask, 0, sizeof(s->mask));
    s->running = false;
    sa_update(s);
}

static void sa_realize(DeviceState *dev, Error **errp)
{
    CxdSaState *s = CXD_SA(dev);

    if (!s->core_id || strlen(s->core_id) != SA_IDLEN) {
        error_setg(errp, "cxd90014-sa: core-id must be %d characters",
                   SA_IDLEN);
        return;
    }
    memcpy(s->id, s->core_id, SA_IDLEN);
}

static void sa_init(Object *obj)
{
    CxdSaState *s = CXD_SA(obj);

    memory_region_init_io(&s->mr, obj, &sa_ops, s, "cxd90014-sa", SA_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    for (int i = 0; i < SA_NSRC; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, sa_done, s);
    s->cmd_done = timer_new_ns(QEMU_CLOCK_VIRTUAL, sa_command_done, s);
    s->zoom_poll = timer_new_ns(QEMU_CLOCK_VIRTUAL, zoom_idle_poll, s);
}

static const Property sa_props[] = {
    DEFINE_PROP_BOOL("audio-boot", CxdSaState, audio_boot, false),
    DEFINE_PROP_BOOL("zoom-idle", CxdSaState, zoom_idle, false),
    DEFINE_PROP_UINT32("index", CxdSaState, index, 0),
    DEFINE_PROP_UINT64("base", CxdSaState, base, 0),    /* log only */
    DEFINE_PROP_STRING("core-id", CxdSaState, core_id),
    /* hypothesis: real SA run time unknown (RE_SA_DSP §7 q1) */
    DEFINE_PROP_UINT32("delay-us", CxdSaState, delay_us, 100),
};

static void sa_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sa_realize;
    device_class_set_legacy_reset(dc, sa_reset);
    device_class_set_props(dc, sa_props);
}

static const TypeInfo sa_info = {
    .name = TYPE_CXD_SA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CxdSaState),
    .instance_init = sa_init,
    .class_init = sa_class_init,
};

static void sa_register(void)
{
    type_register_static(&sa_info);
}
type_init(sa_register)
