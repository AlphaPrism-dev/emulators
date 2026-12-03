/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * osal_uipc_fbwatch: passive QEMU TCG plugin that mirrors the osal_uipc.ko
 * fixed-block (32-byte fblock) allocator and reports CPU stores into blocks
 * on the free list (STORE_TO_FREE), allocations of blocks that are in use
 * (ALLOC_OF_USED), double frees, failed allocations (ALLOC_NULL) and every
 * av-cam CAIF SIO read whose destination is in the pool (SIOREAD, with
 * OVERFLOW when the read runs past the 32-byte block).  E0820, E0821.
 * Diagnostic only: it reads registers and memory and writes nothing.
 *
 * Build (QEMU 11.1.3 tree):
 *   gcc -O2 -shared -fPIC -Wall -I$QEMU/include/plugins $(pkg-config --cflags glib-2.0) \
 *     osal_uipc_fbwatch.c -o osal_uipc_fbwatch.so $(pkg-config --libs glib-2.0)
 * Use: QEMU_EXTRA="... -plugin osal_uipc_fbwatch.so,body=a6400,out=fbwatch.txt"
 *
 * args: body=a7rm4a|a6400 out=<file> [modbase=<osal_uipc .text VA>] [max=<n>]
 * Without modbase= the module is found by fblock_init's first TB (44 bytes,
 * unique in osal_uipc .text and identical in both bodies).  The pool range
 * comes from fblock_init(base, size).
 * Kernel lowmem: PA = VA - 0x60000000.
 */
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAXCPU 8
/* ILCE-7RM4A 1.13 offsets; ILCE-6400 2.00 adds 4 (valloc) or 8 (fblock code),
 * checked byte-for-byte against both osal_uipc.ko files. */
static uint64_t OFF_ALLOC = 0x4ec0, OFF_ALLOC_RET = 0x4fd4, OFF_FREE = 0x4fe4,
                OFF_INIT = 0x504c, OFF_INIT_END = 0x50a4, OFF_VALLOC = 0x2958;
static const uint8_t init_sig[44] = {
    0x0d,0xc0,0xa0,0xe1, 0x00,0xd8,0x2d,0xe9, 0x04,0xb0,0x4c,0xe2, 0x40,0x30,0x9f,0xe5,
    0x00,0x20,0xa0,0xe3, 0x0c,0x00,0x83,0xe5, 0x00,0x20,0x83,0xe5, 0x10,0x10,0x83,0xe5,
    0x14,0x10,0x83,0xe5, 0x18,0x10,0x83,0xe5, 0x04,0x20,0x83,0xe5 };

enum { ST_UNKNOWN, ST_FREE, ST_USED };
typedef struct {
    uint8_t st;
    uint8_t cpu;
    uint32_t op_pc;      /* caller of the last alloc/free */
    uint64_t op_n;       /* global op counter at last change */
    uint32_t req;        /* size requested from valloc */
} Blk;

static uint64_t sioread = 0x63aa23c8;
static uint32_t pend_req[MAXCPU];
static uint64_t modbase, lo, hi, maxrep = 3000;
static Blk *blk;
static size_t nblk;
static FILE *out;
static GMutex lock;
static uint64_t opn, nrep, nstore;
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
    uint32_t v = 0xffffffff;
    if (qemu_plugin_read_memory_vaddr(va, b, 4) && b->len >= 4) {
        memcpy(&v, b->data, 4);
    }
    g_byte_array_free(b, TRUE);
    return v;
}

static Blk *find(uint64_t pa)
{
    if (!blk || pa < lo || pa >= hi) {
        return NULL;
    }
    return &blk[(pa - lo) >> 5];
}

static void rep(const char *kind, unsigned cpu, uint64_t pc, uint64_t pa, Blk *b, const char *extra)
{
    if (nrep++ >= maxrep) {
        return;
    }
    fprintf(out, "%s cpu=%u pc=0x%08" PRIx64 " pa=0x%08" PRIx64 " st=%u last_cpu=%u last_caller=0x%08x ops_since=%" PRIu64 " stores=%" PRIu64 " %s\n",
            kind, cpu, pc, pa, b ? b->st : 9, b ? b->cpu : 9, b ? b->op_pc : 0,
            b ? opn - b->op_n : 0, nstore, extra ? extra : "");
    fflush(out);
}

static void on_init(unsigned cpu, void *ud)
{
    uint32_t base = reg(cpu, 0), size = reg(cpu, 1);
    g_mutex_lock(&lock);
    fprintf(out, "INIT cpu=%u base=0x%08x size=0x%x\n", cpu, base, size);
    if (!blk) {
        lo = (uint64_t)base - 0x60000000ull;
        hi = lo + size;
        nblk = size >> 5;
        blk = g_new0(Blk, nblk);
    }
    for (uint64_t va = base; va + 32 <= (uint64_t)base + size; va += 32) {
        Blk *b = find(va - 0x60000000ull);
        if (b) {
            b->st = ST_FREE; b->cpu = cpu; b->op_pc = 0; b->op_n = opn;
        }
    }
    fflush(out);
    g_mutex_unlock(&lock);
}

static void on_free(unsigned cpu, void *ud)
{
    uint32_t va = reg(cpu, 0), lr = reg(cpu, 14);
    g_mutex_lock(&lock);
    opn++;
    Blk *b = find((uint64_t)va - 0x60000000ull);
    if (b) {
        if (b->st == ST_FREE) {
            char x[64];
            snprintf(x, sizeof x, "caller=0x%08x", lr);
            rep("DOUBLE_FREE", cpu, lr, (uint64_t)va - 0x60000000ull, b, x);
        }
        b->st = ST_FREE; b->cpu = cpu; b->op_pc = lr; b->op_n = opn;
    }
    g_mutex_unlock(&lock);
}

static void on_alloc_ret(unsigned cpu, void *ud)
{
    uint32_t va = reg(cpu, 5), fp = reg(cpu, 11);
    if (!va) {
        g_mutex_lock(&lock);
        rep("ALLOC_NULL", cpu, rd32((uint64_t)fp - 4), 0, NULL, NULL);
        g_mutex_unlock(&lock);
        return;
    }
    uint32_t caller = rd32((uint64_t)fp - 4);
    g_mutex_lock(&lock);
    opn++;
    Blk *b = find((uint64_t)va - 0x60000000ull);
    if (b) {
        if (b->st == ST_USED) {
            char x[64];
            snprintf(x, sizeof x, "caller=0x%08x", caller);
            rep("ALLOC_OF_USED", cpu, caller, (uint64_t)va - 0x60000000ull, b, x);
        }
        b->st = ST_USED; b->cpu = cpu; b->op_pc = caller; b->op_n = opn;
        b->req = cpu < MAXCPU ? pend_req[cpu] : 0;
    }
    g_mutex_unlock(&lock);
}

static void on_sioread(unsigned cpu, void *ud)
{
    uint32_t ch = reg(cpu, 0), dst = reg(cpu, 1), len = reg(cpu, 2), lr = reg(cpu, 14);
    uint64_t pa = (uint64_t)dst - 0x60000000ull;
    g_mutex_lock(&lock);
    Blk *b = find(pa);
    if (b) {
        uint64_t blk_pa = pa & ~31ull;
        unsigned room = (unsigned)(blk_pa + 32 - pa);
        fprintf(out, "SIOREAD cpu=%u ch=%u dst=0x%08x len=%u lr=0x%08x blk_off=%u room=%u req=%u%s\n",
                cpu, ch, dst, len, lr, (unsigned)(pa & 31), room, b->req, len > room ? " OVERFLOW" : "");
        fprintf(out, "  msg-12..: %08x %08x %08x | %08x %08x\n", rd32((uint64_t)dst - 20), rd32((uint64_t)dst - 16),
                rd32((uint64_t)dst - 12), rd32((uint64_t)dst - 8), rd32((uint64_t)dst - 4));
        fflush(out);
    }
    g_mutex_unlock(&lock);
}

static void on_valloc(unsigned cpu, void *ud)
{
    if (cpu < MAXCPU) {
        pend_req[cpu] = reg(cpu, 2);
    }
}

static bool in_alloc_code(uint64_t pc)
{
    return modbase && pc >= modbase + OFF_ALLOC && pc < modbase + OFF_INIT_END;
}

static void on_mem(unsigned cpu, qemu_plugin_meminfo_t info, uint64_t va, void *ud)
{
    uint64_t pc = (uint64_t)(uintptr_t)ud;
    struct qemu_plugin_hwaddr *hw = qemu_plugin_get_hwaddr(info, va);
    if (!hw || qemu_plugin_hwaddr_is_io(hw)) {
        return;
    }
    uint64_t pa = qemu_plugin_hwaddr_phys_addr(hw);
    if (!blk || pa < lo || pa >= hi) {
        return;
    }
    g_mutex_lock(&lock);
    nstore++;
    Blk *b = find(pa);
    if (b && b->st == ST_FREE && !in_alloc_code(pc)) {
        qemu_plugin_mem_value mv = qemu_plugin_mem_get_value(info);
        char x[96];
        snprintf(x, sizeof x, "va=0x%08" PRIx64 " off=%u size=%u val=0x%" PRIx64,
                 va, (unsigned)(pa & 31), 1u << qemu_plugin_mem_size_shift(info),
                 mv.type == QEMU_PLUGIN_MEM_VALUE_U32 ? (uint64_t)mv.data.u32 :
                 mv.type == QEMU_PLUGIN_MEM_VALUE_U16 ? (uint64_t)mv.data.u16 :
                 mv.type == QEMU_PLUGIN_MEM_VALUE_U8 ? (uint64_t)mv.data.u8 : mv.data.u64);
        rep("STORE_TO_FREE", cpu, pc, pa, b, x);
    }
    g_mutex_unlock(&lock);
}

static void tb_trans(struct qemu_plugin_tb *tb, void *ud)
{
    size_t n = qemu_plugin_tb_n_insns(tb);
    if (!modbase && n >= 11) {
        uint64_t pc0 = qemu_plugin_insn_vaddr(qemu_plugin_tb_get_insn(tb, 0));
        bool ok = pc0 >= 0x5e000000 && pc0 < 0x60000000;
        for (size_t i = 0; ok && i < 11; i++) {
            uint32_t w = 0;
            qemu_plugin_insn_data(qemu_plugin_tb_get_insn(tb, i), &w, 4);
            ok = !memcmp(&w, init_sig + 4 * i, 4);
        }
        if (ok) {
            modbase = pc0 - OFF_INIT;
            g_mutex_lock(&lock);
            fprintf(out, "MODBASE 0x%08" PRIx64 " (fblock_init at 0x%08" PRIx64 ")\n", modbase, pc0);
            fflush(out);
            g_mutex_unlock(&lock);
        }
    }
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t pc = qemu_plugin_insn_vaddr(insn);
        if (modbase && pc == modbase + OFF_INIT) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_init, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (modbase && pc == modbase + OFF_FREE) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_free, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (modbase && pc == modbase + OFF_VALLOC) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_valloc, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (pc == sioread) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_sioread, QEMU_PLUGIN_CB_R_REGS, NULL);
        } else if (modbase && pc == modbase + OFF_ALLOC_RET) {
            qemu_plugin_register_vcpu_insn_exec_cb(insn, on_alloc_ret, QEMU_PLUGIN_CB_R_REGS, NULL);
        }
        qemu_plugin_register_vcpu_mem_cb(insn, on_mem, QEMU_PLUGIN_CB_NO_REGS,
                                         QEMU_PLUGIN_MEM_W, (void *)(uintptr_t)pc);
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
    size_t f = 0, u = 0;
    for (size_t i = 0; i < nblk; i++) {
        f += blk[i].st == ST_FREE;
        u += blk[i].st == ST_USED;
    }
    fprintf(out, "EXIT reports=%" PRIu64 " stores=%" PRIu64 " ops=%" PRIu64 " free=%zu used=%zu\n",
            nrep, nstore, opn, f, u);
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
        if (!strcmp(argv[i], "modbase")) modbase = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "body")) {
            if (!strcmp(v, "a6400")) {
                OFF_VALLOC += 4; OFF_ALLOC += 8; OFF_ALLOC_RET += 8; OFF_FREE += 8;
                OFF_INIT += 8; OFF_INIT_END += 8;
                sioread = 0x63aa23c8 - 0x45f8c;
            } else if (strcmp(v, "a7rm4a")) {
                fprintf(stderr, "fbwatch: body=a7rm4a|a6400\n");
                return -1;
            }
        }
        else if (!strcmp(argv[i], "max")) maxrep = strtoull(v, NULL, 0);
        else if (!strcmp(argv[i], "out")) path = v;
    }
    out = path ? fopen(path, "w") : stderr;
    if (!out) {
        fprintf(stderr, "fbwatch: need a writable out=\n");
        return -1;
    }
    g_mutex_init(&lock);
    fprintf(out, "START modbase=0x%" PRIx64 " sioread=0x%" PRIx64 " init_off=0x%" PRIx64 "\n",
            modbase, sioread, OFF_INIT);
    fflush(out);
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
