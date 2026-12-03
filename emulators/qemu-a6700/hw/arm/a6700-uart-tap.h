/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * UART line tap for the sony-a6700 and sony-a6700-cp machines (RUN_TERMINATION_PLAN 3.3).
 *
 * A machine-owned chardev sits between the PL011 and its backend (serial_hd(n)): it forwards every
 * byte unchanged in both directions, and scans the transmit bytes into a per-UART line buffer.
 * A completed line (LF; a trailing CR is dropped; a line longer than A6700_TAP_LINE_MAX is cut and
 * tested as is) is tested with an exact substring match (strstr, no regex) against two ';'-separated
 * marker lists:
 *   runctl-uart-stop=<substring>[;...]   -> target event "uart-stop" (kind A6700_RC_TARGET)
 *   runctl-uart-fail=<substring>[;...]   -> fault event  "uart-fail" (kind A6700_RC_FAULT)
 * The event goes to a6700_runctl_event_g(); the run controller stamps guest ns, icount, PC and vCPU.
 * "uart-stop" only ends the run when it is named in runctl-until (or "*"), like every target event.
 * The matched UART number, marker and line are reported with error_report().
 *
 * Opt-in: with both properties unset the machine passes serial_hd(n) to pl011_create() exactly as
 * before (a6700_uart_tap_chardev() returns the original chardev), so the default wiring, timing and
 * behaviour are unchanged. pl011.c is not patched.
 *
 * Context: pl011 writes from the MMIO handler, i.e. the vCPU thread with the BQL held; the tap runs
 * there and nowhere else. Receive data (backend to guest) is forwarded in the main loop.
 *
 * Wiring in a machine file (include after "a6700-runctl.h"):
 *   - member `A6700UartTap uart_tap;` in the machine state
 *   - A6700_UART_TAP_DEFINE_PROPS(prefix, StateType) once, and prefix_uart_tap_class_props(oc) in class_init
 *   - pl011_create(addr, irq, a6700_uart_tap_chardev(&state->uart_tap, n, serial_hd(n)))
 */
#ifndef A6700_UART_TAP_H
#define A6700_UART_TAP_H

#include "qemu/osdep.h"
#include "a6700-qemu-compat.h"
#include "qapi/error.h"
#include "qom/object.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "a6700-runctl.h"

#define TYPE_CHARDEV_A6700_UART_TAP "chardev-a6700-uart-tap"
#define A6700_TAP_LINE_MAX 1024

typedef struct A6700UartTap {
    char *stop;                 /* runctl-uart-stop, ';' separated, NULL when unset */
    char *fail;                 /* runctl-uart-fail */
} A6700UartTap;

typedef struct A6700TapChardev {
    Chardev parent;
    CharBackend orig;           /* the backend that serial_hd(n) is; unused when there is none */
    bool has_orig;
    unsigned uart;
    GStrv stop_markers;
    GStrv fail_markers;
    char line[A6700_TAP_LINE_MAX + 1];
    unsigned len;
} A6700TapChardev;

#define A6700_UART_TAP_CHARDEV(obj) \
    ((A6700TapChardev *)object_dynamic_cast(OBJECT(obj), TYPE_CHARDEV_A6700_UART_TAP))

static inline void a6700_tap_test_line(A6700TapChardev *t)
{
    t->line[t->len] = 0;
    if (t->len && t->line[t->len - 1] == '\r') {
        t->line[--t->len] = 0;
    }
    for (int pass = 0; pass < 2; pass++) {
        GStrv markers = pass ? t->fail_markers : t->stop_markers;

        for (int i = 0; markers && markers[i]; i++) {
            if (markers[i][0] && strstr(t->line, markers[i])) {
                error_report("a6700-uart-tap: uart%u %s marker '%s' in line '%s'", t->uart,
                             pass ? "fail" : "stop", markers[i], t->line);
                a6700_runctl_event_g(pass ? "uart-fail" : "uart-stop",
                                     pass ? A6700_RC_FAULT : A6700_RC_TARGET);
                return;
            }
        }
    }
}

static int a6700_tap_chr_write(Chardev *chr, const uint8_t *buf, int len)
{
    A6700TapChardev *t = A6700_UART_TAP_CHARDEV(chr);
    int ret = len;

    if (t->has_orig) {
        ret = qemu_chr_fe_write_all(&t->orig, buf, len);
        if (ret < 0) {
            ret = len;          /* a broken backend must not stall the guest differently than before */
        }
    }
    for (int i = 0; i < len; i++) {
        if (buf[i] == '\n') {
            a6700_tap_test_line(t);
            t->len = 0;
        } else if (t->len >= A6700_TAP_LINE_MAX) {
            a6700_tap_test_line(t);
            t->len = 0;
            t->line[t->len++] = (char)buf[i];
        } else {
            t->line[t->len++] = (char)buf[i];
        }
    }
    return ret;
}

#if A6700_QEMU_11
/* 11.1: returning true without CHR_EVENT_OPENED is the old be_opened = false */
static bool a6700_tap_chr_open(Chardev *chr, ChardevBackend *backend, Error **errp)
{
    return true;
}
#else
static void a6700_tap_chr_open(Chardev *chr, ChardevBackend *backend, bool *be_opened,
                               Error **errp)
{
    *be_opened = false;
}
#endif

/* backend -> guest direction */
static int a6700_tap_be_can_read(void *opaque)
{
    return qemu_chr_be_can_write(CHARDEV(opaque));
}

static void a6700_tap_be_read(void *opaque, const uint8_t *buf, int size)
{
    qemu_chr_be_write(CHARDEV(opaque), buf, size);
}

static void a6700_tap_be_event(void *opaque, QEMUChrEvent event)
{
    qemu_chr_be_event(CHARDEV(opaque), event);
}

static void a6700_tap_chr_accept_input(Chardev *chr)
{
    A6700TapChardev *t = A6700_UART_TAP_CHARDEV(chr);

    if (t->has_orig) {
        qemu_chr_fe_accept_input(&t->orig);
    }
}

static void a6700_tap_chr_set_fe_open(Chardev *chr, int fe_open)
{
    A6700TapChardev *t = A6700_UART_TAP_CHARDEV(chr);

    if (t->has_orig) {
        qemu_chr_fe_set_open(&t->orig, fe_open);
    }
}

static void a6700_tap_class_init(ObjectClass *oc, A6700_CLASS_DATA *data)
{
    ChardevClass *cc = CHARDEV_CLASS(oc);

#if A6700_QEMU_11
    cc->chr_open = a6700_tap_chr_open;
#else
    cc->open = a6700_tap_chr_open;
#endif
    cc->chr_write = a6700_tap_chr_write;
    cc->chr_accept_input = a6700_tap_chr_accept_input;
    cc->chr_set_fe_open = a6700_tap_chr_set_fe_open;
}

static void a6700_tap_instance_finalize(Object *obj)
{
    A6700TapChardev *t = A6700_UART_TAP_CHARDEV(obj);

    if (t->has_orig) {
        qemu_chr_fe_deinit(&t->orig, false);
    }
    g_strfreev(t->stop_markers);
    g_strfreev(t->fail_markers);
}

static inline void a6700_uart_tap_register_type(void)
{
    static const TypeInfo info = {
        .name = TYPE_CHARDEV_A6700_UART_TAP,
        .parent = TYPE_CHARDEV,
        .instance_size = sizeof(A6700TapChardev),
        .instance_finalize = a6700_tap_instance_finalize,
        .class_init = a6700_tap_class_init,
    };

    /* both machines are in one binary and include this header: register once */
    if (!object_class_by_name(TYPE_CHARDEV_A6700_UART_TAP)) {
        type_register_static(&info);
    }
}

/*
 * The chardev to hand to pl011_create() for UART `uart`: `orig` (serial_hd(uart), may be NULL)
 * unchanged unless a marker list is set, then a tap that forwards to `orig`.
 */
static inline Chardev *a6700_uart_tap_chardev(const A6700UartTap *cfg, unsigned uart, Chardev *orig)
{
    A6700TapChardev *t;
    Chardev *chr;

    if (!cfg || ((!cfg->stop || !cfg->stop[0]) && (!cfg->fail || !cfg->fail[0]))) {
        return orig;
    }
    a6700_uart_tap_register_type();
    chr = qemu_chardev_new(NULL, TYPE_CHARDEV_A6700_UART_TAP, NULL, NULL, &error_fatal);
    t = A6700_UART_TAP_CHARDEV(chr);
    t->uart = uart;
    t->stop_markers = cfg->stop ? g_strsplit(cfg->stop, ";", -1) : NULL;
    t->fail_markers = cfg->fail ? g_strsplit(cfg->fail, ";", -1) : NULL;
    if (orig) {
        qemu_chr_fe_init(&t->orig, orig, &error_fatal);
        t->has_orig = true;
        qemu_chr_fe_set_handlers(&t->orig, a6700_tap_be_can_read, a6700_tap_be_read,
                                 a6700_tap_be_event, NULL, chr, NULL, true);
    }
    return chr;
}

#define A6700_UART_TAP_DEFINE_PROPS(pfx, StateType)                                  \
static char *pfx##_uart_tap_get_stop(Object *obj, Error **errp)                      \
{ return g_strdup(((StateType *)obj)->uart_tap.stop); }                              \
static void pfx##_uart_tap_set_stop(Object *obj, const char *v, Error **errp)        \
{ g_free(((StateType *)obj)->uart_tap.stop);                                         \
  ((StateType *)obj)->uart_tap.stop = g_strdup(v); }                                 \
static char *pfx##_uart_tap_get_fail(Object *obj, Error **errp)                      \
{ return g_strdup(((StateType *)obj)->uart_tap.fail); }                              \
static void pfx##_uart_tap_set_fail(Object *obj, const char *v, Error **errp)        \
{ g_free(((StateType *)obj)->uart_tap.fail);                                         \
  ((StateType *)obj)->uart_tap.fail = g_strdup(v); }                                 \
static void pfx##_uart_tap_class_props(ObjectClass *oc)                              \
{                                                                                    \
    object_class_property_add_str(oc, "runctl-uart-stop", pfx##_uart_tap_get_stop,   \
                                  pfx##_uart_tap_set_stop);                          \
    object_class_property_set_description(oc, "runctl-uart-stop",                    \
        "UART line tap: ';' separated substrings; a UART line containing one raises "\
        "the runctl target event \"uart-stop\" (default unset: serial wiring unchanged)"); \
    object_class_property_add_str(oc, "runctl-uart-fail", pfx##_uart_tap_get_fail,   \
                                  pfx##_uart_tap_set_fail);                          \
    object_class_property_set_description(oc, "runctl-uart-fail",                    \
        "UART line tap: ';' separated substrings; a UART line containing one raises "\
        "the runctl fault event \"uart-fail\" (default unset: serial wiring unchanged)"); \
}

#endif /* A6700_UART_TAP_H */
