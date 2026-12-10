/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * PROBE-ONLY QEMU plugin (API v7, QEMU 11.1) for the sony-a6700 co-simulation: fenced what-if forks
 * (prism-research RE pipeline review, Recommendation 4). At the Nth execution of a guest PC it
 * writes guest memory or one register ONCE, as given in a poke file, and logs every poke with pc,
 * old value, new value, icount and hit number. It CHANGES THE GUEST: a run that loads it is a
 * hypothesis test ("is forcing X sufficient for Y, and what blocks next?"), never a fidelity
 * result, never a hardware model, never a rung and never evidence of firmware behaviour.
 *
 * This is deliberately a different file from the log-only pc_gate_trace plugin, so the fence is
 * visible on the QEMU command line. Only `a6700_gate_run --probe-poke` loads it; that tool and this
 * plugin both refuse a run that is not a probe run:
 *   - run=<dir name> is required and must start with "probe-" or contain "-probe-";
 *   - out=<path> is required and must contain that run directory name;
 * otherwise qemu_plugin_install fails and QEMU does not start.
 *
 * Plugin arguments: pokes=<file> run=<run dir name> out=<path>
 * Poke file (one per line, '#' comment; a6700_gate_run writes it from the user's --probe-poke file):
 *   NAME abs VA hit=N mem=ADDR:LEN=HEX [ptr=4|8]
 *   NAME abs VA hit=N reg=REGNAME=HEXVALUE
 * VA: guest PC (hex; Thumb bit dropped). hit=N: act at the Nth execution of VA (1-based), once.
 * ADDR: 0xVA | REG[+-OFF], optionally followed by pointer steps @[+-]OFF: each step loads a
 * pointer of ptr= bytes (required with @) at the current address and adds OFF, e.g.
 *   mem=r4+0x4@+0x30:4=00000000 ptr=4      writes 4 zero bytes at [[r4+4]+0x30]
 * HEX is the little-endian byte string written (LEN bytes, 1..64).
 * Register writes go through qemu_plugin_write_register. The CP's AArch32 view (r0..r15,
 * patch_gdb_aa32_view.py) is read-only, so a reg= poke there would log ok=0; a6700_probe_poke refuses
 * side=cp reg= when it parses the poke file (use mem= pokes).
 *
 * Output (flushed at each line):
 *   PROBE run=<name> pokes=<n> stamp=A6700-PROBE-RUN
 *   POKE name=<n> at=0x<va> hit=<N> vcpu=<c> pc=0x<pc> icount=<ic> kind=mem addr=0x<a> len=<L>
 *        old=<hex|unreadable> new=<hex> readback=<hex|unreadable> ok=<0|1> [reason=<r>]
 *   POKE name=<n> ... kind=reg reg=<r> old=0x<v|unreadable> new=0x<v> readback=0x<v> ok=<0|1> [reason=<r>]
 *   POKEEXIT applied=<k> pokes=<n> total_icount=<N>
 */
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <qemu-plugin.h>

#include "a6700-plugin-compat.h"

#if QEMU_PLUGIN_VERSION < 7
#error "probe_poke needs the plugin write calls (plugin API 7, QEMU 11.1); not built for this tree"
#endif

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAX_POKES 32
#define MAX_LEN 64
#define MAX_STEPS 4

typedef struct Poke {
    char name[48];
    uint64_t va;
    uint64_t hit_at, hits;
    int done;
    bool is_reg;
    /* mem */
    bool base_reg;
    char base_name[12];
    struct qemu_plugin_register *base_h;
    uint64_t base_va;
    int64_t base_off;
    int n_steps;
    int64_t step_off[MAX_STEPS];
    unsigned ptr;
    uint8_t data[MAX_LEN];
    unsigned len;
    /* reg */
    char reg_name[12];
    struct qemu_plugin_register *reg_h;
    uint64_t reg_val;
} Poke;

static FILE *out;
static Poke pokes[MAX_POKES];
static int n_pokes;
static int applied;
static qemu_plugin_u64 icount;
static char run_name[128];

static uint64_t cur_icount(void)
{
    return qemu_plugin_u64_sum(icount);
}

static bool read_reg(struct qemu_plugin_register *h, uint64_t *v, unsigned *size)
{
    GByteArray *b = g_byte_array_new();
    bool ok = h && A6700_READ_REG_OK(h, b);
    *v = 0;
    if (size) *size = ok ? b->len : 0;
    if (ok) {
        for (guint i = 0; i < b->len && i < 8; i++) {
            *v |= (uint64_t)b->data[i] << (8 * i);
        }
    }
    g_byte_array_free(b, TRUE);
    return ok;
}

static bool read_mem(uint64_t addr, unsigned len, uint8_t *dst)
{
    GByteArray *m = g_byte_array_new();
    bool ok = qemu_plugin_read_memory_vaddr(addr, m, len) && m->len >= len;
    if (ok) memcpy(dst, m->data, len);
    g_byte_array_free(m, TRUE);
    return ok;
}

static void put_hex(const uint8_t *p, unsigned len, bool ok)
{
    if (!ok) {
        fprintf(out, "unreadable");
        return;
    }
    for (unsigned i = 0; i < len; i++) fprintf(out, "%02x", p[i]);
}

static void vcpu_init_cb A6700_VCPU_CB_PARAMS(vcpu_index)
{
    static bool resolved;
    if (resolved) return;
    GArray *d = qemu_plugin_get_registers();
    if (!d) return;
    for (guint i = 0; i < d->len; i++) {
        qemu_plugin_reg_descriptor *rd = &g_array_index(d, qemu_plugin_reg_descriptor, i);
        for (int k = 0; k < n_pokes; k++) {
            if (pokes[k].base_reg && !strcmp(rd->name, pokes[k].base_name)) pokes[k].base_h = rd->handle;
            if (pokes[k].is_reg && !strcmp(rd->name, pokes[k].reg_name)) pokes[k].reg_h = rd->handle;
        }
    }
    g_array_free(d, TRUE);
    resolved = true;
}

static void apply_mem(Poke *p)
{
    uint64_t addr;
    const char *why = NULL;
    if (p->base_reg) {
        if (!read_reg(p->base_h, &addr, NULL)) why = "base-register-unreadable";
    } else {
        addr = p->base_va;
    }
    if (!why) addr += (uint64_t)p->base_off;
    for (int s = 0; !why && s < p->n_steps; s++) {
        uint8_t b[8] = {0};
        if (!read_mem(addr, p->ptr, b)) {
            why = "pointer-unreadable";
            break;
        }
        uint64_t v = 0;
        for (unsigned i = 0; i < p->ptr; i++) v |= (uint64_t)b[i] << (8 * i);
        fprintf(out, "POKESTEP name=%s step=%d at=0x%" PRIx64 " ptr=0x%" PRIx64 "\n", p->name, s, addr, v);
        addr = v + (uint64_t)p->step_off[s];
    }
    uint8_t old[MAX_LEN], back[MAX_LEN];
    bool old_ok = false, ok = false, back_ok = false;
    if (!why) {
        old_ok = read_mem(addr, p->len, old);
        GByteArray *w = g_byte_array_new();
        g_byte_array_append(w, p->data, p->len);
        ok = qemu_plugin_write_memory_vaddr(addr, w);
        g_byte_array_free(w, TRUE);
        if (!ok) why = "write-refused";
        back_ok = read_mem(addr, p->len, back);
        if (ok && (!back_ok || memcmp(back, p->data, p->len))) {
            ok = false;
            why = "readback-differs";
        }
        fprintf(out, " kind=mem addr=0x%" PRIx64 " len=%u old=", addr, p->len);
    } else {
        fprintf(out, " kind=mem addr=- len=%u old=", p->len);
    }
    put_hex(old, p->len, old_ok);
    fprintf(out, " new=");
    put_hex(p->data, p->len, true);
    fprintf(out, " readback=");
    put_hex(back, p->len, back_ok);
    fprintf(out, " ok=%d", ok);
    if (why) fprintf(out, " reason=%s", why);
    applied += ok;
}

static void apply_reg(Poke *p)
{
    uint64_t old = 0, back = 0;
    unsigned size = 0;
    const char *why = NULL;
    bool old_ok = read_reg(p->reg_h, &old, &size);
    bool ok = false;
    if (!p->reg_h) {
        why = "unknown-register";
    } else if (!old_ok || !size) {
        why = "register-unreadable";
    } else {
        GByteArray *w = g_byte_array_new();
        for (unsigned i = 0; i < size; i++) {
            uint8_t b = i < 8 ? (uint8_t)(p->reg_val >> (8 * i)) : 0;
            g_byte_array_append(w, &b, 1);
        }
        ok = qemu_plugin_write_register(p->reg_h, w);
        g_byte_array_free(w, TRUE);
        if (!ok) why = "write-refused";
        else if (!read_reg(p->reg_h, &back, NULL) || back != p->reg_val) {
            ok = false;
            why = "readback-differs";
        }
    }
    fprintf(out, " kind=reg reg=%s old=", p->reg_name);
    if (old_ok) fprintf(out, "0x%" PRIx64, old); else fprintf(out, "unreadable");
    fprintf(out, " new=0x%" PRIx64 " readback=0x%" PRIx64 " ok=%d", p->reg_val, back, ok);
    if (why) fprintf(out, " reason=%s", why);
    applied += ok;
}

static void cb_site(unsigned int cpu, void *udata)
{
    Poke *p = &pokes[(intptr_t)udata];
    uint64_t h = __atomic_add_fetch(&p->hits, 1, __ATOMIC_ACQ_REL);
    if (h != p->hit_at || __atomic_exchange_n(&p->done, 1, __ATOMIC_ACQ_REL)) {
        return;
    }
    fprintf(out, "POKE name=%s at=0x%" PRIx64 " hit=%" PRIu64 " vcpu=%u pc=0x%" PRIx64
            " icount=%" PRIu64, p->name, p->va, h, cpu, p->va, cur_icount());
    if (p->is_reg) apply_reg(p); else apply_mem(p);
    fprintf(out, "\n");
    fflush(out);
}

static void tb_trans A6700_TB_CB_PARAMS(tb)
{
    qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(tb, QEMU_PLUGIN_INLINE_ADD_U64, icount,
                                                      qemu_plugin_tb_n_insns(tb));
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t va = qemu_plugin_insn_vaddr(insn);
        for (int k = 0; k < n_pokes; k++) {
            if (va == (pokes[k].va & ~1ULL)) {
                qemu_plugin_register_vcpu_insn_exec_cb(
                    insn, cb_site, pokes[k].is_reg ? QEMU_PLUGIN_CB_RW_REGS : QEMU_PLUGIN_CB_R_REGS,
                    (void *)(intptr_t)k);
            }
        }
    }
}

static void plugin_exit A6700_EXIT_CB_PARAMS(p)
{
    fprintf(out, "POKEEXIT applied=%d pokes=%d total_icount=%" PRIu64 "\n", applied, n_pokes,
            cur_icount());
    fflush(out);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool parse_i64(const char *s, const char **end, int64_t *v)
{
    char *e;
    *v = strtoll(s, &e, 0);
    *end = e;
    return e != s;
}

/* ADDR:LEN=HEX with ADDR = 0xVA | REG[+-OFF] then @[+-]OFF steps */
static bool parse_mem(Poke *p, const char *spec)
{
    const char *s = spec, *e;
    if (!strncmp(s, "0x", 2) || !strncmp(s, "0X", 2)) {
        char *ee;
        p->base_va = strtoull(s, &ee, 16);
        s = ee;
    } else {
        size_t n = strcspn(s, "+-@:");
        if (!n || n >= sizeof p->base_name) return false;
        memcpy(p->base_name, s, n);
        p->base_reg = true;
        s += n;
    }
    if (*s == '+' || *s == '-') {
        if (!parse_i64(s, &e, &p->base_off)) return false;
        s = e;
    }
    while (*s == '@') {
        if (p->n_steps >= MAX_STEPS) return false;
        s++;
        int64_t off = 0;
        if (*s == '+' || *s == '-') {
            if (!parse_i64(s, &e, &off)) return false;
            s = e;
        }
        p->step_off[p->n_steps++] = off;
    }
    if (*s++ != ':') return false;
    char *ee;
    long len = strtol(s, &ee, 0);
    if (len < 1 || len > MAX_LEN || *ee != '=') return false;
    p->len = (unsigned)len;
    s = ee + 1;
    if (strlen(s) != 2 * p->len) return false;
    for (unsigned i = 0; i < p->len; i++) {
        int hi = hexval(s[2 * i]), lo = hexval(s[2 * i + 1]);
        if (hi < 0 || lo < 0) return false;
        p->data[i] = (uint8_t)(hi << 4 | lo);
    }
    return true;
}

static int load_pokes(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[512];
    if (!f) {
        fprintf(stderr, "probe_poke: cannot open pokes file %s\n", path);
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char *tok[8];
        int nt = 0;
        char *sp = NULL;
        for (char *t = strtok_r(line, " \t\r\n", &sp); t; t = strtok_r(NULL, " \t\r\n", &sp)) {
            if (nt == 8) goto bad;
            tok[nt++] = t;
        }
        if (!nt) continue;
        if (nt < 5 || n_pokes >= MAX_POKES || strcmp(tok[1], "abs")) goto bad;
        Poke *p = &pokes[n_pokes];
        memset(p, 0, sizeof *p);
        snprintf(p->name, sizeof p->name, "%s", tok[0]);
        p->va = strtoull(tok[2], NULL, 16);
        const char *mem = NULL;
        for (int i = 3; i < nt; i++) {
            if (!strncmp(tok[i], "hit=", 4)) {
                p->hit_at = strtoull(tok[i] + 4, NULL, 0);
            } else if (!strncmp(tok[i], "ptr=", 4)) {
                p->ptr = (unsigned)strtoul(tok[i] + 4, NULL, 0);
            } else if (!strncmp(tok[i], "mem=", 4)) {
                mem = tok[i] + 4;
            } else if (!strncmp(tok[i], "reg=", 4)) {
                char *eq = strchr(tok[i] + 4, '=');
                if (!eq || eq == tok[i] + 4 || (size_t)(eq - tok[i] - 4) >= sizeof p->reg_name) goto bad;
                memcpy(p->reg_name, tok[i] + 4, eq - tok[i] - 4);
                char *ee;
                p->reg_val = strtoull(eq + 1, &ee, 16);
                if (*ee || ee == eq + 1) goto bad;
                p->is_reg = true;
            } else {
                goto bad;
            }
        }
        if (!p->hit_at || (mem != NULL) == p->is_reg) goto bad;
        if (p->is_reg && (!strcmp(p->reg_name, "pc") || !strcmp(p->reg_name, "r15"))) goto bad;
        if (mem && !parse_mem(p, mem)) goto bad;
        if (p->n_steps && p->ptr != 4 && p->ptr != 8) goto bad;
        n_pokes++;
    }
    fclose(f);
    return n_pokes ? 0 : -1;
bad:
    fprintf(stderr, "probe_poke: bad poke line in %s\n", path);
    fclose(f);
    return -1;
}

static bool probe_name_ok(const char *name)
{
    return !strncmp(name, "probe-", 6) || strstr(name, "-probe-") != NULL;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    const char *pokes_path = NULL, *out_path = NULL;
    for (int i = 0; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) {
            fprintf(stderr, "probe_poke: bad arg %s\n", argv[i]);
            return -1;
        }
        *eq = 0;
        const char *k = argv[i], *v = eq + 1;
        if (!strcmp(k, "pokes")) pokes_path = v;
        else if (!strcmp(k, "out")) out_path = v;
        else if (!strcmp(k, "run")) snprintf(run_name, sizeof run_name, "%s", v);
        else {
            fprintf(stderr, "probe_poke: unknown arg %s\n", k);
            return -1;
        }
    }
    /* Fence: never on a non-probe run. */
    if (!run_name[0] || strchr(run_name, '/') || !probe_name_ok(run_name)) {
        fprintf(stderr, "probe_poke: FENCE: run=<name> must start with probe- or contain -probe- "
                "(probe runs only; see a6700_gate_run --probe-poke)\n");
        return -1;
    }
    if (!out_path || !strstr(out_path, run_name)) {
        fprintf(stderr, "probe_poke: FENCE: out=<path> is required and must lie in the probe run %s\n",
                run_name);
        return -1;
    }
    if (!pokes_path || load_pokes(pokes_path)) {
        fprintf(stderr, "probe_poke: pokes=<file> required with 1..%d valid pokes\n", MAX_POKES);
        return -1;
    }
    out = fopen(out_path, "w");
    if (!out) return -1;
    fprintf(out, "PROBE run=%s pokes=%d stamp=A6700-PROBE-RUN\n", run_name, n_pokes);
    fflush(out);
    icount = qemu_plugin_scoreboard_u64(qemu_plugin_scoreboard_new(sizeof(uint64_t)));
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init_cb A6700_REG_UDATA);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans A6700_REG_UDATA);
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
    return 0;
}
