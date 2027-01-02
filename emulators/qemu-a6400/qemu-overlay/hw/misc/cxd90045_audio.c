/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * CXD90045 AudioIp I/O Controller (0xF3420000 .. 0xF3428FFF, 36 KiB).
 *
 * Hardware contract derived from av-cam.bin ADF/AIP audio subsystem
 * (0x639e8d00..0x639ea500, E0528, and a5000 RE_AUDIO.md):
 *   - 0xF3420000..0xF3420FFF: AudioIp master clock, PLL & reset control
 *   - 0xF3421000..0xF3421FFF: I2S / serial audio interface routing
 *   - 0xF3422000..0xF3422FFF: Internal stereo ADC / DAC / PGA gain & mute
 *   - 0xF3423000..0xF3423FFF: Capture & playback ring-buffer DMA engine:
 *       +0x3000: Capture DMA control (bit 0 = enable/run)
 *       +0x3004: Capture ring base PA
 *       +0x3008: Capture ring byte size (or end offset)
 *       +0x300C: Capture ring current write offset (polled on VSYNC/tick)
 *       +0x3100: Playback DMA control (bit 0 = enable/run)
 *       +0x3104: Playback ring base PA
 *       +0x3108: Playback ring byte size
 *       +0x310C: Playback ring current read offset
 *       +0x3C00..+0x3C28: Peak/VU level meters & channel DMA status
 *   - 0xF3428000..0xF3428FFF: CXD90045 extended codec / jack-detect block
 *     (previously uncovered by the 0x8000 regfile; 0x639e93f6 accesses +0x8000..+0x8038)
 *
 * PCM ring channels (+0x1000/+0x1400/+0x1800): the write pointer +0x14 holds
 * the address of the last 32-bit word written (av-cam's AIP position reply at
 * 0x63d64448 returns WP + 3 as the last byte).  A started channel advances at
 * 48 kHz x 4 bytes of virtual time, and the position is brought up to date on
 * every +0x14 read, so the guest sees a continuous DMA instead of 1920-byte
 * steps every 10 ms.  With 10 ms steps the av-cam audio-pin stream stalled
 * for exactly one ring period (0x10E000 B / 192000 B/s = 5.76 s) in about
 * half of the movie starts, and the clip was not written.
 */

#include "qemu/osdep.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "hw/core/sysbus.h"
#include "hw/misc/cxd90045_peripherals.h"
#include "hw/misc/cxd90045_cam.h"
#include "migration/vmstate.h"
#include "system/address-spaces.h"
#include "qemu/log.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"

#define TYPE_CXD90045_AUDIO "cxd90045-audio"
OBJECT_DECLARE_SIMPLE_TYPE(Cxd90045AudioState, CXD90045_AUDIO)

#define AUDIOIP_BASE        0xF3420000ULL
#define AUDIOIP_SIZE        0x00009000ULL /* Covers 0xF3420000..0xF3428FFF */
#define AUDIOIP_WORDS       (AUDIOIP_SIZE >> 2)

/* 3-channel hardware capture DMA engine at +0x1000, +0x1400, +0x1800 */
#define AUDIO_DMA_CH_COUNT  3u
#define AUDIO_DMA_CH_BASE   0x1000u
#define AUDIO_DMA_CH_STRIDE 0x0400u
#define AUDIO_CH_REG_BASE   0x00u
#define AUDIO_CH_REG_SIZE   0x04u
#define AUDIO_CH_REG_INIT   0x0Cu
#define AUDIO_CH_REG_WP     0x14u
#define AUDIO_CH_REG_STATUS 0x1Cu
#define AUDIO_CH_REG_APPLY  0x2Cu
#define AUDIO_CH_REG_CTL    0x30u
#define AUDIO_CH_REG_START  0x38u

/* 48 kHz stereo 16-bit PCM = 192 bytes per ms -> 1920 bytes per 10 ms tick */
#define AUDIO_RATE_HZ       48000u
#define AUDIO_TICK_NS       (10 * 1000 * 1000LL)
#define AUDIO_SAMPLES_TICK  480u
#define AUDIO_BYTES_TICK    (AUDIO_SAMPLES_TICK * 4u)
#define AUDIO_MAX_RING      (16u * 1024u * 1024u)

enum {
    AUDIO_IN_NONE = 0,
    AUDIO_IN_SILENCE,
    AUDIO_IN_SINE440,
};

struct Cxd90045AudioState {
    SysBusDevice parent_obj;
    MemoryRegion iomem;
    QEMUTimer *dma_timer;

    uint32_t regs[AUDIOIP_WORDS];
    int input_mode;
    bool mic_plugged;
    uint32_t sine_phase;
    bool ch_active[AUDIO_DMA_CH_COUNT];
    uint32_t ch_pos[AUDIO_DMA_CH_COUNT];
    int64_t ch_t0_ns[AUDIO_DMA_CH_COUNT];   /* virtual time of START */
    uint64_t ch_done[AUDIO_DMA_CH_COUNT];   /* sample frames written since START */
    DeviceState *movie_clock;
    uint32_t ch_rate[AUDIO_DMA_CH_COUNT];
    bool ch_clock_loaded;

    /* Telemetry */
    uint64_t capture_frames;
    uint64_t playback_frames;
    int32_t last_peak_l;
    int32_t last_peak_r;
};

#define AUDIO_SINE_STEP ((440u * 32u * 1024u) / AUDIO_RATE_HZ)

/* 32-entry quarter/full sine table (amplitude ~8192 = -12 dBFS in int16) */
static const int16_t sine32[32] = {
       0,  1606,  3134,  4551,  5793,  6811,  7568,  8035,
    8192,  8035,  7568,  6811,  5793,  4551,  3134,  1606,
       0, -1606, -3134, -4551, -5793, -6811, -7568, -8035,
   -8192, -8035, -7568, -6811, -5793, -4551, -3134, -1606,
};

static bool audio_pa_in_dram(uint32_t pa, uint32_t len)
{
    if (len == 0 || len > AUDIO_MAX_RING) {
        return false;
    }
    /* Avoid reserved first MiB; allow RAM0 (1 MiB..1 GiB) and RAM1 (2 GiB+) */
    if (pa >= 0x00100000u && (uint64_t)pa + len <= 0x40000000ULL) {
        return true;
    }
    if (pa >= 0x80000000u && (uint64_t)pa + len <= 0xBF800000ULL) {
        return true;
    }
    return false;
}

static void audio_parse_mode(Cxd90045AudioState *s, const char *mode)
{
    if (!mode || !*mode || strcmp(mode, "sine440") == 0) {
        s->input_mode = AUDIO_IN_SINE440;
    } else if (strcmp(mode, "silence") == 0) {
        s->input_mode = AUDIO_IN_SILENCE;
    } else {
        s->input_mode = AUDIO_IN_NONE;
    }
}

static void audio_fill_pcm_ring(Cxd90045AudioState *s, uint32_t base,
                                uint32_t size, uint32_t cur, uint32_t step,
                                uint32_t *phase)
{
    if (s->input_mode == AUDIO_IN_NONE || !audio_pa_in_dram(base, size)) {
        return;
    }

    uint8_t pcm[AUDIO_BYTES_TICK];
    int32_t peak = 0;

    for (unsigned i = 0; i < step / 4u; i++) {
        int16_t l = 0, r = 0;
        if (s->input_mode == AUDIO_IN_SINE440) {
            /* 440 Hz @ 48 kHz: phase step = 440 * 32 / 48000 */
            uint32_t idx = (*phase >> 10) & 31u;
            l = sine32[idx];
            r = sine32[(idx + 8u) & 31u]; /* 90-deg stereo phase */
            *phase += AUDIO_SINE_STEP;
        }
        stw_le_p(&pcm[4u * i], (uint16_t)l);
        stw_le_p(&pcm[4u * i + 2u], (uint16_t)r);
        if (abs(l) > peak) {
            peak = abs(l);
        }
    }

    uint32_t first = MIN(step, size - cur);
    address_space_write(&address_space_memory, base + cur,
                        MEMTXATTRS_UNSPECIFIED, pcm, first);
    if (first < step) {
        address_space_write(&address_space_memory, base,
                            MEMTXATTRS_UNSPECIFIED, pcm + first,
                            step - first);
    }
    s->last_peak_l = peak;
    s->last_peak_r = peak;
    /* Expose VU peak level in +0x3C00 / +0x3C04 */
    s->regs[0x3C00 >> 2] = (uint32_t)peak;
    s->regs[0x3C04 >> 2] = (uint32_t)peak;
}

/*
 * Bring PCM ring channel @ch up to virtual time @now: write the sample frames
 * due since START (48 kHz, 4 bytes each) and set +0x14 to the last word written.
 */
static void audio_ch_advance(Cxd90045AudioState *s, unsigned ch, int64_t now)
{
    uint32_t cb = AUDIO_DMA_CH_BASE + ch * AUDIO_DMA_CH_STRIDE;
    uint32_t base = s->regs[(cb + AUDIO_CH_REG_BASE) >> 2];
    uint32_t size = s->regs[(cb + AUDIO_CH_REG_SIZE) >> 2];
    uint64_t target, n;
    uint32_t cur;

    if (!s->ch_active[ch] || size < 64u || size > AUDIO_MAX_RING ||
        (size & 3u) != 0u || now <= s->ch_t0_ns[ch]) {
        return;
    }
    uint32_t rate = cxd90045_movie_pcm_rate(s->movie_clock);
    if (rate != s->ch_rate[ch]) {
        /* Preserve the write position and oscillator phase across mode changes. */
        s->ch_t0_ns[ch] = now - muldiv64(s->ch_done[ch], NANOSECONDS_PER_SECOND, rate);
        s->ch_rate[ch] = rate;
    }
    target = muldiv64(now - s->ch_t0_ns[ch], rate,
                      NANOSECONDS_PER_SECOND);
    if (target <= s->ch_done[ch]) {
        return;
    }
    n = target - s->ch_done[ch];
    cur = s->ch_pos[ch] % size;
    if (n > size / 4u) {
        /* More than one ring is due: only the last ring survives. */
        cur = (uint32_t)((cur + (n - size / 4u) * 4u) % size);
        n = size / 4u;
    }
    s->capture_frames += n;
    while (n) {
        uint32_t frames = (uint32_t)MIN(n, (uint64_t)MIN(AUDIO_SAMPLES_TICK,
                                                         size / 4u));
        /* Simultaneous channels sample the same oscillator independently. */
        uint32_t phase = (uint32_t)(target - n) * AUDIO_SINE_STEP;
        audio_fill_pcm_ring(s, base, size, cur, frames * 4u, &phase);
        cur = (cur + frames * 4u) % size;
        n -= frames;
    }
    s->ch_pos[ch] = cur;
    s->ch_done[ch] = target;
    s->regs[(cb + AUDIO_CH_REG_WP) >> 2] =
        base + (uint32_t)(((uint64_t)cur + size - 4u) % size);
}

/* The movie encoder can run before the last 10 ms DMA tick at the same
 * virtual instant. Synchronize only the ring it is about to consume, as
 * for a guest read of that channel's write pointer. */
bool cxd90045_audio_ring_ready(DeviceState *dev, uint32_t base, uint32_t size,
                               uint32_t read_pos, uint32_t bytes)
{
    Cxd90045AudioState *s = CXD90045_AUDIO(dev);

    for (unsigned ch = 0; ch < AUDIO_DMA_CH_COUNT; ch++) {
        uint32_t cb = AUDIO_DMA_CH_BASE + ch * AUDIO_DMA_CH_STRIDE;

        if (s->ch_active[ch] &&
            s->regs[(cb + AUDIO_CH_REG_BASE) >> 2] == base &&
            s->regs[(cb + AUDIO_CH_REG_SIZE) >> 2] == size) {
            uint32_t available;

            audio_ch_advance(s, ch, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
            available = (s->ch_pos[ch] + size - read_pos) % size;
            /* Do not interpret reads ahead of the first write as a wrap. */
            return available >= bytes && available / 4u <= s->ch_done[ch];
        }
    }
    /* A stopped channel may still have pre-recorded samples in RAM. */
    return true;
}

static void audio_dma_tick(void *opaque)
{
    Cxd90045AudioState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    bool active = false;

    /* Capture DMA channel (+0x3000..+0x300C) */
    uint32_t cap_ctl  = s->regs[0x3000 >> 2];
    uint32_t cap_base = s->regs[0x3004 >> 2];
    uint32_t cap_size = s->regs[0x3008 >> 2];
    uint32_t cap_pos  = s->regs[0x300C >> 2];

    if ((cap_ctl & 1u) && cap_size >= 64 && cap_size <= AUDIO_MAX_RING &&
        (cap_size & 3u) == 0) {
        active = true;
        uint32_t step = MIN(AUDIO_BYTES_TICK, cap_size);
        uint32_t cur = cap_pos % cap_size;
        audio_fill_pcm_ring(s, cap_base, cap_size, cur, step, &s->sine_phase);
        s->regs[0x300C >> 2] = (cur + step) % cap_size;
        s->capture_frames += step / 4;
    }

    /* 3-channel hardware capture DMA (+0x1000, +0x1400, +0x1800) */
    for (unsigned ch = 0; ch < AUDIO_DMA_CH_COUNT; ch++) {
        if (!s->ch_active[ch]) {
            continue;
        }
        active = true;
        audio_ch_advance(s, ch, now);
    }

    /* Playback DMA channel (+0x3100..+0x310C) */
    uint32_t pb_ctl  = s->regs[0x3100 >> 2];
    uint32_t pb_base = s->regs[0x3104 >> 2];
    uint32_t pb_size = s->regs[0x3108 >> 2];
    uint32_t pb_pos  = s->regs[0x310C >> 2];

    if ((pb_ctl & 1u) && pb_size >= 64 && pb_size <= AUDIO_MAX_RING &&
        (pb_size & 3u) == 0) {
        active = true;
        uint32_t step = MIN(AUDIO_BYTES_TICK, pb_size);
        uint32_t cur = pb_pos % pb_size;
        if (audio_pa_in_dram(pb_base, pb_size)) {
            uint8_t out_pcm[AUDIO_BYTES_TICK];
            uint32_t n = MIN(step, pb_size - cur);
            address_space_read(&address_space_memory, pb_base + cur,
                               MEMTXATTRS_UNSPECIFIED, out_pcm, n);
            int32_t p_l = 0, p_r = 0;
            for (unsigned i = 0; i + 4 <= n; i += 4) {
                int16_t sl = (int16_t)lduw_le_p(&out_pcm[i]);
                int16_t sr = (int16_t)lduw_le_p(&out_pcm[i + 2]);
                if (abs(sl) > p_l) {
                    p_l = abs(sl);
                }
                if (abs(sr) > p_r) {
                    p_r = abs(sr);
                }
            }
            if (p_l || p_r) {
                s->last_peak_l = p_l;
                s->last_peak_r = p_r;
            }
        }
        s->regs[0x310C >> 2] = (cur + step) % pb_size;
        s->playback_frames += step / 4;
    }

    if (active) {
        timer_mod(s->dma_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + AUDIO_TICK_NS);
    }
}

static uint64_t audioip_read(void *opaque, hwaddr off, unsigned size)
{
    Cxd90045AudioState *s = opaque;
    uint32_t idx = (uint32_t)(off >> 2);
    uint32_t v;

    if (idx >= AUDIOIP_WORDS) {
        return 0;
    }
    if ((off & ~3ULL) >= AUDIO_DMA_CH_BASE &&
        (off & ~3ULL) < AUDIO_DMA_CH_BASE + AUDIO_DMA_CH_COUNT * AUDIO_DMA_CH_STRIDE &&
        (off & ~3ULL) % AUDIO_DMA_CH_STRIDE == AUDIO_CH_REG_WP) {
        audio_ch_advance(s, (unsigned)(((off & ~3ULL) - AUDIO_DMA_CH_BASE) /
                                       AUDIO_DMA_CH_STRIDE),
                         qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
    }
    v = s->regs[idx];

    switch (off & ~3ULL) {
    case 0x0004: /* AudioIp PLL / clock lock status */
        v |= 0x00000001u;
        break;
    case 0x8004: /* Extended codec ready + 3.5mm external mic jack sense */
        v = (v & ~0x03u) | 0x01u | (s->mic_plugged ? 0x02u : 0x00u);
        break;
    default:
        break;
    }

    if (size < 4) {
        unsigned sh = (off & 3) * 8;
        v = (v >> sh) & ((1u << (size * 8)) - 1u);
    }
    return v;
}

static void audioip_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    Cxd90045AudioState *s = opaque;
    uint32_t idx = (uint32_t)(off >> 2);

    if (idx >= AUDIOIP_WORDS) {
        return;
    }

    if (size == 4) {
        s->regs[idx] = (uint32_t)val;
    } else {
        unsigned sh = (off & 3) * 8;
        uint32_t mask = ((1u << (size * 8)) - 1u) << sh;
        s->regs[idx] = (s->regs[idx] & ~mask) | (((uint32_t)val << sh) & mask);
    }

    if ((off & ~3ULL) == 0x3000 || (off & ~3ULL) == 0x3100) {
        if ((s->regs[0x3000 >> 2] & 1u) || (s->regs[0x3100 >> 2] & 1u)) {
            timer_mod(s->dma_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + AUDIO_TICK_NS);
        }
    }

    if ((off & ~3ULL) >= AUDIO_DMA_CH_BASE &&
        (off & ~3ULL) < AUDIO_DMA_CH_BASE + AUDIO_DMA_CH_COUNT * AUDIO_DMA_CH_STRIDE) {
        unsigned ch = (unsigned)(((off & ~3ULL) - AUDIO_DMA_CH_BASE) /
                                 AUDIO_DMA_CH_STRIDE);
        uint32_t reg = (uint32_t)((off & ~3ULL) % AUDIO_DMA_CH_STRIDE);
        uint32_t cb = AUDIO_DMA_CH_BASE + ch * AUDIO_DMA_CH_STRIDE;

        if (reg == AUDIO_CH_REG_APPLY && (off & 3u) == 0u && (val & 1u)) {
            uint32_t ctl30 = s->regs[(cb + AUDIO_CH_REG_CTL) >> 2];
            if ((ctl30 & 0x40u) == 0u) {
                audio_ch_advance(s, ch, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
                if (s->ch_active[ch]) {
                    qemu_log_mask(LOG_UNIMP,
                                  "cxd90045.audio: ch%u STOP ctl30=0x%08x\n",
                                  ch, ctl30);
                }
                s->ch_active[ch] = false;
                s->regs[(cb + AUDIO_CH_REG_STATUS) >> 2] = 0u;
            }
        } else if (reg == AUDIO_CH_REG_START && (off & 3u) == 0u && (val & 1u)) {
            uint32_t base = s->regs[(cb + AUDIO_CH_REG_BASE) >> 2];
            uint32_t ring_sz = s->regs[(cb + AUDIO_CH_REG_SIZE) >> 2];
            uint32_t init = s->regs[(cb + AUDIO_CH_REG_INIT) >> 2];
            uint32_t ctl30 = s->regs[(cb + AUDIO_CH_REG_CTL) >> 2];
            uint32_t cur = 0u;

            if (ring_sz >= 64u && ring_sz <= AUDIO_MAX_RING &&
                init >= base && (init - base) < ring_sz) {
                cur = (init - base) & ~3u;
            }
            s->ch_active[ch] = true;
            s->ch_rate[ch] = cxd90045_movie_pcm_rate(s->movie_clock);
            s->ch_pos[ch] = cur;
            s->ch_t0_ns[ch] = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            s->ch_done[ch] = 0;
            s->regs[(cb + AUDIO_CH_REG_STATUS) >> 2] = 1u;
            if (ring_sz >= 64u) {
                s->regs[(cb + AUDIO_CH_REG_WP) >> 2] = base + cur;
            }
            qemu_log_mask(LOG_UNIMP,
                          "cxd90045.audio: ch%u START base=0x%08x size=0x%08x init=0x%08x ctl30=0x%08x\n",
                          ch, base, ring_sz, init, ctl30);
            timer_mod(s->dma_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + AUDIO_TICK_NS);
        }
    }
}

static const MemoryRegionOps audioip_ops = {
    .read = audioip_read,
    .write = audioip_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void audioip_reset(DeviceState *dev)
{
    Cxd90045AudioState *s = CXD90045_AUDIO(dev);

    timer_del(s->dma_timer);
    memset(s->regs, 0, sizeof(s->regs));
    s->sine_phase = 0;
    memset(s->ch_active, 0, sizeof(s->ch_active));
    memset(s->ch_pos, 0, sizeof(s->ch_pos));
    memset(s->ch_t0_ns, 0, sizeof(s->ch_t0_ns));
    memset(s->ch_done, 0, sizeof(s->ch_done));
}

static void audioip_realize(DeviceState *dev, Error **errp)
{
    Cxd90045AudioState *s = CXD90045_AUDIO(dev);

    s->dma_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, audio_dma_tick, s);
    memory_region_init_io(&s->iomem, OBJECT(dev), &audioip_ops, s,
                          "cxd90045.audio-io", AUDIOIP_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->iomem);
}

static void audioip_unrealize(DeviceState *dev)
{
    Cxd90045AudioState *s = CXD90045_AUDIO(dev);

    timer_free(s->dma_timer);
    s->dma_timer = NULL;
}

static bool audio_ch_clock_needed(void *opaque)
{
    Cxd90045AudioState *s = opaque;

    for (unsigned ch = 0; ch < AUDIO_DMA_CH_COUNT; ch++) {
        if (s->ch_active[ch]) {
            return true;
        }
    }
    return false;
}

static int audio_ch_clock_post_load(void *opaque, int version_id)
{
    CXD90045_AUDIO(opaque)->ch_clock_loaded = true;
    return 0;
}

static const VMStateDescription vmstate_cxd90045_audio_ch_clock = {
    .name = TYPE_CXD90045_AUDIO "/ch-clock",
    .version_id = 2,
    .minimum_version_id = 1,
    .needed = audio_ch_clock_needed,
    .post_load = audio_ch_clock_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_INT64_ARRAY(ch_t0_ns, Cxd90045AudioState, AUDIO_DMA_CH_COUNT),
        VMSTATE_UINT64_ARRAY(ch_done, Cxd90045AudioState, AUDIO_DMA_CH_COUNT),
        VMSTATE_UINT32_ARRAY_V(ch_rate, Cxd90045AudioState, AUDIO_DMA_CH_COUNT, 2),
        VMSTATE_END_OF_LIST()
    }
};

static int audio_pre_load(void *opaque)
{
    Cxd90045AudioState *s = opaque;
    s->ch_clock_loaded = false;
    for (unsigned ch = 0; ch < AUDIO_DMA_CH_COUNT; ch++) {
        s->ch_rate[ch] = AUDIO_RATE_HZ;
    }
    return 0;
}

static int audio_post_load(void *opaque, int version_id)
{
    Cxd90045AudioState *s = opaque;

    if (!s->ch_clock_loaded) {
        /* State saved before the channel clock existed: restart it here. */
        int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
        for (unsigned ch = 0; ch < AUDIO_DMA_CH_COUNT; ch++) {
            s->ch_t0_ns[ch] = now;
            s->ch_done[ch] = 0;
        }
    }
    return 0;
}

static const VMStateDescription vmstate_cxd90045_audio = {
    .name = TYPE_CXD90045_AUDIO,
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_load = audio_pre_load,
    .post_load = audio_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(regs, Cxd90045AudioState, AUDIOIP_WORDS),
        VMSTATE_UINT32(sine_phase, Cxd90045AudioState),
        VMSTATE_BOOL_ARRAY(ch_active, Cxd90045AudioState, AUDIO_DMA_CH_COUNT),
        VMSTATE_UINT32_ARRAY(ch_pos, Cxd90045AudioState, AUDIO_DMA_CH_COUNT),
        VMSTATE_TIMER_PTR(dma_timer, Cxd90045AudioState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxd90045_audio_ch_clock,
        NULL
    }
};

static bool audio_get_mic_plugged(Object *obj, Error **errp)
{
    return CXD90045_AUDIO(obj)->mic_plugged;
}

static void audio_set_mic_plugged(Object *obj, bool val, Error **errp)
{
    CXD90045_AUDIO(obj)->mic_plugged = val;
}

static void audio_get_u64(Object *obj, Visitor *v, const char *name,
                          void *opaque, Error **errp)
{
    Cxd90045AudioState *s = CXD90045_AUDIO(obj);
    uint64_t val = 0;

    if (strcmp(name, "capture-frames") == 0) {
        val = s->capture_frames;
    } else if (strcmp(name, "playback-frames") == 0) {
        val = s->playback_frames;
    } else if (strcmp(name, "peak-left") == 0) {
        val = (uint64_t)s->last_peak_l;
    } else if (strcmp(name, "peak-right") == 0) {
        val = (uint64_t)s->last_peak_r;
    }
    visit_type_uint64(v, name, &val, errp);
}

static void audioip_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = audioip_realize;
    dc->unrealize = audioip_unrealize;
    dc->vmsd = &vmstate_cxd90045_audio;
    device_class_set_legacy_reset(dc, audioip_reset);
    object_class_property_add_bool(klass, "mic-plugged",
                                   audio_get_mic_plugged,
                                   audio_set_mic_plugged);
    object_class_property_add(klass, "capture-frames", "uint64",
                              audio_get_u64, NULL, NULL, NULL);
    object_class_property_add(klass, "playback-frames", "uint64",
                              audio_get_u64, NULL, NULL, NULL);
    object_class_property_add(klass, "peak-left", "uint64",
                              audio_get_u64, NULL, NULL, NULL);
    object_class_property_add(klass, "peak-right", "uint64",
                              audio_get_u64, NULL, NULL, NULL);
}

static const TypeInfo audioip_info = {
    .name          = TYPE_CXD90045_AUDIO,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(Cxd90045AudioState),
    .class_init    = audioip_class_init,
};

static void audioip_register_types(void)
{
    type_register_static(&audioip_info);
}
type_init(audioip_register_types)

DeviceState *cxd90045_audio_create(MachineState *machine, MemoryRegion *sysmem,
                                   const char *input_mode, bool mic_plugged,
                                   DeviceState *movie_clock)
{
    DeviceState *dev = qdev_new(TYPE_CXD90045_AUDIO);
    Cxd90045AudioState *s = CXD90045_AUDIO(dev);

    s->movie_clock = movie_clock;
    audio_parse_mode(s, input_mode);
    s->mic_plugged = mic_plugged;
    object_property_add_child(OBJECT(machine), "cxd90045-audio", OBJECT(dev));
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    /* Map at priority -400, above the baseline -500 regfile if present */
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, AUDIOIP_BASE, -400);
    audioip_reset(dev);
    return dev;
}
