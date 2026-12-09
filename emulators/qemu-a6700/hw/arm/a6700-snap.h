/*
 * ILCE-6700 snapshot blobs for non-qdev models (E9396 mechanism, shared header since E9413).
 *
 * A blob saves a model struct as raw bytes, then its heap buffers, then its timers, so no
 * field is dropped.  Raw bytes are valid only for the identical QEMU binary: the snapshot
 * manifests pin the binary SHA-256, and the stream carries the struct size and every buffer
 * size, so a different layout refuses the load instead of restoring garbage.  Host handles
 * inside the struct (MemoryRegion, qemu_irq, QEMUTimer, CharBackend and object/buffer
 * pointers) are `keep` ranges: their live values survive the load.  RULE: a new pointer or
 * host-handle field in a model registered here must be added to its keep list.  Timers are
 * saved with timer_put/timer_get, so their expiry is absolute guest time.
 *
 * The CP machine (sony-a6700-cp.c) uses this header.  The AP machine (sony-a6700.c) still has
 * its own identical static copy from E9396 (same names, same stream format); merging the two
 * is a cleanup for a time when no other agent edits that file.
 *
 * RULE (F-054, P-004): state that exists only with an opt-in or stand-in option lives in its own
 * blob (or vmstate subsection) registered only when that option is on, never as new fields of an
 * existing blob: a rung saved without the option then keeps loading.  The layout descriptor
 * (a6700-layout.h, A6700_LAYOUT_DUMP) and build_qemu.sh's check against the pinned rungs
 * (tools.research.a6700_layout check-build) catch a violation at build time.
 */
#ifndef A6700_SNAP_H
#define A6700_SNAP_H

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "migration/vmstate.h"
#include "migration/qemu-file-types.h"

#define A6700_SNAP_MAX 24
#define A6700_SNAP_MAX_TIMERS 4

typedef struct A6700SnapRange {
    size_t off, len;
} A6700SnapRange;

typedef struct A6700SnapBlob {
    void *obj;
    uint32_t size;
    A6700SnapRange keep[A6700_SNAP_MAX];
    unsigned nkeep;
    struct {
        void *ptr;
        uint32_t len;
    } buf[A6700_SNAP_MAX];
    unsigned nbuf;
    QEMUTimer *timer[A6700_SNAP_MAX_TIMERS];
    unsigned ntimer;
} A6700SnapBlob;

#define A6700_SNAP_FIELD(type, field) \
    ((A6700SnapRange){ offsetof(type, field), sizeof(((type *)0)->field) })

static int a6700_snap_put(QEMUFile *f, void *pv, size_t size,
                          const VMStateField *field, JSONWriter *vmdesc)
{
    A6700SnapBlob *b = pv;
    unsigned i;

    qemu_put_be32(f, b->size);
    qemu_put_buffer(f, b->obj, b->size);
    qemu_put_be32(f, b->nbuf);
    for (i = 0; i < b->nbuf; i++) {
        uint32_t len = b->buf[i].ptr ? b->buf[i].len : 0;

        qemu_put_be32(f, len);
        if (len) {
            qemu_put_buffer(f, b->buf[i].ptr, len);
        }
    }
    qemu_put_be32(f, b->ntimer);
    for (i = 0; i < b->ntimer; i++) {
        timer_put(f, b->timer[i]);
    }
    return 0;
}

static int a6700_snap_get(QEMUFile *f, void *pv, size_t size,
                          const VMStateField *field)
{
    A6700SnapBlob *b = pv;
    g_autofree uint8_t *tmp = NULL;
    uint32_t n;
    unsigned i;

    n = qemu_get_be32(f);
    if (n != b->size) {
        error_report("a6700-snap %s: struct size %u in the stream, %u here "
                     "(different QEMU binary); refusing the load",
                     field->name, n, b->size);
        return -EINVAL;
    }
    tmp = g_malloc(b->size);
    qemu_get_buffer(f, tmp, b->size);
    for (i = 0; i < b->nkeep; i++) {
        memcpy(tmp + b->keep[i].off, (uint8_t *)b->obj + b->keep[i].off,
               b->keep[i].len);
    }
    n = qemu_get_be32(f);
    if (n != b->nbuf) {
        error_report("a6700-snap: %u buffers in the stream, %u here", n, b->nbuf);
        return -EINVAL;
    }
    for (i = 0; i < b->nbuf; i++) {
        uint32_t want = b->buf[i].ptr ? b->buf[i].len : 0;

        n = qemu_get_be32(f);
        if (n != want) {
            error_report("a6700-snap: buffer %u is %u bytes in the stream, "
                         "%u here", i, n, want);
            return -EINVAL;
        }
        if (n) {
            qemu_get_buffer(f, b->buf[i].ptr, n);
        }
    }
    n = qemu_get_be32(f);
    if (n != b->ntimer) {
        error_report("a6700-snap: %u timers in the stream, %u here", n, b->ntimer);
        return -EINVAL;
    }
    for (i = 0; i < b->ntimer; i++) {
        timer_get(f, b->timer[i]);
    }
    if (qemu_file_get_error(f)) {
        return qemu_file_get_error(f);
    }
    memcpy(b->obj, tmp, b->size);
    return 0;
}

static const VMStateInfo a6700_snap_info = {
    .name = "a6700-snap-blob",
    .get = a6700_snap_get,
    .put = a6700_snap_put,
};

static const VMStateField a6700_snap_fields[] = {
    {
        .name = "blob",
        .info = &a6700_snap_info,
        .flags = VMS_SINGLE,
        .offset = 0,
        .size = sizeof(A6700SnapBlob),
    },
    VMSTATE_END_OF_LIST()
};

/* Register `obj` (size bytes) as section `name`/`instance`; add keeps, buffers, timers before the first save. */
static inline A6700SnapBlob *a6700_snap_register(const char *name, int instance,
                                                 void *obj, size_t size)
{
    A6700SnapBlob *b = g_new0(A6700SnapBlob, 1);
    VMStateDescription *vmsd = g_new0(VMStateDescription, 1);

    vmsd->name = g_strdup(name);
    vmsd->version_id = 1;
    vmsd->minimum_version_id = 1;
    vmsd->fields = a6700_snap_fields;
    b->obj = obj;
    b->size = size;
    vmstate_register(NULL, instance, vmsd, b);
    return b;
}

static inline void a6700_snap_keep(A6700SnapBlob *b, A6700SnapRange r)
{
    assert(b->nkeep < A6700_SNAP_MAX);
    b->keep[b->nkeep++] = r;
}

static inline void a6700_snap_buf(A6700SnapBlob *b, void *ptr, uint32_t len)
{
    assert(b->nbuf < A6700_SNAP_MAX);
    b->buf[b->nbuf].ptr = ptr;
    b->buf[b->nbuf].len = len;
    b->nbuf++;
}

static inline void a6700_snap_timer(A6700SnapBlob *b, QEMUTimer *t)
{
    assert(b->ntimer < A6700_SNAP_MAX_TIMERS);
    b->timer[b->ntimer++] = t;
}

/* Layout descriptor entry of one blob (a6700-layout.h): what the stream checks, plus the keeps. */
static void a6700_snap_describe(FILE *f, void *opaque)
{
    A6700SnapBlob *b = opaque;
    unsigned i;

    fprintf(f, "\"size\":%u,\"keep\":[", b->size);
    for (i = 0; i < b->nkeep; i++) {
        fprintf(f, "%s[%zu,%zu]", i ? "," : "", b->keep[i].off, b->keep[i].len);
    }
    fprintf(f, "],\"bufs\":[");
    for (i = 0; i < b->nbuf; i++) {
        fprintf(f, "%s%u", i ? "," : "", b->buf[i].ptr ? b->buf[i].len : 0);
    }
    fprintf(f, "],\"timers\":%u", b->ntimer);
}

#endif /* A6700_SNAP_H */
