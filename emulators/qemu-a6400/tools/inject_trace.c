/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * inject_trace: QEMU Plugin API v7 probe for sony-a6400 with emulator-only injection.
 * Debug instrumentation ([DEBUG-fps1] tag); never part of a mod. It answers "what does the next
 * stage do if this value were different?" without building a mod first.
 *
 *   -plugin ./libinject_trace.so,watch=/path/watch.txt,log=/path/trace.txt[,base=/path/libmpr.base]
 * watch.txt lines:
 *   <va> <label> <memreg: r0..r15|sp|lr|pc|-> <nwords 0..512> [<offset hex> <maxhits: then every 1000th>]
 *   <va> SET <label> <op> [<op> ...]     ops: rN=HEX   m:rN+OFF=HEX32   m16:rN+OFF=HEX16   m:@ADDR=HEX32
 *                                            if:rN=HEX (all ifs must hold)   max:N (apply N times)
 *        memory writes go through qemu_plugin_write_memory_vaddr: read-only pages are refused
 *        (logged with "!"), so write a writable copy (stack, heap) instead.
 *   L <lib off> <first 4 insn bytes hex> <rest of a watch or SET line without the va>
 *        bound to <base> + <lib off> once the file named by base= holds the library load base
 *        (read it from /proc/<pid>/maps in the guest: ASLR moves libmpr.so at every boot);
 *        code translated before that is not watched. The 4 bytes are checked against the translated
 *        instruction(s) at that address; on a mismatch the watch or SET is not attached and the log
 *        says "! want mismatch".
 *   Blank lines and lines starting with # are ignored. Any other line that does not follow this
 *   grammar (unknown op, register outside r0..r15/sp/lr/pc, missing "=", value not hex, dump length
 *   over 512 words, more than 12 ops) is reported on stderr with its line number and the plugin
 *   refuses to load.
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
    fprintf(logf, "[DEBUG-fps1] t=%.6f cpu=%u STORE pc=%08x addr=%08" PRIx64 " val=%" PRIx64 "\n",
            g_get_monotonic_time() / 1e6, vcpu, (uint32_t)(uintptr_t)udata, vaddr, val);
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
                ok = regs[vcpu][o->reg] && qemu_plugin_write_register(regs[vcpu][o->reg], b) > 0;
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

/* The L-line guard: the first 4 bytes at the bound address (one ARM or Thumb-32 instruction, or two
 * Thumb-16 ones within this block) must equal the bytes on the line. Returns the bytes compared and
 * sets *ok; fewer than 4 only when the block ends after a 2-byte instruction. */
static size_t want_check(struct qemu_plugin_tb *tb, size_t i, const uint8_t want[4], uint8_t got[4], int *ok)
{
    size_t n = 0, nins = qemu_plugin_tb_n_insns(tb);
    uint64_t va = qemu_plugin_insn_vaddr(qemu_plugin_tb_get_insn(tb, i));
    for (size_t j = i; j < nins && n < 4; j++) {
        struct qemu_plugin_insn *in = qemu_plugin_tb_get_insn(tb, j);
        if (qemu_plugin_insn_vaddr(in) != va + n) {
            break;
        }
        n += qemu_plugin_insn_data(in, got + n, 4 - n);
    }
    *ok = n > 0 && memcmp(got, want, n) == 0;
    return n;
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
            Watch *x = &watch[w];
            if (va != x->va || (x->lib && !x->bound)) {
                continue;
            }
            if (x->lib) {
                uint8_t got[4] = { 0 };
                int ok;
                size_t k = want_check(tb, i, x->want, got, &ok);
                if (!ok || k < 4) {
                    g_mutex_lock(&lock);
                    fprintf(logf, "[DEBUG-fps1] %s %s va=%08" PRIx64 " want=%02x%02x%02x%02x got=%02x%02x%02x%02x"
                            " (%zu bytes)%s\n", ok ? "note" : "! want mismatch", x->label, va,
                            x->want[0], x->want[1], x->want[2], x->want[3], got[0], got[1], got[2], got[3], k,
                            ok ? ": block ends, fewer than 4 bytes compared" : ": not attached");
                    fflush(logf);
                    g_mutex_unlock(&lock);
                }
                if (!ok) {
                    continue;
                }
            }
            qemu_plugin_register_vcpu_insn_exec_cb(insn, hit,
                x->set ? QEMU_PLUGIN_CB_RW_REGS : QEMU_PLUGIN_CB_R_REGS, GUINT_TO_POINTER(w));
        }
    }
}

static void at_exit(void *p)
{
    fprintf(logf, "[DEBUG-fps1] exit\n");
    fclose(logf);
}

/* ---- watch-file grammar: every line is validated; a malformed line refuses the whole file ---- */
#define MAXDUMP 512     /* words per dump: the formatted dump must fit hit()'s 8 KiB buffer */
#define MAXTOK 40

static char perr[160];

static int fail(const char *what, const char *tok)
{
    snprintf(perr, sizeof(perr), "%s%s%s", what, tok ? ": " : "", tok ? tok : "");
    return -1;
}

/* [s, end) must be a non-empty hex number (optional 0x) that fits in 32 bits (or in `max`) */
static int hex_span(const char *s, const char *end, uint32_t max, uint32_t *out)
{
    if (!end) {
        end = s + strlen(s);
    }
    if (end - s > 2 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    if (s >= end || end - s > 8) {
        return -1;
    }
    uint32_t v = 0;
    for (const char *p = s; p < end; p++) {
        int d = g_ascii_xdigit_value(*p);
        if (d < 0) {
            return -1;
        }
        v = v << 4 | (uint32_t)d;
    }
    if (v > max) {
        return -1;
    }
    *out = v;
    return 0;
}

static int dec_str(const char *s, long lo, long hi, long *out)
{
    char *e;
    if (!*s) {
        return -1;
    }
    long v = strtol(s, &e, 10);
    if (*e || v < lo || v > hi) {
        return -1;
    }
    *out = v;
    return 0;
}

/* r0..r15, sp, lr, pc in [s, end) -> index into regs[][16]; -1 if not a register */
static int parse_reg(const char *s, const char *end)
{
    size_t n = end - s;
    if (n == 2 && !strncmp(s, "sp", 2)) {
        return 13;
    }
    if (n == 2 && !strncmp(s, "lr", 2)) {
        return 14;
    }
    if (n == 2 && !strncmp(s, "pc", 2)) {
        return 15;
    }
    if (n < 2 || n > 3 || s[0] != 'r') {
        return -1;
    }
    int v = 0;
    for (size_t i = 1; i < n; i++) {
        if (!g_ascii_isdigit(s[i])) {
            return -1;
        }
        v = v * 10 + (s[i] - '0');
    }
    return v <= 15 ? v : -1;
}

static int parse_op(Watch *w, const char *tok)
{
    if (!strncmp(tok, "max:", 4)) {
        long v;
        if (dec_str(tok + 4, 1, 1000000000L, &v)) {
            return fail("bad max:N", tok);
        }
        w->maxapply = v;
        return 0;
    }
    if (w->nops >= MAXOPS) {
        return fail("more than 12 operations", tok);
    }
    Op o = { 0 };
    const char *eq = strchr(tok, '=');
    if (!eq) {
        return fail("operation without '='", tok);
    }
    if (!strncmp(tok, "if:", 3) || (tok[0] == 'r' || !strncmp(tok, "sp=", 3) || !strncmp(tok, "lr=", 3))) {
        const char *r = tok[0] == 'i' ? tok + 3 : tok;
        o.kind = tok[0] == 'i' ? 3 : 0;
        o.reg = parse_reg(r, eq);
        if (o.reg < 0) {
            return fail("bad register", tok);
        }
    } else if (!strncmp(tok, "m:", 2) || !strncmp(tok, "m16:", 4)) {
        o.kind = tok[1] == ':' ? 1 : 2;
        const char *p = strchr(tok, ':') + 1;
        if (p[0] == '@') {
            o.reg = -2;
            if (hex_span(p + 1, eq, 0xffffffffu, &o.off)) {
                return fail("bad absolute address", tok);
            }
        } else {
            const char *plus = memchr(p, '+', eq - p);
            o.reg = parse_reg(p, plus ? plus : eq);
            if (o.reg < 0) {
                return fail("bad base register", tok);
            }
            if (plus && hex_span(plus + 1, eq, 0xffffffffu, &o.off)) {
                return fail("bad offset", tok);
            }
        }
    } else {
        return fail("unknown operation", tok);
    }
    if (hex_span(eq + 1, NULL, o.kind == 2 ? 0xffffu : 0xffffffffu, &o.val)) {
        return fail("bad value", tok);
    }
    w->ops[w->nops++] = o;
    return 0;
}

/* tok[0] = va; then "SET <label> <op>..." or "<label> <memreg> <nwords> [<off> <maxhits>]" */
static int parse_watch(Watch *w, char **tok, int nt)
{
    uint32_t va;
    if (nt < 2 || hex_span(tok[0], NULL, 0xffffffffu, &va)) {
        return fail("bad address", nt ? tok[0] : NULL);
    }
    w->va = va;
    if (!strcmp(tok[1], "SET")) {
        if (nt < 4) {
            return fail("SET needs a label and at least one operation", NULL);
        }
        snprintf(w->label, sizeof(w->label), "%s", tok[2]);
        w->set = 1;
        for (int i = 3; i < nt; i++) {
            if (parse_op(w, tok[i])) {
                return -1;
            }
        }
        if (w->nops == 0) {
            return fail("SET without a register or memory operation", NULL);
        }
        return 0;
    }
    if (nt < 4 || nt > 6) {
        return fail("watch needs <label> <memreg> <nwords> [<off> <maxhits>]", NULL);
    }
    snprintf(w->label, sizeof(w->label), "%s", tok[1]);
    if (!strcmp(tok[2], "-")) {
        w->memreg = -1;
    } else if ((w->memreg = parse_reg(tok[2], tok[2] + strlen(tok[2]))) < 0) {
        return fail("bad dump register", tok[2]);
    }
    long v;
    if (dec_str(tok[3], 0, MAXDUMP, &v)) {
        return fail("dump length must be 0..512 words", tok[3]);
    }
    w->nwords = (int)v;
    if (nt > 4 && hex_span(tok[4], NULL, 0xffffffffu, &w->off)) {
        return fail("bad dump offset", tok[4]);
    }
    if (nt > 5) {
        if (dec_str(tok[5], 0, 1000000000L, &v)) {
            return fail("bad maxhits", tok[5]);
        }
        w->maxhits = v;
    }
    return 0;
}

/* one line of the watch file; 0 ok, 1 nothing to add (blank, comment, WSTORE), -1 error in perr */
static int parse_line(char *line, Watch *w)
{
    char *tok[MAXTOK];
    int nt = 0;
    for (char *t = strtok(line, " \t\r\n"); t; t = strtok(NULL, " \t\r\n")) {
        if (nt == MAXTOK) {
            return fail("too many fields", NULL);
        }
        tok[nt++] = t;
    }
    if (nt == 0 || tok[0][0] == '#') {
        return 1;
    }
    memset(w, 0, sizeof(*w));
    if (!strcmp(tok[0], "WSTORE")) {
        uint32_t a[4];
        if (nt != 5) {
            return fail("WSTORE needs <lo> <hi> <code_lo> <code_hi>", NULL);
        }
        for (int i = 0; i < 4; i++) {
            if (hex_span(tok[1 + i], NULL, 0xffffffffu, &a[i])) {
                return fail("bad WSTORE address", tok[1 + i]);
            }
        }
        ws_lo = a[0]; ws_hi = a[1]; wc_lo = a[2]; wc_hi = a[3]; ws_on = 1;
        return 1;
    }
    if (!strcmp(tok[0], "L")) {
        uint32_t want;
        if (nt < 4) {
            return fail("L needs <lib off> <first 4 insn bytes hex> and a watch or SET", NULL);
        }
        if (hex_span(tok[1], NULL, 0xffffffffu, &w->liboff)) {
            return fail("bad library offset", tok[1]);
        }
        if (strlen(tok[2]) != 8 || hex_span(tok[2], NULL, 0xffffffffu, &want)) {
            return fail("instruction bytes must be 8 hex digits", tok[2]);
        }
        tok[2] = (char *)"0";   /* the va slot of the watch or SET part */
        if (parse_watch(w, tok + 2, nt - 2)) {
            return -1;
        }
        w->lib = 1;
        w->va = (uint64_t)-1;
        for (int k = 0; k < 4; k++) {
            w->want[k] = (uint8_t)(want >> (24 - 8 * k));   /* bytes in file order */
        }
        return 0;
    }
    return parse_watch(w, tok, nt);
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
        fprintf(stderr, "inject_trace: cannot open watch file %s\n", wpath ? wpath : "(none: watch=)");
        return -1;
    }
    char line[512], copy[512];
    int lineno = 0;
    while (fgets(line, sizeof(line), wf)) {
        lineno++;
        if (!strchr(line, '\n') && !feof(wf)) {
            fprintf(stderr, "inject_trace: %s line %d: longer than %zu bytes\n", wpath, lineno, sizeof(line) - 2);
            fclose(wf);
            return -1;
        }
        snprintf(copy, sizeof(copy), "%s", line);
        copy[strcspn(copy, "\r\n")] = 0;
        if (nw == 256) {
            fprintf(stderr, "inject_trace: %s line %d: more than 256 watches\n", wpath, lineno);
            fclose(wf);
            return -1;
        }
        int rc = parse_line(line, &watch[nw]);
        if (rc < 0) {
            fprintf(stderr, "inject_trace: %s line %d: %s: \"%s\"; plugin not loaded\n", wpath, lineno, perr, copy);
            fclose(wf);
            return -1;
        }
        if (rc == 0) {
            nw++;
        }
    }
    fclose(wf);
    logf = fopen(path, "w");
    if (!logf) {
        fprintf(stderr, "inject_trace: cannot open log %s\n", path);
        return -1;
    }
    fprintf(logf, "[DEBUG-fps1] watches=%d\n", nw);
    for (int i = 0; i < nw; i++) {
        fprintf(logf, "[DEBUG-fps1] watch %llx %s set=%d nops=%d\n", (unsigned long long)watch[i].va,
                watch[i].label, watch[i].set, watch[i].nops);
    }
    fflush(logf);
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init, NULL);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans, NULL);
    qemu_plugin_register_atexit_cb(id, at_exit, NULL);
    return 0;
}
