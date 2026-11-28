/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Written for the sony-a6000 machine of this directory (first published
 * in Kagander/a6k-emulator, ported to QEMU 11.1.3); not part of
 * voxivoid/a6000-qemu.
 */
/*
 * CXD90014 "AudioIp" block at 0xF3420000 (16 KiB) of the A6000: the
 * system-sound player at +0x1C00, which plays the camera's beeps (Setup >
 * Audio signals) through the speaker.  av-cam 3.21 drives the block
 * directly (no Linux driver, no interrupt): it copies a file from
 * /usr/share/avsystemsound into a buffer, points the player at it and
 * polls the status once per frame.
 *
 * Evidence (av-cam.bin 3.21, VA = file offset + 0x43541000; register
 * traffic logged with -d unimp during a 2 s self-timer countdown):
 *
 *   +0x1C00 W   ring base (PA)                43931F98
 *   +0x1C04 W   ring size (bytes)             43931FB0
 *   +0x1C0C W   play start (PA)               43931FC8
 *   +0x1C14 R   current address               43932168
 *   +0x1C18 W   play end (PA, exclusive)      43931FE0
 *   +0x1C1C R   bits 1:0 = 1 while playing    4393217C; 0 ends the
 *               request (43930080 state 1 -> 2)
 *   +0x1C2C RMW bit 0 enable                  43931FF8
 *   +0x1C30 RMW command byte                  43932020
 *   +0x1C34 R   bits 2:0 sounds queued behind the current one
 *               (43932194; 439306C0 returns 2 unless it reads 0)
 *   +0x1C60 RMW bit 0 kick (executes +0x1C30), bit 16 latch status
 *               (43932040, 4393205C)
 *   +0x3904 RMW bits 14:12 = 7 - volume, volume 0..7 (43931D4C, 43B4A1D6)
 *   +0x3908 RMW bit 0 mute (43931D98, 43B4A30E)
 *
 * Commands (439306C0 start and repeat, 43930748 stop): 0xF1 plays
 * start..end, or queues it behind the current sound when one is playing;
 * 0xD5 finishes the current sound at the new end; 0xFF and 0xBF stop at
 * once (av-cam mutes around both).  A new request sends 0xFF first if a
 * sound is still playing.
 *
 * Sample format (the files themselves): 32-byte blocks, one header byte
 * and 31 signed 8-bit samples; the header's low nibble e (0..8) scales
 * the block to 16 bits (sample << e).  Mono, 16 kHz: at that rate the
 * self-timer tone is G5 (783 Hz) with harmonics and the focus-lock sound
 * is two 46 ms pips.
 *
 * hypothesis (model assumptions, not read from hardware):
 *   - bits 0 and 16 of +0x1C60 clear themselves.  av-cam sets bit 16
 *     with a read-modify-write at every status poll; with a sticky bit 0
 *     each poll repeated the last command.
 *   - one volume step is 3 dB and volume 0 is silence.  av-cam sends
 *     volume 7 for the beeps and 0 for the speaker shutter sounds.
 *   - bit 4 of the block header does not change the level (block-to-block
 *     continuity over the 24 files gives the same gain with and without).
 *   - the queue (0xF1 while playing) is read from the driver; the sounds
 *     tested so far play once.
 *
 * The player advances on the virtual clock, so what the guest reads does
 * not depend on the host's sound device.  Host output is opt-in: only
 * with the "audiodev" property set (machine option audiodev=ID plus
 * -audiodev ...,id=ID) is a voice opened and the decoded samples sent to
 * it.  The QOM property "muted" (/machine/audio) silences that output at
 * run time; the guest-visible player is unaffected.
 *
 * Everything else in the block (input paths, the filter coefficients at
 * +0x3800, the three PCM ring channels at +0x1000/+0x1400/+0x1800 that
 * movie sound would use) keeps register-file behaviour: reads return the
 * last value written, and each access is logged with LOG_UNIMP.
 */

#include "qemu/osdep.h"
#include "hw/core/sysbus.h"
#include "hw/core/qdev-properties.h"
#include "qemu/audio.h"
#include "system/address-spaces.h"
#include "system/memory.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qapi/error.h"
#include "qom/object.h"

#define TYPE_CXD90014_AUDIO "cxd90014-audio"
OBJECT_DECLARE_SIMPLE_TYPE(CXDAudioState, CXD90014_AUDIO)

#define AIP_BASE        0xF3420000u     /* for log lines only */
#define AIP_SIZE        0x4000
#define SN_BASE         0x1C00
#define SN_SIZE         0x1C04
#define SN_START        0x1C0C
#define SN_POS          0x1C14
#define SN_END          0x1C18
#define SN_STAT         0x1C1C
#define SN_EN           0x1C2C
#define SN_CMD          0x1C30
#define SN_PEND         0x1C34
#define SN_CTRL         0x1C60
#define SN_GAIN         0x3904
#define SN_MUTE         0x3908

#define SN_RATE         16000
#define SN_BLOCK        32
#define SN_PER_BLOCK    31
#define TICK_NS         (5 * SCALE_MS)
#define FIFO_LEN        8192            /* samples, 0.5 s */
#define FIFO_MAX        (SN_RATE / 4)   /* drop beyond 250 ms of backlog */

struct CXDAudioState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    AudioBackend *audio_be;
    SWVoiceOut *voice;
    QEMUTimer *timer;
    uint32_t regs[AIP_SIZE / 4];

    /* system-sound player */
    bool playing;
    bool queued;                /* 0xF1 while playing: q_start..q_end next */
    uint32_t cur, end;          /* PA of the next block, end (exclusive) */
    uint32_t q_start, q_end;
    int16_t blk[SN_PER_BLOCK];
    int blk_pos;                /* next sample in blk, SN_PER_BLOCK = empty */
    int64_t last_ns;
    int64_t frac;               /* sample-clock remainder, ns * rate */
    int tail;                   /* ticks to keep the voice open after a sound */

    int16_t fifo[FIFO_LEN];
    unsigned rd, wr;            /* free-running indices */
    bool muted;                 /* QOM "muted": host speaker off, player runs */
};

static uint32_t reg(CXDAudioState *s, hwaddr off)
{
    return s->regs[off / 4];
}

static void sn_set_status(CXDAudioState *s)
{
    s->regs[SN_STAT / 4] = (s->regs[SN_STAT / 4] & ~3u) | (s->playing ? 1 : 0);
    s->regs[SN_PEND / 4] = (s->regs[SN_PEND / 4] & ~7u) | (s->queued ? 1 : 0);
    s->regs[SN_POS / 4] = s->cur;
}

static void sn_stop(CXDAudioState *s)
{
    s->playing = false;
    s->queued = false;
    s->blk_pos = SN_PER_BLOCK;
    sn_set_status(s);
}

/* Fetch and expand the block at s->cur; false at the end of the sound. */
static bool sn_next_block(CXDAudioState *s)
{
    uint32_t base = reg(s, SN_BASE), size = reg(s, SN_SIZE);
    uint8_t b[SN_BLOCK];

    if (s->cur >= s->end || s->cur + SN_BLOCK > s->end) {
        if (!s->queued) {
            return false;
        }
        s->queued = false;
        s->cur = s->q_start;
        s->end = s->q_end;
        if (s->cur >= s->end) {
            return false;
        }
    }
    if (size && s->cur >= base + size) {
        s->cur = base + (s->cur - base) % size;     /* ring wrap */
    }
    if (address_space_read(&address_space_memory, s->cur,
                           MEMTXATTRS_UNSPECIFIED, b, sizeof(b)) != MEMTX_OK) {
        qemu_log_mask(LOG_GUEST_ERROR, "cxd90014-audio: sysnd read at 0x%08x\n",
                      s->cur);
        return false;
    }
    int e = b[0] & 0x0F;
    if (e > 8) {
        e = 8;
    }
    for (int i = 0; i < SN_PER_BLOCK; i++) {
        s->blk[i] = (int16_t)((int8_t)b[1 + i] * (1 << e));
    }
    s->blk_pos = 0;
    s->cur += SN_BLOCK;
    return true;
}

static void fifo_push(CXDAudioState *s, int16_t v)
{
    if (!s->voice) {
        return;
    }
    if (s->wr - s->rd >= FIFO_MAX) {
        s->rd++;                /* host sound is behind: drop the oldest */
    }
    s->fifo[s->wr++ % FIFO_LEN] = v;
}

static int sn_gain_q8(CXDAudioState *s)
{
    /*
     * +0x3904 bits 14:12 = 7 - volume.  av-cam keeps a volume per sound
     * kind and sends 7 for the beeps and 0 for the speaker shutter sounds
     * (the a6000 has a mechanical shutter, so those stay silent).  The
     * step size is not known; 3 dB per step, volume 0 = off.
     */
    static const int q8[8] = { 256, 181, 128, 91, 64, 45, 32, 0 };
    if (s->muted || (reg(s, SN_MUTE) & 1)) {
        return 0;
    }
    return q8[(reg(s, SN_GAIN) >> 12) & 7];
}

static void sn_tick(void *opaque)
{
    CXDAudioState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t n;

    s->frac += (now - s->last_ns) * SN_RATE;
    s->last_ns = now;
    n = s->frac / NANOSECONDS_PER_SECOND;
    s->frac %= NANOSECONDS_PER_SECOND;
    if (n > SN_RATE / 10) {
        n = SN_RATE / 10;       /* guest was stopped: do not catch up */
    }

    int g = sn_gain_q8(s);
    for (; n > 0; n--) {
        int16_t v = 0;
        if (s->playing) {
            if (s->blk_pos >= SN_PER_BLOCK && !sn_next_block(s)) {
                sn_stop(s);
                s->tail = 20;
            } else {
                v = (int16_t)((s->blk[s->blk_pos++] * g) >> 8);
            }
        }
        if (s->playing || s->tail) {
            fifo_push(s, v);
        }
    }
    sn_set_status(s);

    /* after a sound, feed 100 ms of silence so the host buffer drains */
    if (!s->playing && s->tail > 0) {
        s->tail--;
    }
    if (s->playing || s->tail > 0) {
        timer_mod(s->timer, now + TICK_NS);
    } else if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, false);
    }
}

static void sn_out_cb(void *opaque, int avail)
{
    CXDAudioState *s = opaque;

    while (avail >= 2 && s->rd != s->wr) {
        unsigned i = s->rd % FIFO_LEN;
        unsigned run = MIN(s->wr - s->rd, FIFO_LEN - i);
        run = MIN(run, (unsigned)avail / 2);
        size_t done = audio_be_write(s->audio_be, s->voice, &s->fifo[i], run * 2);
        if (!done) {
            break;
        }
        s->rd += done / 2;
        avail -= done;
    }
}

static void sn_command(CXDAudioState *s)
{
    uint8_t cmd = reg(s, SN_CMD) & 0xFF;

    switch (cmd) {
    case 0xF1:                          /* play, or queue behind */
        if (s->playing) {
            s->queued = true;
            s->q_start = reg(s, SN_START);
            s->q_end = reg(s, SN_END);
        } else {
            s->playing = true;
            s->cur = reg(s, SN_START);
            s->end = reg(s, SN_END);
            s->blk_pos = SN_PER_BLOCK;
        }
        break;
    case 0xD5:                          /* finish at the new end */
        s->end = reg(s, SN_END);
        s->queued = false;
        break;
    case 0xFF:                          /* stop now */
    case 0xBF:
        sn_stop(s);
        break;
    default:
        qemu_log_mask(LOG_UNIMP, "cxd90014-audio: sysnd command 0x%02x\n", cmd);
        return;
    }
    sn_set_status(s);
    if (s->playing) {
        if (s->voice) {
            audio_be_set_active_out(s->audio_be, s->voice, true);
        }
        if (!timer_pending(s->timer)) {
            s->last_ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            s->frac = 0;
            timer_mod(s->timer, s->last_ns + TICK_NS);
        }
    }
}

/*
 * The registers this model gives a meaning to.  Every other offset of the
 * block is only stored, and each access to it is logged with LOG_UNIMP in
 * the format of the catch-all register file (cxd90014-regfile) that
 * covered the block before, so -d unimp still shows the traffic to the
 * parts that are not modelled.
 */
static bool aip_modelled(hwaddr w)
{
    switch (w) {
    case SN_BASE:
    case SN_SIZE:
    case SN_START:
    case SN_POS:
    case SN_END:
    case SN_STAT:
    case SN_EN:
    case SN_CMD:
    case SN_PEND:
    case SN_CTRL:
    case SN_GAIN:
    case SN_MUTE:
        return true;
    default:
        return false;
    }
}

static uint64_t aip_read(void *opaque, hwaddr off, unsigned size)
{
    CXDAudioState *s = opaque;
    uint32_t v = s->regs[(off & (AIP_SIZE - 1)) / 4];

    if (size < 4) {
        v >>= (off & 3) * 8;
        v &= (1u << (size * 8)) - 1;
    }
    if (!aip_modelled(off & ~3)) {
        qemu_log_mask(LOG_UNIMP, "cxd90014-audio: rd%u 0x%08" HWADDR_PRIx
                      " -> 0x%x\n", size, AIP_BASE + off, v);
    }
    return v;
}

static void aip_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CXDAudioState *s = opaque;
    hwaddr w = (off & (AIP_SIZE - 1)) & ~3;

    if (!aip_modelled(w)) {
        qemu_log_mask(LOG_UNIMP, "cxd90014-audio: wr%u 0x%08" HWADDR_PRIx
                      " = 0x%" PRIx64 "\n", size, AIP_BASE + off, val);
    }
    if (size < 4) {
        uint32_t sh = (off & 3) * 8, m = ((1ULL << (size * 8)) - 1) << sh;
        val = (s->regs[w / 4] & ~m) | (((uint32_t)val << sh) & m);
    }
    switch (w) {
    case SN_POS:
    case SN_STAT:
    case SN_PEND:
        return;                         /* status, read-only */
    case SN_CTRL:
        /*
         * bit 0 starts the command in +0x1C30, bit 16 latches the status;
         * both clear themselves (av-cam sets each with a read-modify-write,
         * so a sticky bit 0 would repeat the last command at every status
         * poll).
         */
        s->regs[w / 4] = val & ~0x10001u;
        if ((val & 1) && (reg(s, SN_EN) & 1)) {
            sn_command(s);
        }
        return;
    }
    s->regs[w / 4] = val;
}

static const MemoryRegionOps aip_ops = {
    .read = aip_read,
    .write = aip_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void aip_realize(DeviceState *dev, Error **errp)
{
    CXDAudioState *s = CXD90014_AUDIO(dev);
    struct audsettings as = {
        .freq = SN_RATE, .nchannels = 1, .fmt = AUDIO_FORMAT_S16,
        .big_endian = HOST_BIG_ENDIAN,
    };

    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sn_tick, s);
    if (!s->audio_be) {
        return;                         /* no audiodev: no host output */
    }
    if (!audio_be_check(&s->audio_be, errp)) {
        return;
    }
    s->voice = audio_be_open_out(s->audio_be, NULL, "a6k.sysnd", s,
                                 sn_out_cb, &as);
    if (!s->voice) {
        error_setg(errp, "cxd90014-audio: cannot open the audio output");
    }
}

static void aip_reset(DeviceState *dev)
{
    CXDAudioState *s = CXD90014_AUDIO(dev);

    timer_del(s->timer);
    memset(s->regs, 0, sizeof(s->regs));
    s->cur = s->end = 0;
    s->tail = 0;
    s->rd = s->wr = 0;
    sn_stop(s);
    if (s->voice) {
        audio_be_set_active_out(s->audio_be, s->voice, false);
    }
}

static bool aip_get_muted(Object *obj, Error **errp)
{
    return CXD90014_AUDIO(obj)->muted;
}

static void aip_set_muted(Object *obj, bool value, Error **errp)
{
    CXD90014_AUDIO(obj)->muted = value;
}

static void aip_init(Object *obj)
{
    CXDAudioState *s = CXD90014_AUDIO(obj);

    /* settable while running (qom-set /machine/audio muted true) */
    object_property_add_bool(obj, "muted", aip_get_muted, aip_set_muted);

    memory_region_init_io(&s->mr, obj, &aip_ops, s, "cxd90014-audio", AIP_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
}

static const Property aip_props[] = {
    DEFINE_AUDIO_PROPERTIES(CXDAudioState, audio_be),
};

static void aip_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = aip_realize;
    device_class_set_legacy_reset(dc, aip_reset);
    device_class_set_props(dc, aip_props);
    dc->desc = "CXD90014 AudioIp (system sound)";
}

static const TypeInfo aip_info = {
    .name = TYPE_CXD90014_AUDIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CXDAudioState),
    .instance_init = aip_init,
    .class_init = aip_class_init,
};

static void aip_register(void)
{
    type_register_static(&aip_info);
}

type_init(aip_register)
