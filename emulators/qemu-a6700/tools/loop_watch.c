/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * loop_watch: opt-in QEMU plugin that finds a vCPU spinning in a small code footprint (E9501).
 * Never loaded by default; a run without `-plugin libloop_watch.so,...` is unchanged.
 *
 * Why.  E9490 found 83 % of a cold boot in one eMMC driver wait loop with a profiler; E9492 found a
 * CP vCPU stuck for minutes in a 2-block loop.  This plugin finds such loops without a profiler and
 * says what they poll, so the next candidate for spin_ff (or the next missing device model) is
 * visible in the run's own log.
 *
 * Detection.  Every translation block (TB) carries three inline counters (instructions total,
 * instructions in the current window, executions of this TB), all per vCPU; no callback runs per
 * TB.  A conditional callback fires on a vCPU when its window counter reaches `w` instructions.
 * The callback scans the plugin's TB table, takes the executions of every TB since the previous
 * window of that vCPU and computes the instruction share of the `k` busiest TBs.  A window whose
 * top-`k` TBs hold at least `cover` percent of its instructions is a spin window (interrupt
 * handlers that run inside the loop are the reason for `cover` < 100).  Consecutive spin windows
 * with (mostly) the same TBs form one episode.  An episode ends at the first window that is not a
 * spin window of the same TBs.  The resolution of start, end and duration is one window.
 *
 * Determinism.  The plugin writes no guest register or memory, calls no icount API and only uses
 * inline counters plus one callback per window.  With mem=N it additionally flushes the TB cache
 * (qemu_plugin_reset) once per newly reported episode (at most `resets` times) and re-registers
 * its callbacks, so that loads of the loop's TBs are observed; the retranslated TBs are the same
 * blocks.  Guest-visible behaviour is not affected [I]; run-identity checks with and without the
 * plugin are in the E9501 record.
 *
 * Stop.  action=stop ends the run through qemu_plugin_runctl_event() (patch_plugin_runctl.py;
 * found with dlsym) as a `fault` event named `loop_watch` after the episode has lasted
 * `stop_after` windows.  Without that API call in QEMU the plugin only reports (REFUSE line).  It
 * never exits the process.
 *
 * Exact skip (action=ff, E9505).  Opt-in.  When an episode is reported, the blocks of the loop (every
 * block of the window whose executions are at least a quarter of the head's, at most `ffset`)
 * are armed: the TB cache is flushed once and the retranslated blocks get a load/store callback
 * with the accessed value, an instruction counter and (the head) a head callback.  The head is
 * the block with the largest instruction share of the window; an iteration is the code between
 * two hits of it on one vCPU.  At a head hit the plugin skips the rest of the current -icount
 * slice in whole iterations through qemu_plugin_icount_ff() (patch_plugin_icount_ff.py; same accounting as spin_ff, E9491)
 * only when all of the following hold for the iteration that just ended, checked at run time:
 *   C1  no store (stores=none, the default).  With stores=fixpoint, stores are allowed when the
 *       iteration that just ended performed the identical ordered list of (load|store, address,
 *       size, value) as the complete iteration before it, both in this slice, and its registers
 *       are identical at both of its ends: every further iteration then repeats it (each load
 *       reads what the same load read one iteration earlier; the argument is in the E9505 record).
 *   C2  every access is to RAM (not MMIO) inside the `ram=` virtual ranges; an MMIO load counts as
 *       RAM only when its physical page is in `mmio=` (empty by default); an MMIO store never.
 *   C3  the iteration lay in one slice (executed-in-slice grew by exactly the vCPU's own
 *       instruction count, qemu_plugin_icount_slice()), so no other vCPU ran inside it; no exit or
 *       interrupt request is pending; the skip ends at the latest at the end of the current slice,
 *       whose budget QEMU derived from the next QEMU_CLOCK_VIRTUAL deadline, so no timer, interrupt
 *       or other vCPU is passed.  DMA and other host threads cannot be excluded in general: ff is
 *       therefore restricted to accesses inside the `ram=` ranges named by the spec, an
 *       assumption the record that chooses them must justify.
 *   C4  the iteration ran only armed blocks whose instructions contain no system-register access,
 *       hint other than NOP/CSDB, barrier aside (WFI, WFE, YIELD, SEV, MRS, MSR, SYS), exception
 *       generation, exclusive/ordered or atomic access, SVE/SME or MTE tag instruction, and whose
 *       code bytes never changed under the same (pc, length); the vCPU is in AArch64 state; the
 *       registers (x0..x30, sp, cpsr; plus v0..v31, fpsr, fpcr when a set block uses FP/SIMD;
 *       pc is the head pc at every hit by construction)
 *       are byte-identical at both ends of the last iteration (read only at hits that close an
 *       iteration inside the slice).  Then nothing the loop can read changes
 *       before the slice ends, and its exit can only follow an external (timer/interrupt) change.
 * Before arming, a set with a refused instruction class (C4) or a stack pointer outside `ram=`
 * (C2) is refused at once and not armed, which saves its TB-cache flush; refusing is always safe.
 * A failed condition is a refusal: the loop is executed.  Every skip writes an FF line (guest ns
 * before and after, instructions), every distinct verified access list an FFREAD line, the first
 * refusal of each reason per episode an FFREFUSE line, and LEAVE is followed by FFSUM.  Skipped
 * instructions are added to the plugin's own instruction counters, so windows and icount values
 * stay in guest instructions.  An episode that is allowlisted or suppressed (max) is never skipped.
 *
 * Plugin arguments (key=value; ',' separates arguments, so lists use ':'):
 *   w=<n[k|M|G]>      window in guest instructions of one vCPU (default 50M)
 *   k=<n>             max distinct TBs of a spin (1..16, default 8)
 *   cover=<pct>       instruction share of the top-k TBs that makes a spin (1..100, default 80;
 *                     the eMMC wait of E9490 shows 86..95 % per 50M window, its waits are
 *                     interleaved with SD block reads)
 *   allow=<pc:pc>     hex PCs of known loops: an episode with any top TB start in the list is
 *                     counted but not reported
 *   max=<n>           max reported episodes (default 16; 256 with action=ff, because only
 *                     reported episodes are skipped)
 *   action=report|stop|ff  (default report)
 *   stores=none|fixpoint  ff only: C1 strict (default) or the two-iteration fixed-point rule
 *   ram=<lo-hi:lo-hi>  ff only, required: hex virtual ranges [lo, hi) every access must lie in
 *   mmio=<page:page>   ff only: hex physical 4 KiB pages whose loads are time-stable (default none)
 *   ffset=<n>         ff only: max blocks in a loop's set (1..64, default 32; more are dropped)
 *   skiplog=all|<n>   ff only: FF lines written (default all; counting continues after the cap)
 *   stop_after=<n>    windows an episode must last before action=stop fires (default 1)
 *   mem=<n>           track the last n (1..64) distinct addresses loaded by the loop TBs (default 0
 *                     = off; needs one TB-cache flush per new episode, see above)
 *   resets=<n>        max TB-cache flushes for mem (default 4)
 *   regs=on|off       registers at the TB where the episode was detected (default on); only
 *                     AArch64 state is printed, AArch32 vCPUs (CP) print cpsr and a label
 *   out=<path>        report file (default stderr)
 *
 * Report lines:
 *   START w=.. k=.. cover=.. allow=.. action=.. mem=.. runctl=yes|no
 *   SPIN id=<n> vcpu=<c> icount=<total> vcpu_insns=<n> start_icount=<n> win_insns=<n> cover=<pct>
 *        pc=0x.. wall_ns=.. tbs=0x<pc>/<len>:<execs>,... regs=x0=0x..,...
 *   POLL id=<n> vcpu=<c> icount=<total> loads=0x<va>/<size>:<count>,...   (mem=N, window 2 and at LEAVE)
 *   LEAVE id=<n> vcpu=<c> icount=<total> reason=exit|run-end windows=<n> loop_insns=<n>
 *        duration_insns=<n> loads=...
 *        (icount and duration_insns count the instructions of all vCPUs; loop_insns are the
 *        episode vCPU's own instructions in the loop TBs; no guest time is available to a plugin)
 *   EVENT name=loop_watch kind=fault icount=<total> vcpu=<c> pc=0x.. via=runctl
 *   REFUSE reason=<text>
 *   FFSET id=<n> vcpu=<c> head=0x.. stores=none|fixpoint dropped=<k> set=0x<pc>/<len>:<execs>,...
 *         (ff considered; '!' marks a block with a refused instruction class; dropped = blocks
 *         over ffset)
 *   FFREAD id=<n> vcpu=<c> rs=<k> loads=0x<va>/<size>,... stores=0x<va>/<size>,...
 *   FF <id> <vcpu> <ns0> <ns1> <units> <unit> <rs> <n|f>   one per skip, positional to stay small
 *      (about 45 bytes; the runners delete logs above 50 MB unless --keep-big-logs): episode id,
 *      vCPU, guest ns before and after the skip, iterations skipped, instructions per iteration
 *      (skipped instructions = units * unit), FFREAD read-set id, rule n=nostore f=fixpoint
 *   FFREFUSE id=<n> vcpu=<c> reason=<cond> icount=<total> detail=<text>   (first per reason)
 *   FFSUM id=<n> vcpu=<c> skips=<k> skipped_insns=<n> ns_first=<ns> ns_last=<ns> short=<k>
 *         refusals=<reason>:<k>,...   (soft states slice-crossed and fixpoint-pending included)
 *   SUMMARY windows=<n> spin_windows=<n> episodes=<n> reported=<n> allowlisted=<n>
 *           suppressed=<n> tbs=<n> resets=<n> total_icount=<n>
 *           [ff_skips=<k> ff_skipped_insns=<n> ff_episodes_skipped=<k> ff_episodes_refused=<k>]
 *   (total_icount includes skipped instructions)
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

#define KMAX 16
#define MAX_VCPUS 16
#define MAX_ALLOW 16
#define MAX_MEM 64
#define MAX_REGS 40
#define MAX_FFSET 64
#define MAX_ACC 256
#define MAX_RANGES 16
#define MAX_MMIO 16
#define MAX_SNAP 1024
#define MAX_FPREGS 40
#define NCAND 64
#define CHUNK 4096              /* block counters per scoreboard entry (one window scan reads them
                                 * as contiguous memory instead of one API call per block) */

/* ff refusal reasons (C1..C4 of the header) and the soft states that are not refusals */
enum {
    R_STORE,          /* C1: a store with stores=none */
    R_FIXPOINT,       /* C1: stores=fixpoint, the two iterations or their accesses differ */
    R_MMIO,           /* C2: MMIO access outside mmio= (or any MMIO store) */
    R_RANGE,          /* C2/C3: access outside ram= */
    R_ACCLOG,         /* more than MAX_ACC accesses in one iteration */
    R_PATH,           /* C4: the iteration ran a block that is not armed and clean */
    R_REGS,           /* C4: registers differ between the ends of the iteration */
    R_INSN,           /* C4: a set block holds a refused instruction class */
    R_AARCH32,        /* C4: vCPU in AArch32 state */
    R_EXIT,           /* C3: exit or interrupt request pending */
    R_NOAPI,          /* QEMU lacks qemu_plugin_icount_ff / _slice, or -icount is off */
    R_UNREADABLE,     /* registers unreadable */
    R_NOTARMED,       /* reset cap reached: the set could not be instrumented */
    N_HARD,
    S_SLICE = N_HARD, /* soft: the iteration crossed a slice boundary (no proof yet) */
    S_PENDING,        /* soft: fixpoint rule waits for its second iteration */
    S_SHORT,          /* soft: less than one iteration left in the slice */
    N_REASON
};
static const char *const reason_name[N_REASON] = {
    "store", "fixpoint-mismatch", "mmio", "outside-ram-ranges", "access-log-full", "path",
    "regs-change", "insn-class", "aarch32", "exit-pending", "no-api", "regs-unreadable",
    "not-armed", "slice-crossed", "fixpoint-pending", "short",
};

typedef struct Block {
    uint64_t pc;
    unsigned n;                 /* instructions */
    qemu_plugin_u64 cnt;        /* executions per vCPU (slot idx % CHUNK of chunk idx / CHUNK) */
    unsigned idx;               /* position in block_list */
    bool ffhead, head_cb;       /* head of an ff set; current translations carry the head cb */
    uint64_t prev[MAX_VCPUS];   /* cnt at the end of the vCPU's previous window */
    bool armed;                 /* loads are observed (mem=N), ff instrumentation (action=ff) */
    bool hashed, fp;            /* code hash recorded; a FP/SIMD instruction is present */
    uint8_t bad;                /* 0 clean, else 1 + index into insn_bad_name (sticky) */
    uint64_t code_hash;
} Block;

static const char *const insn_bad_name[] = {
    "system", "exception-gen", "exclusive-or-ordered", "atomic", "sve-sme", "mte", "code-changed",
};

typedef struct Acc {
    uint64_t va, lo, hi;
    uint8_t size, store;
} Acc;

typedef struct FfState {
    bool on;                    /* ff armed for this vCPU's current episode */
    bool ep;                    /* ff was considered for the current episode (FFSUM at LEAVE) */
    Block *head;
    unsigned nset;
    Block *set[MAX_FFSET];
    bool usefp;
    /* verification */
    bool have_prev, it_valid;
    uint64_t prev_own, prev_armed, prev_exec, it_len;
    unsigned prev_len, nacc, it_nacc;
    bool overflow, stores, it_stores;
    int bad;                    /* -1 or a reason of the iteration in progress */
    uint64_t bad_va, bad_pa;
    uint8_t prev_regs[MAX_SNAP];
    Acc acc[MAX_ACC], it_acc[MAX_ACC];
    /* report */
    uint64_t skips, skipped, refusals[N_REASON], last_rs_hash, rs_id;
    int64_t ns_first, ns_last;  /* guest ns before the first and after the last skip */
    bool logged[N_REASON];
} FfState;

typedef struct BKey {
    uint64_t pc;
    unsigned n;
} BKey;

typedef struct MemEnt {
    uint64_t va;
    unsigned size;
    uint64_t count, seq;
} MemEnt;

typedef struct Episode {
    bool active, reported, allowed, polled;
    uint64_t id, start_icount, vcpu_start, windows, loop_insns;
    unsigned npc;
    uint64_t pcs[KMAX];
    unsigned nmem;
    uint64_t mem_seq;
    MemEnt mem[MAX_MEM];
} Episode;

typedef struct Top {
    Block *b;
    uint64_t d;                 /* executions in the window */
    uint64_t ins;               /* instructions in the window (ff credit included) */
} Top;

/* options */
static uint64_t opt_w = 50ull * 1000 * 1000;
static unsigned opt_k = 8, opt_cover = 80, opt_max = 16, opt_stop_after = 1, opt_mem, opt_resets = 4;
static bool opt_stop, opt_regs = true, opt_ff, opt_fix, max_given;
static unsigned opt_ffset = 32;
static uint64_t opt_skiplog = UINT64_MAX;
static uint64_t allow[MAX_ALLOW];
static unsigned n_allow;
static uint64_t ram_lo[MAX_RANGES], ram_hi[MAX_RANGES], mmio_pg[MAX_MMIO];
static unsigned n_ram, n_mmio;
static FILE *out;

/* ff */
typedef uint64_t (*icount_ff_fn)(uint64_t unit, uint64_t max_units);
typedef bool (*icount_slice_fn)(uint64_t *executed, uint64_t *left, int64_t *guest_ns,
                                bool *exit_pending);
static icount_ff_fn icount_ff;
static icount_slice_fn icount_slice;
static FfState ffst[MAX_VCPUS];
static qemu_plugin_u64 armed_insns;          /* instructions of armed clean blocks, per vCPU */
static uint64_t credit[MAX_VCPUS];           /* skipped instructions since the vCPU's last window */
static struct qemu_plugin_register *core_h[MAX_REGS], *fp_h[MAX_FPREGS];
static unsigned n_core, n_fp;
static int core_cpsr = -1;                   /* index of cpsr in core_h */
static struct qemu_plugin_register *sp_h;    /* sp, for the pre-arm check */
static GByteArray *regbuf;
static uint64_t ff_skips, ff_skipped, ff_lines, ff_ep_skipped, ff_ep_refused;

/* state */
typedef void (*runctl_event_fn)(const char *name, int kind, uint64_t icount, uint64_t pc,
                                unsigned tail_insns);
static runctl_event_fn runctl_event;
static qemu_plugin_id_t plugin_id;
static qemu_plugin_u64 total_insns, win_insns;
static GHashTable *blocks;
static GPtrArray *block_list;
static GPtrArray *chunks;              /* struct qemu_plugin_scoreboard *, CHUNK u64 per vCPU */
static GMutex lock;
static Episode eps[MAX_VCPUS];
static struct qemu_plugin_register *regh[MAX_REGS];
static const char *regname[MAX_REGS];
static unsigned n_regs;
static bool regs_resolved, stop_done, reset_pending;
static uint64_t next_id = 1, n_windows, n_spin_windows, n_episodes, n_reported, n_allowed,
                n_suppressed, n_resets;
static struct timespec t0;

static uint64_t wall_ns(void)
{
    struct timespec t;

    clock_gettime(CLOCK_MONOTONIC, &t);
    return (uint64_t)(t.tv_sec - t0.tv_sec) * 1000000000ull + (uint64_t)t.tv_nsec - (uint64_t)t0.tv_nsec;
}

static guint bkey_hash(gconstpointer p)
{
    const BKey *k = p;

    return (guint)(k->pc ^ (k->pc >> 32) ^ ((uint64_t)k->n * 0x9e3779b1u));
}

static gboolean bkey_eq(gconstpointer a, gconstpointer b)
{
    const BKey *x = a, *y = b;

    return x->pc == y->pc && x->n == y->n;
}

static bool in_allow(uint64_t pc)
{
    for (unsigned i = 0; i < n_allow; i++) {
        if (allow[i] == pc) {
            return true;
        }
    }
    return false;
}

static int cmp_mem(const void *a, const void *b)
{
    const MemEnt *x = a, *y = b;

    return x->count < y->count ? 1 : x->count > y->count ? -1 : 0;
}

/* Append "loads=..." to f; entries by descending count. */
static void print_loads(Episode *e)
{
    MemEnt tmp[MAX_MEM];

    memcpy(tmp, e->mem, e->nmem * sizeof tmp[0]);
    qsort(tmp, e->nmem, sizeof tmp[0], cmp_mem);
    fprintf(out, "loads=");
    for (unsigned i = 0; i < e->nmem; i++) {
        fprintf(out, "%s0x%" PRIx64 "/%u:%" PRIu64, i ? "," : "", tmp[i].va, tmp[i].size,
                tmp[i].count);
    }
    if (!e->nmem) {
        fprintf(out, "none");
    }
}

static void mem_cb(unsigned int cpu, qemu_plugin_meminfo_t info, uint64_t va, void *udata)
{
    Block *b = udata;
    Episode *e;
    MemEnt *victim = NULL;
    unsigned size = 1u << qemu_plugin_mem_size_shift(info);

    if (cpu >= MAX_VCPUS) {
        return;
    }
    e = &eps[cpu];
    if (!e->active || !opt_mem) {
        return;
    }
    for (unsigned i = 0; i < e->npc; i++) {
        if (e->pcs[i] == b->pc) {
            goto mine;
        }
    }
    return;
mine:
    e->mem_seq++;
    for (unsigned i = 0; i < e->nmem; i++) {
        if (e->mem[i].va == va && e->mem[i].size == size) {
            e->mem[i].count++;
            e->mem[i].seq = e->mem_seq;
            return;
        }
        if (!victim || e->mem[i].seq < victim->seq) {
            victim = &e->mem[i];
        }
    }
    if (e->nmem < opt_mem) {
        victim = &e->mem[e->nmem++];
    }
    victim->va = va;
    victim->size = size;
    victim->count = 1;
    victim->seq = e->mem_seq;
}

/* ------------------------------------------------------------------------------------------ */
/* action=ff                                                                                    */

static bool in_ram(uint64_t va, unsigned size)
{
    for (unsigned i = 0; i < n_ram; i++) {
        if (va >= ram_lo[i] && va + size <= ram_hi[i] && va + size > va) {
            return true;
        }
    }
    return false;
}

static bool in_mmio(uint64_t pa)
{
    for (unsigned i = 0; i < n_mmio; i++) {
        if ((pa & ~0xfffull) == mmio_pg[i]) {
            return true;
        }
    }
    return false;
}

/*
 * A64 instruction classes that make an iteration's effect depend on something other than its
 * registers and its logged memory accesses, or that leave the slice.  Returns 0 (clean) or
 * 1 + index into insn_bad_name.  *fp is set for FP/SIMD data processing and loads/stores.
 */
static unsigned classify_a64(uint32_t w, bool *fp)
{
    unsigned op0 = (w >> 25) & 0xf;

    if ((op0 & 0x7) == 0x7 || ((op0 & 0x5) == 0x4 && ((w >> 26) & 1))) {
        *fp = true;
    }
    if ((w & 0xff000000u) == 0xd5000000u) {
        if (w == 0xd503201fu || w == 0xd503229fu) {          /* NOP, CSDB */
            return 0;
        }
        switch (w & 0xfffff0ffu) {
        case 0xd503309fu: case 0xd50330bfu: case 0xd50330dfu:   /* DSB, DMB, ISB */
            return 0;
        }
        return 1;                                             /* MRS/MSR/SYS/hints */
    }
    if ((w & 0xff000000u) == 0xd4000000u) {
        return 2;                                             /* SVC/HVC/SMC/BRK/HLT */
    }
    if ((w & 0x3f000000u) == 0x08000000u) {
        return 3;                                             /* exclusive / ordered / CAS */
    }
    if ((w & 0x3b200c00u) == 0x38200000u) {
        return 4;                                             /* LSE atomics, LDAPR */
    }
    if (op0 == 0x2 || (w & 0x9e000000u) == 0x80000000u) {
        return 5;                                             /* SVE, SME */
    }
    if ((w & 0xff200000u) == 0xd9200000u) {
        return 6;                                             /* MTE tag stores/loads */
    }
    return 0;
}

static void ff_refuse(unsigned cpu, int reason, const char *detail)
{
    FfState *f = &ffst[cpu];
    Episode *e = &eps[cpu];

    f->refusals[reason]++;
    if (!f->logged[reason] && reason < N_HARD) {
        f->logged[reason] = true;
        fprintf(out, "FFREFUSE id=%" PRIu64 " vcpu=%u reason=%s icount=%" PRIu64 " detail=%s\n",
                e->id, cpu, reason_name[reason], qemu_plugin_u64_sum(total_insns),
                detail && *detail ? detail : "-");
        fflush(out);
    }
}

static bool read_into(struct qemu_plugin_register *h, uint8_t *dst, unsigned *o)
{
    g_byte_array_set_size(regbuf, 0);
    if (!h || !A6700_READ_REG_OK(h, regbuf) || !regbuf->len || *o + regbuf->len > MAX_SNAP) {
        return false;
    }
    memcpy(dst + *o, regbuf->data, regbuf->len);
    *o += regbuf->len;
    return true;
}

/* Register image used for the fixed-point test; false when a register cannot be read. */
static bool snapshot_regs(bool usefp, uint8_t *dst, unsigned *len, uint32_t *cpsr)
{
    unsigned o = 0;

    *cpsr = 0;
    for (unsigned i = 0; i < n_core; i++) {
        unsigned at = o;

        if (!read_into(core_h[i], dst, &o)) {
            return false;
        }
        if ((int)i == core_cpsr && o - at >= 4) {
            memcpy(cpsr, dst + at, 4);
        }
    }
    for (unsigned i = 0; usefp && i < n_fp; i++) {
        if (!read_into(fp_h[i], dst, &o)) {
            return false;
        }
    }
    *len = o;
    return n_core > 0 && (!usefp || n_fp > 0);
}

static void ff_mem_cb(unsigned int cpu, qemu_plugin_meminfo_t info, uint64_t va, void *udata)
{
    FfState *f;
    bool store;
    unsigned size;
    struct qemu_plugin_hwaddr *hw;
    qemu_plugin_mem_value v;
    Acc *a;

    if (opt_mem && !qemu_plugin_mem_is_store(info)) {
        mem_cb(cpu, info, va, udata);
    }
    if (cpu >= MAX_VCPUS) {
        return;
    }
    f = &ffst[cpu];
    if (!f->on || !f->have_prev) {
        return;
    }
    store = qemu_plugin_mem_is_store(info);
    size = 1u << qemu_plugin_mem_size_shift(info);
    hw = qemu_plugin_get_hwaddr(info, va);
    if (!hw || qemu_plugin_hwaddr_is_io(hw)) {
        uint64_t pa = hw ? qemu_plugin_hwaddr_phys_addr(hw) : 0;

        if (store || !hw || !in_mmio(pa)) {
            if (f->bad < 0) {
                f->bad = R_MMIO;
                f->bad_va = va;
                f->bad_pa = pa;
            }
        }
    } else if (!in_ram(va, size) && f->bad < 0) {
        f->bad = R_RANGE;
        f->bad_va = va;
        f->bad_pa = qemu_plugin_hwaddr_phys_addr(hw);
    }
    if (store) {
        f->stores = true;
        if (!opt_fix && f->bad < 0) {
            f->bad = R_STORE;
            f->bad_va = va;
        }
    }
    if (f->nacc >= MAX_ACC) {
        f->overflow = true;
        return;
    }
    v = qemu_plugin_mem_get_value(info);
    a = &f->acc[f->nacc++];
    memset(a, 0, sizeof *a);            /* the fixpoint rule compares whole entries */
    a->va = va;
    a->size = (uint8_t)size;
    a->store = store;
    a->hi = 0;
    switch (v.type) {
    case QEMU_PLUGIN_MEM_VALUE_U8:  a->lo = v.data.u8; break;
    case QEMU_PLUGIN_MEM_VALUE_U16: a->lo = v.data.u16; break;
    case QEMU_PLUGIN_MEM_VALUE_U32: a->lo = v.data.u32; break;
    case QEMU_PLUGIN_MEM_VALUE_U64: a->lo = v.data.u64; break;
    default: a->lo = v.data.u128.low; a->hi = v.data.u128.high; break;
    }
}

static uint64_t acc_hash(const Acc *acc, unsigned n)
{
    uint64_t h = 1469598103934665603ull;

    for (unsigned i = 0; i < n; i++) {
        h = (h ^ acc[i].va) * 1099511628211ull;
        h = (h ^ ((uint64_t)acc[i].size << 1 | acc[i].store)) * 1099511628211ull;
    }
    return h;
}

/* FFREAD: the distinct (address, size) loads and stores of the verified iteration. */
static uint64_t log_read_set(unsigned cpu, const Acc *acc, unsigned n)
{
    FfState *f = &ffst[cpu];
    uint64_t h = acc_hash(acc, n);

    if (f->rs_id && h == f->last_rs_hash) {
        return f->rs_id;
    }
    f->last_rs_hash = h;
    f->rs_id++;
    fprintf(out, "FFREAD id=%" PRIu64 " vcpu=%u rs=%" PRIu64, eps[cpu].id, cpu, f->rs_id);
    for (int pass = 0; pass < 2; pass++) {
        unsigned shown = 0;

        fprintf(out, pass ? " stores=" : " loads=");
        for (unsigned i = 0; i < n; i++) {
            bool dup = false;

            if (acc[i].store != pass) {
                continue;
            }
            for (unsigned j = 0; j < i && !dup; j++) {
                dup = acc[j].store == pass && acc[j].va == acc[i].va && acc[j].size == acc[i].size;
            }
            if (!dup) {
                fprintf(out, "%s0x%" PRIx64 "/%u", shown++ ? "," : "", acc[i].va, acc[i].size);
            }
        }
        if (!shown) {
            fprintf(out, "none");
        }
    }
    fprintf(out, "\n");
    fflush(out);
    return f->rs_id;
}

static void ff_reset_iter(FfState *f)
{
    f->nacc = 0;
    f->overflow = false;
    f->stores = false;
    f->bad = -1;
}

/* Head of the vCPU's ff set reached: close the iteration that ends here, maybe skip. */
static void ff_head_cb(unsigned int cpu, void *udata)
{
    Block *b = udata;
    FfState *f;
    uint64_t own, armed, exec = 0, left = 0;
    int64_t ns0 = 0;
    bool exitp = false;
    uint8_t regs[MAX_SNAP];
    unsigned rlen = 0;
    uint32_t cpsr = 0;
    int reason = -1;
    bool regs_same = false, can = false, fixrule = false;
    char detail[96] = "";

    if (cpu >= MAX_VCPUS) {
        return;
    }
    f = &ffst[cpu];
    if (!f->on || b != f->head) {
        return;
    }
    own = qemu_plugin_u64_get(total_insns, cpu);
    armed = qemu_plugin_u64_get(armed_insns, cpu);
    if (!icount_slice || !icount_ff || !icount_slice(&exec, &left, &ns0, &exitp)) {
        ff_refuse(cpu, R_NOAPI, "qemu_plugin_icount_slice/ff missing or -icount off");
        f->have_prev = false;
        return;
    }
    /*
     * Registers are needed only at a hit that closes an iteration lying in this slice: a skip
     * compares the registers at both ends of the last iteration; the iteration before it (the
     * fixpoint witness) contributes only its access list.  The first hit of a slice therefore
     * reads none (prev_len = 0 below), which saves a third of the register reads.
     */
    if (f->have_prev && exec - f->prev_exec == own - f->prev_own) {
        if (!snapshot_regs(f->usefp, regs, &rlen, &cpsr)) {
            ff_refuse(cpu, R_UNREADABLE, "");
            f->have_prev = false;
            return;
        }
        if (core_cpsr < 0 || ((cpsr >> 4) & 1)) {
            /* PSTATE.nRW (bit 4) set = AArch32: x0..x30 are stale there (E9495) */
            ff_refuse(cpu, R_AARCH32, core_cpsr < 0 ? "no-cpsr" : "");
            f->on = false;
            return;
        }
    }
    if (f->have_prev) {
        uint64_t d_own = own - f->prev_own, d_arm = armed - f->prev_armed, d_exec = exec - f->prev_exec;
        bool complete;

        regs_same = rlen && rlen == f->prev_len && !memcmp(regs, f->prev_regs, rlen);
        if (d_exec != d_own) {
            reason = S_SLICE;
        } else if (d_arm != d_own) {
            reason = R_PATH;
            snprintf(detail, sizeof detail, "iteration_insns=%" PRIu64 ",armed_clean=%" PRIu64,
                     d_own, d_arm);
        } else if (f->overflow) {
            reason = R_ACCLOG;
        } else if (f->bad >= 0) {
            reason = f->bad;
            snprintf(detail, sizeof detail, "va=0x%" PRIx64 ",pa=0x%" PRIx64, f->bad_va, f->bad_pa);
        } else if (!f->prev_len) {
            reason = S_PENDING;             /* no registers at its start (first hit of the slice) */
        } else if (!regs_same) {
            reason = R_REGS;
        } else if (!f->stores) {
            can = true;
        } else if (f->it_valid && f->it_len == d_own && f->it_nacc == f->nacc &&
                   !memcmp(f->it_acc, f->acc, f->nacc * sizeof f->acc[0])) {
            can = fixrule = true;
        } else if (f->it_valid) {
            reason = R_FIXPOINT;
        } else {
            reason = S_PENDING;
        }
        /* the iteration ran completely inside this slice through armed clean blocks with a
         * complete access log: a fixpoint witness, whatever its registers did */
        complete = !(reason == S_SLICE || reason == R_PATH || reason == R_ACCLOG ||
                     reason == R_STORE || reason == R_MMIO || reason == R_RANGE);
        if (can && exitp) {
            can = false;
            reason = R_EXIT;
        }
        if (can) {
            uint64_t units = icount_ff(d_own, UINT64_MAX);

            if (!units) {
                reason = S_SHORT;
            } else {
                uint64_t ex2 = 0, l2 = 0, n = units * d_own;
                int64_t ns1 = 0;
                bool x2 = false;
                uint64_t rs = log_read_set(cpu, f->acc, f->nacc);

                icount_slice(&ex2, &l2, &ns1, &x2);
                if (!f->skips) {
                    f->ns_first = ns0;
                }
                f->ns_last = ns1;
                f->skips++;
                f->skipped += n;
                ff_skips++;
                ff_skipped += n;
                credit[cpu] += n;
                qemu_plugin_u64_add(total_insns, cpu, n);
                qemu_plugin_u64_add(win_insns, cpu, n);
                if (ff_lines < opt_skiplog) {
                    ff_lines++;
                    fprintf(out, "FF %" PRIu64 " %u %" PRId64 " %" PRId64 " %" PRIu64 " %" PRIu64
                            " %" PRIu64 " %c\n", eps[cpu].id, cpu, ns0, ns1, units, d_own, rs,
                            fixrule ? 'f' : 'n');
                }
                /* less than one iteration is left in this slice: start over in the next one */
                f->have_prev = false;
                f->it_valid = false;
                ff_reset_iter(f);
                return;
            }
        }
        if (reason >= 0) {
            ff_refuse(cpu, reason, detail);
        }
        /* the iteration that just ended becomes the previous one for the fixpoint rule */
        f->it_valid = complete;
        if (f->it_valid) {
            f->it_len = d_own;
            f->it_nacc = f->nacc;
            f->it_stores = f->stores;
            memcpy(f->it_acc, f->acc, f->nacc * sizeof f->acc[0]);
        }
    }
    f->have_prev = true;
    f->prev_own = own;
    f->prev_armed = armed;
    f->prev_exec = exec;
    f->prev_len = rlen;
    memcpy(f->prev_regs, regs, rlen);
    ff_reset_iter(f);
}

static void ff_disarm(unsigned cpu)
{
    FfState *f = &ffst[cpu];
    Episode *e = &eps[cpu];
    bool any = false;

    if (!f->ep) {
        return;
    }
    fprintf(out, "FFSUM id=%" PRIu64 " vcpu=%u skips=%" PRIu64 " skipped_insns=%" PRIu64
            " ns_first=%" PRId64 " ns_last=%" PRId64 " short=%" PRIu64 " refusals=", e->id, cpu,
            f->skips, f->skipped, f->ns_first, f->ns_last, f->refusals[S_SHORT]);
    for (int r = 0; r < N_REASON; r++) {
        if (r != S_SHORT && f->refusals[r]) {
            fprintf(out, "%s%s:%" PRIu64, any ? "," : "", reason_name[r], f->refusals[r]);
            any = true;
        }
    }
    fprintf(out, "%s\n", any ? "" : "none");
    fflush(out);
    if (f->skips) {
        ff_ep_skipped++;
    } else {
        ff_ep_refused++;
    }
    memset(f, 0, sizeof *f);
}

static int cmp_cand(const void *a, const void *b)
{
    const Top *x = a, *y = b;

    return x->d < y->d ? 1 : x->d > y->d ? -1 : (x->b->pc > y->b->pc) - (x->b->pc < y->b->pc);
}

/*
 * Episode reported on `cpu`: choose the loop's block set from the window's most executed blocks
 * (cand, by executions) and arm it.  Returns true when a TB-cache flush is needed.
 */
static bool ff_arm(unsigned cpu, Top *cand, unsigned ncand, Block *hb, uint64_t dref, bool a32)
{
    FfState *f = &ffst[cpu];
    Episode *e = &eps[cpu];
    bool need = false;
    unsigned bad = 0, dropped = 0;
    char detail[96] = "";

    memset(f, 0, sizeof *f);
    f->ep = true;
    f->bad = -1;
    /*
     * Head: the block with the largest instruction share of the window (top[0]).  Set: the head
     * plus the most executed blocks with at least a quarter of the head's executions, at most
     * ffset.  The set choice only decides whether an iteration can be proven (the path check
     * refuses an iteration through any block outside it), never whether a skip is sound.
     */
    f->set[f->nset++] = hb;
    f->head = hb;
    qsort(cand, ncand, sizeof cand[0], cmp_cand);
    for (unsigned i = 0; i < ncand; i++) {
        if (cand[i].b == hb || cand[i].d * 4 < dref) {
            continue;
        }
        if (f->nset >= opt_ffset) {
            dropped++;
            continue;
        }
        f->set[f->nset++] = cand[i].b;
    }
    fprintf(out, "FFSET id=%" PRIu64 " vcpu=%u head=0x%" PRIx64 " stores=%s dropped=%u set=", e->id,
            cpu, f->head->pc, opt_fix ? "fixpoint" : "none", dropped);
    for (unsigned i = 0; i < f->nset; i++) {
        Block *b = f->set[i];
        uint64_t d = 0;

        for (unsigned j = 0; j < ncand; j++) {
            if (cand[j].b == b) {
                d = cand[j].d;
            }
        }
        fprintf(out, "%s0x%" PRIx64 "/%u:%" PRIu64 "%s", i ? "," : "", b->pc, b->n, d,
                b->bad ? "!" : "");
        f->usefp |= b->fp;
        if (b->bad && !bad) {
            bad = b->bad;
            snprintf(detail, sizeof detail, "pc=0x%" PRIx64 ",class=%s", b->pc,
                     insn_bad_name[b->bad - 1]);
        }
    }
    fprintf(out, "\n");
    fflush(out);
    if (a32) {
        ff_refuse(cpu, R_AARCH32, "");
        return false;
    }
    /*
     * Pre-arm refusals (conservative: refusing never changes the guest).  A set block with a
     * refused instruction class, or a stack pointer outside ram= (a loop on that stack would
     * be refused at its first stack access), is not armed, which saves a TB-cache flush.
     */
    if (bad) {
        ff_refuse(cpu, R_INSN, detail);
        return false;
    }
    if (sp_h) {
        uint8_t spb[MAX_SNAP];
        unsigned o = 0;
        uint64_t sp = 0;

        if (read_into(sp_h, spb, &o) && o >= 8) {
            memcpy(&sp, spb, 8);
            if (!in_ram(sp - 16, 16)) {
                snprintf(detail, sizeof detail, "sp=0x%" PRIx64 ",at-arm", sp);
                ff_refuse(cpu, R_RANGE, detail);
                return false;
            }
        }
    }
    for (unsigned i = 0; i < f->nset; i++) {
        if (!f->set[i]->armed) {
            f->set[i]->armed = true;
            need = true;
        }
    }
    if (!f->head->ffhead) {
        f->head->ffhead = true;
        need = true;            /* its translations need the head callback */
    }
    f->on = true;
    return need;
}

static void tb_trans A6700_TB_CB_PARAMS(tb);
static void plugin_exit A6700_EXIT_CB_PARAMS(p);

static void reset_done(void *udata)
{
    /* All callbacks were unregistered and the TB cache flushed: register the translation and exit
     * callbacks again; the TB table (and its counters) stays. */
    qemu_plugin_register_vcpu_tb_trans_cb(plugin_id, tb_trans A6700_REG_UDATA);
    qemu_plugin_register_atexit_cb(plugin_id, plugin_exit, NULL);
    reset_pending = false;
}

static void finish_episode(unsigned cpu, uint64_t icount, const char *reason)
{
    Episode *e = &eps[cpu];

    if (!e->active) {
        return;
    }
    if (e->reported) {
        fprintf(out, "LEAVE id=%" PRIu64 " vcpu=%u icount=%" PRIu64 " reason=%s windows=%" PRIu64
                " loop_insns=%" PRIu64 " duration_insns=%" PRIu64 " ", e->id, cpu, icount, reason,
                e->windows, e->loop_insns, icount - e->start_icount);
        if (opt_mem) {
            print_loads(e);
        } else {
            fprintf(out, "loads=off");
        }
        fprintf(out, "\n");
        fflush(out);
    }
    ff_disarm(cpu);
    e->active = false;
}

/*
 * The register API of the aarch64 target serves env->xregs[] and env->pc, which only hold the
 * architectural state while the CPU runs in AArch64.  A vCPU in AArch32 state (the ILCE-6700 CP
 * cores, cortex-a53 started in AArch32) keeps r0..r15 elsewhere, so x0..x30 are stale there
 * (E9495).  The plugin therefore reads cpsr first (PSTATE.nRW, bit 4, set = AArch32) and prints
 * the general registers only for AArch64; for AArch32 it prints the cpsr and says so.
 */
static void read_regs_line(char *buf, size_t sz)
{
    size_t o = 0;
    uint64_t cpsr = 0;
    bool have_cpsr = false, a32 = false;

    buf[0] = 0;
    for (unsigned i = 0; i < n_regs; i++) {
        GByteArray *b = g_byte_array_new();

        if (!strcmp(regname[i], "cpsr") && regh[i] && A6700_READ_REG_OK(regh[i], b) && b->len >= 4) {
            uint32_t v;

            memcpy(&v, b->data, 4);
            cpsr = v;
            have_cpsr = true;
            a32 = (v >> 4) & 1;
        }
        g_byte_array_free(b, TRUE);
    }
    if (!have_cpsr) {
        snprintf(buf, sz, "regset=unknown(no-cpsr)");
        return;
    }
    if (a32) {
        snprintf(buf, sz, "regset=aarch32-unavailable(xregs-stale) cpsr=0x%" PRIx64, cpsr);
        return;
    }
    o += snprintf(buf + o, sz - o, "regset=aarch64 cpsr=0x%" PRIx64, cpsr);
    for (unsigned i = 0; i < n_regs && o + 40 < sz; i++) {
        if (!strcmp(regname[i], "cpsr")) {
            continue;
        }
        GByteArray *b = g_byte_array_new();

        if (regh[i] && A6700_READ_REG_OK(regh[i], b) && b->len >= 8) {
            uint64_t v;

            memcpy(&v, b->data, 8);
            o += snprintf(buf + o, sz - o, ",%s=0x%" PRIx64, regname[i], v);
        }
        g_byte_array_free(b, TRUE);
    }
}

static void window_cb(unsigned int cpu, void *udata)
{
    Block *cur = udata;
    Top top[KMAX], cand[NCAND];
    unsigned ntop = 0, ncand = 0;
    uint64_t sum = 0, ep_sum = 0, top_sum = 0, icount = qemu_plugin_u64_sum(total_insns);
    uint64_t vcpu_ic = qemu_plugin_u64_get(total_insns, cpu);
    uint64_t cr;
    Block *ffhead;
    const uint64_t *base = NULL;
    Episode *e;
    bool spin, same;
    unsigned shared = 0;

    if (cpu >= MAX_VCPUS) {
        return;
    }
    qemu_plugin_u64_set(win_insns, cpu, 0);
    e = &eps[cpu];
    /* skipped instructions (action=ff) count as instructions of the loop's head block */
    cr = credit[cpu];
    credit[cpu] = 0;
    ffhead = ffst[cpu].on ? ffst[cpu].head : NULL;

    g_mutex_lock(&lock);
    for (guint i = 0, c = 0; i < block_list->len; i++) {
        Block *b = g_ptr_array_index(block_list, i);
        uint64_t now;

        if (i % CHUNK == 0) {
            base = qemu_plugin_scoreboard_find(g_ptr_array_index(chunks, c++), cpu);
        }
        now = base[i % CHUNK];
        uint64_t d = now - b->prev[cpu];
        uint64_t ins;

        if (!d && !(cr && b == ffhead)) {
            continue;
        }
        b->prev[cpu] = now;
        ins = d * b->n + (b == ffhead ? cr : 0);
        sum += ins;
        for (unsigned j = 0; e->active && j < e->npc; j++) {
            if (e->pcs[j] == b->pc) {
                ep_sum += ins;
            }
        }
        if (ntop < opt_k || ins > top[ntop - 1].ins) {
            unsigned pos = ntop < opt_k ? ntop++ : ntop - 1;

            while (pos > 0 && ins > top[pos - 1].ins) {
                top[pos] = top[pos - 1];
                pos--;
            }
            top[pos].b = b;
            top[pos].d = d;
            top[pos].ins = ins;
        }
        if (opt_ff && (ncand < NCAND || d > cand[ncand - 1].d)) {
            unsigned pos = ncand < NCAND ? ncand++ : ncand - 1;

            while (pos > 0 && d > cand[pos - 1].d) {
                cand[pos] = cand[pos - 1];
                pos--;
            }
            cand[pos].b = b;
            cand[pos].d = d;
            cand[pos].ins = ins;
        }
    }
    for (unsigned i = 0; i < ntop; i++) {
        top_sum += top[i].ins;
    }
    g_mutex_unlock(&lock);

    n_windows++;
    spin = sum && top_sum * 100 >= sum * opt_cover;
    if (spin && e->active) {
        for (unsigned i = 0; i < ntop; i++) {
            for (unsigned j = 0; j < e->npc; j++) {
                if (top[i].b->pc == e->pcs[j]) {
                    shared++;
                }
            }
        }
        same = shared * 2 >= (ntop > e->npc ? ntop : e->npc);
    } else {
        same = false;
    }
    if (e->active && !same) {
        e->loop_insns += ep_sum;
        finish_episode(cpu, icount, "exit");
    }
    if (!spin) {
        return;
    }
    n_spin_windows++;
    if (!e->active) {
        bool allowed = false;

        n_episodes++;
        memset(e, 0, sizeof *e);
        e->active = true;
        e->npc = ntop;
        for (unsigned i = 0; i < ntop; i++) {
            e->pcs[i] = top[i].b->pc;
            allowed |= in_allow(top[i].b->pc);
        }
        e->allowed = allowed;
        e->vcpu_start = vcpu_ic > sum ? vcpu_ic - sum : 0;
        e->start_icount = icount > sum ? icount - sum : 0;
        if (allowed) {
            n_allowed++;
        } else if (n_reported >= opt_max) {
            n_suppressed++;
        } else {
            char regs[(MAX_REGS + 1) * 28];
            bool need = false;

            e->reported = true;
            e->id = next_id++;
            n_reported++;
            regs[0] = 0;
            if (opt_regs || opt_ff) {
                read_regs_line(regs, sizeof regs);
            }
            fprintf(out, "SPIN id=%" PRIu64 " vcpu=%u icount=%" PRIu64 " vcpu_insns=%" PRIu64
                    " start_icount=%" PRIu64 " win_insns=%" PRIu64 " cover=%.2f pc=0x%" PRIx64
                    " wall_ns=%" PRIu64 " tbs=", e->id, cpu, icount, vcpu_ic, e->start_icount, sum,
                    100.0 * (double)top_sum / (double)sum, cur->pc, wall_ns());
            for (unsigned i = 0; i < ntop; i++) {
                fprintf(out, "%s0x%" PRIx64 "/%u:%" PRIu64, i ? "," : "", top[i].b->pc,
                        top[i].b->n, top[i].d);
            }
            fprintf(out, " regs=%s\n", opt_regs ? regs : "off");
            fflush(out);
            if (opt_mem) {
                for (unsigned i = 0; i < ntop; i++) {
                    if (!top[i].b->armed) {
                        top[i].b->armed = true;
                        need = true;
                    }
                }
            }
            if (opt_ff && ncand) {
                bool a32 = strncmp(regs, "regset=aarch64", 14) != 0;
                bool cap = n_resets >= opt_resets || reset_pending;

                if (ff_arm(cpu, cand, ncand, top[0].b, top[0].d, a32)) {
                    need = true;
                    if (cap) {
                        ff_refuse(cpu, R_NOTARMED, "reset cap reached; new blocks stay unarmed");
                    }
                }
            }
            if (need && n_resets < opt_resets && !reset_pending) {
                n_resets++;
                reset_pending = true;
                qemu_plugin_reset(plugin_id, reset_done, NULL);
            }
        }
    }
    e->windows++;
    e->loop_insns += ep_sum ? ep_sum : sum;
    if (e->reported && opt_mem && e->windows == 2 && !e->polled) {
        e->polled = true;
        fprintf(out, "POLL id=%" PRIu64 " vcpu=%u icount=%" PRIu64 " ", e->id, cpu, icount);
        print_loads(e);
        fprintf(out, "\n");
        fflush(out);
    }
    if (opt_stop && e->reported && e->windows >= opt_stop_after && !stop_done) {
        stop_done = true;
        fprintf(out, "EVENT name=loop_watch kind=fault icount=%" PRIu64 " vcpu=%u pc=0x%" PRIx64
                " via=%s\n", icount, cpu, cur->pc, runctl_event ? "runctl" : "none");
        fflush(out);
        if (runctl_event) {
            runctl_event("loop_watch", 2, icount, cur->pc, cur->n - 1);
        } else {
            fprintf(out, "REFUSE reason=qemu-lacks-qemu_plugin_runctl_event\n");
            fflush(out);
        }
    }
}

static Block *get_block(uint64_t pc, unsigned n)
{
    BKey key = { pc, n };
    Block *b;

    g_mutex_lock(&lock);
    b = g_hash_table_lookup(blocks, &key);
    if (!b) {
        BKey *k = g_new(BKey, 1);

        *k = key;
        b = g_new0(Block, 1);
        b->pc = pc;
        b->n = n;
        b->idx = block_list->len;
        if (b->idx % CHUNK == 0) {
            g_ptr_array_add(chunks, qemu_plugin_scoreboard_new(CHUNK * sizeof(uint64_t)));
        }
        b->cnt.score = g_ptr_array_index(chunks, b->idx / CHUNK);
        b->cnt.offset = (b->idx % CHUNK) * sizeof(uint64_t);
        g_hash_table_insert(blocks, k, b);
        g_ptr_array_add(block_list, b);
    }
    g_mutex_unlock(&lock);
    return b;
}

static void tb_trans A6700_TB_CB_PARAMS(tb)
{
    size_t n = qemu_plugin_tb_n_insns(tb);
    uint64_t pc = qemu_plugin_insn_vaddr(qemu_plugin_tb_get_insn(tb, 0));
    Block *b = get_block(pc, (unsigned)n);

    qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(tb, QEMU_PLUGIN_INLINE_ADD_U64,
                                                      total_insns, n);
    qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(tb, QEMU_PLUGIN_INLINE_ADD_U64,
                                                      win_insns, n);
    qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(tb, QEMU_PLUGIN_INLINE_ADD_U64, b->cnt, 1);
    qemu_plugin_register_vcpu_tb_exec_cond_cb(tb, window_cb, QEMU_PLUGIN_CB_R_REGS,
                                              QEMU_PLUGIN_COND_GE, win_insns, opt_w, b);
    if (opt_ff) {
        /* instruction classes (C4) and a code hash per (pc, length); both sticky */
        uint64_t h = 1469598103934665603ull;
        bool fp = false;

        for (size_t i = 0; i < n; i++) {
            uint32_t w = 0;
            size_t got = qemu_plugin_insn_data(qemu_plugin_tb_get_insn(tb, i), &w, sizeof w);
            unsigned c = got == 4 ? classify_a64(w, &fp) : 1;

            h = (h ^ w ^ ((uint64_t)got << 32)) * 1099511628211ull;
            if (c && !b->bad) {
                b->bad = (uint8_t)c;
            }
        }
        if (b->hashed && b->code_hash != h && !b->bad) {
            b->bad = 7;
        }
        b->hashed = true;
        b->code_hash = h;
        b->fp |= fp;
    }
    if (b->armed && opt_ff) {
        struct qemu_plugin_insn *i0 = qemu_plugin_tb_get_insn(tb, 0);

        if (!b->bad) {
            qemu_plugin_register_vcpu_tb_exec_inline_per_vcpu(tb, QEMU_PLUGIN_INLINE_ADD_U64,
                                                              armed_insns, n);
        }
        if (b->ffhead) {
            qemu_plugin_register_vcpu_insn_exec_cb(i0, ff_head_cb, QEMU_PLUGIN_CB_R_REGS, b);
            b->head_cb = true;
        }
        for (size_t i = 0; i < n; i++) {
            qemu_plugin_register_vcpu_mem_cb(qemu_plugin_tb_get_insn(tb, i), ff_mem_cb,
                                             QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_RW, b);
        }
    } else if (b->armed) {
        for (size_t i = 0; i < n; i++) {
            qemu_plugin_register_vcpu_mem_cb(qemu_plugin_tb_get_insn(tb, i), mem_cb,
                                             QEMU_PLUGIN_CB_NO_REGS, QEMU_PLUGIN_MEM_R, b);
        }
    }
}

static void vcpu_init_cb A6700_VCPU_CB_PARAMS(vcpu_index)
{
    GArray *d;

    if (regs_resolved) {
        return;
    }
    d = qemu_plugin_get_registers();
    for (guint r = 0; r < d->len && n_regs < MAX_REGS; r++) {
        qemu_plugin_reg_descriptor *rd = &g_array_index(d, qemu_plugin_reg_descriptor, r);
        const char *nm = rd->name;
        bool want = false;

        if (!nm) {
            continue;
        }
        if (nm[0] == 'x' && nm[1] >= '0' && nm[1] <= '9') {
            want = true;                      /* x0..x30 */
        } else if (!strcmp(nm, "sp") || !strcmp(nm, "pc") || !strcmp(nm, "cpsr")) {
            want = true;
        }
        if (want) {
            regh[n_regs] = rd->handle;
            regname[n_regs] = g_strdup(nm);
            n_regs++;
            if (!strcmp(nm, "sp")) {
                sp_h = rd->handle;
            }
            if (n_core < MAX_REGS && strcmp(nm, "pc")) {      /* pc is the head pc at every hit */
                if (!strcmp(nm, "cpsr")) {
                    core_cpsr = (int)n_core;
                }
                core_h[n_core++] = rd->handle;
            }
        } else if (rd->feature && strstr(rd->feature, ".fpu") && n_fp < MAX_FPREGS) {
            fp_h[n_fp++] = rd->handle;          /* v0..v31, fpsr, fpcr */
        }
    }
    g_array_free(d, TRUE);
    regs_resolved = true;
}

static void plugin_exit A6700_EXIT_CB_PARAMS(p)
{
    uint64_t icount = qemu_plugin_u64_sum(total_insns);

    for (unsigned c = 0; c < MAX_VCPUS; c++) {
        finish_episode(c, icount, "run-end");
    }
    fprintf(out, "SUMMARY windows=%" PRIu64 " spin_windows=%" PRIu64 " episodes=%" PRIu64
            " reported=%" PRIu64 " allowlisted=%" PRIu64 " suppressed=%" PRIu64 " tbs=%u resets=%"
            PRIu64 " total_icount=%" PRIu64, n_windows, n_spin_windows, n_episodes,
            n_reported, n_allowed, n_suppressed, block_list->len, n_resets, icount);
    if (opt_ff) {
        fprintf(out, " ff_skips=%" PRIu64 " ff_skipped_insns=%" PRIu64 " ff_episodes_skipped=%"
                PRIu64 " ff_episodes_refused=%" PRIu64 " ff_lines=%" PRIu64, ff_skips, ff_skipped,
                ff_ep_skipped, ff_ep_refused, ff_lines);
    }
    fprintf(out, "\n");
    fflush(out);
}

/* "lo-hi:lo-hi" (hex) into ram_lo/ram_hi; false on syntax error or an empty range */
static bool parse_ranges(const char *v)
{
    gchar **parts = g_strsplit(v, ":", -1);
    bool ok = true;

    for (int p = 0; parts[p] && ok; p++) {
        char *dash, *end;

        if (!*parts[p]) {
            continue;
        }
        dash = strchr(parts[p], '-');
        if (!dash || n_ram >= MAX_RANGES) {
            ok = false;
            break;
        }
        *dash = 0;
        ram_lo[n_ram] = g_ascii_strtoull(parts[p], &end, 16);
        ok = end != parts[p] && !*end;
        ram_hi[n_ram] = g_ascii_strtoull(dash + 1, &end, 16);
        ok = ok && end != dash + 1 && !*end && ram_hi[n_ram] > ram_lo[n_ram];
        n_ram++;
    }
    g_strfreev(parts);
    return ok && n_ram > 0;
}

static bool parse_pages(const char *v)
{
    gchar **parts = g_strsplit(v, ":", -1);
    bool ok = true;

    for (int p = 0; parts[p] && ok; p++) {
        char *end;

        if (!*parts[p]) {
            continue;
        }
        if (n_mmio >= MAX_MMIO) {
            ok = false;
            break;
        }
        mmio_pg[n_mmio] = g_ascii_strtoull(parts[p], &end, 16);
        ok = end != parts[p] && !*end && !(mmio_pg[n_mmio] & 0xfff);
        n_mmio++;
    }
    g_strfreev(parts);
    return ok;
}

static bool parse_count(const char *s, uint64_t *v)
{
    char *end;
    uint64_t x = g_ascii_strtoull(s, &end, 10);

    if (end == s) {
        return false;
    }
    if (*end == 'k') {
        x *= 1000, end++;
    } else if (*end == 'M') {
        x *= 1000000, end++;
    } else if (*end == 'G') {
        x *= 1000000000ull, end++;
    }
    *v = x;
    return *end == 0 && x > 0;
}

QEMU_PLUGIN_EXPORT int qemu_plugin_install(qemu_plugin_id_t id, const qemu_info_t *info,
                                           int argc, char **argv)
{
    char allow_txt[256] = "";

    out = stderr;
    plugin_id = id;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    for (int i = 0; i < argc; i++) {
        char *eq = strchr(argv[i], '=');
        const char *k, *v;
        uint64_t x;

        if (!eq) {
            fprintf(stderr, "loop_watch: bad arg %s\n", argv[i]);
            return -1;
        }
        *eq = 0;
        k = argv[i];
        v = eq + 1;
        if (!strcmp(k, "out")) {
            out = fopen(v, "w");
            if (!out) {
                return -1;
            }
        } else if (!strcmp(k, "w")) {
            if (!parse_count(v, &opt_w)) {
                goto bad;
            }
        } else if (!strcmp(k, "k") || !strcmp(k, "cover") || !strcmp(k, "max") ||
                   !strcmp(k, "stop_after") || !strcmp(k, "mem") || !strcmp(k, "resets")) {
            char *end;

            x = g_ascii_strtoull(v, &end, 10);
            if (end == v || *end) {
                goto bad;
            }
            if (!strcmp(k, "k")) {
                if (!x || x > KMAX) {
                    goto bad;
                }
                opt_k = (unsigned)x;
            } else if (!strcmp(k, "cover")) {
                if (!x || x > 100) {
                    goto bad;
                }
                opt_cover = (unsigned)x;
            } else if (!strcmp(k, "max")) {
                opt_max = (unsigned)x;
                max_given = true;
            } else if (!strcmp(k, "stop_after")) {
                opt_stop_after = x ? (unsigned)x : 1;
            } else if (!strcmp(k, "mem")) {
                if (x > MAX_MEM) {
                    goto bad;
                }
                opt_mem = (unsigned)x;
            } else {
                opt_resets = (unsigned)x;
            }
        } else if (!strcmp(k, "action")) {
            if (!strcmp(v, "stop")) {
                opt_stop = true;
            } else if (!strcmp(v, "ff")) {
                opt_ff = true;
            } else if (strcmp(v, "report")) {
                goto bad;
            }
        } else if (!strcmp(k, "stores")) {
            if (!strcmp(v, "fixpoint")) {
                opt_fix = true;
            } else if (strcmp(v, "none")) {
                goto bad;
            }
        } else if (!strcmp(k, "ram")) {
            if (!parse_ranges(v)) {
                goto bad;
            }
        } else if (!strcmp(k, "mmio")) {
            if (!parse_pages(v)) {
                goto bad;
            }
        } else if (!strcmp(k, "ffset")) {
            char *end;

            x = g_ascii_strtoull(v, &end, 10);
            if (end == v || *end || !x || x > MAX_FFSET) {
                goto bad;
            }
            opt_ffset = (unsigned)x;
        } else if (!strcmp(k, "skiplog")) {
            char *end;

            if (!strcmp(v, "all")) {
                opt_skiplog = UINT64_MAX;
            } else {
                x = g_ascii_strtoull(v, &end, 10);
                if (end == v || *end) {
                    goto bad;
                }
                opt_skiplog = x;
            }
        } else if (!strcmp(k, "regs")) {
            opt_regs = !strcmp(v, "on");
        } else if (!strcmp(k, "allow")) {
            gchar **parts = g_strsplit(v, ":", -1);

            for (int p = 0; parts[p]; p++) {
                if (!*parts[p]) {
                    continue;
                }
                if (n_allow >= MAX_ALLOW) {
                    g_strfreev(parts);
                    goto bad;
                }
                allow[n_allow++] = g_ascii_strtoull(parts[p], NULL, 16);
            }
            g_strfreev(parts);
            snprintf(allow_txt, sizeof allow_txt, "%s", v);
        } else {
            goto bad;
        }
        continue;
bad:
        fprintf(stderr, "loop_watch: bad or unknown arg %s=%s\n", k, v);
        return -1;
    }
    runctl_event = (runctl_event_fn)dlsym(RTLD_DEFAULT, "qemu_plugin_runctl_event");
    if (opt_stop && !runctl_event) {
        fprintf(stderr, "loop_watch: action=stop needs qemu_plugin_runctl_event "
                "(patch_plugin_runctl.py)\n");
        return -1;
    }
    if (opt_ff && (opt_stop || !n_ram)) {
        fprintf(stderr, "loop_watch: action=ff needs ram=<lo-hi:...> (the virtual ranges every access "
                "of a skipped loop must lie in)\n");
        return -1;
    }
    if (!opt_ff && (opt_fix || n_ram || n_mmio)) {
        fprintf(stderr, "loop_watch: stores=, ram= and mmio= apply to action=ff only\n");
        return -1;
    }
    if (opt_ff && !max_given) {
        opt_max = 256;
    }
    icount_ff = (icount_ff_fn)dlsym(RTLD_DEFAULT, "qemu_plugin_icount_ff");
    icount_slice = (icount_slice_fn)dlsym(RTLD_DEFAULT, "qemu_plugin_icount_slice");
    blocks = g_hash_table_new(bkey_hash, bkey_eq);
    block_list = g_ptr_array_new();
    chunks = g_ptr_array_new();
    total_insns = qemu_plugin_scoreboard_u64(qemu_plugin_scoreboard_new(sizeof(uint64_t)));
    win_insns = qemu_plugin_scoreboard_u64(qemu_plugin_scoreboard_new(sizeof(uint64_t)));
    armed_insns = qemu_plugin_scoreboard_u64(qemu_plugin_scoreboard_new(sizeof(uint64_t)));
    regbuf = g_byte_array_new();
    fprintf(out, "START w=%" PRIu64 " k=%u cover=%u allow=%s action=%s stop_after=%u mem=%u "
            "resets=%u max=%u runctl=%s", opt_w, opt_k, opt_cover, allow_txt[0] ? allow_txt : "-",
            opt_stop ? "stop" : opt_ff ? "ff" : "report", opt_stop_after, opt_mem, opt_resets,
            opt_max, runctl_event ? "yes" : "no");
    if (opt_ff) {
        fprintf(out, " stores=%s ffset=%u icount_ff=%s icount_slice=%s ram=", opt_fix ? "fixpoint" : "none",
                opt_ffset, icount_ff ? "yes" : "no", icount_slice ? "yes" : "no");
        for (unsigned i = 0; i < n_ram; i++) {
            fprintf(out, "%s%" PRIx64 "-%" PRIx64, i ? ":" : "", ram_lo[i], ram_hi[i]);
        }
        fprintf(out, " mmio=");
        for (unsigned i = 0; i < n_mmio; i++) {
            fprintf(out, "%s%" PRIx64, i ? ":" : "", mmio_pg[i]);
        }
        fprintf(out, "%s", n_mmio ? "" : "-");
    }
    fprintf(out, "\n");
    fflush(out);
    qemu_plugin_register_vcpu_init_cb(id, vcpu_init_cb A6700_REG_UDATA);
    qemu_plugin_register_vcpu_tb_trans_cb(id, tb_trans A6700_REG_UDATA);
    qemu_plugin_register_atexit_cb(id, plugin_exit, NULL);
    return 0;
}
