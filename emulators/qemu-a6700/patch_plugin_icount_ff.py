#!/usr/bin/env python3
"""Add an icount fast-forward call to QEMU's plugin API (idempotent; needs patch_plugin_runctl.py first).

Why (E9490): 83 % of the instructions of a cold ILCE-6700 AP boot are one busy-wait loop of the
camera's eMMC driver that polls `jiffies`.  Under `-icount` every iteration is executed although its
result cannot change before the next timer interrupt, and no interrupt is delivered inside a
round-robin slice.  A plugin that has verified such a loop (tools/spin_ff.c) can account whole
iterations without executing them.

What: one new plugin API function

    uint64_t qemu_plugin_icount_ff(uint64_t unit, uint64_t max_units);

It runs in the vCPU thread, inside an instruction callback.  It takes `n = min(max_units, left / unit)`
where `left` is the calling vCPU's remaining instruction budget of the current `-icount` slice
(`icount_decr.u16.low + icount_extra`), removes `n * unit` instructions from that budget and returns
`n`.  The virtual clock and the slice accounting then read exactly as if `n * unit` instructions had
been executed (`icount_get_executed()` is `budget - (low + extra)`); the instructions that are left
are executed normally, so the slice still ends at the same instruction.  Without `-icount`, outside a
vCPU thread, or with `unit == 0`, it returns 0 and changes nothing.

The call itself has no effect unless a plugin calls it; no plugin is loaded by default.

Second call (E9505, read-only, for loop_watch action=ff):

    bool qemu_plugin_icount_slice(uint64_t *executed, uint64_t *left, int64_t *guest_ns,
                                  bool *exit_pending);

It reports the calling vCPU's position in its current `-icount` slice: instructions charged so far
(`icount_budget - (low + extra)`, TB granular), instructions left, the QEMU_CLOCK_VIRTUAL value that
includes this slice's executed instructions (computed from the icount state without the `can_do_io`
check of icount_get(), which would abort inside a plugin callback), and whether an exit or interrupt
request is pending (`icount_decr.u16.high != 0`: the next translation block start leaves the slice).
A plugin uses `executed` to prove that two points lie in one slice (no other vCPU ran between them)
and `exit_pending` to refuse a skip that would move a pending exit later in virtual time.  Without
`-icount` or outside a vCPU thread it returns false and writes nothing.  It changes no state.

A tree that already has the first call (an E9491 build) gets only the second one.

usage: patch_plugin_icount_ff.py <qemu-source-root>     (QEMU 11.1.x; anchors are checked)
Every anchor must occur exactly once, otherwise the script exits non-zero and changes nothing.  The
patched files stay under QEMU's GPL-2.0-or-later; only this script is in the repository.
"""
import os
import sys

MARK = "qemu_plugin_icount_ff"
MARK2 = "qemu_plugin_icount_slice"

HEADER_OLD = "include/qemu/qemu-plugin.h"
HEADER_NEW = "include/plugins/qemu-plugin.h"
API_FILE = "plugins/api.c"

HEADER_ANCHOR = "#endif /* QEMU_QEMU_PLUGIN_H */"
HEADER_DECL = '''/**
 * qemu_plugin_icount_ff() - account instructions of the current -icount slice without executing them
 * @unit: instructions of one unit (for example one iteration of a verified busy-wait loop)
 * @max_units: upper bound of units to account
 *
 * a6700 patch (patch_plugin_icount_ff.py, E9490).  Call from an instruction callback in the vCPU
 * thread.  Removes n * @unit instructions from the calling vCPU's remaining slice budget, with
 * n = min(@max_units, remaining / @unit), so the virtual clock reads as if they had been executed.
 * The caller must have verified that executing n units from the current instruction leaves the
 * guest in exactly the state it is in now.
 *
 * Returns: n (0 without -icount, outside a vCPU thread, or when less than one unit is left).
 */
QEMU_PLUGIN_API
uint64_t qemu_plugin_icount_ff(uint64_t unit, uint64_t max_units);

#endif /* QEMU_QEMU_PLUGIN_H */'''

API_INCLUDE_ANCHOR = '#include "qemu/plugin-runctl.h"\n'
API_INCLUDE = '#include "qemu/plugin-runctl.h"\n#include "exec/icount.h"\n'

API_ANCHOR = "\nbool qemu_plugin_bool_parse("
API_IMPL = '''
/*
 * icount fast-forward (a6700 patch, patch_plugin_icount_ff.py, E9490): vCPU thread, inside an
 * instruction callback.  The translation block that holds the callback was charged at its start;
 * the budget that is left is icount_decr.u16.low + icount_extra.  Taking instructions from it is
 * what executing them would have done (icount_get_executed() = budget - (low + extra)).
 */
uint64_t qemu_plugin_icount_ff(uint64_t unit, uint64_t max_units)
{
    CPUState *cpu = current_cpu;
    uint64_t left, units, take, from_extra;

    if (!cpu || !icount_enabled() || unit == 0 || cpu->icount_extra < 0) {
        return 0;
    }
    left = (uint64_t)cpu->neg.icount_decr.u16.low + (uint64_t)cpu->icount_extra;
    units = left / unit;
    if (units > max_units) {
        units = max_units;
    }
    if (units == 0) {
        return 0;
    }
    take = units * unit;
    from_extra = MIN(take, (uint64_t)cpu->icount_extra);
    cpu->icount_extra -= from_extra;
    cpu->neg.icount_decr.u16.low -= (uint16_t)(take - from_extra);
    return units;
}

bool qemu_plugin_bool_parse('''


HEADER_DECL2 = '''/**
 * qemu_plugin_icount_slice() - position of the calling vCPU in its current -icount slice
 * @executed: instructions charged in this slice so far (translation-block granular)
 * @left: instructions left in this slice's budget
 * @guest_ns: QEMU_CLOCK_VIRTUAL now, including this slice's executed instructions
 * @exit_pending: an exit or interrupt request is pending (the next block start leaves the slice)
 *
 * a6700 patch (patch_plugin_icount_ff.py, E9505).  Read-only.  Call from a callback in the vCPU
 * thread.  Two calls in one slice satisfy executed2 - executed1 == instructions run in between.
 *
 * Returns: false (outputs untouched) without -icount or outside a vCPU thread.
 */
QEMU_PLUGIN_API
bool qemu_plugin_icount_slice(uint64_t *executed, uint64_t *left, int64_t *guest_ns,
                              bool *exit_pending);

#endif /* QEMU_QEMU_PLUGIN_H */'''

API_INCLUDE2_ANCHOR = '#include "exec/icount.h"\n'
API_INCLUDE2 = ('#include "exec/icount.h"\n#include "qemu/seqlock.h"\n'
                '#include "system/cpu-timers-internal.h"\n')

API_IMPL2 = '''
/*
 * icount slice query (a6700 patch, patch_plugin_icount_ff.py, E9505): vCPU thread, read-only.
 * guest_ns is icount_get() without its can_do_io check (a plugin callback runs with can_do_io
 * false): bias + ((qemu_icount + executed) << shift), read under the vm_clock seqlock.
 */
bool qemu_plugin_icount_slice(uint64_t *executed, uint64_t *left, int64_t *guest_ns,
                              bool *exit_pending)
{
    CPUState *cpu = current_cpu;
    int64_t l, ex, raw, bias;
    int shift;
    unsigned start;

    if (!cpu || !icount_enabled() || cpu->icount_extra < 0) {
        return false;
    }
    l = (int64_t)cpu->neg.icount_decr.u16.low + cpu->icount_extra;
    ex = cpu->icount_budget - l;
    do {
        start = seqlock_read_begin(&timers_state.vm_clock_seqlock);
        raw = qatomic_read(&timers_state.qemu_icount);
        bias = qatomic_read(&timers_state.qemu_icount_bias);
        shift = qatomic_read(&timers_state.icount_time_shift);
    } while (seqlock_read_retry(&timers_state.vm_clock_seqlock, start));
    *executed = (uint64_t)ex;
    *left = (uint64_t)l;
    *guest_ns = bias + ((raw + ex) << shift);
    *exit_pending = qatomic_read(&cpu->neg.icount_decr.u16.high) != 0;
    return true;
}

bool qemu_plugin_bool_parse('''


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_plugin_icount_ff.py <qemu-source-root>")
    root = sys.argv[1]
    header = HEADER_NEW if os.path.isfile(os.path.join(root, HEADER_NEW)) else HEADER_OLD
    edits = [(header, HEADER_ANCHOR, HEADER_DECL),
             (API_FILE, API_INCLUDE_ANCHOR, API_INCLUDE),
             (API_FILE, API_ANCHOR, API_IMPL)]
    texts = {}
    for rel in (header, API_FILE):
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            sys.exit("not a QEMU tree (no %s): %s" % (rel, root))
        with open(path, encoding="utf-8") as handle:
            texts[rel] = handle.read()
    edits2 = [(header, HEADER_ANCHOR, HEADER_DECL2),
              (API_FILE, API_INCLUDE2_ANCHOR, API_INCLUDE2),
              (API_FILE, API_ANCHOR, API_IMPL2)]
    for mark in (MARK, MARK2):
        marked = [rel for rel, text in texts.items() if mark in text]
        if marked and len(marked) != len(texts):
            sys.exit("partially patched tree (%s has %s only), refusing to continue: %s"
                     % (", ".join(marked), mark, root))
    has1 = MARK in texts[API_FILE]
    has2 = MARK2 in texts[API_FILE]
    if has1 and has2:
        print("patch_plugin_icount_ff: already applied")
        return
    if has2:
        sys.exit("tree has qemu_plugin_icount_slice without qemu_plugin_icount_ff, refusing: " + root)
    if "qemu_plugin_runctl_event" not in texts[API_FILE]:
        sys.exit("patch_plugin_runctl.py must be applied first: " + root)
    if not os.path.isfile(os.path.join(root, "include", "exec", "icount.h")):
        sys.exit("unexpected layout (QEMU 11.1.x only): include/exec/icount.h is missing: " + root)
    if not os.path.isfile(os.path.join(root, "include", "system", "cpu-timers-internal.h")):
        sys.exit("unexpected layout (QEMU 11.1.x only): include/system/cpu-timers-internal.h is "
                 "missing: " + root)
    if has1:
        edits = []
    for rel, old, new in edits + edits2:
        if texts[rel].count(old) != 1:
            sys.exit("unexpected layout, nothing patched: %s: %r" % (rel, old.strip()[:60]))
        texts[rel] = texts[rel].replace(old, new, 1)
    for rel, text in texts.items():
        with open(os.path.join(root, rel), "w", encoding="utf-8", newline="\n") as handle:
            handle.write(text)
    print("patch_plugin_icount_ff: applied to %s (%s)" % (root, "slice query only" if has1 else "both calls"))


if __name__ == "__main__":
    main()
