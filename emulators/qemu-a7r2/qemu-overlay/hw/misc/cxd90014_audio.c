/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-7RM2 AudioIp capture, one channel. See Oein/a5000-emulator
 * 05742f1 (cxd90014_regfile.c) and AlphaPrism-dev/emulators 397cf29
 * (cxd90045_audio.c). 4.01 programs ch0/ch1 with the same absolute DDR
 * addresses, beyond the A5000's 512 MiB window. No host audio is used.
 */
#include "qemu/osdep.h"
#include "hw/sysbus.h"
#include "qemu/timer.h"
#include "qemu/units.h"
#include "qemu/module.h"
#include "system/address-spaces.h"

#define TYPE_CXD_AUDIO "cxd90014-audio-capture"
OBJECT_DECLARE_SIMPLE_TYPE(CxdAudio, CXD_AUDIO)

enum {
    BASE = 0, LENGTH = 4, INITIAL = 0x0c, POSITION = 0x14,
    STATUS = 0x1c, APPLY = 0x2c, MODE = 0x30, START = 0x38,
};

struct CxdAudio {
    SysBusDevice parent_obj;
    MemoryRegion mmio;
    QEMUTimer *tick;
    uint32_t regs[0x40 / 4];
    uint32_t base, length, pos;
    int64_t epoch;
    uint64_t frames;
};

static void audio_stop(CxdAudio *s)
{
    timer_del(s->tick);
    s->length = 0;
    s->regs[STATUS / 4] = 0;
}

/* Stereo S16 silence. Account for fractional milliseconds on pointer reads,
 * including the case where virtual time has skipped a full ring. */
static void audio_advance(CxdAudio *s)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint64_t target, bytes;

    if (!s->length || now <= s->epoch) {
        return;
    }
    target = muldiv64(now - s->epoch, 48000, NANOSECONDS_PER_SECOND);
    if (target <= s->frames) {
        return;
    }
    bytes = (target - s->frames) * 4;
    if (bytes > s->length) {
        s->pos = (s->pos + bytes) % s->length;
        bytes = s->length;
    }
    while (bytes) {
        uint32_t chunk = MIN(bytes, s->length - s->pos);

        if (address_space_set(&address_space_memory, s->base + s->pos,
                              0, chunk, MEMTXATTRS_UNSPECIFIED) != MEMTX_OK) {
            audio_stop(s);
            return;
        }
        s->pos = (s->pos + chunk) % s->length;
        bytes -= chunk;
    }
    s->frames = target;
    s->regs[POSITION / 4] = s->base + (s->pos ? s->pos : s->length) - 4;
}

static void audio_tick(void *opaque)
{
    CxdAudio *s = opaque;

    audio_advance(s);
    if (s->length) {
        timer_mod(s->tick, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + SCALE_MS);
    }
}

static void audio_start(CxdAudio *s)
{
    uint32_t base = s->regs[BASE / 4];
    uint32_t len = s->regs[LENGTH / 4];
    uint32_t init = s->regs[INITIAL / 4];

    audio_stop(s);
    if (s->regs[MODE / 4] != 0x7c || len < 64 || len > 16 * MiB ||
        base < 0x80000000 || base > 0xc0000000 - len ||
        init < base || init - base >= len || ((base | init | len) & 3)) {
        return;
    }
    s->base = base;
    s->length = len;
    s->pos = init - base;
    s->epoch = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    s->frames = 0;
    s->regs[STATUS / 4] = 1;
    s->regs[POSITION / 4] = init;
    timer_mod(s->tick, s->epoch + SCALE_MS);
}

static uint64_t audio_read(void *opaque, hwaddr off, unsigned size)
{
    CxdAudio *s = opaque;

    if (off / 4 == POSITION / 4) {
        audio_advance(s);
    }
    return s->regs[off / 4] >> (8 * (off & 3));
}

static void audio_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    CxdAudio *s = opaque;
    uint32_t *r = &s->regs[off / 4];

    *r = deposit32(*r, 8 * (off & 3), size * 8, value);
    if (off == START && (value & 1)) {
        audio_start(s);
    } else if (off == APPLY && (value & 1) && !(s->regs[MODE / 4] & 0x40)) {
        audio_advance(s);
        audio_stop(s);
    }
}

static const MemoryRegionOps audio_ops = {
    .read = audio_read,
    .write = audio_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void audio_reset(DeviceState *dev)
{
    CxdAudio *s = CXD_AUDIO(dev);

    audio_stop(s);
    memset(s->regs, 0, sizeof(s->regs));
}

static void audio_init(Object *obj)
{
    CxdAudio *s = CXD_AUDIO(obj);

    s->tick = timer_new_ns(QEMU_CLOCK_VIRTUAL, audio_tick, s);
    memory_region_init_io(&s->mmio, obj, &audio_ops, s, TYPE_CXD_AUDIO,
                          sizeof(s->regs));
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mmio);
}

static void audio_class_init(ObjectClass *oc, const void *data)
{
    device_class_set_legacy_reset(DEVICE_CLASS(oc), audio_reset);
}

static const TypeInfo audio_type = {
    .name = TYPE_CXD_AUDIO,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CxdAudio),
    .instance_init = audio_init,
    .class_init = audio_class_init,
};

static void audio_register_types(void)
{
    type_register_static(&audio_type);
}

type_init(audio_register_types)
