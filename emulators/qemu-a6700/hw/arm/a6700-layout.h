/*
 * ILCE-6700 snapshot layout descriptor (F-054 follow-up, P-004).
 *
 * A pair rung restores raw a6700-snap blobs and the vmstate sections of the machine.  Whether a
 * rebuilt binary can load a rung therefore depends on the layout of that state, not on the binary
 * hash.  This header records every section the machine registers and, when the environment
 * variable A6700_LAYOUT_DUMP names a file, writes a JSON layout descriptor there once machine
 * creation is done and exits with status 0 (before any -loadvm, no guest instruction runs):
 *
 *   build    the generated a6700-build-info.h (struct-definition hashes of the machine sources,
 *            core QEMU tree hash, emulators commit), or null when the tree was built without it
 *   blobs    a6700-snap blobs: name, instance, struct size, keep ranges, buffer sizes, timers
 *            (exactly what the stream checks on load, plus the keep list)
 *   vmsd     every other vmstate_register()ed section and every qdev device's vmsd: field names,
 *            offsets, sizes, counts, flags and versions, subsections recursively
 *   options  every machine property with its effective value and the option group from its
 *            description tag ([model], [stand-in], [diagnostic], [param], [harness])
 *
 * The research tools (tools/research/a6700_layout.py) compare it with the descriptor recorded for
 * a rung.  Include this header after migration/vmstate.h and before any other a6700 header that
 * calls vmstate_register(): it redirects vmstate_register() of the including file to a recorder.
 */
#ifndef A6700_LAYOUT_H
#define A6700_LAYOUT_H

#include "qemu/osdep.h"
#include "qemu/error-report.h"
#include "qemu/notify.h"
#include "qemu/cutils.h"
#include "qom/object.h"
#include "hw/boards.h"
#include "migration/vmstate.h"
#include "system/system.h"

#if defined(__has_include)
#if __has_include("a6700-build-info.h")
#include "a6700-build-info.h"
#endif
#endif

#define A6700_LAYOUT_MAX 256

typedef struct A6700LayoutSection {
    const VMStateDescription *vmsd;
    int instance;
    void *opaque;
} A6700LayoutSection;

static A6700LayoutSection a6700_layout_sec[A6700_LAYOUT_MAX];
static unsigned a6700_layout_nsec;
static bool a6700_layout_armed;
static bool a6700_layout_overflow;
static Notifier a6700_layout_notifier;

/* Defined by the snapshot blob code of the including file (a6700-snap.h or the AP's own copy). */
static void a6700_snap_describe(FILE *f, void *opaque);

static void a6700_layout_str(FILE *f, const char *s)
{
    fputc('"', f);
    for (; s && *s; s++) {
        unsigned char c = (unsigned char)*s;

        if (c == '"' || c == '\\') {
            fprintf(f, "\\%c", c);
        } else if (c < 0x20) {
            fprintf(f, "\\u%04x", c);
        } else {
            fputc(c, f);
        }
    }
    fputc('"', f);
}

static void a6700_layout_vmsd(FILE *f, const VMStateDescription *vmsd, int depth)
{
    const VMStateField *fl;
    bool first = true;

    fprintf(f, "{\"name\":");
    a6700_layout_str(f, vmsd->name);
    fprintf(f, ",\"version_id\":%d,\"minimum_version_id\":%d,\"fields\":[",
            vmsd->version_id, vmsd->minimum_version_id);
    for (fl = vmsd->fields; fl && fl->name; fl++) {
        fprintf(f, "%s{\"name\":", first ? "" : ",");
        a6700_layout_str(f, fl->name);
        fprintf(f, ",\"offset\":%zu,\"size\":%zu,\"start\":%zu,\"num\":%d,\"flags\":%u,"
                "\"version_id\":%d,\"info\":", fl->offset, fl->size, fl->start, fl->num,
                (unsigned)fl->flags, fl->version_id);
        a6700_layout_str(f, fl->info ? fl->info->name : "");
        if (fl->vmsd && depth < 8) {
            fprintf(f, ",\"vmsd\":");
            a6700_layout_vmsd(f, fl->vmsd, depth + 1);
        }
        fputc('}', f);
        first = false;
    }
    fprintf(f, "],\"subsections\":[");
    first = true;
    if (vmsd->subsections && depth < 8) {
        const VMStateDescription * const *sub;

        for (sub = vmsd->subsections; *sub; sub++) {
            if (!first) {
                fputc(',', f);
            }
            a6700_layout_vmsd(f, *sub, depth + 1);
            first = false;
        }
    }
    fprintf(f, "]}");
}

typedef struct A6700LayoutWalk {
    FILE *f;
    bool first;
} A6700LayoutWalk;

static int a6700_layout_qdev(Object *obj, void *opaque)
{
    A6700LayoutWalk *w = opaque;
    DeviceState *dev = (DeviceState *)object_dynamic_cast(obj, TYPE_DEVICE);
    DeviceClass *dc;
    char *path;

    if (!dev) {
        return 0;
    }
    dc = DEVICE_GET_CLASS(dev);
    if (!dc->vmsd) {
        return 0;
    }
    path = object_get_canonical_path(obj);
    fprintf(w->f, "%s{\"path\":", w->first ? "" : ",\n");
    a6700_layout_str(w->f, path);
    fprintf(w->f, ",\"type\":");
    a6700_layout_str(w->f, object_get_typename(obj));
    fprintf(w->f, ",\"vmsd\":");
    a6700_layout_vmsd(w->f, dc->vmsd, 0);
    fputc('}', w->f);
    w->first = false;
    g_free(path);
    return 0;
}

static const char *a6700_layout_group(const char *desc)
{
    static const char *const tags[] = { "model", "stand-in", "diagnostic", "param", "harness" };
    unsigned i;

    if (!desc || desc[0] != '[') {
        return NULL;
    }
    for (i = 0; i < ARRAY_SIZE(tags); i++) {
        size_t n = strlen(tags[i]);

        if (!strncmp(desc + 1, tags[i], n) && desc[1 + n] == ']') {
            return tags[i];
        }
    }
    return NULL;
}

static void a6700_layout_options(FILE *f, Object *obj)
{
    ObjectPropertyIterator it;
    ObjectProperty *prop;
    bool first = true;

    object_property_iter_init(&it, obj);
    while ((prop = object_property_iter_next(&it))) {
        const char *group = a6700_layout_group(prop->description);
        char *val = NULL;
        Error *err = NULL;

        if (!prop->get || !prop->set || strstart(prop->type, "child<", NULL) ||
            strstart(prop->type, "link<", NULL)) {
            continue;   /* read-only status (cp-link-status), children and links */
        }
        val = object_property_print(obj, prop->name, true, &err);
        if (err) {
            error_free(err);
            val = NULL;
        }
        fprintf(f, "%s{\"name\":", first ? "" : ",\n");
        a6700_layout_str(f, prop->name);
        fprintf(f, ",\"type\":");
        a6700_layout_str(f, prop->type);
        fprintf(f, ",\"value\":");
        if (val) {
            a6700_layout_str(f, val);
        } else {
            fprintf(f, "null");
        }
        fprintf(f, ",\"group\":");
        if (group) {
            a6700_layout_str(f, group);
        } else {
            fprintf(f, "null");
        }
        fputc('}', f);
        g_free(val);
        first = false;
    }
}

static void a6700_layout_dump(Notifier *n, void *data)
{
    const char *path = getenv("A6700_LAYOUT_DUMP");
    Object *machine = qdev_get_machine();
    A6700LayoutWalk w;
    FILE *f;
    unsigned i;

    if (!path || !*path) {
        return;
    }
    f = fopen(path, "w");
    if (!f) {
        error_report("A6700_LAYOUT_DUMP: cannot write %s", path);
        exit(1);
    }
    fprintf(f, "{\"schema\":\"a6700-snap-layout\",\"schema_version\":1,\"machine\":");
    a6700_layout_str(f, object_get_typename(machine));
#ifdef A6700_BUILD_INFO_JSON
    fprintf(f, ",\n\"build\":%s", A6700_BUILD_INFO_JSON);
#else
    fprintf(f, ",\n\"build\":null");
#endif
    fprintf(f, ",\n\"incomplete\":%s", a6700_layout_overflow ? "true" : "false");
    fprintf(f, ",\n\"blobs\":[");
    for (i = 0, w.first = true; i < a6700_layout_nsec; i++) {
        const VMStateDescription *v = a6700_layout_sec[i].vmsd;

        if (!v->fields || !v->fields[0].info ||
            strcmp(v->fields[0].info->name, "a6700-snap-blob")) {
            continue;
        }
        fprintf(f, "%s{\"name\":", w.first ? "\n" : ",\n");
        a6700_layout_str(f, v->name);
        fprintf(f, ",\"instance\":%d,", a6700_layout_sec[i].instance);
        a6700_snap_describe(f, a6700_layout_sec[i].opaque);
        fputc('}', f);
        w.first = false;
    }
    fprintf(f, "],\n\"vmsd\":[");
    for (i = 0, w.first = true; i < a6700_layout_nsec; i++) {
        const VMStateDescription *v = a6700_layout_sec[i].vmsd;

        if (v->fields && v->fields[0].info &&
            !strcmp(v->fields[0].info->name, "a6700-snap-blob")) {
            continue;
        }
        fprintf(f, "%s{\"instance\":%d,\"vmsd\":", w.first ? "\n" : ",\n",
                a6700_layout_sec[i].instance);
        a6700_layout_vmsd(f, v, 0);
        fputc('}', f);
        w.first = false;
    }
    fprintf(f, "],\n\"qdev\":[\n");
    w.f = f;
    w.first = true;
    object_child_foreach_recursive(machine, a6700_layout_qdev, &w);
    fprintf(f, "],\n\"options\":[\n");
    a6700_layout_options(f, machine);
    fprintf(f, "]}\n");
    if (fclose(f)) {
        error_report("A6700_LAYOUT_DUMP: write error on %s", path);
        exit(1);
    }
    error_printf("A6700_LAYOUT_DUMP: layout descriptor written to %s; exiting\n", path);
    exit(0);
}

static inline int a6700_layout_vmstate_register(VMStateIf *obj, int instance_id,
                                                const VMStateDescription *vmsd, void *opaque)
{
    if (!a6700_layout_armed) {
        a6700_layout_armed = true;
        a6700_layout_notifier.notify = a6700_layout_dump;
        qemu_add_machine_init_done_notifier(&a6700_layout_notifier);
    }
    if (a6700_layout_nsec < A6700_LAYOUT_MAX) {
        a6700_layout_sec[a6700_layout_nsec++] =
            (A6700LayoutSection){ .vmsd = vmsd, .instance = instance_id, .opaque = opaque };
    } else {
        a6700_layout_overflow = true;   /* the descriptor says incomplete; tools refuse it */
    }
    return vmstate_register(obj, instance_id, vmsd, opaque);
}

#define vmstate_register(obj, id, vmsd, opaque) \
    a6700_layout_vmstate_register(obj, id, vmsd, opaque)

#endif /* A6700_LAYOUT_H */
