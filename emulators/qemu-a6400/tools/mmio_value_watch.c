/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * mmio_value_watch: passive QEMU TCG plugin. Logs every guest store to an I/O (MMIO) address
 * whose value lies in [lo, hi), with the physical address, value and guest PC; each (address,
 * PC) pair is logged at most `per` times. E0825 used it to find which register receives the
 * address of a frame buffer nobody writes (lo/hi around the buffer).
 *
 * Build (QEMU 11.1.3 tree):
 *   gcc -O2 -shared -fPIC -Wall -I$QEMU/include/plugins $(pkg-config --cflags glib-2.0) \
 *     mmio_value_watch.c -o mmio_value_watch.so $(pkg-config --libs glib-2.0)
 * Use: QEMU_EXTRA_ADD="-plugin mmio_value_watch.so,out=mmio.txt,lo=0x1dd00000,hi=0x1f200000"
 * Every store gets a callback, so the guest runs slower; scale plan delays.
 * args: out=<file> lo=<value> hi=<value> [per=<n>]
 */
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

static uint64_t lo = 0x1dd00000, hi = 0x1f200000, per = 8;
static FILE *out;
static GMutex lock;
static GHashTable *seen;

static void on_store(unsigned cpu, qemu_plugin_meminfo_t info, uint64_t va, void *ud)
{
    struct qemu_plugin_hwaddr *hw = qemu_plugin_get_hwaddr(info, va);
    if (!hw || !qemu_plugin_hwaddr_is_io(hw)) {
        return;
    }
    qemu_plugin_mem_value mv = qemu_plugin_mem_get_value(info);
    uint64_t v = mv.type == QEMU_PLUGIN_MEM_VALUE_U32 ? mv.data.u32 :
                 mv.type == QEMU_PLUGIN_MEM_VALUE_U64 ? mv.data.u64 : 0;
    if (v < lo || v >= hi) {
        return;
    }
    uint64_t pa = qemu_plugin_hwaddr_phys_addr(hw);
    uint64_t pc = (uint64_t)(uintptr_t)ud;
    uint64_t key = (pa << 32) ^ pc;
    g_mutex_lock(&lock);
    guint n = GPOINTER_TO_UINT(g_hash_table_lookup(seen, &key));
    if (n < per) {
        uint64_t *k = g_new(uint64_t, 1);
        *k = key;
        g_hash_table_replace(seen, k, GUINT_TO_POINTER(n + 1));
        fprintf(out, "STORE cpu=%u pa=0x%08" PRIx64 " val=0x%08" PRIx64 " pc=0x%08" PRIx64 "\n",
                cpu, pa, v, pc);
        fflush(out);
    }
    g_mutex_unlock(&lock);
}

static void tb_trans(struct qemu_plugin_tb *tb, void *ud)
{
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        qemu_plugin_register_vcpu_mem_cb(insn, on_store, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_W,
                                         (void *)(uintptr_t)qemu_plugin_insn_vaddr(insn));
    }
}

static void at_exit(void *p)
{
    fclose(out);
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    const char *path = NULL;
    for (int i = 0; i < argc; i++) {
        char *v = strchr(argv[i], '=');
        if (!v) {
            continue;
        }
        *v++ = 0;
        if (!strcmp(argv[i], "lo")) lo = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "hi")) hi = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "per")) per = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "out")) path = v;
    }
    out = path ? fopen(path, "w") : stderr;
    if (!out) {
        return -1;
    }
    g_mutex_init(&lock);
    seen = g_hash_table_new_full(g_int64_hash, g_int64_equal, g_free, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
