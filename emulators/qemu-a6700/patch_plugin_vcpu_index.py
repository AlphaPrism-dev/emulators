#!/usr/bin/env python3
"""Plugin callbacks read the executing vCPU's index at run time (idempotent, plugin-only).

Why (E9613): gen_cpu_index() (accel/tcg/plugin-gen.c) returns a constant, ``current_cpu->cpu_index``, when the
translation is not CF_PARALLEL, i.e. in every single-threaded -icount run.  A TB is translated once and shared
by all vCPUs of the round-robin thread, so its plugin callbacks report the vCPU that happened to be current
when the TB was translated, not the vCPU that executes it.  A resumed run translates its blocks again, so the
same instruction stream carried different vcpu= labels in the resumed and the uninterrupted run (E9613:
38988 of 124823 CP blocks; pc, instruction counts and the executed sequence were identical).

What: the index is loaded from the vCPU's CPUState at run time, as in parallel TCG.  Guest execution is
unchanged: only the plugin callback argument differs.  Cold runs keep their order of executions.

usage: patch_plugin_vcpu_index.py <qemu-source-root>
Every anchor must occur exactly once, otherwise the script exits non-zero and changes nothing.  The patched
file stays under QEMU's GPL-2.0-or-later; only this script is in the repository.
"""
import os
import sys

MARK = "patch_plugin_vcpu_index.py"

GEN_FILE = "accel/tcg/plugin-gen.c"

EDITS = [(
    "    if (!tcg_cflags_has(current_cpu, CF_PARALLEL)) {\n"
    "        return tcg_constant_i32(current_cpu->cpu_index);\n"
    "    }\n",
    "    /*\n"
    "     * a6700 (patch_plugin_vcpu_index.py, E9613): always load the index at run time.  A shared TB\n"
    "     * would otherwise report the vCPU that translated it, not the vCPU that executes it.\n"
    "     */\n",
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
        sys.exit("usage: patch_plugin_vcpu_index.py <qemu-source-root>")
    root = sys.argv[1]
    path = os.path.join(root, GEN_FILE)
    if not os.path.isfile(path):
        sys.exit("not a QEMU tree (no %s): %s" % (GEN_FILE, root))
    with open(path, encoding="utf-8") as fh:
        text = fh.read()
    if MARK in text:
        print("patch_plugin_vcpu_index: already applied")
        return
    try:
        out = patch_text(text, EDITS, GEN_FILE)
    except ValueError as exc:
        sys.exit("unexpected layout, nothing patched: %s" % exc)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(out)
    print("patch_plugin_vcpu_index: applied to " + root)


if __name__ == "__main__":
    main()
