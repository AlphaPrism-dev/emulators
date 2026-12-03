#!/usr/bin/env python3
"""Make `-icount sleep=off` round-robin runs independent of the RCU thread's timing (idempotent).

Why (E9498): after E9463 cold AP boots on the WSL host still reached one of two G7 identities (E9493).
The second one appears when the ``call_rcu`` thread forces a grace period while the round-robin vCPU
thread is executing.  ``wait_for_readers()`` (util/rcu.c) forces as soon as 30 callbacks are queued, after
5 sleeps of 10 ms host time, or during ``drain_call_rcu()``, and then calls every reader's force-RCU
notifier.  The round-robin notifier, ``rr_force_rcu()``, calls ``rr_kick_next_cpu()``, which sets
``exit_request`` on the vCPU that is running at that host moment.  Its slice ends at a host-timed
instruction count, the round ends early, and the other vCPUs run earlier than they otherwise would.
At machine start (about 30 callbacks are queued by machine init) this moves the secondary CPUs' parking
code in front of the boot CPU's first counter reads, so the kernel's early timestamps and the entropy
that depends on them differ; the run then follows a second, equally fixed trajectory.

What: while ``icount_det_active()`` holds (patch_icount_det.py: icount on, ``sleep=off``, no
record/replay, ``A6700_ICOUNT_MAINLOOP_WARP`` not ``1``) and the environment variable
``A6700_RR_RCU_KICK`` is not ``1``, ``rr_force_rcu()`` returns without kicking.  The grace period then
ends when the vCPU thread leaves ``cpu_exec()`` at the end of its slice, which under icount always
happens after at most one round budget (the slice limit is derived from virtual deadlines, and the
round-robin kick timer is a QEMU_CLOCK_VIRTUAL timer).  An idle round-robin thread waits outside any
RCU read-side section and does not delay a grace period.  ``A6700_RR_RCU_KICK=1`` restores the upstream
kick (comparison only).

usage: patch_rr_rcu_det.py <qemu-source-root>
Needs patch_rr_resume.py and patch_icount_det.py applied first.  Every anchor must occur exactly once,
otherwise the script exits non-zero and changes nothing.  The patched file stays under QEMU's
GPL-2.0-or-later; only this script is in the repository.
"""
import os
import sys

MARK = "patch_rr_rcu_det.py"   # in the comment of every edit

RR_FILE = "accel/tcg/tcg-accel-ops-rr.c"

RR_EDITS = [(
    "static void rr_force_rcu(Notifier *notify, void *data)\n"
    "{\n"
    "    rr_kick_next_cpu();\n"
    "}\n",
    "/*\n"
    " * a6700 (patch_rr_rcu_det.py, E9498): in a deterministic -icount sleep=off run the RCU thread\n"
    " * does not kick the running vCPU; its grace period ends at the end of the current slice.  The\n"
    " * kick would cut the slice at a host-timed instruction count.  A6700_RR_RCU_KICK=1 restores it.\n"
    " */\n"
    "static bool rr_rcu_kick_upstream(void)\n"
    "{\n"
    "    static int upstream = -1;\n"
    "\n"
    "    if (upstream < 0) {\n"
    "        const char *env = getenv(\"A6700_RR_RCU_KICK\");\n"
    "\n"
    "        upstream = env && !strcmp(env, \"1\");\n"
    "    }\n"
    "    return upstream;\n"
    "}\n"
    "\n"
    "static void rr_force_rcu(Notifier *notify, void *data)\n"
    "{\n"
    "    if (icount_det_active() && !rr_rcu_kick_upstream()) {\n"
    "        return;   /* a6700: no host-timed slice cut (patch_rr_rcu_det.py) */\n"
    "    }\n"
    "    rr_kick_next_cpu();\n"
    "}\n",
)]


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
        sys.exit("usage: patch_rr_rcu_det.py <qemu-source-root>")
    root = sys.argv[1]
    path = os.path.join(root, RR_FILE)
    if not os.path.isfile(path):
        sys.exit("not a QEMU tree (no %s): %s" % (RR_FILE, root))
    with open(path, encoding="utf-8") as fh:
        text = fh.read()
    if MARK in text:
        print("patch_rr_rcu_det: already applied")
        return
    if "rr_any_vcpu_stopped" not in text:
        sys.exit("patch_rr_resume.py must be applied first: " + root)
    if "icount_det_warp" not in text:
        sys.exit("patch_icount_det.py must be applied first: " + root)
    try:
        out = patch_text(text, RR_EDITS, RR_FILE)
    except ValueError as exc:
        sys.exit("unexpected layout, nothing patched: %s" % exc)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(out)
    print("patch_rr_rcu_det: applied to " + root)


if __name__ == "__main__":
    main()
