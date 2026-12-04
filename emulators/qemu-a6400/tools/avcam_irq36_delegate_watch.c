/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * avcam_irq36_delegate_watch: passive QEMU TCG plugin for the ILCE-7RM4A 1.13 IRQ-36 delegate race
 * (E0823 C8865, E0824). The addresses are av-cam 1.13 (loaded at 0x635c6000) on sony-a7rm4a.
 *
 * Build (QEMU 11.1.3 tree):
 *   gcc -O2 -shared -fPIC -Wall -I$QEMU/include/plugins $(pkg-config --cflags glib-2.0) \
 *     avcam_irq36_delegate_watch.c -o avcam_irq36_delegate_watch.so $(pkg-config --libs glib-2.0)
 * Use: QEMU_EXTRA_ADD="-plugin avcam_irq36_delegate_watch.so,out=dw.txt"
 * Then: python3 avcam_irq36_racecheck.py dw.txt
 *
 * Logs, in execution order:
 *   THUNK  the pointer-to-member thunk 0x63d0ddba when it is about to call 0x63d0ef0d
 *   ENTER  entries to 0x63d0ef0c (this, this->+0x48, +0x7c, +0x80, +0x84, lr)
 *   STORE  stores done by the listed "str rX, [rY, #0x48]" sites (va, value)
 *   WATCH  any store to the watched address (default 0x642b78c0 = 0x642b7878 + 0x48)
 *   DCOPY  dispatcher 0x6377b020 released lock 0x13 after copying r5 matching delegates
 *   DDONE  dispatcher finished calling its copies
 *   TDOWN  teardown code (0x637772c0..0x6377734e) has taken lock 0x13 (hook 0x637772c8, this = r4)
 *   IRQ36  CamPig IRQ 36 handler 0x63d160ca: T = 0x63d15ae8(0xF3000000) goes to 0x6377b3cc(base, 0, T)
 *          and is dispatched by 0x6377b020 as T | 0x20000000; S = 0x63d15af0(0xF3000000), when
 *          nonzero, is dispatched by 0x6377b1e0 as S | 0x20000000
 * Diagnostic only: reads registers and memory, writes nothing.
 * args: out=<file> [watch=<va>] [max=<n>] [any=1: WATCH every kernel/av-cam store, slow]
 */
#include <glib.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAXCPU 8
static const uint64_t THUNK = 0x63d0ddba, TARGET = 0x63d0ef0c;
static const uint64_t SITES[] = {
    0x63d0c1a2, 0x63d0c364, 0x63d0ced0, 0x63d0d776, 0x63d0da16, 0x63d0da9e, 0x63d0efd0,
    0x63d0f2de, 0x63d0f2fc, 0x63d0f64a, 0x63d0fbbe, 0x63d0fc82, 0x63d106e4,
};
static uint64_t watch = 0x642b78c0, maxrep = 200000, nrep, seq, any;
static FILE *out;
static GMutex lock;
static struct qemu_plugin_register *rh[MAXCPU][16];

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

static uint32_t rd32(uint64_t va)
{
    GByteArray *b = g_byte_array_new();
    uint32_t v = 0xdeadbeef;
    if (qemu_plugin_read_memory_vaddr(va, b, 4) && b->len >= 4) {
        memcpy(&v, b->data, 4);
    }
    g_byte_array_free(b, TRUE);
    return v;
}

static void emit(const char *fmt, ...) G_GNUC_PRINTF(1, 2);
static void emit(const char *fmt, ...)
{
    va_list ap;
    g_mutex_lock(&lock);
    if (nrep++ < maxrep) {
        fprintf(out, "%8" PRIu64 " ", seq++);
        va_start(ap, fmt);
        vfprintf(out, fmt, ap);
        va_end(ap);
        fflush(out);
    }
    g_mutex_unlock(&lock);
}

static void on_thunk(unsigned cpu, void *ud)
{
    uint32_t target = reg(cpu, 3);       /* at blx r3 */
    if ((target | 1) != (TARGET | 1)) {
        return;
    }
    emit("THUNK cpu=%u this=0x%08x caller=0x%08x\n", cpu, reg(cpu, 0), reg(cpu, 14));
}

static uint32_t irq_t[MAXCPU];

static void on_irq_t(unsigned cpu, void *ud)
{
    if (cpu < MAXCPU) {
        irq_t[cpu] = reg(cpu, 0);
    }
}

static void on_irq_s(unsigned cpu, void *ud)
{
    emit("IRQ36 cpu=%u T=0x%08x S=0x%08x\n", cpu, cpu < MAXCPU ? irq_t[cpu] : 0, reg(cpu, 0));
}

static void on_dcopy(unsigned cpu, void *ud)
{
    emit("DCOPY cpu=%u n=%u mask=0x%08x\n", cpu, reg(cpu, 5), reg(cpu, 8));
}

static void on_ddone(unsigned cpu, void *ud)
{
    emit("DDONE cpu=%u\n", cpu);
}

static void on_tdown(unsigned cpu, void *ud)
{
    uint32_t t = reg(cpu, 4);
    emit("TDOWN cpu=%u this=0x%08x +48=0x%08x lr=0x%08x\n", cpu, t, rd32(t + 0x48), reg(cpu, 14));
}

static void on_enter(unsigned cpu, void *ud)
{
    uint32_t t = reg(cpu, 0);
    emit("ENTER cpu=%u this=0x%08x +48=0x%08x +7c=0x%08x +80=0x%08x +84=0x%08x lr=0x%08x sp=0x%08x\n",
         cpu, t, rd32(t + 0x48), rd32(t + 0x7c), rd32(t + 0x80), rd32(t + 0x84),
         reg(cpu, 14), reg(cpu, 13));
}

static uint64_t mval(qemu_plugin_meminfo_t info)
{
    qemu_plugin_mem_value mv = qemu_plugin_mem_get_value(info);
    return mv.type == QEMU_PLUGIN_MEM_VALUE_U32 ? (uint64_t)mv.data.u32 :
           mv.type == QEMU_PLUGIN_MEM_VALUE_U16 ? (uint64_t)mv.data.u16 :
           mv.type == QEMU_PLUGIN_MEM_VALUE_U8 ? (uint64_t)mv.data.u8 : mv.data.u64;
}

static void on_site(unsigned cpu, qemu_plugin_meminfo_t info, uint64_t va, void *ud)
{
    emit("STORE cpu=%u pc=0x%08" PRIx64 " va=0x%08" PRIx64 " val=0x%08" PRIx64 " lr=0x%08x\n",
         cpu, (uint64_t)(uintptr_t)ud, va, mval(info), reg(cpu, 14));
}

static void on_any(unsigned cpu, qemu_plugin_meminfo_t info, uint64_t va, void *ud)
{
    unsigned sz = 1u << qemu_plugin_mem_size_shift(info);
    if (va + sz <= watch || va >= watch + 4) {
        return;
    }
    emit("WATCH cpu=%u pc=0x%08" PRIx64 " va=0x%08" PRIx64 " size=%u val=0x%08" PRIx64 "\n",
         cpu, (uint64_t)(uintptr_t)ud, va, sz, mval(info));
}

static void tb_trans(struct qemu_plugin_tb *tb, void *ud)
{
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t pc = qemu_plugin_insn_vaddr(insn);
        if (pc == THUNK + 0x1a) {        /* blx r3: target computed */
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_thunk, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (pc == 0x6377b08a) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_dcopy, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (pc == 0x6377b0a2) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_ddone, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (pc == 0x637772c8) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_tdown, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (pc == 0x63d160d4) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_irq_t, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (pc == 0x63d160de) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_irq_s, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (pc == TARGET) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_enter, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        for (size_t k = 0; k < G_N_ELEMENTS(SITES); k++) {
            if (pc == SITES[k]) {
                qemu_plugin_register_vcpu_mem_cb(insn, on_site, QEMU_PLUGIN_CB_R_REGS,
                                                 QEMU_PLUGIN_MEM_W, (void *)(uintptr_t)pc);
            }
        }
        /* kernel and av-cam stores only (user space below 0x5e000000 is skipped) */
        if (any && pc >= 0x5e000000) {
            qemu_plugin_register_vcpu_mem_cb(insn, on_any, QEMU_PLUGIN_CB_NO_REGS,
                                             QEMU_PLUGIN_MEM_W, (void *)(uintptr_t)pc);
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
        int r = -1;
        if (d->name[0] == 'r' && d->name[1] >= '0' && d->name[1] <= '9') {
            r = atoi(d->name + 1);
        } else if (!strcmp(d->name, "sp")) {
            r = 13;
        } else if (!strcmp(d->name, "lr")) {
            r = 14;
        } else if (!strcmp(d->name, "pc")) {
            r = 15;
        }
        if (r >= 0 && r < 16) {
            rh[cpu][r] = d->handle;
        }
    }
    if (regs) {
        g_array_free(regs, TRUE);
    }
}

static void at_exit(void *p)
{
    fprintf(out, "EXIT events=%" PRIu64 "\n", nrep);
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
        if (!strcmp(argv[i], "watch")) watch = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "max")) maxrep = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "out")) path = v;
        else if (!strcmp(argv[i], "any")) any = strtoull(v, NULL, 0);
    }
    out = path ? fopen(path, "w") : stderr;
    if (!out) {
        return -1;
    }
    g_mutex_init(&lock);
    fprintf(out, "START watch=0x%" PRIx64 "\n", watch);
    fflush(out);
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
