/*
 * ILCE-6700 run controller (plan docs/a6700-cp/RUN_TERMINATION_PLAN.md, phase P1).
 *
 * A run ends when the guest reaches a declared condition measured in guest time and
 * decided inside QEMU, not when host wall time runs out.  Opt-in: with runctl=off
 * (default) nothing is created, no timer exists and no behaviour changes.
 *
 * Properties (both machines, like a6700-timebase.h):
 *   runctl=on|off            master switch (default off)
 *   runctl-budget-ns         guest-time budget since machine start (0 = none)
 *   runctl-idle-ns           idle window in guest ns (default 5 s, 0 = idle detector off)
 *   runctl-idle-poll-ns      poll period in guest ns (default 10 ms)
 *   runctl-idle-ratio        percent of polls that must see all vCPUs idle (default 95)
 *   runctl-idle-max-insns    max guest instructions per idle window (default 50M, 0 = off;
 *                            needs -icount, else the criterion is skipped)
 *   runctl-until             comma list of target-event names that end the run ("*" = any);
 *                            other target events are recorded and count as progress
 *   runctl-out               JSONL file: events, per-window idle stats, final verdict
 *   runctl-stop=pause|shutdown   how the run stops (pause = exact vmstop like the timebase;
 *                            shutdown = qemu_system_shutdown_request, no savevm possible)
 * Read-only: runctl-verdict and runctl-event (JSON strings, readable over QMP qom-get).
 *
 * API: a6700_runctl_event(rc, name, kind, pc, vcpu).  Kinds: progress (resets the idle
 * window), target (ends the run as `reached` if named in runctl-until, else progress),
 * fault (ends the run, verdict `fault`), refused (ends the run, verdict `refused`).
 * The first terminal event wins; later events are ignored.
 *
 * Thread safety: events may arrive from vCPU threads without the BQL (the TCG plugin hook).
 * All state is under one QemuMutex.  A terminal event raised under the BQL stops the VM
 * directly; one raised without the BQL schedules a bottom half on the main context, which
 * performs the same exact stop (vmstop request prepare + request + cpu->stop + kick, the
 * pattern of a6700-timebase.h).  The caller of the plugin hook calls cpu_exit() so the
 * vCPU leaves its TB promptly; the stop point is therefore not the event point, and the
 * verdict records the event's own guest_ns and icount.
 *
 * Idle (verdict `idle`): at each poll (QEMU_CLOCK_VIRTUAL) the controller samples
 * all_cpu_threads_idle() and the instruction counter.  Over runctl-idle-ns without any
 * progress event: idle polls >= ratio percent of polls and, when -icount is on, the
 * instructions executed in the window <= runctl-idle-max-insns.  WFE/yield spins keep the
 * vCPU runnable (they never halt in TCG), so they never count as idle and end as `budget`
 * with the hottest PCs.  The instruction threshold is a tuning value [A]: the instruction
 * count is the delta of icount_get_raw() over the window (guest instructions, the
 * deterministic measure under -icount), the idle ratio is the poll-phase-dependent one,
 * so both are logged per window to runctl-out for calibration.
 *
 * Waiting PCs (verdict fields `waiting`, `wait_pcs`, `wait_exact`): the decision (idle, budget,
 * event) is taken while vCPUs may still run, so the PCs read there are best effort.  The exact
 * ones are captured by a vm state change handler on the transition to not-running
 * (do_vm_stop(): pause_all_vcpus() first, then the notifier), i.e. with every vCPU stopped and
 * the clock frozen; the verdict is then re-rendered with `wait_exact` true, the per-vCPU
 * pc/lr/halted flag, `stop_guest_ns`, `stop_icount` and, under -icount, `insns_after_event`
 * (stop_icount - event icount: the cost of the stop path).  The runctl-out file gets both
 * lines (preliminary, then exact); a reader takes the last "verdict" line.  A halted vCPU
 * (WFI) reports the address AFTER the WFI [I: the translator advances the PC before the
 * halt; the self-test checks it].  `hot_pcs` (budget and idle) is the per-poll PC histogram
 * with the number of polls and of idle polls at each PC.
 *
 * Accuracy of icount/guest_ns (RUN_TERMINATION_PLAN 3.6, issue 3), [O] by
 * tests/qemu_integration/test_a6700_runctl_selftest.py:
 *  - Under -icount, QEMU exit(1)s ("Bad icount read") when icount_get_raw() or the virtual
 *    clock is read from a vCPU thread while cpu->neg.can_do_io is false, which is the case in
 *    the middle of a TB (plugin callbacks).  a6700_rc_clock_read() therefore sets can_do_io
 *    for the duration of the read when it runs in a vCPU thread.  The read is then at TB
 *    granularity (icount_decr was charged for the whole TB at its start); the accounting
 *    stays consistent because icount_update_locked() works on the budget delta.
 *  - MMIO-originated events (the hook runs in the MMIO handler of the vCPU thread) are exact:
 *    the I/O instruction is the last one of its TB (CF_LAST_IO) and can_do_io is set, so
 *    icount_get_raw() counts every instruction up to and including the accessing one.
 *  - Plugin events carry the plugin's own counter (TB start + whole TB); guest_ns of such an
 *    event is the TB-granular clock read described above.
 *
 * Snapshots (issue 4): runctl state is NOT in a vmstate.  After loadvm the budget, the idle
 * window and the progress counters restart relative to the load point: the vm state change
 * handler (transition to running) notices a restore (RUN_STATE_RESTORE_VM was seen, or the
 * frozen clock/icount differ from their values at the last stop), re-bases `start_ns`,
 * re-arms the budget and poll timers, forgets an earlier verdict (so a snapshot ladder can
 * continue) and writes a line {"runctl":"run"|"rebase","loaded_from_snapshot":..,
 * "guest_ns":..,"icount":..}.  The first runctl-out line is that "run" line, so it records
 * whether the run started from a snapshot and the load-time guest_ns/icount.  Verdicts carry
 * loaded_from_snapshot, load_guest_ns, load_icount, start_ns and event_since_start_ns/icount
 * (the offsets since the load point); guest_ns and icount fields stay absolute.
 *
 * The plugin hook (include/qemu/plugin-runctl.h, added by the P2 core patch) is registered
 * only when that header exists and CONFIG_PLUGIN is set, so the machine builds without it.
 * Stop race on that path: see a6700_rc_plugin_hook().
 */
#ifndef A6700_RUNCTL_H
#define A6700_RUNCTL_H

#include "qemu/osdep.h"
#include "a6700-qemu-compat.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "qemu/thread.h"
#include "qemu/main-loop.h"
#include "qemu/bswap.h"
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "qom/object.h"
#include "system/runstate.h"
#include "system/cpus.h"
#include "system/cpu-timers.h"
#include "hw/core/cpu.h"
#include "target/arm/cpu.h"

#if defined(CONFIG_PLUGIN) && defined(__has_include)
# if __has_include("qemu/plugin-runctl.h")
#  include "qemu/plugin-runctl.h"
#  define A6700_RUNCTL_HAVE_PLUGIN_HOOK 1
# endif
#endif
/* patch_rr_resume.py (E9396): the rr schedule survives the stop (pause/cont and -loadvm) */
#if defined(__has_include)
# if __has_include("qemu/rr-resume.h")
#  include "qemu/rr-resume.h"
#  define A6700_RUNCTL_HAVE_RR_RESUME 1
# endif
#endif

typedef enum {
    A6700_RC_PROGRESS = 0,
    A6700_RC_TARGET = 1,
    A6700_RC_FAULT = 2,
    A6700_RC_REFUSED = 3,
} A6700RunctlKind;

#define A6700_RC_PC_AUTO UINT64_MAX      /* pc: read it from current_cpu if there is one */
#define A6700_RC_VCPU_AUTO (-1)          /* vcpu: use current_cpu if there is one */
#define A6700_RC_NAMES 16
#define A6700_RC_HOT 32
#define A6700_RC_MAX_VCPU 8

typedef struct A6700Runctl {
    /* properties */
    bool enabled;
    bool early_stop;                     /* plugin path: park the vCPUs at the event (default on) */
    uint64_t budget_ns;
    uint64_t idle_ns;
    uint64_t idle_poll_ns;
    uint32_t idle_ratio;
    uint64_t idle_max_insns;
    char *until;
    char *out_path;
    char *stop_mode;                     /* "pause" or "shutdown" */

    /* runtime */
    QemuMutex lock;
    bool started;
    bool done;
    bool stop_scheduled;
    QEMUBH *stop_bh;
    QEMUTimer *budget_timer;
    QEMUTimer *poll_timer;
    FILE *out;
    int64_t start_ns;
    int64_t next_poll_ns;
    /* idle window */
    int64_t win_start_ns;                /* -1 = no window open */
    int64_t win_icount;
    uint64_t win_polls, win_idle_polls;
    uint64_t win_index;
    /* progress */
    uint64_t progress_events;
    int64_t last_progress_ns;
    struct { char name[40]; uint64_t count; } names[A6700_RC_NAMES];
    /* PCs: per vCPU, polled (best effort) until the stop handler makes them exact */
    struct {
        uint64_t pc, lr;
        bool halted, a64, thumb;
        int el;                          /* -1 for AArch32 */
    } wait[A6700_RC_MAX_VCPU];
    unsigned n_vcpu;
    bool wait_exact;                     /* wait[] captured with every vCPU stopped */
    int64_t stop_ns, stop_icount;        /* clock/icount at that capture */
    /* PC histogram of the polls */
    struct { uint32_t vcpu; uint64_t pc; uint64_t count, idle_count; } hot[A6700_RC_HOT];
    unsigned n_hot;
    /* terminal verdict inputs (the JSON is rendered from them, again when the stop lands) */
    char fin_verdict[16];
    char fin_name[64];
    int fin_kind;
    int64_t fin_event_ns, fin_event_icount, fin_end_ns, fin_end_icount, fin_src_icount;
    int fin_vcpu;
    uint64_t fin_pc;
    bool fin_hot;
    /* vm state tracking (snapshots) */
    VMChangeStateEntry *vmstate_entry;
    int64_t last_stop_ns, last_stop_icount;
    bool restore_seen;
    bool run_line_written;
    bool loaded_from_snapshot;
    int64_t load_ns, load_icount;
    /* results (JSON strings) */
    char *verdict_json;
    char *event_json;
} A6700Runctl;

/* The machine this translation unit instantiates; the hook sites without a machine pointer use it. */
static A6700Runctl *a6700_rc_global;

static inline void a6700_runctl_init_defaults(A6700Runctl *rc)
{
    rc->enabled = false;
    rc->early_stop = true;
    rc->budget_ns = 0;
    rc->idle_ns = 5ULL * 1000 * 1000 * 1000;
    rc->idle_poll_ns = 10ULL * 1000 * 1000;
    rc->idle_ratio = 95;
    rc->idle_max_insns = 50ULL * 1000 * 1000;
    rc->until = g_strdup("");
    rc->out_path = g_strdup("");
    rc->stop_mode = g_strdup("pause");
}

static inline const char *a6700_rc_kind_name(int kind)
{
    switch (kind) {
    case A6700_RC_PROGRESS: return "progress";
    case A6700_RC_TARGET: return "target";
    case A6700_RC_FAULT: return "fault";
    case A6700_RC_REFUSED: return "refused";
    default: return "unknown";
    }
}

static inline void a6700_rc_json_str(GString *s, const char *v)
{
    g_string_append_c(s, '"');
    for (; *v; v++) {
        unsigned char c = (unsigned char)*v;
        if (c == '"' || c == '\\') {
            g_string_append_printf(s, "\\%c", c);
        } else if (c < 0x20 || c >= 0x7f) {
            g_string_append_printf(s, "\\u%04x", c);
        } else {
            g_string_append_c(s, c);
        }
    }
    g_string_append_c(s, '"');
}

/*
 * Reads the virtual clock and the raw instruction counter.  In a vCPU thread in the middle of
 * a TB (can_do_io false, e.g. a plugin callback) QEMU would exit(1) ("Bad icount read"), so
 * can_do_io is set for the duration of the read; the result is then TB granular (see the
 * header comment).  Elsewhere (main loop, MMIO handler) it is a plain read.
 */
static inline void a6700_rc_clock_read(int64_t *ns, int64_t *icount)
{
    CPUState *cs = current_cpu;
    bool forced = false;

    if (cs && cs->running && icount_enabled() && !cs->neg.can_do_io) {
        cs->neg.can_do_io = true;
        forced = true;
    }
    if (ns) {
        *ns = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    }
    if (icount) {
        *icount = icount_enabled() ? icount_get_raw() : 0;
    }
    if (forced) {
        cs->neg.can_do_io = false;
    }
}

static inline int64_t a6700_rc_icount_now(void)
{
    int64_t ic;

    a6700_rc_clock_read(NULL, &ic);
    return ic;
}

/*
 * Reads the PC of one vCPU.  Exact for a vCPU that is stopped or halted (the stop handler);
 * for one that is running, env->pc is only synchronised at TB exits, so it is the start of
 * the TB in progress (best effort).
 */
static inline uint64_t a6700_rc_cpu_pc(CPUState *cs)
{
    CPUARMState *env = &ARM_CPU(cs)->env;

    return is_a64(env) ? env->pc : env->regs[15];
}

static inline void a6700_rc_cpu_snapshot(CPUState *cs, unsigned idx, A6700Runctl *rc)
{
    CPUARMState *env = &ARM_CPU(cs)->env;

    if (idx >= A6700_RC_MAX_VCPU) {
        return;
    }
    rc->wait[idx].a64 = is_a64(env);
    rc->wait[idx].pc = a6700_rc_cpu_pc(cs);
    rc->wait[idx].lr = is_a64(env) ? env->xregs[30] : env->regs[14];
    rc->wait[idx].halted = cs->halted;
    rc->wait[idx].thumb = !is_a64(env) && env->thumb;
    rc->wait[idx].el = is_a64(env) ? (int)((env->pstate >> 2) & 3) : -1;
}

/* Appends {"name":..,"kind":..,"guest_ns":..,"icount":..,"vcpu":..,"pc":".."} */
static inline void a6700_rc_event_json(GString *s, const char *name, int kind,
                                       int64_t guest_ns, int64_t icount,
                                       int vcpu, uint64_t pc, int64_t plugin_icount)
{
    g_string_append(s, "{\"name\":");
    a6700_rc_json_str(s, name);
    g_string_append_printf(s, ",\"kind\":\"%s\",\"guest_ns\":%" PRId64
                           ",\"icount\":%" PRId64 ",\"vcpu\":%d,\"pc\":\"0x%016"
                           PRIx64 "\"", a6700_rc_kind_name(kind), guest_ns, icount,
                           vcpu, pc);
    if (plugin_icount >= 0) {
        g_string_append_printf(s, ",\"plugin_icount\":%" PRId64, plugin_icount);
    }
    g_string_append_c(s, '}');
}

static inline void a6700_rc_out_line(A6700Runctl *rc, const char *line)
{
    if (rc->out) {
        fputs(line, rc->out);
        fputc('\n', rc->out);
        fflush(rc->out);
    }
}

/* ---- stop ----------------------------------------------------------------------- */

/*
 * BQL held.  P4 fix (E9396): the pause must not let virtual time move.  The old code only
 * requested the vmstop (handled by main_loop_should_exit(), i.e. after the next
 * main_loop_wait()) and parked the vCPUs.  In that window every vCPU is stopped while the
 * runstate is still `running`, so main_loop_wait() ran icount_start_warp_timer(): with
 * `-icount sleep=off` that warps QEMU_CLOCK_VIRTUAL to the next deadline and runs the expired
 * virtual timers, with no instruction executed (observed: event at 595,767,566 ns, frozen clock
 * 600,000,000 ns, 0 instructions after the event).  A snapshot taken there is not the state a
 * cold run has at that instruction.  Now the main thread calls vm_stop() directly (from the BH
 * when the event came from a vCPU thread): the BH is scheduled before the vCPUs park and BHs
 * are dispatched before the warp in the same main_loop_wait(), so the runstate is `paused`
 * before any warp can start.
 */
static inline void a6700_rc_stop_now(A6700Runctl *rc)
{
    CPUState *cpu;

    if (!strcmp(rc->stop_mode, "shutdown")) {
        qemu_system_shutdown_request(SHUTDOWN_CAUSE_HOST_QMP_QUIT);
        return;
    }
    if (qemu_in_vcpu_thread()) {
        qemu_bh_schedule(rc->stop_bh);    /* vm_stop() in the main thread, before any warp */
        CPU_FOREACH(cpu) {
            cpu->stop = true;
            qemu_cpu_kick(cpu);
        }
        return;
    }
    vm_stop(RUN_STATE_PAUSED);
}

static inline void a6700_rc_stop_bh(void *opaque)
{
    a6700_rc_stop_now(opaque);
}

/* Called with the lock released, after a terminal event was recorded. */
static inline void a6700_rc_request_stop(A6700Runctl *rc)
{
#ifdef A6700_RUNCTL_HAVE_RR_RESUME
    if (qemu_in_vcpu_thread()) {
        tcg_rr_note_stop_event();    /* exit_request flags before the stop's own kicks */
    }
#endif
    qatomic_set(&rc->stop_scheduled, true);
    if (bql_locked()) {
        a6700_rc_stop_now(rc);
    } else {
        qemu_bh_schedule(rc->stop_bh);    /* thread-safe; the BH runs with the BQL */
    }
}

/*
 * Records the terminal verdict.  Lock held.  Returns true if this call is the first
 * terminal one (the caller then requests the stop after unlocking).
 */
static inline int a6700_rc_hot_cmp(const void *a, const void *b)
{
    const uint64_t x = ((const typeof(((A6700Runctl *)0)->hot[0]) *)a)->count;
    const uint64_t y = ((const typeof(((A6700Runctl *)0)->hot[0]) *)b)->count;

    return x < y ? 1 : x > y ? -1 : 0;
}

/* Renders rc->verdict_json from the fin_* inputs and the current wait[] / hot[].  Lock held. */
static inline void a6700_rc_render_locked(A6700Runctl *rc)
{
    g_autoptr(GString) ev = g_string_new(NULL);
    GString *v;
    unsigned i;

    a6700_rc_event_json(ev, rc->fin_name, rc->fin_kind, rc->fin_event_ns,
                        rc->fin_event_icount, rc->fin_vcpu, rc->fin_pc, rc->fin_src_icount);
    v = g_string_new("{\"verdict\":");
    a6700_rc_json_str(v, rc->fin_verdict);
    g_string_append(v, ",\"event\":");
    g_string_append(v, ev->str);
    g_string_append_printf(v, ",\"end_guest_ns\":%" PRId64 ",\"end_icount\":%"
                           PRId64 ",\"icount_enabled\":%s,\"progress_events\":%"
                           PRIu64 ",\"last_progress_ns\":%" PRId64
                           ",\"start_ns\":%" PRId64 ",\"loaded_from_snapshot\":%s"
                           ",\"load_guest_ns\":%" PRId64 ",\"load_icount\":%" PRId64
                           ",\"event_since_start_ns\":%" PRId64,
                           rc->fin_end_ns, rc->fin_end_icount,
                           icount_enabled() ? "true" : "false",
                           rc->progress_events, rc->last_progress_ns, rc->start_ns,
                           rc->loaded_from_snapshot ? "true" : "false",
                           rc->load_ns, rc->load_icount,
                           rc->fin_event_ns - rc->start_ns);
    g_string_append_printf(v, ",\"wait_exact\":%s", rc->wait_exact ? "true" : "false");
    if (rc->wait_exact) {
        g_string_append_printf(v, ",\"stop_guest_ns\":%" PRId64 ",\"stop_icount\":%"
                               PRId64, rc->stop_ns, rc->stop_icount);
        if (icount_enabled()) {
            g_string_append_printf(v, ",\"insns_after_event\":%" PRId64,
                                   rc->stop_icount - rc->fin_event_icount);
        }
    }
    g_string_append(v, ",\"wait_pcs\":[");
    for (i = 0; i < rc->n_vcpu; i++) {
        g_string_append_printf(v, "%s\"0x%016" PRIx64 "\"", i ? "," : "", rc->wait[i].pc);
    }
    g_string_append(v, "],\"waiting\":[");
    for (i = 0; i < rc->n_vcpu; i++) {
        g_string_append_printf(v, "%s{\"vcpu\":%u,\"pc\":\"0x%016" PRIx64 "\",\"lr\":\"0x%016"
                               PRIx64 "\",\"halted\":%s,\"a64\":%s,\"thumb\":%s,\"el\":%d}",
                               i ? "," : "", i, rc->wait[i].pc, rc->wait[i].lr,
                               rc->wait[i].halted ? "true" : "false",
                               rc->wait[i].a64 ? "true" : "false",
                               rc->wait[i].thumb ? "true" : "false", rc->wait[i].el);
    }
    g_string_append(v, "],\"hot_pcs\":[");
    if (rc->fin_hot && rc->n_hot > 1) {
        qsort(rc->hot, rc->n_hot, sizeof(rc->hot[0]), a6700_rc_hot_cmp);
    }
    for (i = 0; rc->fin_hot && i < rc->n_hot; i++) {
        g_string_append_printf(v, "%s{\"vcpu\":%u,\"pc\":\"0x%016" PRIx64
                               "\",\"polls\":%" PRIu64 ",\"idle_polls\":%" PRIu64 "}",
                               i ? "," : "", rc->hot[i].vcpu, rc->hot[i].pc,
                               rc->hot[i].count, rc->hot[i].idle_count);
    }
    g_string_append(v, "]}");
    g_free(rc->verdict_json);
    rc->verdict_json = g_string_free(v, false);
}

/*
 * Records the terminal verdict.  Lock held.  Returns true if this call is the first
 * terminal one (the caller then requests the stop after unlocking).  The caller supplies the
 * event time and the end time (read with a6700_rc_clock_read() in the right context).
 */
static inline bool a6700_rc_finish_locked(A6700Runctl *rc, const char *verdict,
                                          const char *name, int kind,
                                          int64_t guest_ns, int64_t icount,
                                          int vcpu, uint64_t pc, bool hot_pcs,
                                          int64_t end_ns, int64_t end_icount,
                                          int64_t src_icount)
{
    g_autoptr(GString) ev = g_string_new(NULL);

    if (rc->done) {
        return false;
    }
    rc->done = true;
    rc->wait_exact = false;
    g_strlcpy(rc->fin_verdict, verdict, sizeof(rc->fin_verdict));
    g_strlcpy(rc->fin_name, name, sizeof(rc->fin_name));
    rc->fin_kind = kind;
    rc->fin_event_ns = guest_ns;
    rc->fin_event_icount = icount;
    rc->fin_end_ns = end_ns;
    rc->fin_end_icount = end_icount;
    rc->fin_vcpu = vcpu;
    rc->fin_pc = pc;
    rc->fin_hot = hot_pcs;
    a6700_rc_event_json(ev, name, kind, guest_ns, icount, vcpu, pc, src_icount);
    rc->fin_src_icount = src_icount;
    g_free(rc->event_json);
    rc->event_json = g_strdup(ev->str);
    a6700_rc_render_locked(rc);
    a6700_rc_out_line(rc, rc->verdict_json);
    error_printf("a6700-runctl: verdict %s event %s at guest %" PRId64 " ns\n",
                 verdict, name, guest_ns);
    return true;
}

static inline bool a6700_rc_until_match(A6700Runctl *rc, const char *name)
{
    g_auto(GStrv) parts = g_strsplit(rc->until, ",", -1);

    for (int i = 0; parts[i]; i++) {
        if (!strcmp(parts[i], "*") || !strcmp(parts[i], name)) {
            return true;
        }
    }
    return false;
}

/*
 * Core event entry.  icount < 0: read it now (only valid with the BQL or on a vCPU
 * thread; the plugin path always supplies its TB-start count).
 */
static inline void a6700_runctl_event_tail(A6700Runctl *rc, const char *name, int kind,
                                           uint64_t pc, int vcpu, int64_t icount,
                                           int64_t tail)
{
    int64_t now, raw, src_icount;
    bool stop = false;
    bool terminal;
    const char *verdict = NULL;
    g_autoptr(GString) ev = NULL;
    unsigned i;

    if (!rc || !rc->enabled || !rc->started) {
        return;
    }
    if (current_cpu) {
        if (vcpu < 0) {
            vcpu = current_cpu->cpu_index;
        }
        if (pc == A6700_RC_PC_AUTO) {
            pc = a6700_rc_cpu_pc(current_cpu);
        }
    }
    if (pc == A6700_RC_PC_AUTO) {
        pc = 0;
    }
    a6700_rc_clock_read(&now, &raw);        /* safe mid-TB, see a6700_rc_clock_read() */
    /*
     * icount >= 0 is the plugin's own counter.  Under -icount it is NOT used as the event's
     * icount: the plugin adds a TB's length at every TB start, and QEMU re-executes a TB that
     * did its first MMIO access (cpu_io_recompile) after correcting only its own counter, so
     * the plugin count drifts up by one TB length per first-executed I/O site (measured: +40
     * after 12 UART writes).  The event's icount is then the machine's raw count, TB
     * granular and consistent with stop_icount; the plugin's value is kept as plugin_icount.
     */
    src_icount = icount;
    if (icount < 0 || icount_enabled()) {
        icount = raw - (tail > 0 ? tail : 0);
        if (icount_enabled() && tail > 0) {
            now -= icount_to_ns(tail);        /* guest_ns through the event instruction too */
        }
    }

    qemu_mutex_lock(&rc->lock);
    if (rc->done) {
        qemu_mutex_unlock(&rc->lock);
        return;
    }
    switch (kind) {
    case A6700_RC_TARGET:
        terminal = a6700_rc_until_match(rc, name);
        verdict = "reached";
        break;
    case A6700_RC_FAULT:
        terminal = true;
        verdict = "fault";
        break;
    case A6700_RC_REFUSED:
        terminal = true;
        verdict = "refused";
        break;
    default:
        terminal = false;
        break;
    }
    ev = g_string_new(NULL);
    a6700_rc_event_json(ev, name, kind, now, icount, vcpu, pc, src_icount);
    g_free(rc->event_json);
    rc->event_json = g_strdup(ev->str);
    if (terminal) {
        stop = a6700_rc_finish_locked(rc, verdict, name, kind, now, icount, vcpu, pc,
                                      false, now, raw, src_icount);
    } else {
        /* progress (or a target event nobody asked to stop on): reset the idle window */
        rc->progress_events++;
        rc->last_progress_ns = now;
        rc->win_start_ns = -1;
        for (i = 0; i < A6700_RC_NAMES; i++) {
            if (!rc->names[i].name[0]) {
                g_strlcpy(rc->names[i].name, name, sizeof(rc->names[i].name));
            }
            if (!strcmp(rc->names[i].name, name)) {
                rc->names[i].count++;
                break;
            }
        }
        /* JSONL: every non-progress event, and the 1st, then every 1024th progress one. */
        if (kind != A6700_RC_PROGRESS || i == A6700_RC_NAMES ||
            rc->names[i].count == 1 || !(rc->names[i].count & 1023)) {
            a6700_rc_out_line(rc, ev->str);
        }
    }
    qemu_mutex_unlock(&rc->lock);
    if (stop) {
        a6700_rc_request_stop(rc);
    }
}

static inline void a6700_runctl_event_full(A6700Runctl *rc, const char *name, int kind,
                                           uint64_t pc, int vcpu, int64_t icount)
{
    a6700_runctl_event_tail(rc, name, kind, pc, vcpu, icount, 0);
}

static inline void a6700_runctl_event(A6700Runctl *rc, const char *name, int kind,
                                      uint64_t pc, int vcpu)
{
    a6700_runctl_event_full(rc, name, kind, pc, vcpu, -1);
}

/* For hook sites without a machine pointer: pc and vcpu come from current_cpu. */
static inline void a6700_runctl_event_g(const char *name, int kind)
{
    a6700_runctl_event_full(a6700_rc_global, name, kind, A6700_RC_PC_AUTO,
                            A6700_RC_VCPU_AUTO, -1);
}

static inline bool a6700_runctl_on(void)
{
    return a6700_rc_global && a6700_rc_global->enabled && a6700_rc_global->started;
}

/* ---- timers ---------------------------------------------------------------------- */

static inline void a6700_rc_budget_fire(void *opaque)
{
    A6700Runctl *rc = opaque;
    int64_t now, ic;
    bool stop;
    CPUState *cpu;
    unsigned n = 0;

    a6700_rc_clock_read(&now, &ic);
    qemu_mutex_lock(&rc->lock);
    if (rc->done) {
        qemu_mutex_unlock(&rc->lock);
        return;
    }
    CPU_FOREACH(cpu) {
        a6700_rc_cpu_snapshot(cpu, n++, rc);
    }
    rc->n_vcpu = MIN(n, A6700_RC_MAX_VCPU);
    stop = a6700_rc_finish_locked(rc, "budget", "budget", A6700_RC_PROGRESS, now, ic, 0,
                                  n ? rc->wait[0].pc : 0, true, now, ic, -1);
    qemu_mutex_unlock(&rc->lock);
    if (stop) {
        a6700_rc_request_stop(rc);
    }
}

static inline void a6700_rc_hot_add(A6700Runctl *rc, uint32_t vcpu, uint64_t pc, bool idle)
{
    unsigned i;

    for (i = 0; i < rc->n_hot; i++) {
        if (rc->hot[i].vcpu == vcpu && rc->hot[i].pc == pc) {
            rc->hot[i].count++;
            rc->hot[i].idle_count += idle;
            return;
        }
    }
    if (rc->n_hot < A6700_RC_HOT) {
        rc->hot[rc->n_hot].vcpu = vcpu;
        rc->hot[rc->n_hot].pc = pc;
        rc->hot[rc->n_hot].count = 1;
        rc->hot[rc->n_hot].idle_count = idle;
        rc->n_hot++;
    }
}

static inline void a6700_rc_poll_fire(void *opaque)
{
    A6700Runctl *rc = opaque;
    int64_t now, ic;
    bool idle = all_cpu_threads_idle();
    bool stop = false;
    CPUState *cpu;
    unsigned n = 0;

    a6700_rc_clock_read(&now, &ic);
    qemu_mutex_lock(&rc->lock);
    if (rc->done) {
        qemu_mutex_unlock(&rc->lock);
        return;
    }
    CPU_FOREACH(cpu) {
        a6700_rc_cpu_snapshot(cpu, n, rc);
        a6700_rc_hot_add(rc, n, rc->wait[MIN(n, A6700_RC_MAX_VCPU - 1)].pc, idle);
        n++;
    }
    rc->n_vcpu = MIN(n, A6700_RC_MAX_VCPU);
    if (rc->win_start_ns < 0) {
        rc->win_start_ns = now;
        rc->win_icount = ic;
        rc->win_polls = 0;
        rc->win_idle_polls = 0;
    }
    rc->win_polls++;
    if (idle) {
        rc->win_idle_polls++;
    }
    if (rc->idle_ns && now - rc->win_start_ns >= (int64_t)rc->idle_ns) {
        int64_t insns = ic - rc->win_icount;
        bool ratio_ok = rc->win_idle_polls * 100 >=
                        (uint64_t)rc->idle_ratio * rc->win_polls;
        bool insns_ok = !icount_enabled() || !rc->idle_max_insns ||
                        (uint64_t)insns <= rc->idle_max_insns;
        char line[320];

        snprintf(line, sizeof(line),
                 "{\"window\":%" PRIu64 ",\"start_ns\":%" PRId64 ",\"end_ns\":%"
                 PRId64 ",\"polls\":%" PRIu64 ",\"idle_polls\":%" PRIu64
                 ",\"insns\":%" PRId64 ",\"ratio_ok\":%s,\"insns_ok\":%s}",
                 rc->win_index++, rc->win_start_ns, now, rc->win_polls,
                 rc->win_idle_polls, insns, ratio_ok ? "true" : "false",
                 insns_ok ? "true" : "false");
        a6700_rc_out_line(rc, line);
        if (ratio_ok && insns_ok) {
            stop = a6700_rc_finish_locked(rc, "idle", "idle-window", A6700_RC_PROGRESS,
                                          now, ic, 0, rc->wait[0].pc, true, now, ic, -1);
        } else {
            rc->win_start_ns = -1;
        }
    }
    if (!rc->done) {
        rc->next_poll_ns += (int64_t)rc->idle_poll_ns;
        if (rc->next_poll_ns <= now) {
            rc->next_poll_ns = now + (int64_t)rc->idle_poll_ns;
        }
        timer_mod(rc->poll_timer, rc->next_poll_ns);
    }
    qemu_mutex_unlock(&rc->lock);
    if (stop) {
        a6700_rc_request_stop(rc);
    }
}

#ifdef A6700_RUNCTL_HAVE_PLUGIN_HOOK
/*
 * vCPU thread, no BQL (called by qemu_plugin_runctl_event(), which runs cpu_exit() on this
 * vCPU afterwards).  Records the event under the lock; a terminal one schedules the exact
 * stop as a main-loop BH (a6700_rc_request_stop).  Stop race: the BH needs the BQL and the
 * main loop, so without more the vCPU could execute on for a long time (it only leaves its
 * TB loop, and the round-robin/MTTCG loop re-enters cpu_exec() while cpu->stop is still
 * clear).  Therefore, after a terminal event, cpu->stop is set here on every vCPU (and the
 * others kicked): the vCPU leaves at the end of the TB it is in, finds cpu_can_run() false
 * and parks in qemu_cpu_stop(); the BH's vmstop request and pause_all_vcpus() then find the
 * vCPUs already stopped.  The cost is the rest of the TB (the self-test measures it as
 * insns_after_event).  Setting `stop` early is the same state that pause_all_vcpus() sets
 * itself, so a cont/loadvm resumes it normally (resume_all_vcpus clears stop and stopped).
 */
static inline void a6700_rc_plugin_hook(const char *name, int kind, uint64_t icount,
                                        unsigned vcpu_index, uint64_t pc,
                                        unsigned tail_insns)
{
    A6700Runctl *rc = a6700_rc_global;

    a6700_runctl_event_tail(rc, name, kind, pc, (int)vcpu_index, (int64_t)icount,
                            (int64_t)tail_insns);
    if (rc && rc->early_stop && qatomic_read(&rc->stop_scheduled)) {
        CPUState *cs;

        CPU_FOREACH(cs) {
            qatomic_set(&cs->stop, true);
            if (cs != current_cpu) {
                qemu_cpu_kick(cs);
            }
        }
    }
}
#endif

/*
 * Transition to running: detect a snapshot load or the first run and (re)base the controller
 * on this point.  Lock held, BQL held (main thread).
 */
static inline void a6700_rc_rebase_locked(A6700Runctl *rc, int64_t now, int64_t ic,
                                          bool loaded)
{
    char line[256];

    if (loaded) {
        rc->loaded_from_snapshot = true;
        rc->load_ns = now;
        rc->load_icount = ic;
        rc->start_ns = now;
        rc->done = false;
        rc->stop_scheduled = false;
        rc->wait_exact = false;
        rc->progress_events = 0;
        rc->last_progress_ns = -1;
        rc->win_start_ns = -1;
        rc->n_hot = 0;
        memset(rc->names, 0, sizeof(rc->names));
        g_free(rc->verdict_json);
        rc->verdict_json = g_strdup("{\"verdict\":\"running\"}");
        g_free(rc->event_json);
        rc->event_json = g_strdup("{}");
        if (rc->budget_timer) {
            timer_mod(rc->budget_timer, now + (int64_t)rc->budget_ns);
        }
        if (rc->poll_timer) {
            /*
             * P4 (E9396): stay on the absolute poll grid of a cold run (k * poll from guest 0).
             * Under -icount every QEMU_CLOCK_VIRTUAL deadline cuts the round-robin vCPU
             * slices, so a poll phase shifted to the load point changes the guest's
             * interleaving and a loaded run would no longer follow the cold run.
             */
            rc->next_poll_ns = (now / (int64_t)rc->idle_poll_ns + 1) * (int64_t)rc->idle_poll_ns;
            timer_mod(rc->poll_timer, rc->next_poll_ns);
        }
    }
    snprintf(line, sizeof(line),
             "{\"runctl\":\"%s\",\"loaded_from_snapshot\":%s,\"guest_ns\":%" PRId64
             ",\"icount\":%" PRId64 ",\"start_ns\":%" PRId64 ",\"budget_ns\":%" PRIu64 "}",
             rc->run_line_written ? "rebase" : "run", loaded ? "true" : "false", now, ic,
             rc->start_ns, rc->budget_ns);
    a6700_rc_out_line(rc, line);
    rc->run_line_written = true;
}

/*
 * vm state change handler.  Running: first run or snapshot load -> rebase.  Not running (all
 * vCPUs stopped, clock frozen): after a runctl terminal verdict capture the exact waiting
 * PCs and re-render the verdict.
 */
static inline void a6700_rc_vm_state(void *opaque, bool running, RunState state)
{
    A6700Runctl *rc = opaque;
    int64_t now, ic;
    CPUState *cpu;
    unsigned n = 0;

    if (!rc->started) {
        return;
    }
    a6700_rc_clock_read(&now, &ic);
    qemu_mutex_lock(&rc->lock);
    if (running) {
        bool loaded = rc->restore_seen || now != rc->last_stop_ns ||
                      ic != rc->last_stop_icount;

        rc->restore_seen = false;
        if (loaded || !rc->run_line_written) {
            a6700_rc_rebase_locked(rc, now, ic, loaded);
        }
    } else {
        rc->last_stop_ns = now;
        rc->last_stop_icount = ic;
        rc->restore_seen = (state == RUN_STATE_RESTORE_VM);
        if (rc->done && !rc->wait_exact) {
            CPU_FOREACH(cpu) {
                a6700_rc_cpu_snapshot(cpu, n++, rc);
            }
            rc->n_vcpu = MIN(n, A6700_RC_MAX_VCPU);
            rc->wait_exact = true;
            rc->stop_ns = now;
            rc->stop_icount = ic;
            a6700_rc_render_locked(rc);
            a6700_rc_out_line(rc, rc->verdict_json);
        }
    }
    qemu_mutex_unlock(&rc->lock);
}

/* Call once at the end of machine init; a no-op while enabled is false. */
static inline void a6700_runctl_start(A6700Runctl *rc, const char *who)
{
    int64_t now;

    if (!rc->enabled) {
        return;
    }
    if (strcmp(rc->stop_mode, "pause") && strcmp(rc->stop_mode, "shutdown")) {
        error_report("%s: runctl-stop must be pause or shutdown", who);
        exit(1);
    }
    qemu_mutex_init(&rc->lock);
    rc->stop_bh = qemu_bh_new(a6700_rc_stop_bh, rc);
    rc->win_start_ns = -1;
    rc->last_progress_ns = -1;
    rc->verdict_json = g_strdup("{\"verdict\":\"running\"}");
    rc->event_json = g_strdup("{}");
    if (rc->out_path && rc->out_path[0]) {
        rc->out = fopen(rc->out_path, "w");
        if (!rc->out) {
            error_report("%s: cannot open runctl-out %s: %s", who, rc->out_path,
                         strerror(errno));
            exit(1);
        }
    }
    now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    rc->start_ns = now;
    rc->last_stop_ns = now;
    rc->last_stop_icount = a6700_rc_icount_now();
    a6700_rc_global = rc;
    rc->started = true;
    rc->vmstate_entry = qemu_add_vm_change_state_handler(a6700_rc_vm_state, rc);
    if (rc->budget_ns) {
        rc->budget_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_rc_budget_fire, rc);
        timer_mod(rc->budget_timer, now + (int64_t)rc->budget_ns);
    }
    if (rc->idle_ns && rc->idle_poll_ns) {
        rc->poll_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6700_rc_poll_fire, rc);
        rc->next_poll_ns = now + (int64_t)rc->idle_poll_ns;
        timer_mod(rc->poll_timer, rc->next_poll_ns);
    }
#ifdef A6700_RUNCTL_HAVE_PLUGIN_HOOK
    qemu_plugin_runctl_set_hook(a6700_rc_plugin_hook);
#endif
    error_printf("%s: runctl on: budget %" PRIu64 " ns, idle window %" PRIu64
                 " ns (poll %" PRIu64 " ns, ratio %u%%, max insns %" PRIu64
                 "), until '%s', stop=%s, out=%s, icount %s, plugin hook %s\n",
                 who, rc->budget_ns, rc->idle_ns, rc->idle_poll_ns, rc->idle_ratio,
                 rc->idle_max_insns, rc->until, rc->stop_mode,
                 rc->out_path[0] ? rc->out_path : "-",
                 icount_enabled() ? "on" : "off",
#ifdef A6700_RUNCTL_HAVE_PLUGIN_HOOK
                 "registered"
#else
                 "absent"
#endif
                 );
}

/* ---- QOM properties --------------------------------------------------------------- */

/*
 * Generates the accessors and a class-registration helper for a machine state type with
 * an `A6700Runctl rc` member.  `pfx` names the functions.
 */
#define A6700_RUNCTL_DEFINE_PROPS(pfx, StateType)                                    \
static bool pfx##_rc_get_on(Object *obj, Error **errp)                               \
{ return ((StateType *)obj)->rc.enabled; }                                           \
static void pfx##_rc_set_on(Object *obj, bool v, Error **errp)                       \
{ ((StateType *)obj)->rc.enabled = v; }                                              \
static bool pfx##_rc_get_early(Object *obj, Error **errp)                            \
{ return ((StateType *)obj)->rc.early_stop; }                                        \
static void pfx##_rc_set_early(Object *obj, bool v, Error **errp)                    \
{ ((StateType *)obj)->rc.early_stop = v; }                                           \
static void pfx##_rc_get_u64(Object *obj, Visitor *v, const char *name,              \
                             void *opaque, Error **errp)                             \
{                                                                                    \
    A6700Runctl *rc = &((StateType *)obj)->rc;                                       \
    uint64_t val = !strcmp(name, "runctl-budget-ns") ? rc->budget_ns :               \
                   !strcmp(name, "runctl-idle-ns") ? rc->idle_ns :                   \
                   !strcmp(name, "runctl-idle-poll-ns") ? rc->idle_poll_ns :         \
                   !strcmp(name, "runctl-idle-ratio") ? rc->idle_ratio :             \
                   rc->idle_max_insns;                                               \
    visit_type_uint64(v, name, &val, errp);                                          \
}                                                                                    \
static void pfx##_rc_set_u64(Object *obj, Visitor *v, const char *name,              \
                             void *opaque, Error **errp)                             \
{                                                                                    \
    A6700Runctl *rc = &((StateType *)obj)->rc;                                       \
    uint64_t val;                                                                    \
    if (!visit_type_uint64(v, name, &val, errp)) {                                   \
        return;                                                                      \
    }                                                                                \
    if (!strcmp(name, "runctl-budget-ns")) {                                         \
        rc->budget_ns = val;                                                         \
    } else if (!strcmp(name, "runctl-idle-ns")) {                                    \
        rc->idle_ns = val;                                                           \
    } else if (!strcmp(name, "runctl-idle-poll-ns")) {                               \
        rc->idle_poll_ns = val;                                                      \
    } else if (!strcmp(name, "runctl-idle-ratio")) {                                 \
        if (val > 100) {                                                             \
            error_setg(errp, "runctl-idle-ratio is a percentage (0..100)");          \
            return;                                                                  \
        }                                                                            \
        rc->idle_ratio = val;                                                        \
    } else {                                                                         \
        rc->idle_max_insns = val;                                                    \
    }                                                                                \
}                                                                                    \
static char *pfx##_rc_get_str(Object *obj, Error **errp)                            \
{ return g_strdup(((StateType *)obj)->rc.until); }                                   \
static void pfx##_rc_set_until(Object *obj, const char *v, Error **errp)             \
{ g_free(((StateType *)obj)->rc.until); ((StateType *)obj)->rc.until = g_strdup(v); }\
static char *pfx##_rc_get_out(Object *obj, Error **errp)                             \
{ return g_strdup(((StateType *)obj)->rc.out_path); }                                \
static void pfx##_rc_set_out(Object *obj, const char *v, Error **errp)               \
{ g_free(((StateType *)obj)->rc.out_path);                                           \
  ((StateType *)obj)->rc.out_path = g_strdup(v); }                                   \
static char *pfx##_rc_get_stop(Object *obj, Error **errp)                            \
{ return g_strdup(((StateType *)obj)->rc.stop_mode); }                               \
static void pfx##_rc_set_stop(Object *obj, const char *v, Error **errp)              \
{                                                                                    \
    if (strcmp(v, "pause") && strcmp(v, "shutdown")) {                               \
        error_setg(errp, "runctl-stop must be pause or shutdown");                   \
        return;                                                                      \
    }                                                                                \
    g_free(((StateType *)obj)->rc.stop_mode);                                        \
    ((StateType *)obj)->rc.stop_mode = g_strdup(v);                                  \
}                                                                                    \
static char *pfx##_rc_get_verdict(Object *obj, Error **errp)                         \
{                                                                                    \
    A6700Runctl *rc = &((StateType *)obj)->rc;                                       \
    char *r;                                                                         \
    if (!rc->started) {                                                              \
        return g_strdup("{\"verdict\":\"off\"}");                                    \
    }                                                                                \
    qemu_mutex_lock(&rc->lock);                                                      \
    r = g_strdup(rc->verdict_json);                                                  \
    qemu_mutex_unlock(&rc->lock);                                                    \
    return r;                                                                        \
}                                                                                    \
static char *pfx##_rc_get_event(Object *obj, Error **errp)                           \
{                                                                                    \
    A6700Runctl *rc = &((StateType *)obj)->rc;                                       \
    char *r;                                                                         \
    if (!rc->started) {                                                              \
        return g_strdup("{}");                                                       \
    }                                                                                \
    qemu_mutex_lock(&rc->lock);                                                      \
    r = g_strdup(rc->event_json);                                                    \
    qemu_mutex_unlock(&rc->lock);                                                    \
    return r;                                                                        \
}                                                                                    \
static void pfx##_rc_class_props(ObjectClass *oc)                                    \
{                                                                                    \
    static const char *const u64s[] = { "runctl-budget-ns", "runctl-idle-ns",        \
        "runctl-idle-poll-ns", "runctl-idle-ratio", "runctl-idle-max-insns" };       \
    static const char *const u64d[] = {                                              \
        "Run controller: guest-time budget in ns since machine start (0: none)",     \
        "Run controller: idle window in guest ns (default 5e9, 0: idle off)",        \
        "Run controller: idle poll period in guest ns (default 1e7)",               \
        "Run controller: percent of polls with all vCPUs idle (default 95)",         \
        "Run controller: max guest instructions per idle window, needs -icount "    \
        "(default 5e7, 0: criterion off)" };                                         \
    object_class_property_add_bool(oc, "runctl", pfx##_rc_get_on, pfx##_rc_set_on);  \
    object_class_property_set_description(oc, "runctl",                              \
        "Run controller (plan P1): end the run on a guest event, idle window or "   \
        "guest-time budget, decided in QEMU (default off: no timers, no change)");   \
    object_class_property_add_bool(oc, "runctl-early-stop", pfx##_rc_get_early,      \
                                   pfx##_rc_set_early);                              \
    object_class_property_set_description(oc, "runctl-early-stop",                   \
        "Run controller: after a plugin event park every vCPU at once (default on); "\
        "off reproduces the plain BH stop, only for measuring the stop race");       \
    for (unsigned i = 0; i < G_N_ELEMENTS(u64s); i++) {                              \
        object_class_property_add(oc, u64s[i], "uint64", pfx##_rc_get_u64,           \
                                  pfx##_rc_set_u64, NULL, NULL);                     \
        object_class_property_set_description(oc, u64s[i], u64d[i]);                 \
    }                                                                                \
    object_class_property_add_str(oc, "runctl-until", pfx##_rc_get_str,              \
                                  pfx##_rc_set_until);                               \
    object_class_property_set_description(oc, "runctl-until",                        \
        "Run controller: comma list of target-event names that end the run "         \
        "(\"*\" = any); other target events count as progress");                     \
    object_class_property_add_str(oc, "runctl-out", pfx##_rc_get_out,                \
                                  pfx##_rc_set_out);                                 \
    object_class_property_set_description(oc, "runctl-out",                          \
        "Run controller: JSONL file for events, idle-window stats and the verdict"); \
    object_class_property_add_str(oc, "runctl-stop", pfx##_rc_get_stop,              \
                                  pfx##_rc_set_stop);                                \
    object_class_property_set_description(oc, "runctl-stop",                         \
        "Run controller: pause (exact vmstop, default) or shutdown (no savevm)");    \
    object_class_property_add_str(oc, "runctl-verdict", pfx##_rc_get_verdict, NULL); \
    object_class_property_set_description(oc, "runctl-verdict",                      \
        "Read-only: run controller verdict as JSON");                                \
    object_class_property_add_str(oc, "runctl-event", pfx##_rc_get_event, NULL);     \
    object_class_property_set_description(oc, "runctl-event",                        \
        "Read-only: last run controller event as JSON");                             \
}

#endif /* A6700_RUNCTL_H */
