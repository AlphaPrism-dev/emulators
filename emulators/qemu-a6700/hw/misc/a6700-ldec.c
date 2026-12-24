/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 (CXD90057) LDEC hardware LZ77 decoder, memory-to-memory mode (E9421).
 *
 * Opt-in device of the sony-a6700 machine (property `ldec=on`, default off; with it off the
 * register window stays in the log-only `a6700-soc` catch-all and nothing here exists).
 *
 * Provenance: the register model is the A6000/A6400 LDEC (emulators/a6000/qemu-overlay/
 * hw/misc/cxd90014_ldec.c, voxivoid/a6000-qemu from Oein/a5000-emulator, GPL-2.0;
 * emulators/qemu-a6400/qemu-overlay/hw/arm/sony_a6400.c, `cxd90045_ldec_*`, E0657), ported to
 * the QEMU 10.0.0 headers.  The decoder is a6700-ldec-lz77.h.  The register facts below are
 * [O] from the disassembly of the A6700 ldec.ko (docs/a6700-cp/research/R5, SHA-256
 * 7663d343...); the input window role and the "whole chunks + last page" completion rule are
 * [I]/[A] carried over from the A6000/A6400 model.
 *
 *   regs   PA 0xF1055000 (0x1000), IRQ INTID 224 (SPI 192, level)
 *     +0x00  written 0 at setup (plain storage)
 *     +0x04  bit 0 = hold: write 1 resets status (+0x34) and drops the job; a 0 write after a
 *            hold starts a job (hw_ldec_set: 1, program, 0)
 *     +0x0C  output size in 4 KiB pages
 *     +0x10  output physical address (low 32 bits of a DRAM address, written through the DMA view)
 *     +0x24  bit 0 = abort (hw_ldec_stop)
 *     +0x28  0x7B, +0x2C 4 (plain storage)
 *     +0x30  acknowledge, write-1-to-clear on the status; the ISR writes the status it read back
 *            (setup writes 0x7B)
 *     +0x34  status: 1 = done (read-only; 4 = error is never produced by this model)
 *   window PA 0xFC000000 (0x10000): the compressed stream, pushed by the DMA330 (PL330) one
 *          page per request; the destination offset wraps every 64 KiB.
 *
 * Fail-closed contract: a window write whose offset is not (stream position mod 0x10000), a
 * write while no job runs, a window read, or a malformed stream is refused with a log line that
 * includes the guest PC and no status is invented (the guest sees its own 6000-jiffy timeout).
 *
 * Snapshots: a qdev VMState (like the DWC3 and SDHCI models) saves the registers, the job state
 * and the received stream bytes; the decoder output is rebuilt from the saved stream after a load.
 */

#include "qemu/osdep.h"
#include "../arm/a6700-qemu-compat.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/qdev-properties.h"
#include "migration/vmstate.h"
#include "crypto/hash.h"
#include "qapi/error.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "qemu/timer.h"
#include "qom/object.h"
#include "exec/memory.h"
#include "target/arm/cpu.h"
#include "../arm/a6700-ckpt.h"    /* state sections and arena of the boot checkpoint: after the QEMU headers */
#include "a6700-ldec-lz77.h"

#define TYPE_A6700_LDEC "a6700-ldec"
OBJECT_DECLARE_SIMPLE_TYPE(A6700LdecState, A6700_LDEC)

#define LDEC_REGS_SIZE   0x1000
#define LDEC_WIN_SIZE    0x10000
#define LDEC_NREGS       0x40          /* 0x100 bytes of registers [O] */
#define LDEC_MAX_IN      (8 << 20)
#define LDEC_MAX_OUT     (16 << 20)
#define LDEC_TRY_DELAY   1000          /* virtual ns after the last window write */
#define LDEC_STATUS_DONE 1
#define LDEC_MAX_LOGS    64            /* per-class cap for repeated refusal lines */

#define R_HOLD   0x04
#define R_PAGES  0x0C
#define R_DST    0x10
#define R_ABORT  0x24
#define R_ACK    0x30
#define R_STATUS 0x34

struct A6700LdecState {
    SysBusDevice parent_obj;
    MemoryRegion regs, win;
    MemoryRegion *dma_mr;              /* link: a6700.dma-view */
    AddressSpace dma_as;
    qemu_irq irq;
    QEMUTimer *timer;

    uint32_t r[LDEC_NREGS];
    bool running;
    bool refused;                      /* last job was refused: no status is produced */
    bool first_logged;
    uint32_t inlen;                    /* bytes received == stream position */
    uint32_t job_no;
    uint32_t win_writes;
    uint8_t *in;                       /* LDEC_MAX_IN */

    /* transient, rebuilt after a load */
    uint8_t *out;
    size_t out_cap;
    size_t dec_i, dec_o;
    uint32_t log_count;
};

static void ldec_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void ldec_log(const char *fmt, ...)
{
    va_list ap;
    char *msg;

    va_start(ap, fmt);
    msg = g_strdup_vprintf(fmt, ap);
    va_end(ap);
    error_printf("a6700-ldec: %s", msg);
    /* The same line in the -d unimp log lands between the pl330-reg lines of the DMA330. */
    qemu_log_mask(LOG_UNIMP, "a6700-ldec: %s", msg);
    g_free(msg);
}

static uint64_t ldec_pc(bool *valid)
{
    CPUState *cs = current_cpu;

    *valid = cs != NULL;
    return cs ? ARM_CPU(cs)->env.pc : 0;
}

/* One refusal line with the guest PC; capped so a runaway DMA cannot flood the log. */
static void ldec_refuse(A6700LdecState *s, const char *what, hwaddr off,
                        unsigned size, uint64_t val)
{
    bool pcv;
    uint64_t pc = ldec_pc(&pcv);

    if (s->log_count++ >= LDEC_MAX_LOGS) {
        return;
    }
    if (pcv) {
        ldec_log("REFUSED %s: off 0x%" HWADDR_PRIx " size %u val 0x%" PRIx64
                 " pc=0x%" PRIx64 " job %u inlen %u running %d\n",
                 what, off, size, val, pc, s->job_no, s->inlen, s->running);
    } else {
        ldec_log("REFUSED %s: off 0x%" HWADDR_PRIx " size %u val 0x%" PRIx64
                 " pc=none(dma-context) job %u inlen %u running %d\n",
                 what, off, size, val, s->job_no, s->inlen, s->running);
    }
}

static void ldec_update_irq(A6700LdecState *s)
{
    qemu_set_irq(s->irq, s->r[R_STATUS / 4] != 0);
}

static void ldec_drop_job(A6700LdecState *s)
{
    s->running = false;
    g_free(s->out);
    s->out = NULL;
    s->out_cap = 0;
    s->dec_i = s->dec_o = 0;
    timer_del(s->timer);
}

static void ldec_arm(A6700LdecState *s)
{
    timer_mod(s->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + LDEC_TRY_DELAY);
}

/* Job start: hold released with the registers programmed (hw_ldec_set). */
static void ldec_start(A6700LdecState *s)
{
    uint32_t pages = s->r[R_PAGES / 4];
    size_t cap = (size_t)pages * 4096;

    ldec_drop_job(s);
    s->inlen = 0;
    s->win_writes = 0;
    s->first_logged = false;
    s->refused = false;
    s->log_count = 0;
    s->job_no++;
    s->r[R_STATUS / 4] = 0;
    ldec_update_irq(s);
    if (!pages || cap > LDEC_MAX_OUT) {
        s->refused = true;
        ldec_log("REFUSED job %u start: pages %u out of range (1..%u)\n",
                 s->job_no, pages, LDEC_MAX_OUT / 4096);
        return;
    }
    s->out = g_malloc0(cap);
    s->out_cap = cap;
    s->running = true;
    ldec_log("job %u start: pages %u dst 0x%08x\n", s->job_no, pages,
             s->r[R_DST / 4]);
}

static void ldec_try(void *opaque)
{
    A6700LdecState *s = opaque;
    bool complete = false;
    int rc;

    if (!s->running || !s->out) {
        return;
    }
    rc = a6700_ldec_lz77_stream(s->in, s->inlen, s->out, s->out_cap,
                                &s->dec_i, &s->dec_o, &complete);
    if (rc != A6700_LDEC_LZ77_OK) {
        char head[3 * 48 + 1];
        unsigned k, n = MIN(s->inlen, 48u);

        for (k = 0; k < n; k++) {
            snprintf(head + 3 * k, 4, " %02x", s->in[k]);
        }
        head[3 * n] = '\0';
        ldec_log("REFUSED job %u: malformed stream near byte %zu (inlen %u, out %zu of "
                 "%zu); no status produced; stream head:%s\n", s->job_no, s->dec_i,
                 s->inlen, s->dec_o, s->out_cap, head);
        s->refused = true;
        ldec_drop_job(s);
        return;
    }
    /*
     * E9440 diagnostic (log only): one bounded progress line per try while the job has not
     * completed, so a stalled input stream or an unmet completion rule is visible.
     */
    if (!(complete && s->inlen && s->dec_o > s->out_cap - 4096 && s->dec_o <= s->out_cap) &&
        s->log_count < LDEC_MAX_LOGS) {
        s->log_count++;
        ldec_log("job %u progress: inlen %u window_writes %u dec_i %zu dec_o %zu out_cap %zu "
                 "chunks_complete %d (not done)\n", s->job_no, s->inlen, s->win_writes,
                 s->dec_i, s->dec_o, s->out_cap, complete);
    }
    /* [A] A6000 completion rule: whole chunks, output within the last page. */
    if (complete && s->inlen && s->dec_o > s->out_cap - 4096 && s->dec_o <= s->out_cap) {
        uint32_t dst = s->r[R_DST / 4];
        g_autofree char *hex = NULL;
        Error *err = NULL;
        MemTxResult res;

        if (qcrypto_hash_digest(QCRYPTO_HASH_ALGO_SHA256, (const char *)s->out, s->dec_o,
                                &hex, &err) < 0) {
            error_free(err);
            hex = g_strdup("unavailable");
        }
        res = address_space_write(&s->dma_as, dst, MEMTXATTRS_UNSPECIFIED, s->out,
                                  s->dec_o);
        if (res != MEMTX_OK) {
            ldec_log("REFUSED job %u: output write to dma-view 0x%08x len %zu failed (%d);"
                     " no status produced\n", s->job_no, dst, s->dec_o, (int)res);
            s->refused = true;
            ldec_drop_job(s);
            return;
        }
        ldec_log("job %u done: pages %u dst 0x%08x in_len %u out_len %zu window_writes %u "
                 "sha256 %s\n", s->job_no, s->r[R_PAGES / 4], dst, s->inlen, s->dec_o,
                 s->win_writes, hex);
        ldec_drop_job(s);
        s->r[R_STATUS / 4] = LDEC_STATUS_DONE;
        ldec_update_irq(s);
    }
}

static uint64_t ldec_reg_read(void *opaque, hwaddr off, unsigned size)
{
    A6700LdecState *s = opaque;

    if (off < sizeof(s->r)) {
        return s->r[off / 4];
    }
    ldec_log("register read +0x%" HWADDR_PRIx " outside the 0x%zx-byte block -> 0\n", off,
             sizeof(s->r));
    return 0;
}

static void ldec_reg_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    A6700LdecState *s = opaque;
    uint32_t v = (uint32_t)val;

    if (off >= sizeof(s->r)) {
        ldec_log("register write +0x%" HWADDR_PRIx " <- 0x%x outside the 0x%zx-byte block "
                 "ignored\n", off, v, sizeof(s->r));
        return;
    }
    switch (off) {
    case R_HOLD:
        if (v & 1) {                    /* hold / reset: drops the job, clears the status */
            if (s->running) {
                ldec_log("job %u dropped by hold (inlen %u)\n", s->job_no, s->inlen);
            }
            ldec_drop_job(s);
            s->r[R_STATUS / 4] = 0;
            s->r[off / 4] = v;
            ldec_update_irq(s);
        } else if (s->r[off / 4] & 1) { /* released after a hold: start */
            s->r[off / 4] = v;
            ldec_start(s);
        } else {
            s->r[off / 4] = v;
        }
        return;
    case R_PAGES:
    case R_DST:
        if (s->running) {
            ldec_refuse(s, "register write while a job runs", off, size, v);
            return;
        }
        break;
    case R_ABORT:
        if (v & 1) {
            if (s->running) {
                ldec_log("job %u aborted (+0x24, inlen %u)\n", s->job_no, s->inlen);
            }
            ldec_drop_job(s);
        }
        break;
    case R_ACK:                         /* acknowledge: write-1-to-clear on the status */
        s->r[R_STATUS / 4] &= ~v;
        s->r[off / 4] = v;
        ldec_update_irq(s);
        return;
    case R_STATUS:
        ldec_refuse(s, "write to read-only status +0x34", off, size, v);
        return;
    default:
        break;
    }
    s->r[off / 4] = v;
}

static MemTxResult ldec_win_write(void *opaque, hwaddr off, uint64_t val, unsigned size,
                                  MemTxAttrs attrs)
{
    A6700LdecState *s = opaque;
    unsigned i;

    if (!s->running) {
        ldec_refuse(s, "window write with no running job", off, size, val);
        return MEMTX_ERROR;
    }
    if (off != (s->inlen & (LDEC_WIN_SIZE - 1)) || s->inlen + size > LDEC_MAX_IN) {
        ldec_refuse(s, "window write out of position (expected offset = stream position mod "
                    "0x10000)", off, size, val);
        s->refused = true;
        ldec_drop_job(s);
        return MEMTX_ERROR;
    }
    if (!s->first_logged) {
        bool pcv;
        uint64_t pc = ldec_pc(&pcv);

        s->first_logged = true;
        /* The pl330-reg exec lines of the -d unimp log that precede this line are the first
         * DMA330 program of the job (the {len, src, dst} assumption of R5 2.3). */
        if (pcv) {
            ldec_log("job %u first window write: off 0x%" HWADDR_PRIx " size %u pc=0x%"
                     PRIx64 " t=%" PRId64 " ns\n", s->job_no, off, size, pc,
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        } else {
            ldec_log("job %u first window write: off 0x%" HWADDR_PRIx " size %u "
                     "pc=none(dma-context) t=%" PRId64 " ns\n", s->job_no, off, size,
                     qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL));
        }
    }
    for (i = 0; i < size; i++) {
        s->in[s->inlen++] = val >> (8 * i);
    }
    s->win_writes++;
    ldec_arm(s);
    return MEMTX_OK;
}

static MemTxResult ldec_win_read(void *opaque, hwaddr off, uint64_t *data, unsigned size,
                                 MemTxAttrs attrs)
{
    A6700LdecState *s = opaque;

    ldec_refuse(s, "window read", off, size, 0);
    *data = 0;
    return MEMTX_ERROR;
}

static const MemoryRegionOps ldec_reg_ops = {
    .read = ldec_reg_read,
    .write = ldec_reg_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static const MemoryRegionOps ldec_win_ops = {
    .read_with_attrs = ldec_win_read,
    .write_with_attrs = ldec_win_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static int ldec_post_load(void *opaque, int version_id)
{
    A6700LdecState *s = opaque;

    if (s->inlen > LDEC_MAX_IN) {
        return -EINVAL;
    }
    g_free(s->out);
    s->out = NULL;
    s->out_cap = 0;
    s->dec_i = s->dec_o = 0;
    if (s->running) {
        size_t cap = (size_t)s->r[R_PAGES / 4] * 4096;

        if (!cap || cap > LDEC_MAX_OUT) {
            return -EINVAL;
        }
        s->out = g_malloc0(cap);
        s->out_cap = cap;
        ldec_arm(s);
    }
    ldec_update_irq(s);
    return 0;
}

static const VMStateDescription vmstate_a6700_ldec = {
    .name = "a6700-ldec",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = ldec_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(r, A6700LdecState, LDEC_NREGS),
        VMSTATE_BOOL(running, A6700LdecState),
        VMSTATE_BOOL(refused, A6700LdecState),
        VMSTATE_BOOL(first_logged, A6700LdecState),
        VMSTATE_UINT32(job_no, A6700LdecState),
        VMSTATE_UINT32(win_writes, A6700LdecState),
        VMSTATE_UINT32(inlen, A6700LdecState),
        VMSTATE_VBUFFER_UINT32(in, A6700LdecState, 1, NULL, inlen),
        VMSTATE_TIMER_PTR(timer, A6700LdecState),
        VMSTATE_END_OF_LIST()
    }
};

static void ldec_reset(DeviceState *dev)
{
    A6700LdecState *s = A6700_LDEC(dev);

    ldec_drop_job(s);
    memset(s->r, 0, sizeof(s->r));
    s->refused = false;
    s->first_logged = false;
    s->inlen = 0;
    ldec_update_irq(s);
}

static void ldec_realize(DeviceState *dev, Error **errp)
{
    A6700LdecState *s = A6700_LDEC(dev);

    if (!s->dma_mr) {
        error_setg(errp, "a6700-ldec: the 'dma' link (a6700.dma-view) is required");
        return;
    }
    address_space_init(&s->dma_as, s->dma_mr, "a6700-ldec-dma");
    s->in = g_malloc(LDEC_MAX_IN);
    s->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, ldec_try, s);
}

static void ldec_init(Object *obj)
{
    A6700LdecState *s = A6700_LDEC(obj);
    SysBusDevice *sbd = SYS_BUS_DEVICE(obj);

    memory_region_init_io(&s->regs, obj, &ldec_reg_ops, s, "a6700-ldec-regs",
                          LDEC_REGS_SIZE);
    memory_region_init_io(&s->win, obj, &ldec_win_ops, s, "a6700-ldec-window",
                          LDEC_WIN_SIZE);
    sysbus_init_mmio(sbd, &s->regs);
    sysbus_init_mmio(sbd, &s->win);
    sysbus_init_irq(sbd, &s->irq);
    object_property_add_link(obj, "dma", TYPE_MEMORY_REGION,
                             (Object **)&s->dma_mr,
                             qdev_prop_allow_set_link_before_realize,
                             OBJ_PROP_LINK_STRONG);
}

static void ldec_class_init(ObjectClass *klass, A6700_CLASS_DATA *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->vmsd = &vmstate_a6700_ldec;
    dc->realize = ldec_realize;
    device_class_set_legacy_reset(dc, ldec_reset);
}

static const TypeInfo ldec_info = {
    .name          = TYPE_A6700_LDEC,
    .parent        = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(A6700LdecState),
    .instance_init = ldec_init,
    .class_init    = ldec_class_init,
};

static void ldec_register_types(void)
{
    type_register_static(&ldec_info);
}

type_init(ldec_register_types)
