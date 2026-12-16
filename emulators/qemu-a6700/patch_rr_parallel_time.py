#!/usr/bin/env python3
"""Parallel virtual time for the round-robin icount thread (plan AF, idempotent).

Why: in QEMU 11.1.4 the round-robin thread shares one virtual clock between the vCPUs: every executed
instruction of every vCPU adds to qemu_icount, and a slice that a vCPU does not use is discarded.  Virtual
time is therefore the SUM of the vCPUs' instructions.  On the camera the cores run in parallel, so the
CP's memcfg loop (one TLBI safe-work exit per MiB, the other cores spinning on a barrier) advanced the
clock about 3.9 ms per MiB instead of about 1 ms of real CPU time.  That is a systematic AP/CP timing error
whenever more than one core is busy.

What: with a6700_parallel_time (set by the machine property parallel-time, default on; off = upstream) a
round gives every vCPU its own clock.  A round opens at the deadline-aware budget (at most PT_ROUND_NS of
guest time, icount_pt_round_budget()).  The executed instructions of a vCPU go to pt_local[cpu_index]; the
clock every vCPU reads is qemu_icount (the round start) plus its own pt_local.  A vCPU runs until
pt_target - pt_local is used up, or it halts (done for the round).  An interrupt from another vCPU to a
halted one records the waker's time (pt_wake, the earliest wins); the halted vCPU runs again from there.  An
early exit (exit_request, TLBI safe work, I/O) keeps the same vCPU as the pass cursor (pt_next).  A stop
breaks the pass at pt_next, and the round continues there after the resume.  When every vCPU is done the
round closes: qemu_icount = pt_base + max(pt_local).  The round state is saved as the subsection
``a6700-tcg-rr-pt`` of ``a6700-tcg-rr`` (.needed = pt_open); with the flag off nothing changes.

Files (all anchors must occur exactly once, otherwise the script exits non-zero and changes nothing):
accel/tcg/tcg-accel-ops-rr.c, accel/tcg/tcg-accel-ops-icount.c, accel/tcg/tcg-accel-ops-icount.h,
accel/tcg/icount-common.c, accel/tcg/tcg-accel-ops.c, include/exec/icount.h, include/qemu/rr-resume.h,
plugins/api.c.  The machine sources (hw/arm/sony-a6700.c, sony-a6700-cp.c) set a6700_parallel_time from
their property; they are not patched here.

usage: patch_rr_parallel_time.py <qemu-source-root>
Needs patch_rr_cursor.py applied first.  The patched files stay under QEMU's GPL-2.0-or-later; only this
script is in the repository.
"""
import os
import sys

MARK = "patch_rr_parallel_time.py"   # in the comment of every edit

RR_FILE = "accel/tcg/tcg-accel-ops-rr.c"
ICOUNT_FILE = "accel/tcg/tcg-accel-ops-icount.c"
ICOUNT_H = "accel/tcg/tcg-accel-ops-icount.h"
COMMON_FILE = "accel/tcg/icount-common.c"
OPS_FILE = "accel/tcg/tcg-accel-ops.c"
EXEC_ICOUNT_H = "include/exec/icount.h"
RR_RESUME_H = "include/qemu/rr-resume.h"
API_FILE = "plugins/api.c"


def L(*lines):
    """Join C source lines with a trailing newline."""
    return "\n".join(lines) + "\n"


RR_EDITS = [
    # 1. the round state, in the resume structure (the vmstate subsection uses its offsets)
    (
        "typedef struct RRResume {\n",
        L("/* a6700 (patch_rr_parallel_time.py, plan AF): vCPU slots of the parallel-time round */",
          "#define PT_MAX_CPUS 8",
          "",
          "typedef struct RRResume {"),
    ),
    (
        "    uint64_t flags;\n} RRResume;\n",
        L("    uint64_t flags;",
          "    /* a6700 (patch_rr_parallel_time.py, plan AF): the parallel-time round, subsection a6700-tcg-rr-pt */",
          "    bool pt_open;",
          "    int64_t pt_base;",
          "    int64_t pt_target;",
          "    int32_t pt_next;",
          "    int64_t pt_local[PT_MAX_CPUS];",
          "    bool pt_done[PT_MAX_CPUS];",
          "    int64_t pt_wake[PT_MAX_CPUS];",
          "} RRResume;"),
    ),
    # 2. the pass sees a stop without a resume point: the exit flags are restored, the round continues at pt_next
    (
        "        rr_cursor_restore = rr_resume.cursor;\n    }\n",
        L("        rr_cursor_restore = rr_resume.cursor;",
          "    }",
          "    /* a6700 (patch_rr_parallel_time.py, plan AF): a parallel-time round resumes at its pass cursor */",
          "    if (rr_resume.pt_open) {",
          "        rr_cursor_restore = rr_resume.pt_next;",
          "    }"),
    ),
    # 3. the subsection, before the main description
    (
        "static const VMStateDescription vmstate_rr_resume = {\n",
        L("/*",
          " * a6700 (patch_rr_parallel_time.py, plan AF): the round is written only while it is open; a snapshot",
          " * without it loads as a closed round.",
          " */",
          "static bool rr_pt_needed(void *opaque)",
          "{",
          "    return rr_resume.pt_open;",
          "}",
          "",
          "static const VMStateDescription vmstate_rr_pt = {",
          "    .name = \"a6700-tcg-rr-pt\",",
          "    .version_id = 1,",
          "    .minimum_version_id = 1,",
          "    .needed = rr_pt_needed,",
          "    .fields = (const VMStateField[]) {",
          "        VMSTATE_BOOL(pt_open, RRResume),",
          "        VMSTATE_INT64(pt_base, RRResume),",
          "        VMSTATE_INT64(pt_target, RRResume),",
          "        VMSTATE_INT32(pt_next, RRResume),",
          "        VMSTATE_INT64_ARRAY(pt_local, RRResume, PT_MAX_CPUS),",
          "        VMSTATE_BOOL_ARRAY(pt_done, RRResume, PT_MAX_CPUS),",
          "        VMSTATE_INT64_ARRAY(pt_wake, RRResume, PT_MAX_CPUS),",
          "        VMSTATE_END_OF_LIST()",
          "    }",
          "};",
          "",
          "static const VMStateDescription vmstate_rr_resume = {"),
    ),
    (
        "        &vmstate_rr_cursor, NULL\n",
        "        &vmstate_rr_cursor, &vmstate_rr_pt, NULL\n",
    ),
    # 4. a round in progress is not a stop: the flags are restored and the pass continues (no resume point)
    (
        "    if (rr_resume.idx < 0) {\n",
        "    if (rr_resume.idx < 0 || rr_resume.pt_open) {   /* a6700 (patch_rr_parallel_time.py, plan AF) */\n",
    ),
    # 5. the round machinery, before the round-robin thread
    (
        "/*\n * In the single-threaded case each vCPU is simulated in turn. If\n",
        L("/*",
          " * a6700 (patch_rr_parallel_time.py, plan AF): parallel virtual time.  With a6700_parallel_time a round",
          " * gives every vCPU its own clock: its executed instructions go to pt_local[cpu_index] and qemu_icount",
          " * stays at pt_base until the round closes at pt_base + max(pt_local).  A vCPU is done for the round",
          " * when it has pt_target of its own time, or halts; a halted vCPU woken by another one runs again from",
          " * the waker's time.  A round is open from its start (the deadlines run then) to its close.",
          " */",
          "bool a6700_parallel_time;",
          "",
          "bool tcg_rr_pt_open(void)",
          "{",
          "    return rr_resume.pt_open;",
          "}",
          "",
          "int64_t tcg_rr_pt_local(int cpu_index)",
          "{",
          "    assert(cpu_index >= 0 && cpu_index < PT_MAX_CPUS);",
          "    return rr_resume.pt_local[cpu_index];",
          "}",
          "",
          "void tcg_rr_pt_add(int cpu_index, int64_t executed)",
          "{",
          "    assert(cpu_index >= 0 && cpu_index < PT_MAX_CPUS);",
          "    rr_resume.pt_local[cpu_index] += executed;",
          "}",
          "",
          "/* waker: the vCPU that raised the interrupt, -1 when none (the round start, time 0) */",
          "void tcg_rr_pt_note_wake(int target, int waker)",
          "{",
          "    int64_t at = waker >= 0 ? tcg_rr_pt_local(waker) : 0;",
          "",
          "    assert(target >= 0 && target < PT_MAX_CPUS);",
          "    if (rr_resume.pt_wake[target] < 0 || at < rr_resume.pt_wake[target]) {",
          "        rr_resume.pt_wake[target] = at;",
          "    }",
          "}",
          "",
          "void tcg_rr_pt_open_round(int64_t target)",
          "{",
          "    CPUState *cpu;",
          "    int i;",
          "",
          "    /* no round of length 0: a due timer the main loop must run (an AioContext list) needs the upstream",
          "     * zero-budget path, which drops the BQL in the slice */",
          "    if (!a6700_parallel_time || target <= 0) {",
          "        return;",
          "    }",
          "    CPU_FOREACH(cpu) {",
          "        assert(cpu->cpu_index < PT_MAX_CPUS);",
          "    }",
          "    rr_resume.pt_base = icount_get_raw();",
          "    rr_resume.pt_target = target;",
          "    rr_resume.pt_next = first_cpu ? first_cpu->cpu_index : -1;",
          "    for (i = 0; i < PT_MAX_CPUS; i++) {",
          "        rr_resume.pt_local[i] = 0;",
          "        rr_resume.pt_done[i] = false;",
          "        rr_resume.pt_wake[i] = -1;",
          "    }",
          "    rr_resume.pt_open = true;",
          "}",
          "",
          "/* a halted vCPU that an interrupt woke since it halted runs again from the waker's time */",
          "static void rr_pt_wake(CPUState *cpu)",
          "{",
          "    int i = cpu->cpu_index;",
          "",
          "    if (rr_resume.pt_wake[i] < 0 || !cpu_has_work(cpu)) {",
          "        return;",
          "    }",
          "    rr_resume.pt_local[i] = MAX(rr_resume.pt_local[i], rr_resume.pt_wake[i]);",
          "    rr_resume.pt_wake[i] = -1;",
          "    rr_resume.pt_done[i] = false;",
          "}",
          "",
          "static int64_t rr_pt_budget(CPUState *cpu)",
          "{",
          "    return rr_resume.pt_target - rr_resume.pt_local[cpu->cpu_index];",
          "}",
          "",
          "/* true: the vCPU takes no slice in this pass (done for the round, or halted and not woken) */",
          "static bool rr_pt_skip(CPUState *cpu)",
          "{",
          "    int i = cpu->cpu_index;",
          "",
          "    rr_pt_wake(cpu);",
          "    if (rr_resume.pt_done[i]) {",
          "        return true;",
          "    }",
          "    if (rr_pt_budget(cpu) <= 0 || (!cpu_can_run(cpu) && !cpu->stop)) {",
          "        rr_resume.pt_done[i] = true;",
          "        return true;",
          "    }",
          "    return false;",
          "}",
          "",
          "/* after a slice: true when the vCPU is done for the round (budget used up, or halted: WFI returns",
          " * EXCP_HLT with cpu->halted set, an idle vCPU EXCP_HALTED); false: an early exit with round time",
          " * left, so the pass stays on this vCPU */",
          "static bool rr_pt_slice_over(CPUState *cpu, int r)",
          "{",
          "    int i = cpu->cpu_index;",
          "",
          "    if (r == EXCP_HALTED || cpu->halted || rr_pt_budget(cpu) <= 0) {",
          "        rr_resume.pt_done[i] = true;",
          "    }",
          "    return rr_resume.pt_done[i];",
          "}",
          "",
          "/* the round is over when every vCPU is done (a vCPU woken meanwhile is not) */",
          "static bool rr_pt_round_over(void)",
          "{",
          "    CPUState *cpu;",
          "    bool over = true;",
          "",
          "    CPU_FOREACH(cpu) {",
          "        rr_pt_wake(cpu);",
          "        over = over && rr_resume.pt_done[cpu->cpu_index];",
          "    }",
          "    return over;",
          "}",
          "",
          "/* qemu_icount moves to the end of the busiest vCPU's time (monotonic, never backwards) */",
          "static void rr_pt_close_round(void)",
          "{",
          "    int64_t max = 0;",
          "    int i;",
          "",
          "    for (i = 0; i < PT_MAX_CPUS; i++) {",
          "        max = MAX(max, rr_resume.pt_local[i]);",
          "    }",
          "    icount_pt_end(rr_resume.pt_base + max);",
          "    rr_resume.pt_open = false;",
          "}",
          "",
          "/*",
          " * In the single-threaded case each vCPU is simulated in turn. If"),
    ),
    # 6. the round loop: the flag for this iteration, the round open, the per-vCPU dispatch, the pass end
    (
        "        bool resume;\n",
        "        bool resume;\n"
        "        bool pt_on = icount_enabled() && a6700_parallel_time;   /* a6700 (patch_rr_parallel_time.py) */\n",
    ),
    (
        "            icount_handle_deadline();\n\n            cpu_budget = icount_percpu_budget(cpu_count);\n",
        L("            if (!tcg_rr_pt_open()) {",
          "                icount_handle_deadline();",
          "",
          "                cpu_budget = icount_percpu_budget(cpu_count);",
          "                /* a6700 (patch_rr_parallel_time.py, plan AF): a parallel-time round opens here */",
          "                tcg_rr_pt_open_round(a6700_parallel_time ? icount_pt_round_budget() : 0);",
          "            }",
          "            /* a6700 (patch_rr_parallel_time.py, plan AF): no open round (length 0): upstream slices */",
          "            pt_on = pt_on && tcg_rr_pt_open();"),
    ),
    (
        "            if (cpu_can_run(cpu)) {\n                int r;\n\n                bql_unlock();\n",
        L("            /* a6700 (patch_rr_parallel_time.py, plan AF): no round time left, or halted: no slice */",
          "            if (pt_on && rr_pt_skip(cpu)) {",
          "                cpu = CPU_NEXT(cpu);",
          "                continue;",
          "            }",
          "            if (cpu_can_run(cpu)) {",
          "                int r;",
          "",
          "                if (pt_on) {",
          "                    cpu_budget = rr_pt_budget(cpu);",
          "                }",
          "                bql_unlock();"),
    ),
    (
        "                } else if (r == EXCP_ATOMIC) {\n"
        "                    bql_unlock();\n"
        "                    cpu_exec_step_atomic(cpu);\n"
        "                    bql_lock();\n"
        "                    break;\n"
        "                }\n",
        L("                } else if (r == EXCP_ATOMIC) {",
          "                    bql_unlock();",
          "                    cpu_exec_step_atomic(cpu);",
          "                    bql_lock();",
          "                    break;",
          "                }",
          "                /* a6700 (patch_rr_parallel_time.py, plan AF): an early exit keeps this vCPU as the cursor */",
          "                if (pt_on && !rr_pt_slice_over(cpu, r)) {",
          "                    break;",
          "                }"),
    ),
    (
        "        if (icount_enabled() && all_cpu_threads_idle()) {\n",
        L("        if (icount_enabled() && all_cpu_threads_idle()) {",
          "            /* a6700 (patch_rr_parallel_time.py, plan AF): every vCPU sleeps, so none moves in this round:",
          "             * close it before the idle warp, which must start from the closed clock */",
          "            if (a6700_parallel_time && tcg_rr_pt_open()) {",
          "                rr_pt_close_round();",
          "            }"),
    ),
    (
        "        rr_cursor_now = cpu ? cpu->cpu_index : -1;\n",
        L("        rr_cursor_now = cpu ? cpu->cpu_index : -1;",
          "        /* a6700 (patch_rr_parallel_time.py, plan AF): the pass cursor; the round closes when all are done */",
          "        if (pt_on) {",
          "            rr_resume.pt_next = rr_cursor_now;",
          "            if (!cpu && tcg_rr_pt_open() && rr_pt_round_over()) {",
          "                rr_pt_close_round();",
          "            }",
          "        }"),
    ),
]

ICOUNT_EDITS = {
    ICOUNT_FILE: [
        (
            "#include \"tcg-accel-ops-rr.h\"\n",
            "#include \"tcg-accel-ops-rr.h\"\n"
            "#include \"qemu/rr-resume.h\"   /* a6700 (patch_rr_parallel_time.py, plan AF) */\n",
        ),
        (
            "    cpu->icount_budget = MIN(icount_get_limit(), cpu_budget);\n",
            L("    /*",
              "     * a6700 (patch_rr_parallel_time.py, plan AF): a parallel-time slice is not cut at a timer armed inside",
              "     * the round; the round length already stops at the deadlines known at its open (timers fire then)",
              "     */",
              "    cpu->icount_budget = tcg_rr_pt_open() ? cpu_budget : MIN(icount_get_limit(), cpu_budget);"),
        ),
        (
            "/* Distribute the budget evenly across all CPUs */\n",
            L("/*",
              " * a6700 (patch_rr_parallel_time.py, plan AF): the length of a parallel-time round, icount units:",
              " * PT_ROUND_NS of guest time (10 us, the minimum of cp-rr-slice-ns), not past the next deadline.",
              " */",
              "#define PT_ROUND_NS 10000",
              "",
              "int64_t icount_pt_round_budget(void)",
              "{",
              "    return MIN(icount_get_limit(), icount_round(PT_ROUND_NS));",
              "}",
              "",
              "/* Distribute the budget evenly across all CPUs */"),
        ),
    ],
    ICOUNT_H: [
        (
            "int64_t icount_percpu_budget(int cpu_count);\n",
            "int64_t icount_percpu_budget(int cpu_count);\n"
            "int64_t icount_pt_round_budget(void);   /* a6700 (patch_rr_parallel_time.py, plan AF) */\n",
        ),
    ],
    COMMON_FILE: [
        (
            "#include \"system/cpu-timers-internal.h\"\n",
            "#include \"system/cpu-timers-internal.h\"\n"
            "#include \"qemu/rr-resume.h\"   /* a6700 (patch_rr_parallel_time.py, plan AF) */\n",
        ),
        (
            L("static void icount_update_locked(CPUState *cpu)",
              "{",
              "    int64_t executed = icount_get_executed(cpu);",
              "    cpu->icount_budget -= executed;",
              "",
              "    qatomic_set(&timers_state.qemu_icount,",
              "                timers_state.qemu_icount + executed);",
              "}"),
            L("static void icount_update_locked(CPUState *cpu)",
              "{",
              "    int64_t executed = icount_get_executed(cpu);",
              "    cpu->icount_budget -= executed;",
              "",
              "    /* a6700 (patch_rr_parallel_time.py, plan AF): a parallel-time round keeps the vCPU's own time */",
              "    if (tcg_rr_pt_open()) {",
              "        tcg_rr_pt_add(cpu->cpu_index, executed);",
              "        return;",
              "    }",
              "    qatomic_set(&timers_state.qemu_icount,",
              "                timers_state.qemu_icount + executed);",
              "}"),
        ),
        (
            "    /* The read is protected by the seqlock, but needs atomic to avoid UB */\n"
            "    return qatomic_read(&timers_state.qemu_icount);\n"
            "}\n",
            L("    /* The read is protected by the seqlock, but needs atomic to avoid UB */",
              "    if (cpu && cpu->running && tcg_rr_pt_open()) {",
              "        /* a6700 (patch_rr_parallel_time.py, plan AF): the round start plus this vCPU's own time */",
              "        return qatomic_read(&timers_state.qemu_icount) + tcg_rr_pt_local(cpu->cpu_index);",
              "    }",
              "    return qatomic_read(&timers_state.qemu_icount);",
              "}"),
        ),
        (
            "int64_t icount_to_ns(int64_t icount)\n{\n",
            L("/* a6700 (patch_rr_parallel_time.py, plan AF): end of a parallel-time round, seqlock as icount_update */",
              "void icount_pt_end(int64_t icount)",
              "{",
              "    seqlock_write_lock(&timers_state.vm_clock_seqlock,",
              "                       &timers_state.vm_clock_lock);",
              "    qatomic_set(&timers_state.qemu_icount, icount);",
              "    seqlock_write_unlock(&timers_state.vm_clock_seqlock,",
              "                         &timers_state.vm_clock_lock);",
              "}",
              "",
              "int64_t icount_to_ns(int64_t icount)",
              "{"),
        ),
    ],
    EXEC_ICOUNT_H: [
        (
            "int64_t icount_get_raw(void);\n",
            "int64_t icount_get_raw(void);\n"
            "void icount_pt_end(int64_t icount);   /* a6700 (patch_rr_parallel_time.py, plan AF) */\n",
        ),
    ],
    RR_RESUME_H: [
        (
            "void tcg_rr_note_stop_event(void);\n",
            L("void tcg_rr_note_stop_event(void);",
              "",
              "/*",
              " * a6700 (patch_rr_parallel_time.py, plan AF): parallel virtual time.  a6700_parallel_time is set by the",
              " * machine property parallel-time before the vCPUs start; the rest is the round state of the round-robin",
              " * thread (tcg_rr_pt_*), read by the icount clock, the plugin slice query and the interrupt hook.",
              " */",
              "extern bool a6700_parallel_time;",
              "bool tcg_rr_pt_open(void);",
              "int64_t tcg_rr_pt_local(int cpu_index);",
              "void tcg_rr_pt_add(int cpu_index, int64_t executed);",
              "void tcg_rr_pt_note_wake(int target, int waker);",
              "void tcg_rr_pt_open_round(int64_t target);"),
        ),
    ],
    OPS_FILE: [
        (
            "#include \"tcg-accel-ops-icount.h\"\n",
            "#include \"tcg-accel-ops-icount.h\"\n"
            "#include \"qemu/rr-resume.h\"   /* a6700 (patch_rr_parallel_time.py, plan AF) */\n",
        ),
        (
            "void tcg_handle_interrupt(CPUState *cpu, int mask)\n{\n    cpu_set_interrupt(cpu, mask);\n",
            L("void tcg_handle_interrupt(CPUState *cpu, int mask)",
              "{",
              "    cpu_set_interrupt(cpu, mask);",
              "",
              "    /*",
              "     * a6700 (patch_rr_parallel_time.py, plan AF): a halted vCPU woken during a parallel-time round",
              "     * runs again from the waker's time (no waker: the round start)",
              "     */",
              "    if (cpu->halted && tcg_rr_pt_open()) {",
              "        tcg_rr_pt_note_wake(cpu->cpu_index,",
              "                            current_cpu && current_cpu != cpu ? current_cpu->cpu_index : -1);",
              "    }"),
        ),
    ],
    API_FILE: [
        (
            "#include \"system/cpu-timers-internal.h\"\n",
            "#include \"system/cpu-timers-internal.h\"\n"
            "#include \"qemu/rr-resume.h\"   /* a6700 (patch_rr_parallel_time.py, plan AF) */\n",
        ),
        (
            "    *executed = (uint64_t)ex;\n",
            L("    /* a6700 (patch_rr_parallel_time.py, plan AF): the clock of this vCPU in a parallel-time round */",
              "    if (tcg_rr_pt_open()) {",
              "        raw += tcg_rr_pt_local(cpu->cpu_index);",
              "    }",
              "    *executed = (uint64_t)ex;"),
        ),
    ],
}

PREREQS = {
    RR_FILE: ("patch_rr_cursor.py", "rr_cursor_start()", "rr_resume_due"),
    COMMON_FILE: ("icount_update_locked", "icount_get_raw_locked"),
}


def patch_text(text, edits, name):
    """Return the patched text; raise ValueError naming the first anchor that is not unique."""
    for old, new in edits:
        n = text.count(old)
        if n != 1:
            raise ValueError("%s: anchor found %d times: %r" % (name, n, old[:80]))
        text = text.replace(old, new)
    return text


def all_edits():
    out = {RR_FILE: RR_EDITS}
    out.update(ICOUNT_EDITS)
    return out


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_rr_parallel_time.py <qemu-source-root>")
    root = sys.argv[1]
    if not os.path.isfile(os.path.join(root, RR_FILE)):
        sys.exit("not a QEMU tree (no %s): %s" % (RR_FILE, root))
    texts = {}
    for rel in all_edits():
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            sys.exit("missing %s: %s" % (rel, root))
        with open(path, encoding="utf-8") as fh:
            texts[rel] = fh.read()
    if all(MARK in text for text in texts.values()):
        print("patch_rr_parallel_time: already applied")
        return
    if any(MARK in text for text in texts.values()):
        sys.exit("partly applied (%s): nothing patched, restore the tree first: %s" % (MARK, root))
    for rel, markers in PREREQS.items():
        for marker in markers:
            if marker not in texts[rel]:
                sys.exit("%s must be applied first (%s missing in %s): %s" % ("patch_rr_cursor.py", marker, rel, root))
    outs = {}
    try:
        for rel, edits in all_edits().items():
            outs[rel] = patch_text(texts[rel], edits, rel)
    except ValueError as exc:
        sys.exit("unexpected layout, nothing patched: %s" % exc)
    for rel, out in outs.items():
        with open(os.path.join(root, rel), "w", encoding="utf-8") as fh:
            fh.write(out)
    print("patch_rr_parallel_time: applied to " + root)


if __name__ == "__main__":
    main()
