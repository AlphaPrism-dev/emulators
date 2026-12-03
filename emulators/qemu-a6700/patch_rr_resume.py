#!/usr/bin/env python3
"""Make a pause and a snapshot load transparent to QEMU 10.0.0's round-robin TCG schedule (idempotent).

Why (E9396, P4 snapshots): under ``-icount`` the single TCG thread runs the vCPUs in rounds.
Each round gives every vCPU a slice of ``limit / n_cpus`` instructions (``limit`` = instructions to the
nearest QEMU_CLOCK_VIRTUAL deadline), a vCPU leaves its slice early on ``exit_request``, and the rr kick
timer (100 ms) is one of those deadlines.  The guest's interleaving of its four vCPUs is a function of
this schedule.  Upstream, a pause drops all of it: the interrupted vCPU's remaining slice is lost, the
next round's slice is recomputed, ``pause_all_vcpus()`` leaves ``exit_request`` set on every vCPU, the
kick timer is deleted while the vCPUs are parked and re-armed at ``cont`` (new phase), and a process
started with ``-loadvm`` starts a fresh round at vCPU 0.  A run loaded from a snapshot therefore does not
follow the cold run (observed: G7 reached 55 ms of guest time earlier, at a different icount).

What: the rr thread records, when a stop ends a slice, where the round stood (vCPU to run next, its
remaining slice, the round's slice) and restores exactly that on the first round after the VM runs
again, without re-running the deadline handler that the interrupted round had already run.  The
``exit_request`` flags of all vCPUs are restored from the value a run-control stop event recorded
(``tcg_rr_note_stop_event()``, called by the a6700 machine before it parks the vCPUs; 0 for any other
pause).  The kick timer stays pending while the vCPUs are parked by a stop (it is still deleted when
they all halt in WFI, as upstream).  Everything is in a vmstate section ``a6700-tcg-rr`` (plus the kick
timer expiry), so a ``-loadvm`` process resumes the same round.

usage: patch_rr_resume.py <qemu-source-root>
Only QEMU 10.0.0 is supported: every anchor must occur exactly once, otherwise the script exits non-zero
and changes nothing.  The patched file stays under QEMU's GPL-2.0-or-later; only this script is in the
repository.
"""
import os
import sys

MARK = "tcg_rr_note_stop_event"
RR_FILE = "accel/tcg/tcg-accel-ops-rr.c"
HEADER_FILE = "include/qemu/rr-resume.h"

HEADER = '''/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Round-robin TCG resume state (added by emulators/qemu-a6700/patch_rr_resume.py).
 *
 * tcg_rr_note_stop_event(): call in the vCPU thread at a run-control stop event, before the vCPUs
 * are parked: it records every vCPU's exit_request, which the rr thread restores when the VM runs
 * again (in this process or after -loadvm), so the pause does not change the guest's interleaving.
 */
#ifndef QEMU_RR_RESUME_H
#define QEMU_RR_RESUME_H

void tcg_rr_note_stop_event(void);

#endif /* QEMU_RR_RESUME_H */
'''

STATE = '''static QEMUTimer *rr_kick_vcpu_timer;
static CPUState *rr_current_cpu;

/*
 * a6700 resume state (patch_rr_resume.py, E9396).  `valid`: a stop ended a slice inside a round;
 * the first round after the VM runs again continues it: `idx` runs first with `left` instructions,
 * the vCPUs after it get `round`.  `idx` -1: the round had ended, start a new one.  `exit_mask`:
 * exit_request of every vCPU at the stop event (bit = cpu_index).  `kick_expire`: kick timer
 * expiry, written only for vmstate (-1 = not pending).
 */
typedef struct RRResume {
    bool valid;
    int32_t idx;
    int64_t left;
    int64_t round;
    uint64_t exit_mask;
    int64_t kick_expire;
} RRResume;

static RRResume rr_resume;

static void rr_kick_thread(void *opaque);

void tcg_rr_note_stop_event(void)
{
    CPUState *cpu;
    uint64_t mask = 0;

    CPU_FOREACH(cpu) {
        if (cpu->cpu_index < 64 && qatomic_read(&cpu->exit_request)) {
            mask |= 1ULL << cpu->cpu_index;
        }
    }
    rr_resume.exit_mask = mask;
}

static bool rr_any_vcpu_stopped(void)
{
    CPUState *cpu;

    CPU_FOREACH(cpu) {
        if (cpu->stop || cpu->stopped) {
            return true;
        }
    }
    return false;
}

/* A slice ended (rr thread, after tcg_cpu_exec, before icount_process_data). */
static void rr_resume_note_exit(CPUState *cpu, int64_t round)
{
    uint64_t bit = cpu->cpu_index < 64 ? 1ULL << cpu->cpu_index : 0;
    int64_t left;
    CPUState *next;

    if (!qatomic_read(&cpu->stop) || rr_resume.valid) {
        return;
    }
    left = cpu->neg.icount_decr.u16.low + cpu->icount_extra;
    rr_resume.valid = true;
    rr_resume.round = round;
    if (left > 0 && !(rr_resume.exit_mask & bit)) {
        rr_resume.idx = cpu->cpu_index;     /* without the stop it would have run on */
        rr_resume.left = left;
    } else {
        next = CPU_NEXT(cpu);
        rr_resume.idx = next ? next->cpu_index : -1;
        rr_resume.left = round;
    }
    rr_resume.exit_mask &= ~bit;            /* cpu_exec() consumed this vCPU's request */
}

/* The round loop met a stopped vCPU that had not run in this round. */
static void rr_resume_note_break(CPUState *cpu, int64_t round)
{
    if (rr_resume.valid) {
        return;
    }
    rr_resume.valid = true;
    rr_resume.idx = cpu->cpu_index;
    rr_resume.left = round;
    rr_resume.round = round;
}

/* The VM runs again (no vCPU stopped) and a stop left a resume point: restore the flags. */
static bool rr_resume_due(void)
{
    CPUState *cpu;

    if (!rr_resume.valid || rr_any_vcpu_stopped()) {
        return false;
    }
    CPU_FOREACH(cpu) {
        bool req = cpu->cpu_index < 64 && (rr_resume.exit_mask >> cpu->cpu_index) & 1;

        qatomic_set(&cpu->exit_request, req);
    }
    rr_resume.exit_mask = 0;
    if (rr_resume.idx < 0) {
        rr_resume.valid = false;            /* the round had ended: a normal new round */
        return false;
    }
    return true;
}

static int rr_resume_pre_save(void *opaque)
{
    rr_resume.kick_expire = (rr_kick_vcpu_timer && timer_pending(rr_kick_vcpu_timer))
        ? timer_expire_time_ns(rr_kick_vcpu_timer) : -1;
    return 0;
}

static int rr_resume_post_load(void *opaque, int version_id)
{
    if (rr_resume.kick_expire >= 0) {
        if (!rr_kick_vcpu_timer && CPU_NEXT(first_cpu)) {
            rr_kick_vcpu_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, rr_kick_thread, NULL);
        }
        if (rr_kick_vcpu_timer) {
            timer_mod(rr_kick_vcpu_timer, rr_resume.kick_expire);
        }
    } else if (rr_kick_vcpu_timer) {
        timer_del(rr_kick_vcpu_timer);
    }
    return 0;
}

static const VMStateDescription vmstate_rr_resume = {
    .name = "a6700-tcg-rr",
    .version_id = 1,
    .minimum_version_id = 1,
    .pre_save = rr_resume_pre_save,
    .post_load = rr_resume_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(valid, RRResume),
        VMSTATE_INT32(idx, RRResume),
        VMSTATE_INT64(left, RRResume),
        VMSTATE_INT64(round, RRResume),
        VMSTATE_UINT64(exit_mask, RRResume),
        VMSTATE_INT64(kick_expire, RRResume),
        VMSTATE_END_OF_LIST()
    }
};
'''

EDITS = [
    (
        '#include "tcg-accel-ops-icount.h"\n',
        '#include "tcg-accel-ops-icount.h"\n#include "migration/vmstate.h"\n#include "qemu/rr-resume.h"\n',
    ),
    (
        'static QEMUTimer *rr_kick_vcpu_timer;\nstatic CPUState *rr_current_cpu;\n',
        STATE,
    ),
    (
        '    while (all_cpu_threads_idle()) {\n        rr_stop_kick_timer();\n',
        '    while (all_cpu_threads_idle()) {\n'
        '        if (!rr_any_vcpu_stopped()) {\n'
        '            rr_stop_kick_timer();   /* a6700: a stop keeps the kick phase */\n'
        '        }\n',
    ),
    (
        '        /* Only used for icount_enabled() */\n'
        '        int64_t cpu_budget = 0;\n',
        '        /* Only used for icount_enabled() */\n'
        '        int64_t cpu_budget = 0;\n'
        '        int64_t first_left = -1;    /* a6700: resumed vCPU slice */\n'
        '        bool resume;\n',
    ),
    (
        '        if (icount_enabled()) {\n'
        '            int cpu_count = rr_cpu_count();\n'
        '\n'
        '            /* Account partial waits to QEMU_CLOCK_VIRTUAL.  */\n'
        '            icount_account_warp_timer();\n'
        '            /*\n'
        '             * Run the timers here.  This is much more efficient than\n'
        '             * waking up the I/O thread and waiting for completion.\n'
        '             */\n'
        '            icount_handle_deadline();\n'
        '\n'
        '            cpu_budget = icount_percpu_budget(cpu_count);\n'
        '        }\n'
        '\n'
        '        replay_mutex_unlock();\n'
        '\n'
        '        if (!cpu) {\n'
        '            cpu = first_cpu;\n'
        '        }\n',
        '        resume = icount_enabled() && rr_resume_due();\n'
        '        if (icount_enabled() && !resume) {\n'
        '            int cpu_count = rr_cpu_count();\n'
        '\n'
        '            /* Account partial waits to QEMU_CLOCK_VIRTUAL.  */\n'
        '            icount_account_warp_timer();\n'
        '            /*\n'
        '             * Run the timers here.  This is much more efficient than\n'
        '             * waking up the I/O thread and waiting for completion.\n'
        '             */\n'
        '            icount_handle_deadline();\n'
        '\n'
        '            cpu_budget = icount_percpu_budget(cpu_count);\n'
        '        }\n'
        '\n'
        '        replay_mutex_unlock();\n'
        '\n'
        '        if (resume) {\n'
        '            /* a6700: continue the round a stop interrupted (its deadlines already ran) */\n'
        '            cpu = qemu_get_cpu(rr_resume.idx);\n'
        '            cpu_budget = rr_resume.round;\n'
        '            first_left = rr_resume.left;\n'
        '            rr_resume.valid = false;\n'
        '        }\n'
        '        if (!cpu) {\n'
        '            cpu = first_cpu;\n'
        '        }\n',
    ),
    (
        '                if (icount_enabled()) {\n'
        '                    icount_prepare_for_run(cpu, cpu_budget);\n'
        '                }\n'
        '                r = tcg_cpu_exec(cpu);\n'
        '                if (icount_enabled()) {\n'
        '                    icount_process_data(cpu);\n'
        '                }\n',
        '                if (icount_enabled()) {\n'
        '                    icount_prepare_for_run(cpu, first_left >= 0 ? first_left\n'
        '                                                                : cpu_budget);\n'
        '                    first_left = -1;\n'
        '                }\n'
        '                r = tcg_cpu_exec(cpu);\n'
        '                if (icount_enabled()) {\n'
        '                    rr_resume_note_exit(cpu, cpu_budget);\n'
        '                    icount_process_data(cpu);\n'
        '                }\n',
    ),
    (
        '            } else if (cpu->stop) {\n'
        '                if (cpu->unplug) {\n',
        '            } else if (cpu->stop) {\n'
        '                if (icount_enabled()) {\n'
        '                    rr_resume_note_break(cpu, cpu_budget);\n'
        '                }\n'
        '                if (cpu->unplug) {\n',
    ),
    (
        '        single_tcg_halt_cond = cpu->halt_cond;\n'
        '        single_tcg_cpu_thread = cpu->thread;\n',
        '        single_tcg_halt_cond = cpu->halt_cond;\n'
        '        single_tcg_cpu_thread = cpu->thread;\n'
        '        vmstate_register(NULL, 0, &vmstate_rr_resume, &rr_resume);\n',
    ),
]


def patch_text(text):
    """Return the patched text; raise ValueError naming the first anchor that is not unique."""
    for old, new in EDITS:
        n = text.count(old)
        if n != 1:
            raise ValueError("anchor found %d times: %r" % (n, old[:80]))
        text = text.replace(old, new)
    return text


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_rr_resume.py <qemu-source-root>")
    root = sys.argv[1]
    rr = os.path.join(root, RR_FILE)
    if not os.path.isfile(rr):
        sys.exit("not a QEMU tree: " + root)
    with open(rr, encoding="utf-8") as fh:
        text = fh.read()
    hdr = os.path.join(root, HEADER_FILE)
    if MARK in text:
        if not os.path.isfile(hdr):
            sys.exit("partially patched tree (no %s), refusing to continue: %s" % (HEADER_FILE, root))
        print("patch_rr_resume: already applied")
        return
    try:
        text = patch_text(text)
    except ValueError as exc:
        sys.exit("unexpected layout (QEMU 10.0.0 only), nothing patched: %s: %s" % (RR_FILE, exc))
    with open(hdr, "w", encoding="utf-8") as fh:
        fh.write(HEADER)
    with open(rr, "w", encoding="utf-8") as fh:
        fh.write(text)
    print("patch_rr_resume: applied to " + rr)


if __name__ == "__main__":
    main()
