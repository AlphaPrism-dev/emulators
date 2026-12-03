/*
 * Plugin API compatibility for the a6700 TCG plugins (include after <qemu-plugin.h>).
 *
 * QEMU 10.0.0 ships plugin API version 4, QEMU 11.1.x version 7 (E9430). Between them:
 *   - callbacks lost the qemu_plugin_id_t argument and gained a trailing userdata pointer
 *     (vcpu init: (vcpu_index, udata); tb_trans: (tb, udata); atexit: (udata));
 *   - qemu_plugin_register_vcpu_init_cb / _tb_trans_cb take that userdata pointer;
 *   - qemu_plugin_read_register() returns bool (success) instead of the byte count.
 * Only versions 4 and 7 were built and checked; anything else fails to compile.
 */
#ifndef A6700_PLUGIN_COMPAT_H
#define A6700_PLUGIN_COMPAT_H

#if QEMU_PLUGIN_VERSION == 4
#define A6700_VCPU_CB_PARAMS(v)    (qemu_plugin_id_t a6700_id, unsigned int v)
#define A6700_TB_CB_PARAMS(tb)     (qemu_plugin_id_t a6700_id, struct qemu_plugin_tb *tb)
#define A6700_EXIT_CB_PARAMS(p)    (qemu_plugin_id_t a6700_id, void *p)
#define A6700_EXIT_CB_CALL(fn, p)  fn(0, p)
#define A6700_REG_UDATA            /* no userdata argument */
/* Bytes read into buf, or <= 0 on failure. */
#define A6700_READ_REG_OK(h, buf)  (qemu_plugin_read_register((h), (buf)) > 0)
#elif QEMU_PLUGIN_VERSION == 7
#define A6700_VCPU_CB_PARAMS(v)    (unsigned int v, void *a6700_udata)
#define A6700_TB_CB_PARAMS(tb)     (struct qemu_plugin_tb *tb, void *a6700_udata)
#define A6700_EXIT_CB_PARAMS(p)    (void *p)
#define A6700_EXIT_CB_CALL(fn, p)  fn(p)
#define A6700_REG_UDATA            , NULL
#define A6700_READ_REG_OK(h, buf)  (qemu_plugin_read_register((h), (buf)))
#else
#error "a6700 plugins: only QEMU plugin API versions 4 (QEMU 10.0) and 7 (QEMU 11.1) are supported"
#endif

#endif /* A6700_PLUGIN_COMPAT_H */
