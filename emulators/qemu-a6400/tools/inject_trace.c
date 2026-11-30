/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * inject_trace: QEMU Plugin API v7 probe for sony-a6400 with emulator-only injection.
 * Debug instrumentation ([DEBUG-fps1] tag); never part of a mod. It answers "what does the next
 * stage do if this value were different?" without building a mod first.
 *
 *   -plugin ./libinject_trace.so,watch=/path/watch.txt,log=/path/trace.txt[,base=/path/libmpr.base]
 * watch.txt lines:
 *   <va> <label> <memreg: sp|r0..r12|-> <nwords> [<offset hex> <maxhits: then every 1000th>]
 *   <va> SET <label> <op> [<op> ...]     ops: rN=HEX   m:rN+OFF=HEX32   m16:rN+OFF=HEX16   m:@ADDR=HEX32
 *                                            if:rN=HEX (all ifs must hold)   max:N (apply N times)
 *        memory writes go through qemu_plugin_write_memory_vaddr: read-only pages are refused
 *        (logged with "!"), so write a writable copy (stack, heap) instead.
 *   L <lib off> <first 4 insn bytes hex> <rest of a watch or SET line without the va>
 *        bound to <base> + <lib off> once the file named by base= holds the library load base
 *        (read it from /proc/<pid>/maps in the guest: ASLR moves libmpr.so at every boot);
 *        code translated before that is not watched.
 *   WSTORE <lo> <hi> <code_lo> <code_hi>  log every store to [lo,hi) by code in [code_lo,code_hi)
 *
 * Build: cc -O2 -Wall -fPIC -shared -I<qemu build>/qemu-bundle/usr/local/include \
 *           $(pkg-config --cflags glib-2.0) inject_trace.c -o libinject_trace.so $(pkg-config --libs glib-2.0)
 */
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <qemu-plugin.h>

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAXOPS 12
typedef struct { int kind; int reg; uint32_t off; uint32_t val; } Op; /* kind 0 reg,1 m32,2 m16,3 if */
typedef struct {
    uint64_t va; char label[32]; int memreg; int nwords; uint32_t off; long maxhits; long hits;
    int set; int nops; Op ops[MAXOPS]; long maxapply; long applied;
    int lib; uint32_t liboff; uint8_t want[4]; uint64_t bound;
} Watch;
static Watch watch[256];
static int nw;
static FILE *logf;
static GMutex lock;
static struct qemu_plugin_register *regs[64][16];
static uint64_t ws_lo, ws_hi, wc_lo, wc_hi;
static int ws_on;

static void store_cb(unsigned int vcpu, qemu_plugin_meminfo_t info, uint64_t vaddr, void *udata)
{
    if (vaddr < ws_lo || vaddr >= ws_hi || !qemu_plugin_mem_is_store(info)) {
        return;
    }
    qemu_plugin_mem_value v = qemu_plugin_mem_get_value(info);
    uint64_t val = v.type == QEMU_PLUGIN_MEM_VALUE_U8 ? v.data.u8 : v.type == QEMU_PLUGIN_MEM_VALUE_U16 ? v.data.u16 :
                   v.type == QEMU_PLUGIN_MEM_VALUE_U32 ? v.data.u32 : v.data.u64;
    g_mutex_lock(&lock);
    fprintf(logf, "[DEBUG-fps1] t=%.6f cpu=%u STORE pc=%08x addr=%08" PRIx64 " val=%" PRIx64 " lr=%08x\n",
            g_get_monotonic_time() / 1e6, vcpu, (uint32_t)(uintptr_t)udata, vaddr, val, 0u);
    fflush(logf);
    g_mutex_unlock(&lock);
}

static void vcpu_init(unsigned int vcpu, void *udata)
{
    g_autoptr(GArray) list = qemu_plugin_get_registers();
    static const char *want[] = { "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7",
                                  "r8", "r9", "r10", "r11", "r12", "sp", "lr", "pc" };
    for (guint i = 0; i < list->len; i++) {
        qemu_plugin_reg_descriptor *rd = &g_array_index(list, qemu_plugin_reg_descriptor, i);
        for (int w = 0; w < 16; w++) {
            if (!strcmp(rd->name, want[w]) && vcpu < 64) {
                regs[vcpu][w] = rd->handle;
            }
        }
    }
}

static uint32_t rd(unsigned int vcpu, int r)
{
    g_autoptr(GByteArray) b = g_byte_array_new();
    if (!regs[vcpu][r] || !qemu_plugin_read_register(regs[vcpu][r], b) || b->len < 4) {
        return 0xdeadbeef;
    }
    return *(uint32_t *)b->data;
}

static void logline(unsigned int vcpu, Watch *w, long hn, uint32_t *r, const char *extra)
{
    g_mutex_lock(&lock);
    fprintf(logf, "[DEBUG-fps1] t=%.6f cpu=%u %-14s n=%ld r0=%08x r1=%08x r2=%08x r3=%08x "
            "r4=%08x r5=%08x r6=%08x r7=%08x r8=%08x sp=%08x lr=%08x%s\n",
            g_get_monotonic_time() / 1e6, vcpu, w->label, hn, r[0], r[1], r[2], r[3],
            r[4], r[5], r[6], r[7], r[8], r[13], r[14], extra);
    fflush(logf);
    g_mutex_unlock(&lock);
}

static void hit(unsigned int vcpu, void *udata)
{
    Watch *w = &watch[GPOINTER_TO_UINT(udata)];
    long hn = __atomic_add_fetch(&w->hits, 1, __ATOMIC_RELAXED);
    if (!w->set && w->maxhits > 0 && hn > w->maxhits && (hn % 1000) != 0) {
        return;   /* sample before the (costly) register reads */
    }
    if (w->set && w->maxapply > 0 && w->applied >= w->maxapply) {
        return;
    }
    uint32_t r[16];
    for (int i = 0; i < 16; i++) {
        r[i] = rd(vcpu, i);
    }
    if (w->set) {
        for (int i = 0; i < w->nops; i++) {
            if (w->ops[i].kind == 3 && r[w->ops[i].reg] != w->ops[i].val) {
                return;
            }
        }
        if (w->maxapply > 0 && w->applied >= w->maxapply) {
            return;
        }
        w->applied++;
        char ex[512] = " SET";
        int n = 4;
        for (int i = 0; i < w->nops; i++) {
            Op *o = &w->ops[i];
            bool ok = false;
            if (o->kind == 0) {
                g_autoptr(GByteArray) b = g_byte_array_new();
                g_byte_array_append(b, (guint8 *)&o->val, 4);
                ok = qemu_plugin_write_register(regs[vcpu][o->reg], b) > 0;
                n += snprintf(ex + n, sizeof(ex) - n, " r%d=%x%s", o->reg, o->val, ok ? "" : "!");
            } else if (o->kind == 1 || o->kind == 2) {
                g_autoptr(GByteArray) b = g_byte_array_new();
                g_byte_array_append(b, (guint8 *)&o->val, o->kind == 1 ? 4 : 2);
                uint32_t ad = (o->reg == -2 ? 0 : r[o->reg]) + o->off;
                ok = qemu_plugin_write_memory_vaddr(ad, b);
                n += snprintf(ex + n, sizeof(ex) - n, " m[%08x]=%x%s", ad, o->val, ok ? "" : "!");
            }
        }
        logline(vcpu, w, hn, r, ex);
        return;
    }
    char mem[8192] = "";
    if (w->memreg >= 0 && w->nwords > 0) {
        g_autoptr(GByteArray) b = g_byte_array_new();
        uint32_t addr = r[w->memreg] + w->off;
        if (qemu_plugin_read_memory_vaddr(addr, b, w->nwords * 4)) {
            int n = snprintf(mem, sizeof(mem), " m[%08x]=", addr);
            for (int i = 0; i < w->nwords && n < (int)sizeof(mem) - 10; i++) {
                n += snprintf(mem + n, sizeof(mem) - n, "%08x ", ((uint32_t *)b->data)[i]);
            }
        }
    }
    logline(vcpu, w, hn, r, mem);
}

static char basefile[600];
static uint64_t libbase;
static unsigned long tbcount;

static void try_base(void)
{
    if (libbase || !basefile[0] || (tbcount++ % 2000) != 0) {
        return;
    }
    FILE *f = fopen(basefile, "r");
    unsigned long long b = 0;
    if (!f) {
        return;
    }
    if (fscanf(f, "%llx", &b) == 1 && b) {
        libbase = b;
        for (int w = 0; w < nw; w++) {
            if (watch[w].lib) {
                watch[w].va = libbase + watch[w].liboff;
                watch[w].bound = watch[w].va;
            }
        }
        g_mutex_lock(&lock);
        fprintf(logf, "[DEBUG-fps1] libbase %08llx from %s\n", b, basefile);
        fflush(logf);
        g_mutex_unlock(&lock);
    }
    fclose(f);
}

static void tb_trans(struct qemu_plugin_tb *tb, void *udata)
{
    try_base();
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t va = qemu_plugin_insn_vaddr(insn);
        if (ws_on && va >= wc_lo && va < wc_hi) {
            qemu_plugin_register_vcpu_mem_cb(insn, store_cb, QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_W,
                                             (void *)(uintptr_t)va);
        }
        for (int w = 0; w < nw; w++) {
            if (va == watch[w].va && (!watch[w].lib || watch[w].bound)) {
                qemu_plugin_register_vcpu_insn_exec_cb(insn, hit,
                    watch[w].set ? QEMU_PLUGIN_CB_RW_REGS : QEMU_PLUGIN_CB_R_REGS, GUINT_TO_POINTER(w));
            }
        }
    }
}

static void at_exit(void *p)
{
    fprintf(logf, "[DEBUG-fps1] exit\n");
    fclose(logf);
}

static int parse_reg(const char *s)
{
    if (!strncmp(s, "sp", 2)) {
        return 13;
    }
    return s[0] == 'r' ? atoi(s + 1) : -1;
}

static void parse_set(Watch *w, char *rest)
{
    w->set = 1;
    for (char *tok = strtok(rest, " \t\n"); tok && w->nops < MAXOPS; tok = strtok(NULL, " \t\n")) {
        Op *o = &w->ops[w->nops];
        if (!strncmp(tok, "max:", 4)) {
            w->maxapply = atol(tok + 4);
            continue;
        }
        if (!strncmp(tok, "if:", 3)) {
            o->kind = 3; o->reg = parse_reg(tok + 3);
            o->val = strtoul(strchr(tok, '=') + 1, NULL, 16);
        } else if (!strncmp(tok, "m:", 2) || !strncmp(tok, "m16:", 4)) {
            o->kind = tok[1] == ':' ? 1 : 2;
            char *p = strchr(tok, ':') + 1;
            o->reg = p[0] == '@' ? -2 : parse_reg(p);
            if (o->reg == -2) {
                o->off = strtoul(p + 1, NULL, 16);
                o->val = strtoul(strchr(p, '=') + 1, NULL, 16);
                w->nops++;
                continue;
            }
            char *plus = strchr(p, '+');
            o->off = plus ? strtoul(plus + 1, NULL, 16) : 0;
            o->val = strtoul(strchr(p, '=') + 1, NULL, 16);
        } else if (tok[0] == 'r' && strchr(tok, '=')) {
            o->kind = 0; o->reg = parse_reg(tok);
            o->val = strtoul(strchr(tok, '=') + 1, NULL, 16);
        } else {
            continue;
        }
        w->nops++;
    }
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    const char *path = "inject_trace.txt", *wpath = NULL;
    for (int i = 0; i < argc; i++) {
        if (g_str_has_prefix(argv[i], "log=")) {
            path = argv[i] + 4;
        } else if (g_str_has_prefix(argv[i], "base=")) {
            snprintf(basefile, sizeof(basefile), "%s", argv[i] + 5);
        } else if (g_str_has_prefix(argv[i], "watch=")) {
            wpath = argv[i] + 6;
        }
    }
    FILE *wf = wpath ? fopen(wpath, "r") : NULL;
    if (!wf) {
        return -1;
    }
    char line[512];
    while (fgets(line, sizeof(line), wf) && nw < 256) {
        char label[32], mr[8];
        unsigned long long va;
        int nwords = 0, used = 0;
        unsigned int off = 0;
        long maxhits = 0;
        unsigned long long a1, a2, a3, a4;
        if (sscanf(line, "WSTORE %llx %llx %llx %llx", &a1, &a2, &a3, &a4) == 4) {
            ws_lo = a1; ws_hi = a2; wc_lo = a3; wc_hi = a4; ws_on = 1;
            continue;
        }
        int islib = 0;
        unsigned int liboff = 0;
        char want[16] = "";
        char *lp = line;
        if (line[0] == 'L' && line[1] == ' ') {
            int u2 = 0;
            if (sscanf(line + 2, "%x %8s%n", &liboff, want, &u2) < 2) {
                continue;
            }
            islib = 1;
            static char buf2[512];
            snprintf(buf2, sizeof(buf2), "0 %s", line + 2 + u2);
            lp = buf2;
        }
        if (lp[0] == '#' || sscanf(lp, "%llx %7s%n", &va, mr, &used) < 2) {
            continue;
        }
        Watch *w = &watch[nw];
        memset(w, 0, sizeof(*w));
        w->va = va;
        if (islib) {
            w->lib = 1;
            w->liboff = liboff;
            w->va = (uint64_t)-1;
            for (int k = 0; k < 4; k++) {
                unsigned int x;
                sscanf(want + 2 * k, "%2x", &x);
                w->want[k] = x;
            }
        }
        if (!strcmp(mr, "SET")) {
            char *rest = lp + used;
            if (sscanf(rest, "%31s%n", label, &used) < 1) {
                continue;
            }
            snprintf(w->label, sizeof(w->label), "%s", label);
            parse_set(w, rest + used);
        } else {
            if (sscanf(lp, "%llx %31s %7s %d %x %ld", &va, label, mr, &nwords, &off, &maxhits) < 4) {
                continue;
            }
            snprintf(w->label, sizeof(w->label), "%s", label);
            w->memreg = !strcmp(mr, "sp") ? 13 : (mr[0] == 'r' ? atoi(mr + 1) : -1);
            w->nwords = nwords;
            w->off = off;
            w->maxhits = maxhits;
        }
        nw++;
    }
    fclose(wf);
    logf = fopen(path, "w");
    if (!logf) {
        return -1;
    }
    fprintf(logf, "[DEBUG-fps1] watches=%d\n", nw);
    for (int i = 0; i < nw; i++) {
        fprintf(logf, "[DEBUG-fps1] watch %llx %s set=%d nops=%d\n", (unsigned long long)watch[i].va,
                watch[i].label, watch[i].set, watch[i].nops);
    }
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
