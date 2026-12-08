#!/usr/bin/env python3
"""Save and restore the round-robin cursor across a lockstep pause and -loadvm (idempotent).

Why (E9613): a resumed co-sim (-loadvm of a pair rung) must continue exactly as the uninterrupted run did.
The round-robin thread keeps its position in a local variable (``cpu``): the vCPU it will run next.  The
lockstep timebase pause (a6700-timebase.h) stops every vCPU from a QEMU_CLOCK_VIRTUAL timer, which kicks
each vCPU (exit_request) and breaks the round at the cursor without recording a resume point
(rr_resume_note_break() runs only for a stop that is seen as cpu->stop).  The vmstate ``a6700-tcg-rr`` then
holds no cursor (valid = 0), so a loaded process started its round at vCPU 0.  The kicks also leave
exit_request set on the other vCPUs; a loaded process had them clear, so the uninterrupted run and the
loaded run took different no-op slices.  In E9613's window both happened to be equivalent (the vCPUs
passed over were idle), which is why the cursor was not observed; the state was incomplete regardless.

What: the thread records its cursor after every round-loop iteration (rr_cursor_now).  The vmstate
``a6700-tcg-rr`` gets a subsection ``a6700-tcg-rr-cursor`` (cursor and the exit_request mask of all vCPUs,
taken at save time).  On load, when there is no resume point (valid = 0), the exit_request flags are set
from the mask and the round-robin thread starts at the saved cursor.  Snapshots written by earlier
binaries have no subsection: they load as before.  A cold run is unchanged (no cursor, no flags).

usage: patch_rr_cursor.py <qemu-source-root>
Needs patch_rr_resume.py and patch_icount_det.py applied first.  Every anchor must occur exactly once,
otherwise the script exits non-zero and changes nothing.  The patched file stays under QEMU's
GPL-2.0-or-later; only this script is in the repository.
"""
import os
import sys

MARK = "patch_rr_cursor.py"   # in the comment of every edit

RR_FILE = "accel/tcg/tcg-accel-ops-rr.c"

EDITS = [
    # 1. resume-point state gets the cursor and the exit flags
    (
        "    int64_t kick_expire;\n"
        "} RRResume;\n",
        "    int64_t kick_expire;\n"
        "    /* a6700 (patch_rr_cursor.py, E9613): cursor and exit_request mask, subsection a6700-tcg-rr-cursor */\n"
        "    bool has_cursor;\n"
        "    int32_t cursor;\n"
        "    uint64_t flags;\n"
        "} RRResume;\n",
    ),
    # 2. the cursor after the last round-loop iteration, and the value a load hands to the thread
    (
        "static RRResume rr_resume;\n",
        "static RRResume rr_resume;\n"
        "\n"
        "/*\n"
        " * a6700 (patch_rr_cursor.py, E9613): rr_cursor_now is the vCPU the round-robin loop stopped at\n"
        " * (-1: the round had ended); rr_cursor_restore is set by a load without a resume point and\n"
        " * consumed when the thread starts.\n"
        " */\n"
        "static int rr_cursor_now = -1;\n"
        "static int rr_cursor_restore = -1;\n",
    ),
    # 3. save: the cursor and the live exit_request flags of every vCPU
    (
        "static int rr_resume_pre_save(void *opaque)\n"
        "{\n"
        "    rr_resume.kick_expire = (rr_kick_vcpu_timer && timer_pending(rr_kick_vcpu_timer))\n"
        "        ? timer_expire_time_ns(rr_kick_vcpu_timer) : -1;\n"
        "    return 0;\n"
        "}\n",
        "static int rr_resume_pre_save(void *opaque)\n"
        "{\n"
        "    CPUState *cpu;\n"
        "    uint64_t mask = 0;\n"
        "\n"
        "    rr_resume.kick_expire = (rr_kick_vcpu_timer && timer_pending(rr_kick_vcpu_timer))\n"
        "        ? timer_expire_time_ns(rr_kick_vcpu_timer) : -1;\n"
        "    /* a6700 (patch_rr_cursor.py, E9613): the round-robin position of this stop */\n"
        "    CPU_FOREACH(cpu) {\n"
        "        if (cpu->cpu_index < 64 && qatomic_read(&cpu->exit_request)) {\n"
        "            mask |= 1ULL << cpu->cpu_index;\n"
        "        }\n"
        "    }\n"
        "    rr_resume.has_cursor = true;\n"
        "    rr_resume.cursor = rr_cursor_now;\n"
        "    rr_resume.flags = mask;\n"
        "    return 0;\n"
        "}\n",
    ),
    # 4. load: without a resume point, restore the exit flags and the cursor (after the subsection)
    (
        "static int rr_resume_post_load(void *opaque, int version_id)\n"
        "{\n",
        "static int rr_resume_post_load(void *opaque, int version_id)\n"
        "{\n"
        "    /* a6700 (patch_rr_cursor.py, E9613): a stop without a resume point restores its cursor */\n"
        "    if (rr_resume.has_cursor && !rr_resume.valid) {\n"
        "        CPUState *cpu;\n"
        "\n"
        "        CPU_FOREACH(cpu) {\n"
        "            if (cpu->cpu_index < 64) {\n"
        "                qatomic_set(&cpu->exit_request, (rr_resume.flags >> cpu->cpu_index) & 1);\n"
        "            }\n"
        "        }\n"
        "        rr_cursor_restore = rr_resume.cursor;\n"
        "    }\n",
    ),
    # 5. the subsection and the thread's start position, before the main description
    (
        "static const VMStateDescription vmstate_rr_resume = {\n",
        "/*\n"
        " * a6700 (patch_rr_cursor.py, E9613): the cursor subsection is always written by this binary; a\n"
        " * snapshot without it (earlier binaries) loads with has_cursor = 0.\n"
        " */\n"
        "static bool rr_cursor_needed(void *opaque)\n"
        "{\n"
        "    return true;\n"
        "}\n"
        "\n"
        "static const VMStateDescription vmstate_rr_cursor = {\n"
        "    .name = \"a6700-tcg-rr-cursor\",\n"
        "    .version_id = 1,\n"
        "    .minimum_version_id = 1,\n"
        "    .needed = rr_cursor_needed,\n"
        "    .fields = (const VMStateField[]) {\n"
        "        VMSTATE_BOOL(has_cursor, RRResume),\n"
        "        VMSTATE_INT32(cursor, RRResume),\n"
        "        VMSTATE_UINT64(flags, RRResume),\n"
        "        VMSTATE_END_OF_LIST()\n"
        "    }\n"
        "};\n"
        "\n"
        "/* a6700 (patch_rr_cursor.py, E9613): the thread's first vCPU: the restored cursor, else vCPU 0 */\n"
        "static CPUState *rr_cursor_start(void)\n"
        "{\n"
        "    CPUState *cpu = NULL;\n"
        "\n"
        "    if (rr_cursor_restore >= 0) {\n"
        "        cpu = qemu_get_cpu(rr_cursor_restore);\n"
        "    }\n"
        "    rr_cursor_restore = -1;\n"
        "    return cpu ? cpu : first_cpu;\n"
        "}\n"
        "\n"
        "static const VMStateDescription vmstate_rr_resume = {\n",
    ),
    # 6. the subsection is part of the main description
    (
        "    .post_load = rr_resume_post_load,\n",
        "    .post_load = rr_resume_post_load,\n"
        "    /* a6700 (patch_rr_cursor.py, E9613) */\n"
        "    .subsections = (const VMStateDescription *const []) {\n"
        "        &vmstate_rr_cursor, NULL\n"
        "    },\n",
    ),
    # 7. the thread starts at the restored cursor
    (
        "    rr_start_kick_timer();\n"
        "\n"
        "    cpu = first_cpu;\n"
        "\n"
        "    while (1) {\n",
        "    rr_start_kick_timer();\n"
        "\n"
        "    cpu = rr_cursor_start();   /* a6700 (patch_rr_cursor.py, E9613) */\n"
        "\n"
        "    while (1) {\n",
    ),
    # 8. the cursor after each round-loop iteration
    (
        "        /* Does not need a memory barrier because a spurious wakeup is okay.  */\n"
        "        qatomic_set(&rr_current_cpu, NULL);\n",
        "        /* a6700 (patch_rr_cursor.py, E9613): the position a stop would save */\n"
        "        rr_cursor_now = cpu ? cpu->cpu_index : -1;\n"
        "        /* Does not need a memory barrier because a spurious wakeup is okay.  */\n"
        "        qatomic_set(&rr_current_cpu, NULL);\n",
    ),
]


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
        sys.exit("usage: patch_rr_cursor.py <qemu-source-root>")
    root = sys.argv[1]
    path = os.path.join(root, RR_FILE)
    if not os.path.isfile(path):
        sys.exit("not a QEMU tree (no %s): %s" % (RR_FILE, root))
    with open(path, encoding="utf-8") as fh:
        text = fh.read()
    if MARK in text:
        print("patch_rr_cursor: already applied")
        return
    for prereq in ("rr_any_vcpu_stopped", "icount_det_warp", "patch_rr_rcu_det.py"):
        if prereq not in text:
            sys.exit("%s must be applied first (%s): %s" % (prereq, "patch_rr_resume/icount_det/rcu_det", root))
    try:
        out = patch_text(text, EDITS, RR_FILE)
    except ValueError as exc:
        sys.exit("unexpected layout, nothing patched: %s" % exc)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(out)
    print("patch_rr_cursor: applied to " + root)


if __name__ == "__main__":
    main()
