/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * avcam_logger_trace: passive QEMU TCG plugin. At the entry of av-cam logger functions it prints
 * the format string (r0) and r1..r3; each distinct format at most `per` times. The default
 * functions are the two ILCE-7RM4A 1.13 loggers (av-cam loaded at 0x635c6000): 0x63982008
 * (formatting logger) and 0x63c663d0 (an empty stub in this build whose callers still pass
 * the format). Arguments are raw: resolve %s pointers against av-cam.bin. E0825.
 *
 * Build (QEMU 11.1.3 tree):
 *   gcc -O2 -shared -fPIC -Wall -I$QEMU/include/plugins $(pkg-config --cflags glib-2.0) \
 *     avcam_logger_trace.c -o avcam_logger_trace.so $(pkg-config --libs glib-2.0)
 * Use: QEMU_EXTRA_ADD="-plugin avcam_logger_trace.so,out=log.txt,per=50"
 * args: out=<file> [fn=<va>]... (replaces the defaults) [per=<n>]
 */
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAXCPU 8
static uint64_t fns[8] = {0x63982008, 0x63c663d0};
static int nfn = 2, userfn;
static uint64_t per = 200, seq;
static FILE *out;
static GMutex lock;
static GHashTable *seen;
static struct qemu_plugin_register *rh[MAXCPU][4];

static uint32_t reg(unsigned cpu, int r)
{
    GByteArray *b = g_byte_array_new();
    uint32_t v = 0;
    if (cpu < MAXCPU && rh[cpu][r] && qemu_plugin_read_register(rh[cpu][r], b) && b->len >= 4) {
        memcpy(&v, b->data, 4);
    }
    g_byte_array_free(b, TRUE);
    return v;
}

static void on_log(unsigned cpu, void *ud)
{
    uint32_t f = reg(cpu, 0);
    char str[161];
    GByteArray *b = g_byte_array_new();
    size_t n = 0;
    if (qemu_plugin_read_memory_vaddr(f, b, 160)) {
        for (; n < b->len && n < 160 && b->data[n]; n++) {
            str[n] = (b->data[n] == '\n' || b->data[n] == '\r') ? ' ' : b->data[n];
        }
    }
    str[n] = 0;
    g_byte_array_free(b, TRUE);
    g_mutex_lock(&lock);
    guint c = GPOINTER_TO_UINT(g_hash_table_lookup(seen, GUINT_TO_POINTER(f)));
    if (c < per) {
        g_hash_table_insert(seen, GUINT_TO_POINTER(f), GUINT_TO_POINTER(c + 1));
        fprintf(out, "%8" PRIu64 " cpu=%u fn=0x%08" PRIx64 " fmt=0x%08x r1=0x%08x r2=0x%08x r3=0x%08x |%s|\n",
                seq++, cpu, (uint64_t)(uintptr_t)ud, f, reg(cpu, 1), reg(cpu, 2), reg(cpu, 3), str);
        fflush(out);
    }
    g_mutex_unlock(&lock);
}

static void tb_trans(struct qemu_plugin_tb *tb, void *ud)
{
    struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, 0);
    uint64_t pc = qemu_plugin_insn_vaddr(insn);
    for (int k = 0; k < nfn; k++) {
        if ((pc | 1) == (fns[k] | 1)) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_log, QEMU_PLUGIN_CB_R_REGS,
                                                   (void *)(uintptr_t)fns[k]);
        }
    }
}

static void vcpu_init(unsigned int cpu, void *ud)
{
    if (cpu >= MAXCPU) {
        return;
    }
    GArray *regs = qemu_plugin_get_registers();
    for (guint i = 0; regs && i < regs->len; i++) {
        qemu_plugin_reg_descriptor *d = &g_array_index(regs, qemu_plugin_reg_descriptor, i);
        if (d->name[0] == 'r' && d->name[1] >= '0' && d->name[1] <= '3' && !d->name[2]) {
            rh[cpu][d->name[1] - '0'] = d->handle;
        }
    }
    if (regs) {
        g_array_free(regs, TRUE);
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
        if (!strcmp(argv[i], "out")) path = v;
        else if (!strcmp(argv[i], "per")) per = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "fn") && nfn < 8) {
            if (!userfn) { nfn = 0; userfn = 1; }
            fns[nfn++] = strtoull(v, NULL, 0);
        }
    }
    out = path ? fopen(path, "w") : stderr;
    if (!out) {
        return -1;
    }
    g_mutex_init(&lock);
    seen = g_hash_table_new(g_direct_hash, g_direct_equal);
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
