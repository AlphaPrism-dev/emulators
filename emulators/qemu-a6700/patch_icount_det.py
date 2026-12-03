#!/usr/bin/env python3
"""Make `-icount sleep=off` runs independent of host time: the idle warp moves into the vCPU thread (idempotent).

Why (E9463): two cold AP boots to G7 on the same binary and inputs gave different guest_ns and icount
(E9460), and E9431 saw a sporadic non-canonical rung build.  Upstream QEMU has two host-time inputs in a
non-replay `-icount sleep=off` run:

1. **The idle warp runs in the main-loop thread.**  ``main_loop_wait()`` calls ``icount_start_warp_timer()``
   after every wake-up of the main loop (QMP traffic, eMMC thread-pool completions, the vCPU thread's own
   ``qemu_notify_event()``).  It warps QEMU_CLOCK_VIRTUAL by "next deadline minus now" when
   ``all_cpu_threads_idle()``.  The round-robin vCPU thread updates both inputs without the BQL: a vCPU
   that executes WFI sets ``halted`` inside ``cpu_exec()``, and its executed instructions reach
   ``timers_state.qemu_icount`` only afterwards, in ``icount_process_data()``.  A main-loop wake-up that
   lands in that window sees every vCPU idle and a stale clock, so the warp overshoots the deadline by the
   unaccounted instructions; its ``qemu_clock_notify()`` then queues work on the first vCPU and kicks the
   current one at a host-timed point.  Both change the guest's four-vCPU interleaving.
2. **The icount slice limit includes QEMU_CLOCK_REALTIME deadlines** (``icount_get_limit()``), so any
   realtime timer cuts round-robin slices at host-timed instruction counts.

What: while ``icount_det_active()`` (icount on, ``sleep=off``, no record/replay, and the environment
variable ``A6700_ICOUNT_MAINLOOP_WARP`` not ``1``), ``icount_start_warp_timer()`` returns at once, the
round-robin thread performs the same warp itself in ``rr_wait_io_event()`` (BQL held, every vCPU idle,
every slice accounted, no vCPU stop pending, VM running) and leaves the wait so that its own
``icount_handle_deadline()`` runs the due timers, and ``icount_get_limit()`` ignores realtime timers.
The warp target is upstream's: the earliest non-external QEMU_CLOCK_VIRTUAL deadline, with the rr kick
timer stopped first.  ``A6700_ICOUNT_MAINLOOP_WARP=1`` restores the upstream behaviour (comparison only).

usage: patch_icount_det.py <qemu-source-root>
Needs the round-robin resume patch (patch_rr_resume.py) applied first.  Every anchor must occur exactly
once, otherwise the script exits non-zero and changes nothing.  The patched files stay under QEMU's
GPL-2.0-or-later; only this script is in the repository.
"""
import os
import sys

MARK = "patch_icount_det.py"   # in the comment of every edit

HEADER_FILE = "include/exec/icount.h"
COMMON_FILE = "accel/tcg/icount-common.c"
LIMIT_FILE = "accel/tcg/tcg-accel-ops-icount.c"
RR_FILE = "accel/tcg/tcg-accel-ops-rr.c"

HEADER_EDITS = [(
    "void icount_start_warp_timer(void);\n",
    "void icount_start_warp_timer(void);\n"
    "/* a6700 (patch_icount_det.py, E9463): -icount sleep=off warp in the round-robin thread */\n"
    "bool icount_det_active(void);\n"
    "bool icount_det_warp(void);\n",
)]

COMMON_EDITS = [
    (
        "void icount_start_warp_timer(void)\n"
        "{\n"
        "    int64_t clock;\n"
        "    int64_t deadline;\n"
        "\n"
        "    assert(icount_enabled());\n",
        "/*\n"
        " * a6700 (patch_icount_det.py, E9463): in a non-replay -icount sleep=off run the idle warp is\n"
        " * done by the round-robin vCPU thread (icount_det_warp), never by the main loop, whose wake-ups\n"
        " * are host-timed and race with the vCPU thread's unlocked halt and icount updates.\n"
        " * A6700_ICOUNT_MAINLOOP_WARP=1 restores the upstream main-loop warp.\n"
        " */\n"
        "bool icount_det_active(void)\n"
        "{\n"
        "    static int mainloop_warp = -1;\n"
        "\n"
        "    if (mainloop_warp < 0) {\n"
        "        const char *env = getenv(\"A6700_ICOUNT_MAINLOOP_WARP\");\n"
        "\n"
        "        mainloop_warp = env && !strcmp(env, \"1\");\n"
        "    }\n"
        "    return icount_enabled() && !icount_sleep && replay_mode == REPLAY_MODE_NONE &&\n"
        "           !mainloop_warp;\n"
        "}\n"
        "\n"
        "/*\n"
        " * Round-robin thread, BQL held, every vCPU idle and every slice accounted.  Warp\n"
        " * QEMU_CLOCK_VIRTUAL to the earliest non-external virtual deadline (as upstream\n"
        " * icount_start_warp_timer with sleep=off).  true: the clock is now at a due deadline and the\n"
        " * caller must run the timers (icount_handle_deadline); false: nothing to warp to, wait.\n"
        " */\n"
        "bool icount_det_warp(void)\n"
        "{\n"
        "    int64_t deadline;\n"
        "\n"
        "    if (!icount_det_active() || !runstate_is_running()) {\n"
        "        return false;\n"
        "    }\n"
        "    deadline = qemu_clock_deadline_ns_all(QEMU_CLOCK_VIRTUAL,\n"
        "                                          ~QEMU_TIMER_ATTR_EXTERNAL);\n"
        "    if (deadline < 0) {\n"
        "        return false;\n"
        "    }\n"
        "    if (deadline > 0) {\n"
        "        seqlock_write_lock(&timers_state.vm_clock_seqlock,\n"
        "                           &timers_state.vm_clock_lock);\n"
        "        qatomic_set(&timers_state.qemu_icount_bias,\n"
        "                    timers_state.qemu_icount_bias + deadline);\n"
        "        seqlock_write_unlock(&timers_state.vm_clock_seqlock,\n"
        "                             &timers_state.vm_clock_lock);\n"
        "    }\n"
        "    return true;\n"
        "}\n"
        "\n"
        "void icount_start_warp_timer(void)\n"
        "{\n"
        "    int64_t clock;\n"
        "    int64_t deadline;\n"
        "\n"
        "    assert(icount_enabled());\n"
        "\n"
        "    if (icount_det_active()) {\n"
        "        return;   /* a6700: the round-robin thread warps (icount_det_warp) */\n"
        "    }\n",
    ),
]

LIMIT_EDITS = [(
    "        /* Check realtime timers, because they help with input processing */\n"
    "        deadline = qemu_soonest_timeout(deadline,\n"
    "                qemu_clock_deadline_ns_all(QEMU_CLOCK_REALTIME,\n"
    "                                           QEMU_TIMER_ATTR_ALL));\n",
    "        /*\n"
    "         * Check realtime timers, because they help with input processing.\n"
    "         * a6700 (patch_icount_det.py, E9463): not in a deterministic sleep=off run, where a\n"
    "         * host-time deadline would cut slices at host-timed instruction counts.\n"
    "         */\n"
    "        if (!icount_det_active()) {\n"
    "            deadline = qemu_soonest_timeout(deadline,\n"
    "                    qemu_clock_deadline_ns_all(QEMU_CLOCK_REALTIME,\n"
    "                                               QEMU_TIMER_ATTR_ALL));\n"
    "        }\n",
)]

RR_EDITS = [(
    "    while (all_cpu_threads_idle()) {\n"
    "        if (!rr_any_vcpu_stopped()) {\n"
    "            rr_stop_kick_timer();   /* a6700: a stop keeps the kick phase */\n"
    "        }\n"
    "        qemu_cond_wait_bql(first_cpu->halt_cond);\n"
    "    }\n",
    "    while (all_cpu_threads_idle()) {\n"
    "        if (!rr_any_vcpu_stopped()) {\n"
    "            rr_stop_kick_timer();   /* a6700: a stop keeps the kick phase */\n"
    "            /*\n"
    "             * a6700 (patch_icount_det.py, E9463): -icount sleep=off warp here, with every\n"
    "             * slice accounted, instead of in the main loop; the caller's\n"
    "             * icount_handle_deadline() then runs the due timers in this thread.\n"
    "             */\n"
    "            if (icount_det_warp()) {\n"
    "                break;\n"
    "            }\n"
    "        }\n"
    "        qemu_cond_wait_bql(first_cpu->halt_cond);\n"
    "    }\n",
)]

FILES = [(HEADER_FILE, HEADER_EDITS), (COMMON_FILE, COMMON_EDITS), (LIMIT_FILE, LIMIT_EDITS),
         (RR_FILE, RR_EDITS)]


def patch_text(text, edits, name):
    """Return the patched text; raise ValueError naming the first anchor that is not unique."""
    for old, new in edits:
        n = text.count(old)
        if n != 1:
            raise ValueError("%s: anchor found %d times: %r" % (name, n, old[:80]))
        text = text.replace(old, new)
    return text


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_icount_det.py <qemu-source-root>")
    root = sys.argv[1]
    texts = {}
    for name, _ in FILES:
        path = os.path.join(root, name)
        if not os.path.isfile(path):
            sys.exit("not a QEMU tree (no %s): %s" % (name, root))
        with open(path, encoding="utf-8") as fh:
            texts[name] = fh.read()
    marked = [name for name, _ in FILES if MARK in texts[name]]
    if marked:
        if len(marked) != len(FILES):
            sys.exit("partially patched tree (%s only), refusing to continue: %s"
                     % (", ".join(marked), root))
        print("patch_icount_det: already applied")
        return
    if "rr_any_vcpu_stopped" not in texts[RR_FILE]:
        sys.exit("patch_rr_resume.py must be applied first: " + root)
    out = {}
    try:
        for name, edits in FILES:
            out[name] = patch_text(texts[name], edits, name)
    except ValueError as exc:
        sys.exit("unexpected layout, nothing patched: %s" % exc)
    for name, _ in FILES:
        with open(os.path.join(root, name), "w", encoding="utf-8") as fh:
            fh.write(out[name])
    print("patch_icount_det: applied to " + root)


if __name__ == "__main__":
    main()
