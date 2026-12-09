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
    /* E2: "needed" tells the research tools which subsections are optional in the stream. */
    fprintf(f, ",\"needed\":%s,\"version_id\":%d,\"minimum_version_id\":%d,\"fields\":[",
            vmsd->needed ? "true" : "false", vmsd->version_id, vmsd->minimum_version_id);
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

/*
 * Option groups at run time (P-004 E1).
 *
 * a6700_opts_class_init() runs at the end of a machine's class_init, after every property and its
 * group tag exist.  It (1) wraps the setter of every tagged bool property so the machine knows which
 * options the command line set explicitly, and (2) adds the `models=` profile property:
 *
 *   models=verified   (default, same as no models=) verified hardware models keep their defaults
 *   models=none       every [model] bool the command line did not set explicitly is switched off
 *                     (the flag-off control of all verified models at once; `name=on` after or
 *                     before it still wins, so per-model overrides need no ordering)
 *
 * Explicit `name=on/off` options work exactly as before.  a6700_models_apply() runs first in the
 * machine's init.  a6700_effective_options() prints the effective set once, at machine-init-done,
 * as one line (`a6700-options: {...}`) that the harness copies into harness.json.
 */
static GHashTable *a6700_opt_orig_set;      /* property name -> original setter */
static GHashTable *a6700_opt_explicit;      /* property names the command line set */
static bool a6700_opt_applying;
static char *a6700_models_profile;          /* NULL = verified */

static void a6700_opt_set_shim(Object *obj, Visitor *v, const char *name, void *opaque, Error **errp)
{
    ObjectPropertyAccessor *orig = g_hash_table_lookup(a6700_opt_orig_set, name);
    Error *local = NULL;

    orig(obj, v, name, opaque, &local);
    if (local) {
        error_propagate(errp, local);
        return;
    }
    if (!a6700_opt_applying) {
        g_hash_table_add(a6700_opt_explicit, g_strdup(name));
    }
}

static char *a6700_models_get(Object *obj, Error **errp)
{
    return g_strdup(a6700_models_profile ? a6700_models_profile : "");
}

static void a6700_models_set(Object *obj, const char *value, Error **errp)
{
    if (!*value || !strcmp(value, "verified")) {
        g_free(a6700_models_profile);
        a6700_models_profile = NULL;
    } else if (!strcmp(value, "none")) {
        g_free(a6700_models_profile);
        a6700_models_profile = g_strdup(value);
    } else {
        error_setg(errp, "models=%s: unknown profile (verified, none)", value);
    }
}

static void a6700_opts_class_init(ObjectClass *oc)
{
    ObjectPropertyIterator it;
    ObjectProperty *prop;

    a6700_opt_orig_set = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    a6700_opt_explicit = g_hash_table_new_full(g_str_hash, g_str_equal, g_free, NULL);
    object_class_property_iter_init(&it, oc);
    while ((prop = object_property_iter_next(&it))) {
        if (prop->set && !strcmp(prop->type, "bool") && a6700_layout_group(prop->description)) {
            g_hash_table_insert(a6700_opt_orig_set, g_strdup(prop->name), (gpointer)prop->set);
            prop->set = a6700_opt_set_shim;
        }
    }
    object_class_property_add_str(oc, "models", a6700_models_get, a6700_models_set);
    object_class_property_set_description(oc, "models",
        "[param] Verified-model profile: verified (default; models keep their defaults, =off per "
        "model is the control) or none (every [model] bool not set explicitly is off)");
}

static void a6700_models_apply(Object *machine)
{
    ObjectPropertyIterator it;
    ObjectProperty *prop;
    unsigned n = 0;

    if (!a6700_models_profile) {
        return;
    }
    a6700_opt_applying = true;
    object_property_iter_init(&it, machine);
    while ((prop = object_property_iter_next(&it))) {
        if (strcmp(prop->type, "bool") || g_strcmp0(a6700_layout_group(prop->description), "model") ||
            g_hash_table_contains(a6700_opt_explicit, prop->name)) {
            continue;
        }
        object_property_set_bool(machine, prop->name, false, &error_abort);
        n++;
    }
    a6700_opt_applying = false;
    error_printf("a6700-models: profile %s: %u verified model option(s) switched off "
                 "(explicit name=on/off kept)\n", a6700_models_profile, n);
}

static void a6700_opts_json_name(GString *g, const char *s)
{
    g_string_append_c(g, '"');
    for (; *s; s++) {
        unsigned char c = (unsigned char)*s;

        if (c == '"' || c == '\\') {
            g_string_append_c(g, '\\');
            g_string_append_c(g, c);
        } else if (c < 0x20) {
            g_string_append_printf(g, "\\u%04x", c);
        } else {
            g_string_append_c(g, c);
        }
    }
    g_string_append_c(g, '"');
}

/* One machine-readable line with the effective option set, grouped (stand-ins listed explicitly). */
static void a6700_effective_options(Object *machine)
{
    static const char *const lists[] = { "model_on", "model_off", "stand_in_on", "stand_in_off",
                                         "diagnostic_on", "harness_set" };
    GString *l[ARRAY_SIZE(lists)], *params = g_string_new("");
    ObjectPropertyIterator it;
    ObjectProperty *prop;
    GString *out = g_string_new("a6700-options: {\"schema\":\"a6700-effective-options\","
                                "\"version\":1,\"machine\":");
    unsigned i;

    for (i = 0; i < ARRAY_SIZE(lists); i++) {
        l[i] = g_string_new("");
    }
    a6700_opts_json_name(out, object_get_typename(machine));
    g_string_append_printf(out, ",\"models\":\"%s\"", a6700_models_profile ? a6700_models_profile : "verified");
    object_property_iter_init(&it, machine);
    while ((prop = object_property_iter_next(&it))) {
        const char *group = a6700_layout_group(prop->description);
        Error *err = NULL;
        bool is_bool = !strcmp(prop->type, "bool");
        bool on = false;
        GString *dst = NULL;

        if (!group || !prop->get || !prop->set) {
            continue;
        }
        if (is_bool) {
            on = object_property_get_bool(machine, prop->name, &err);
            if (err) {
                error_free(err);
                continue;
            }
        }
        if (!strcmp(group, "model")) {
            dst = l[on ? 0 : 1];
        } else if (!strcmp(group, "stand-in")) {
            dst = l[on ? 2 : 3];
        } else if (!strcmp(group, "diagnostic") && is_bool && on) {
            dst = l[4];
        } else if (!strcmp(group, "harness") && is_bool && on) {
            dst = l[5];
        } else if (!strcmp(group, "param") || (!strcmp(group, "diagnostic") && !is_bool)) {
            char *val = object_property_print(machine, prop->name, false, &err);

            if (err) {
                error_free(err);
            } else if (val && *val && strcmp(val, "\"\"") && strcmp(val, "0")) {
                size_t n = strlen(val);
                bool numeric = (strstart(prop->type, "uint", NULL) || strstart(prop->type, "int", NULL)) &&
                               strspn(val, "-0123456789") == n;

                g_string_append_printf(params, "%s", params->len ? "," : "");
                a6700_opts_json_name(params, prop->name);
                g_string_append_c(params, ':');
                if (numeric || (n >= 2 && val[0] == '"' && val[n - 1] == '"')) {
                    g_string_append(params, val);       /* a JSON number or string as QEMU printed it */
                } else {
                    a6700_opts_json_name(params, val);  /* a bare string or enum value */
                }
            }
            g_free(val);
            continue;
        }
        if (dst) {
            g_string_append_printf(dst, "%s", dst->len ? "," : "");
            a6700_opts_json_name(dst, prop->name);
        }
    }
    for (i = 0; i < ARRAY_SIZE(lists); i++) {
        g_string_append_printf(out, ",\"%s\":[%s]", lists[i], l[i]->str);
        g_string_free(l[i], true);
    }
    g_string_append_printf(out, ",\"params\":{%s}}", params->str);
    error_printf("%s\n", out->str);
    g_string_free(out, true);
    g_string_free(params, true);
}

static void a6700_layout_dump(Notifier *n, void *data)
{
    const char *path = getenv("A6700_LAYOUT_DUMP");
    Object *machine = qdev_get_machine();
    A6700LayoutWalk w;
    FILE *f;
    unsigned i;

    a6700_effective_options(machine);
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
