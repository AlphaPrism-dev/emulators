/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Log-only QEMU plugin (API v4, QEMU 10.0) for the AP side of the sony-a6700 machine: records, for
 * a list of guest PCs ("gates"), the first hit, the hit count, the first/last executed-instruction
 * count, the first/last hit sequence number and the vCPU of the first hit. Pure instrumentation:
 * it never writes guest memory or registers, never sleeps and never changes timing (-icount sees
 * the same guest). Output only goes to the file given by out=.
 *
 * Plugin arguments (key=value, as in -plugin FILE,key=value,...):
 *   gates=<file>   gate list (required), one gate per line, '#' starts a comment:
 *                    NAME abs VA                  exact guest virtual address (hex), no check
 *                    NAME rel ELFVA SIGHEX        module-relative gate: ELFVA is the offset in
 *                                                 the shared object (Ghidra address minus the
 *                                                 Ghidra image offset, e.g. appFw: ELF VA =
 *                                                 Ghidra - 0x100000); SIGHEX is the file
 *                                                 bytes at ELFVA (8..32 bytes, hex, no spaces)
 *                  A rel gate may name its module: mod=NAME (rootfs file name, F-088; checked
 *                  against the rootfs by a6700_gate_run before launch). HIT and GATE lines of such a
 *                  gate end with " mod=NAME"; gates without it log byte-identical lines.
 *                  Any gate line may end with the optional token stop=target or stop=fault
 *                  (default: none, log only). On the FIRST verified hit of such a gate the plugin
 *                  reports a run-control event (below). Gate lines without it behave as before.
 *                  Gates work for AArch32 (Thumb or ARM) and AArch64 code alike: abs compares the
 *                  instruction address QEMU reports (Thumb bit not included, so use an even VA; an
 *                  odd abs VA is rounded down). CP gate names from the records: abort stub
 *                  0x1282f0 and fault store 0x0044C536 (E9397), exception halt loop 0x62556C
 *                  (E9368), e.g.
 *                    cp_abort_stub     abs 1282f0 stop=fault
 *                    cp_fault_store    abs 44c536 stop=fault
 *                    cp_halt_loop      abs 62556c stop=fault
 *                    ap_open_screen_i  rel 1a2b3c <sig> stop=target
 *                  Optional dump suffixes on any gate line (after the signature and stop=, any order):
 *                    regs=x0,x1,x2     log these vCPU registers at every hit (AArch64 names as the
 *                                      gdb register list gives them: x0..x30, sp, pc, ...; the value
 *                                      is the little-endian register content, up to 16 bytes)
 *                    deref=x0+0x18:8   read LEN (1..64) bytes at guest VA <reg>+OFF (hex or decimal
 *                                      offset, optional) with qemu_plugin_read_memory_vaddr
 *                    deref=rel:0x138bf6e8:8  read LEN bytes at <module base>+<ELF VA> (rel gates only;
 *                                      base = pc - gate ELF VA, as in the HIT line)
 *                    deref2=+0x0:8     follow the first 8 bytes of the deref result as a pointer
 *                                      once more: read LEN bytes at <that pointer>+OFF
 *                  A gate with a suffix logs HIT/REGS/DEREF/DEREF2 lines for each of its first 64
 *                  hits (then the usual 10^k rule); a gate without a suffix is byte-identical.
 *                  E9419 suffixes (a gate without them is byte-identical):
 *                    tkey          log "TKEY name hit vcpu sp=.. <tpidr*>=.." per dumped hit: sp
 *                                  plus every register the API lists with "tpidr" in its name
 *                    skip=N        dump only the armed hits after the first N
 *                    after=GATE    armed only once the named other gate has hit
 *                    max=N         dump at most N hits (default 64)
 *                  Plugin argument reglist=on logs one REGLIST line with every register name the
 *                  API offers.
 *                  AArch32 vCPUs (the ILCE-6700 CP, E9517): QEMU's aarch64-core registers (x0..x30,
 *                  sp, pc, cpsr) are stale while an AArch64-capable vCPU runs in AArch32 state
 *                  (E9516: every CP gate logged x0=0x108000). Use regs=r0,..,r15,aa32_cpsr and
 *                  deref=r4+0x8:12 there; those names come from patch_gdb_aa32_view.py (QEMU
 *                  feature org.qemu.a6700.aarch32-view, r13/r14 = SP/LR of the current mode) and
 *                  read "unreadable" on a QEMU without the patch and in AArch64 state (fail
 *                  closed). With the patch, an aarch64-core name read while the vCPU is in AArch32
 *                  state logs "<name>=stale(aa32)" instead of a value.
 *                  M-profile vCPUs (Darwin, Cortex-M3): regs= and deref= take r0..r12, sp, lr, pc, xpsr
 *                  (and msp, psp, primask, control, basepri, faultmask); they need no AArch32 view.
 *                  PC-only gates work on every machine.
 *   out=<path>     output file (default stderr)
 *   icount=on|off  count executed instructions per vCPU with one inline add per translation
 *                  block (default on); counts are exact at TB start, so a hit is accurate to
 *                  within one TB (about 10 instructions). Under -icount shift=1 the guest
 *                  virtual clock is about 2 ns per instruction (all vCPUs summed).
 *
 * Module base handling (rel gates). A user-space shared object such as appFw.so is loaded at a
 * per-run base (ASLR), so no absolute VA can be given. The shared object base is page aligned,
 * hence the low 12 bits of the load address equal those of ELFVA. At translation time an
 * instruction is a candidate only if (pc & 0xfff) == (ELFVA & 0xfff) and its first 4 bytes equal
 * the first 4 signature bytes (selective: a few candidates per million instructions). At execution
 * time the full signature is read with qemu_plugin_read_memory_vaddr and compared; only a verified
 * match counts as a hit, and base = pc - ELFVA is logged. A candidate that fails the signature is
 * counted in sig_miss and never as a hit. Several different bases for one gate are reported
 * (base_changes), because the same file is mapped once per process that loads it. Gate bytes
 * must come from the exact loaded file (record its SHA-256 next to the gate list); the
 * hit tests use only the signature, which is an identity check, not a proof of the base.
 *
 * Run-control event (stop=target|fault gates, RUN_TERMINATION_PLAN 3.2). With the patched QEMU
 * (emulators/qemu-a6700/patch_plugin_runctl.py) the plugin calls
 *   qemu_plugin_runctl_event(name, kind, icount, pc, tail_insns)   kind: 1 target, 2 fault
 * which the machine receives in the vCPU thread; the stop lands at the next TB boundary and is
 * not part of the result. The machine derives the event's instruction count itself (its own
 * TB-granular count minus tail_insns = the instructions of this TB after the gate); the plugin's
 * own icount= counter is reported as plugin_icount. Caveat [O]: under QEMU -icount the plugin
 * counter drifts up by one TB length for every TB that did its first MMIO access (QEMU
 * re-executes it as a shorter TB, cpu_io_recompile, and corrects only its own counter); without
 * -icount it is exact up to aborted TBs. Option B has no machine, so its EVENT icount carries
 * that drift under -icount. Availability is detected at
 * load time with dlsym, so one plugin binary works with patched and unpatched QEMU. Without the
 * symbol (option B) the plugin writes the EVENT line, the GATE/EXIT tables, flushes and calls
 * exit(code) like contrib/plugins/stoptrigger.c: target -> 0, fault -> 20. Only the first
 * verified hit of each such gate acts; later hits are logged only.
 *
 * Output lines (first hit and every 10^k-th hit are printed at once and flushed, so a run that is
 * killed still leaves them; the full table is printed at exit):
 *   HIT name=<n> hits=<k> seq=<s> vcpu=<c> pc=0x<..> base=0x<..|-> icount=<N|-> wall_ns=<ns>
 *   GATE name=<n> kind=<abs|rel> va=0x<..> hits=<k> first_vcpu=<c> first_pc=0x<..>
 *        first_base=0x<..|-> last_base=0x<..|-> base_changes=<m> first_icount=<N|-> last_icount=<N|->
 *        first_seq=<s> last_seq=<s> sig_miss=<k>
 *   REGS name=<n> hit=<k> <reg>=0x<..> ...                        (only gates with regs=)
 *   DEREF name=<n> hit=<k> addr=0x<..> len=<L> data=<hex bytes|unreadable>   (only gates with deref=)
 *   DEREF2 name=<n> hit=<k> addr=0x<..> len=<L> data=<hex bytes|unreadable>  (only gates with deref2=)
 *   EVENT name=<n> kind=<target|fault> icount=<N|-> vcpu=<c> pc=0x<..> via=<runctl|exit>
 *   EXIT total_icount=<N|-> gates=<n> reached=<m>
 */
#include <dlfcn.h>
#include <glib.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <qemu-plugin.h>

#include "a6700-plugin-compat.h"

QEMU_PLUGIN_EXPORT int qemu_plugin_version = QEMU_PLUGIN_VERSION;

#define MAX_GATES 1024   /* M6c: call-site sweeps (translation-time linear scan only) */
#define MAX_SIG 32
#define MAX_REGS 8
#define MAX_DUMP 64
#define DUMP_HITS 64

typedef struct Gate {
    char name[48];
    bool rel;
    uint64_t va;
    uint8_t sig[MAX_SIG];
    unsigned sig_len;
    uint64_t hits, sig_miss;
    int first_vcpu;
    uint64_t first_pc, first_base, last_base, base_changes;
    uint64_t first_icount, last_icount, first_seq, last_seq;
    int stop_kind;      /* 0 log only, 1 target, 2 fault (runctl kinds) */
    int stop_done;      /* set once by the first verified hit */
    /* optional dump suffix (regs=, deref=, deref2=) */
    int n_regs;
    char reg_name[MAX_REGS][12];
    struct qemu_plugin_register *reg_handle[MAX_REGS];
    bool has_deref, has_deref2;
    bool deref_rel;          /* deref=rel:<ELFVA>:LEN: absolute module-relative address */
    uint64_t deref_va;
    char deref_reg[12];
    struct qemu_plugin_register *deref_handle;
    int64_t deref_off, deref2_off;
    unsigned deref_len, deref2_len;
    /* E9419 window/thread-key suffixes (all optional; absent = old behavior byte for byte) */
    bool tkey;               /* tkey: log sp + thread-pointer registers per dumped hit */
    uint64_t skip;           /* skip=N: dump only after N armed hits */
    uint64_t max_dump;       /* max=N: dump at most N hits (default DUMP_HITS) */
    bool windowed;           /* skip=, after= or max= given */
    char after_name[48];     /* after=GATE: armed once that gate has hit */
    int after_gate;          /* resolved index, -1 none */
    uint64_t armed_hits;     /* hits seen while armed */
    uint64_t dumped;         /* dumps done */
    char mod[48];            /* mod=NAME (F-088), "" none */
} Gate;

/* a6700_gate_run passes mod= through only to builds that carry this marker (older builds refuse it). */
__attribute__((used)) static const char mod_key_marker[] = "a6700-pc-gate-mod-key-v1";

#define MAX_TKEY 6

static bool gate_dumps(const Gate *g)
{
    return g->n_regs || g->has_deref || g->tkey;
}

typedef void (*runctl_event_fn)(const char *name, int kind, uint64_t icount, uint64_t pc,
                                unsigned tail_insns);
static runctl_event_fn runctl_event;
static void plugin_exit A6700_EXIT_CB_PARAMS(p);

static FILE *out;
static Gate gates[MAX_GATES];
static int n_gates;
static bool want_icount = true;
static qemu_plugin_u64 icount;
static uint64_t seq;
static struct timespec t0;

/*
 * P-003 item 5: the log is block-buffered (OUT_BUF bytes) and flushed at most every
 * FLUSH_EVERY_NS of wall time from the hit path, at every EVENT (stop) line and at exit, instead of
 * one fflush per printed hit (+11 % gated run time).  The bytes written are unchanged; only a reader
 * tailing the file live sees them up to FLUSH_EVERY_NS later.
 */
#define OUT_BUF (1u << 20)
#define FLUSH_EVERY_NS 1000000000ull
static uint64_t last_flush_ns;
static uint64_t wall_ns(void);

static void flush_maybe(void)
{
    uint64_t now = wall_ns();
    if (now - last_flush_ns >= FLUSH_EVERY_NS) {
        fflush(out);
        last_flush_ns = now;
    }
}

static uint64_t wall_ns(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)(t.tv_sec - t0.tv_sec) * 1000000000ULL + (t.tv_nsec - t0.tv_nsec);
}

static uint64_t cur_icount(void)
{
    return want_icount ? qemu_plugin_u64_sum(icount) : UINT64_MAX;
}

static void fmt_hex(char *buf, size_t n, uint64_t v, bool valid)
{
    if (valid) {
        snprintf(buf, n, "0x%" PRIx64, v);
    } else {
        snprintf(buf, n, "-");
    }
}

static void fmt_dec(char *buf, size_t n, uint64_t v)
{
    if (v == UINT64_MAX) {
        snprintf(buf, n, "-");
    } else {
        snprintf(buf, n, "%" PRIu64, v);
    }
}

/* The per-instruction callback carries the instruction address and the gate index. */
typedef struct Site {
    int gate;
    uint64_t pc;
    unsigned tail;      /* instructions of the TB after this one (n_insns - 1 - index) */
} Site;


/* Register handles are the same descriptors for every vCPU of the machine; resolve once. */
static bool regs_resolved;
static bool want_reglist;
/* thread key registers: sp plus every register whose name contains "tpidr" (any case) */
static struct qemu_plugin_register *tkey_sp;
static struct qemu_plugin_register *tkey_h[MAX_TKEY];
static char tkey_name[MAX_TKEY][24];
static int n_tkey;
/* patch_gdb_aa32_view.py: readable only while the vCPU is in AArch32 state (E9517) */
static struct qemu_plugin_register *aa32_cpsr_h;

static bool vcpu_in_aa32(void)
{
    GByteArray *b = g_byte_array_new();
    bool ok = aa32_cpsr_h && A6700_READ_REG_OK(aa32_cpsr_h, b);
    g_byte_array_free(b, TRUE);
    return ok;
}

/* aarch64-core register names: stale in AArch32 state (QEMU syncs xregs only on AArch64 entry) */
static bool aa64_core_name(const char *n)
{
    return (n[0] == 'x' && n[1] >= '0' && n[1] <= '9') || !strcmp(n, "sp") || !strcmp(n, "pc") ||
           !strcmp(n, "cpsr");
}

static void vcpu_init_cb A6700_VCPU_CB_PARAMS(vcpu_index)
{
    if (regs_resolved) {
        return;
    }
    GArray *d = qemu_plugin_get_registers();
    if (!d) {
        return;
    }
    if (want_reglist) {
        fprintf(out, "REGLIST n=%u names=", d->len);
        for (guint i = 0; i < d->len; i++) {
            fprintf(out, "%s%s", i ? "," : "",
                    g_array_index(d, qemu_plugin_reg_descriptor, i).name);
        }
        fprintf(out, "\n");
        fflush(out);
    }
    for (guint i = 0; i < d->len; i++) {
        qemu_plugin_reg_descriptor *rd = &g_array_index(d, qemu_plugin_reg_descriptor, i);
        if (!strcmp(rd->name, "sp")) {
            tkey_sp = rd->handle;
        } else if (!strcmp(rd->name, "aa32_cpsr")) {
            aa32_cpsr_h = rd->handle;
        } else if (rd->name && (strcasestr(rd->name, "tpidr")) && n_tkey < MAX_TKEY) {
            tkey_h[n_tkey] = rd->handle;
            snprintf(tkey_name[n_tkey++], sizeof tkey_name[0], "%s", rd->name);
        }
    }
    for (int k = 0; k < n_gates; k++) {
        Gate *g = &gates[k];
        for (guint i = 0; i < d->len; i++) {
            qemu_plugin_reg_descriptor *rd = &g_array_index(d, qemu_plugin_reg_descriptor, i);
            for (int r = 0; r < g->n_regs; r++) {
                if (!strcmp(rd->name, g->reg_name[r])) {
                    g->reg_handle[r] = rd->handle;
                }
            }
            if (g->has_deref && !strcmp(rd->name, g->deref_reg)) {
                g->deref_handle = rd->handle;
            }
        }
    }
    g_array_free(d, TRUE);
    regs_resolved = true;
}

static bool read_reg_u64(struct qemu_plugin_register *h, uint64_t *v)
{
    GByteArray *b = g_byte_array_new();
    bool ok = h && A6700_READ_REG_OK(h, b);
    *v = 0;
    if (ok) {
        for (guint i = 0; i < b->len && i < 8; i++) {
            *v |= (uint64_t)b->data[i] << (8 * i);
        }
    }
    g_byte_array_free(b, TRUE);
    return ok;
}

static bool read_guest(uint64_t addr, unsigned len, const char *tag, const char *name,
                       uint64_t hit, uint64_t *first8)
{
    GByteArray *m = g_byte_array_new();
    bool ok = qemu_plugin_read_memory_vaddr(addr, m, len) && m->len >= len;
    fprintf(out, "%s name=%s hit=%" PRIu64 " addr=0x%" PRIx64 " len=%u data=", tag, name, hit,
            addr, len);
    *first8 = 0;
    if (ok) {
        for (unsigned i = 0; i < len; i++) {
            fprintf(out, "%02x", m->data[i]);
            if (i < 8) {
                *first8 |= (uint64_t)m->data[i] << (8 * i);
            }
        }
    } else {
        fprintf(out, "unreadable");
    }
    fprintf(out, "\n");
    g_byte_array_free(m, TRUE);
    return ok;
}

static void dump_gate(Gate *g, uint64_t hit, uint64_t modbase, unsigned cpu)
{
    bool aa32 = vcpu_in_aa32();
    if (g->tkey) {
        uint64_t v;
        fprintf(out, "TKEY name=%s hit=%" PRIu64 " vcpu=%u", g->name, hit, cpu);
        if (aa32) {
            fprintf(out, " sp=stale(aa32)");
        } else if (read_reg_u64(tkey_sp, &v)) {
            fprintf(out, " sp=0x%" PRIx64, v);
        } else {
            fprintf(out, " sp=unreadable");
        }
        for (int r = 0; r < n_tkey; r++) {
            if (read_reg_u64(tkey_h[r], &v)) {
                fprintf(out, " %s=0x%" PRIx64, tkey_name[r], v);
            } else {
                fprintf(out, " %s=unreadable", tkey_name[r]);
            }
        }
        fprintf(out, "\n");
    }
    if (g->n_regs) {
        fprintf(out, "REGS name=%s hit=%" PRIu64, g->name, hit);
        for (int r = 0; r < g->n_regs; r++) {
            uint64_t v;
            if (aa32 && aa64_core_name(g->reg_name[r])) {
                fprintf(out, " %s=stale(aa32)", g->reg_name[r]);
            } else if (read_reg_u64(g->reg_handle[r], &v)) {
                fprintf(out, " %s=0x%" PRIx64, g->reg_name[r], v);
            } else {
                fprintf(out, " %s=unreadable", g->reg_name[r]);
            }
        }
        fprintf(out, "\n");
    }
    if (g->has_deref) {
        uint64_t base, first8;
        if (g->deref_rel) {
            base = modbase + g->deref_va;
            if (!g->rel) {
                fprintf(out, "DEREF name=%s hit=%" PRIu64 " addr=- len=%u data=unreadable(rel needs a rel gate)\n", g->name, hit, g->deref_len);
            } else if (read_guest(base, g->deref_len, "DEREF", g->name, hit, &first8) && g->has_deref2) {
                uint64_t unused;
                read_guest(first8 + (uint64_t)g->deref2_off, g->deref2_len, "DEREF2", g->name, hit, &unused);
            }
        } else if (aa32 && aa64_core_name(g->deref_reg)) {
            fprintf(out, "DEREF name=%s hit=%" PRIu64 " addr=- len=%u data=unreadable(stale aa32 %s)\n",
                    g->name, hit, g->deref_len, g->deref_reg);
        } else if (!read_reg_u64(g->deref_handle, &base)) {
            fprintf(out, "DEREF name=%s hit=%" PRIu64 " addr=- len=%u data=unreadable\n", g->name,
                    hit, g->deref_len);
        } else if (read_guest(base + (uint64_t)g->deref_off, g->deref_len, "DEREF", g->name, hit,
                              &first8) && g->has_deref2) {
            uint64_t unused;
            read_guest(first8 + (uint64_t)g->deref2_off, g->deref2_len, "DEREF2", g->name, hit,
                       &unused);
        }
    }
    flush_maybe();
}

static void cb_site(unsigned int cpu, void *udata)
{
    Site *s = udata;
    Gate *g = &gates[s->gate];
    uint64_t base = 0;
    if (g->rel) {
        GByteArray *m = g_byte_array_new();
        g_byte_array_set_size(m, g->sig_len);
        bool ok = qemu_plugin_read_memory_vaddr(s->pc, m, g->sig_len) &&
                  !memcmp(m->data, g->sig, g->sig_len);
        g_byte_array_free(m, TRUE);
        if (!ok) {
            g->sig_miss++;
            return;
        }
        base = s->pc - g->va;
    }
    uint64_t ic = cur_icount();
    uint64_t sq = seq++;
    g->hits++;
    if (g->hits == 1) {
        g->first_vcpu = (int)cpu;
        g->first_pc = s->pc;
        g->first_base = base;
        g->first_icount = ic;
        g->first_seq = sq;
    } else if (g->rel && base != g->last_base) {
        g->base_changes++;
    }
    g->last_base = base;
    g->last_icount = ic;
    g->last_seq = sq;
    /* print the first hit and every 10^k-th hit */
    uint64_t h = g->hits;
    /* dump window: default = the first DUMP_HITS hits; with skip=/after=/max= = armed hits
     * beyond skip, at most max (E9419) */
    bool dump_now;
    if (!g->windowed) {
        dump_now = gate_dumps(g) && h <= DUMP_HITS;
    } else {
        bool armed = g->after_gate < 0 || gates[g->after_gate].hits > 0;
        if (armed) {
            g->armed_hits++;
        }
        dump_now = armed && gate_dumps(g) && g->armed_hits > g->skip && g->dumped < g->max_dump;
        if (dump_now) {
            g->dumped++;
        }
    }
    bool pr = (h == 1) || dump_now;
    for (uint64_t p = 10; !pr && p <= h; p *= 10) {
        pr = (h == p);
    }
    bool act = g->stop_kind &&
               !__atomic_exchange_n(&g->stop_done, 1, __ATOMIC_ACQ_REL);
    if (pr) {
        char b[24], i[24];
        fmt_hex(b, sizeof b, base, g->rel);
        fmt_dec(i, sizeof i, ic);
        fprintf(out, "HIT name=%s hits=%" PRIu64 " seq=%" PRIu64 " vcpu=%u pc=0x%" PRIx64
                " base=%s icount=%s wall_ns=%" PRIu64 "%s%s\n",
                g->name, h, sq, cpu, s->pc, b, i, wall_ns(), g->mod[0] ? " mod=" : "", g->mod);
        flush_maybe();
    }
    if (dump_now) {
        dump_gate(g, h, base, cpu);
    }
    if (act) {
        const char *kn = g->stop_kind == 2 ? "fault" : "target";
        char i[24];
        fmt_dec(i, sizeof i, ic);
        fprintf(out, "EVENT name=%s kind=%s icount=%s vcpu=%u pc=0x%" PRIx64 " via=%s\n",
                g->name, kn, i, cpu, s->pc, runctl_event ? "runctl" : "exit");
        fflush(out);
        if (runctl_event) {
            runctl_event(g->name, g->stop_kind, ic == UINT64_MAX ? 0 : ic, s->pc, s->tail);
        } else {
            A6700_EXIT_CB_CALL(plugin_exit, NULL);
            exit(g->stop_kind == 2 ? 20 : 0);
        }
    }
}

static void tb_trans A6700_TB_CB_PARAMS(tb)
{
    if (want_icount) {
        qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(
            tb, QEMU_PLUGIN_INLINE_ADD_U64, icount, qemu_plugin_tb_n_insns(tb));
    }
    size_t n = qemu_plugin_tb_n_insns(tb);
    for (size_t i = 0; i < n; i++) {
        struct qemu_plugin_insn *insn = qemu_plugin_tb_get_insn(tb, i);
        uint64_t va = qemu_plugin_insn_vaddr(insn);
        uint32_t word = 0;
        bool have_word = false;
        for (int k = 0; k < n_gates; k++) {
            Gate *g = &gates[k];
            bool cand;
            if (!g->rel) {
                cand = (va == (g->va & ~1ULL));
            } else {
                cand = ((va & 0xfff) == (g->va & 0xfff));
                if (cand) {
                    if (!have_word) {
                        have_word = qemu_plugin_insn_data(insn, &word, sizeof word) == sizeof word;
                    }
                    cand = have_word && !memcmp(&word, g->sig, 4);
                }
            }
            if (cand) {
                Site *s = g_new0(Site, 1);
                s->gate = k;
                s->pc = va;
                s->tail = (unsigned)(n - 1 - i);
                qemu_plugin_register_vcpu_insn_exec_cb(insn, cb_site,
                                                       gate_dumps(g) ? QEMU_PLUGIN_CB_R_REGS
                                                                     : QEMU_PLUGIN_CB_NO_REGS, s);
            }
        }
    }
}

static void plugin_exit A6700_EXIT_CB_PARAMS(p)
{
    int reached = 0;
    for (int k = 0; k < n_gates; k++) {
        Gate *g = &gates[k];
        char fb[24], lb[24], fi[24], li[24];
        reached += g->hits > 0;
        fmt_hex(fb, sizeof fb, g->first_base, g->rel && g->hits);
        fmt_hex(lb, sizeof lb, g->last_base, g->rel && g->hits);
        fmt_dec(fi, sizeof fi, g->hits ? g->first_icount : UINT64_MAX);
        fmt_dec(li, sizeof li, g->hits ? g->last_icount : UINT64_MAX);
        fprintf(out, "GATE name=%s kind=%s va=0x%" PRIx64 " hits=%" PRIu64
                " first_vcpu=%d first_pc=0x%" PRIx64 " first_base=%s last_base=%s base_changes=%" PRIu64
                " first_icount=%s last_icount=%s first_seq=%" PRIu64 " last_seq=%" PRIu64
                " sig_miss=%" PRIu64 "%s%s\n",
                g->name, g->rel ? "rel" : "abs", g->va, g->hits, g->hits ? g->first_vcpu : -1,
                g->first_pc, fb, lb, g->base_changes, fi, li, g->first_seq, g->last_seq,
                g->sig_miss, g->mod[0] ? " mod=" : "", g->mod);
    }
    char t[24];
    fmt_dec(t, sizeof t, cur_icount());
    fprintf(out, "EXIT total_icount=%s gates=%d reached=%d\n", t, n_gates, reached);
    fflush(out);
}

static int hexval(int c)
{
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}


/* regs=a,b,c ; deref=REG[+OFF]:LEN ; deref2=[+OFF]:LEN.  Returns non-zero on a bad spec. */
static int parse_off_len(const char *s, int64_t *off, unsigned *len)
{
    char *end;
    *off = 0;
    if (*s == '+' || *s == '-') {
        *off = strtoll(s, &end, 0);
        s = end;
    }
    if (*s != ':') return -1;
    long l = strtol(s + 1, &end, 0);
    if (*end || l < 1 || l > MAX_DUMP) return -1;
    *len = (unsigned)l;
    return 0;
}

static int parse_dump(Gate *g, const char *regs, const char *deref, const char *deref2)
{
    if (deref2 && !deref) return -1;
    if (regs) {
        char buf[128];
        snprintf(buf, sizeof buf, "%s", regs);
        char *sp = NULL;
        for (char *t = strtok_r(buf, ",", &sp); t; t = strtok_r(NULL, ",", &sp)) {
            if (g->n_regs >= MAX_REGS || strlen(t) >= sizeof g->reg_name[0]) return -1;
            snprintf(g->reg_name[g->n_regs++], sizeof g->reg_name[0], "%s", t);
        }
        if (!g->n_regs) return -1;
    }
    if (deref && !strncmp(deref, "rel:", 4)) {
        char *end;
        g->deref_va = strtoull(deref + 4, &end, 0);
        if (*end != ':' || end == deref + 4) return -1;
        g->deref_rel = true;
        if (parse_off_len(end, &g->deref_off, &g->deref_len)) return -1;
        g->has_deref = true;
    } else if (deref) {
        size_t n = strcspn(deref, "+-:");
        if (!n || n >= sizeof g->deref_reg) return -1;
        memcpy(g->deref_reg, deref, n);
        g->deref_reg[n] = 0;
        if (parse_off_len(deref + n, &g->deref_off, &g->deref_len)) return -1;
        g->has_deref = true;
    }
    if (deref2) {
        if (parse_off_len(deref2, &g->deref2_off, &g->deref2_len)) return -1;
        g->has_deref2 = true;
    }
    return 0;
}

static int load_gates(const char *path)
{
    FILE *f = fopen(path, "r");
    char line[512];
    if (!f) {
        fprintf(stderr, "pc_gate_trace: cannot open gates file %s\n", path);
        return -1;
    }
    while (fgets(line, sizeof line, f)) {
        char *hash = strchr(line, '#');
        if (hash) *hash = 0;
        char name[48], kind[8], va[32], sig[2 * MAX_SIG + 8] = "";
        char tok[8][96];
        int nt = 0, n;
        {
            char *sp = NULL, *t = strtok_r(line, " \t\r\n", &sp);
            while (t && nt < 8) {
                snprintf(tok[nt++], sizeof tok[0], "%s", t);
                t = strtok_r(NULL, " \t\r\n", &sp);
            }
            if (t) {
                fprintf(stderr, "pc_gate_trace: too many tokens on a gate line\n");
                fclose(f);
                return -1;
            }
        }
        if (nt == 0) continue;
        snprintf(name, sizeof name, "%s", tok[0]);
        kind[0] = va[0] = 0;
        if (nt > 1) snprintf(kind, sizeof kind, "%s", tok[1]);
        if (nt > 2) snprintf(va, sizeof va, "%s", tok[2]);
        n = nt > 3 ? 3 : nt;
        /* tokens after the address: one signature (rel) plus optional stop=/regs=/deref=/deref2= */
        const char *stop = NULL, *regs = NULL, *deref = NULL, *deref2 = NULL;
        const char *skip = NULL, *after = NULL, *maxd = NULL, *mod = NULL;
        bool tkey = false;
        for (int i = 3; i < nt; i++) {
            if (!strncmp(tok[i], "stop=", 5)) stop = tok[i];
            else if (!strcmp(tok[i], "tkey")) tkey = true;
            else if (!strncmp(tok[i], "skip=", 5)) skip = tok[i] + 5;
            else if (!strncmp(tok[i], "after=", 6)) after = tok[i] + 6;
            else if (!strncmp(tok[i], "max=", 4)) maxd = tok[i] + 4;
            else if (!strncmp(tok[i], "regs=", 5)) regs = tok[i] + 5;
            else if (!strncmp(tok[i], "deref2=", 7)) deref2 = tok[i] + 7;
            else if (!strncmp(tok[i], "deref=", 6)) deref = tok[i] + 6;
            else if (!strncmp(tok[i], "mod=", 4)) mod = tok[i] + 4;
            else if (!sig[0]) { snprintf(sig, sizeof sig, "%s", tok[i]); n = 4; }
            else {
                fprintf(stderr, "pc_gate_trace: unexpected token %s\n", tok[i]);
                fclose(f);
                return -1;
            }
        }
        int stop_kind = 0;
        if (stop) {
            if (!strcmp(stop, "stop=target")) {
                stop_kind = 1;
            } else if (!strcmp(stop, "stop=fault")) {
                stop_kind = 2;
            } else {
                fprintf(stderr, "pc_gate_trace: bad action (stop=target|fault): %s\n", stop);
                fclose(f);
                return -1;
            }
        }
        if (n < 3 || n_gates >= MAX_GATES) {
            fprintf(stderr, "pc_gate_trace: bad gate line or too many gates: %s\n", line);
            fclose(f);
            return -1;
        }
        Gate *g = &gates[n_gates];
        snprintf(g->name, sizeof g->name, "%s", name);
        g->va = strtoull(va, NULL, 16);
        g->stop_kind = stop_kind;
        g->after_gate = -1;
        g->max_dump = DUMP_HITS;
        g->tkey = tkey;
        if (mod) {
            if (strcmp(kind, "rel") || !mod[0] || strlen(mod) >= sizeof g->mod) {
                fprintf(stderr, "pc_gate_trace: mod= is for rel gates (1..47 characters): %s\n", name);
                fclose(f);
                return -1;
            }
            snprintf(g->mod, sizeof g->mod, "%s", mod);
        }
        if (skip || after || maxd) {
            g->windowed = true;
            if (skip) g->skip = strtoull(skip, NULL, 0);
            if (maxd) g->max_dump = strtoull(maxd, NULL, 0);
            if (after) snprintf(g->after_name, sizeof g->after_name, "%s", after);
        }
        if (parse_dump(g, regs, deref, deref2)) {
            fprintf(stderr, "pc_gate_trace: bad regs=/deref=/deref2= on gate %s\n", name);
            fclose(f);
            return -1;
        }
        if (!strcmp(kind, "abs")) {
            g->rel = false;
        } else if (!strcmp(kind, "rel")) {
            size_t len = strlen(sig);
            if (n < 4 || len < 8 || len > 2 * MAX_SIG || (len & 1)) {
                fprintf(stderr, "pc_gate_trace: rel gate %s needs 8..32 signature bytes\n", name);
                fclose(f);
                return -1;
            }
            g->rel = true;
            g->sig_len = len / 2;
            for (size_t i = 0; i < g->sig_len; i++) {
                int hi = hexval(sig[2 * i]), lo = hexval(sig[2 * i + 1]);
                if (hi < 0 || lo < 0) {
                    fclose(f);
                    return -1;
                }
                g->sig[i] = (uint8_t)(hi << 4 | lo);
            }
        } else {
            fprintf(stderr, "pc_gate_trace: gate kind must be abs or rel: %s\n", kind);
            fclose(f);
            return -1;
        }
        n_gates++;
    }
    fclose(f);
    for (int k = 0; k < n_gates; k++) {
        if (!gates[k].after_name[0]) continue;
        for (int j = 0; j < n_gates; j++) {
            if (j != k && !strcmp(gates[j].name, gates[k].after_name)) gates[k].after_gate = j;
        }
        if (gates[k].after_gate < 0) {
            fprintf(stderr, "pc_gate_trace: after=%s on gate %s names no other gate\n",
                    gates[k].after_name, gates[k].name);
            return -1;
        }
    }
    return n_gates ? 0 : -1;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    const char *gates_path = NULL;
    out = stderr;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        if (!eq) {
            fprintf(stderr, "pc_gate_trace: bad arg %s\n", argv[i]);
            return -1;
        }
        *eq = 0;
        const char *k = argv[i], *v = eq + 1;
        if (!strcmp(k, "out")) {
            out = fopen(v, "w");
            if (!out) return -1;
            setvbuf(out, NULL, _IOFBF, OUT_BUF);
        } else if (!strcmp(k, "gates")) {
            gates_path = v;
        } else if (!strcmp(k, "reglist")) {
            want_reglist = !strcmp(v, "on");
        } else if (!strcmp(k, "icount")) {
            want_icount = !strcmp(v, "on");
        } else {
            fprintf(stderr, "pc_gate_trace: unknown arg %s\n", k);
            return -1;
        }
    }
    if (!gates_path || load_gates(gates_path)) {
        fprintf(stderr, "pc_gate_trace: gates=<file> required and must hold at least one gate\n");
        return -1;
    }
    runctl_event = (runctl_event_fn)dlsym(RTLD_DEFAULT, "qemu_plugin_runctl_event");
    for (int k = 0; k < n_gates; k++) {
        if (gates[k].stop_kind && !want_icount) {
            fprintf(stderr, "pc_gate_trace: stop= gates need icount=on\n");
            return -1;
        }
    }
    if (want_icount) {
        icount = qemu_plugin_scoreboard_u64(qemu_plugin_scoreboard_new(sizeof(uint64_t)));
    }
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init_cb A6700_REG_UDATA);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans A6700_REG_UDATA);
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
    return 0;
}
