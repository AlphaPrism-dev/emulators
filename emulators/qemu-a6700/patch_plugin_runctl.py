#!/usr/bin/env python3
"""Add a run-control event call to QEMU 10.0.0's plugin API (idempotent, option A of RUN_TERMINATION_PLAN 3.2).

A plugin can observe guest PCs but has no way to end a run. This patch adds

    void qemu_plugin_runctl_event(const char *name, int kind, uint64_t icount, uint64_t pc,
                                  unsigned tail_insns);

(include/qemu/qemu-plugin.h, plugins/api.c; kind 0 progress, 1 target, 2 fault, 3 refused) and the
internal header include/qemu/plugin-runctl.h through which a machine registers the receiving hook:

    typedef void (*qemu_plugin_runctl_hook_fn)(const char *name, int kind, uint64_t icount,
                                               unsigned vcpu_index, uint64_t pc,
                                               unsigned tail_insns);
    void qemu_plugin_runctl_set_hook(qemu_plugin_runctl_hook_fn fn);

Threading: the API call runs in the calling vCPU thread WITHOUT the BQL. It only calls the hook (the
hook must therefore be thread safe and must not take the BQL or touch other CPUs; the a6700 machine
records the event and defers the vm stop to a main-loop bottom half). After the hook returns, the call
runs cpu_exit(current_cpu), so a stop requested by the hook takes effect at the next TB boundary. With
no hook registered the call is a no-op. Without CONFIG_PLUGIN the header offers an inline no-op
set_hook, so machine code builds either way.

usage: patch_plugin_runctl.py <qemu-source-root>
Supported: QEMU 10.0.0 (public header include/qemu/qemu-plugin.h) and QEMU 11.1.x (header moved to
include/plugins/qemu-plugin.h by upstream; the script picks whichever exists). Every anchor must occur
exactly once, otherwise the script exits non-zero and changes nothing. The patched files stay under QEMU's GPL-2.0-or-later; only this script is in the
repository.
"""
import os
import sys

MARK = "qemu_plugin_runctl_event"

INTERNAL_HEADER = '''/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Internal side of qemu_plugin_runctl_event() (added by emulators/qemu-a6700/patch_plugin_runctl.py).
 *
 * A machine registers one hook; the plugin API call forwards (name, kind, icount, vcpu, pc) to it.
 * kind: 0 progress, 1 target, 2 fault, 3 refused. The hook is called in the vCPU thread WITHOUT the
 * BQL: it must be thread safe, must not take the BQL and must not touch other CPUs; record the event
 * and defer the vm stop to a main-loop bottom half. After the hook returns the API call runs
 * cpu_exit(current_cpu) so a stop requested by the hook lands at the next TB boundary.
 * With no hook registered the API call returns at once.
 */
#ifndef QEMU_PLUGIN_RUNCTL_H
#define QEMU_PLUGIN_RUNCTL_H

#include <stdint.h>

typedef void (*qemu_plugin_runctl_hook_fn)(const char *name, int kind, uint64_t icount,
                                           unsigned vcpu_index, uint64_t pc,
                                           unsigned tail_insns);

#ifdef CONFIG_PLUGIN
void qemu_plugin_runctl_set_hook(qemu_plugin_runctl_hook_fn fn);
#else
static inline void qemu_plugin_runctl_set_hook(qemu_plugin_runctl_hook_fn fn)
{
}
#endif

#endif /* QEMU_PLUGIN_RUNCTL_H */
'''

HEADER_DECL = '''/**
 * qemu_plugin_runctl_event() - report a run-control event to the machine (a6700 patch)
 * @name: event name (copied by the receiver if it keeps it)
 * @kind: 0 progress, 1 target, 2 fault, 3 refused
 * @icount: executed-instruction count the plugin measured at the hit (reported, not used to stop)
 * @pc: guest PC of the hit
 * @tail_insns: instructions of the translation block that follow the hit instruction (the
 *              plugin knows it at translation time: n_insns - 1 - index). The machine reads
 *              the TB-granular instruction count (the whole TB is charged at its start) and
 *              subtracts it, which gives the exact count through the hit instruction even
 *              when the TB is aborted afterwards (I/O recompile, exception).
 *
 * Calls the hook a machine registered with qemu_plugin_runctl_set_hook() (include/qemu/
 * plugin-runctl.h), then cpu_exit() on the calling vCPU so a stop requested by the hook takes
 * effect at the next TB boundary. Runs in the vCPU thread without the BQL. No-op without a hook.
 */
QEMU_PLUGIN_API
void qemu_plugin_runctl_event(const char *name, int kind, uint64_t icount,
                              uint64_t pc, unsigned tail_insns);

#endif /* QEMU_QEMU_PLUGIN_H */'''

API_IMPL = '''
/*
 * Run-control event (a6700 patch): vCPU thread, no BQL. Only the registered hook runs here; the
 * machine records the event and defers the stop. cpu_exit() makes the vCPU leave its TB loop.
 */
static qemu_plugin_runctl_hook_fn runctl_hook;

void qemu_plugin_runctl_set_hook(qemu_plugin_runctl_hook_fn fn)
{
    qatomic_set(&runctl_hook, fn);
}

void qemu_plugin_runctl_event(const char *name, int kind, uint64_t icount,
                              uint64_t pc, unsigned tail_insns)
{
    qemu_plugin_runctl_hook_fn fn = qatomic_read(&runctl_hook);

    if (!fn || !current_cpu) {
        return;
    }
    fn(name, kind, icount, current_cpu->cpu_index, pc, tail_insns);
    cpu_exit(current_cpu);
}

bool qemu_plugin_bool_parse('''

# Public plugin header: include/qemu/ up to QEMU 10.x, include/plugins/ from QEMU 11.x on.
HEADER_OLD = "include/qemu/qemu-plugin.h"
HEADER_NEW = "include/plugins/qemu-plugin.h"


def plugin_header(root):
    return HEADER_NEW if os.path.isfile(os.path.join(root, HEADER_NEW)) else HEADER_OLD


EDITS = [
    (HEADER_OLD,
     "#endif /* QEMU_QEMU_PLUGIN_H */",
     HEADER_DECL),
    ("plugins/api.c",
     '#include "disas/disas.h"\n',
     '#include "disas/disas.h"\n#include "qemu/plugin-runctl.h"\n'),
    ("plugins/api.c",
     "\nbool qemu_plugin_bool_parse(",
     API_IMPL),
]


# Second, independent core fix (QEMU 10.0.0 plugin-gen.c; the same code is still in 11.1.4 and in upstream master
# as of 2026-12-02, so the fix is applied on both versions). Without CF_PARALLEL (every -icount run) gen_cpu_index()
# returns a SHARED TCG constant temp and gen_plugin_u64_ptr() multiplies it IN PLACE: for vCPU 1 the shared constant 1
# becomes entry_size (8), so any other use of constant 1 in the same TB (for example the EL argument of
# helper_rebuild_hflags_a64) is corrupted: "arm_mmu_idx_el: code should not be reached" (E9402; found with lldb on rc5).
GEN_FILE = "accel/tcg/plugin-gen.c"
GEN_OLD = """    TCGv_i32 cpu_index = gen_cpu_index();
    tcg_gen_muli_i32(cpu_index, cpu_index, entry_size);
    tcg_gen_ext_i32_ptr(ptr, cpu_index);
    tcg_temp_free_i32(cpu_index);
"""
GEN_NEW = """    TCGv_i32 cpu_index = gen_cpu_index();
    /* a6700 patch: never write the (possibly shared constant) cpu_index temp */
    TCGv_i32 cpu_off = tcg_temp_ebb_new_i32();
    tcg_gen_muli_i32(cpu_off, cpu_index, entry_size);
    tcg_gen_ext_i32_ptr(ptr, cpu_off);
    tcg_temp_free_i32(cpu_off);
    tcg_temp_free_i32(cpu_index);
"""


def apply_gen_fix(root):
    path = os.path.join(root, GEN_FILE)
    if not os.path.isfile(path):
        print("plugin runctl: " + GEN_FILE + " not found, cpu_index fix skipped")
        return
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if "a6700 patch: never write" in text:
        return
    if text.count(GEN_OLD) != 1:
        sys.exit("unexpected layout (QEMU 10.0.0 / 11.1.x only), cpu_index fix not applied: " + GEN_FILE)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text.replace(GEN_OLD, GEN_NEW, 1))
    print("plugin runctl: patched " + GEN_FILE + " (cpu_index constant temp fix)")


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_plugin_runctl.py <qemu-source-root>")
    root = sys.argv[1]
    if not os.path.isfile(os.path.join(root, "plugins", "api.c")):
        sys.exit("not a QEMU tree: " + root)
    header = plugin_header(root)
    edits = [(header if rel == HEADER_OLD else rel, old, new) for rel, old, new in EDITS]
    texts = {}
    for rel in sorted({rel for rel, _, _ in edits}):
        with open(os.path.join(root, rel), encoding="utf-8") as handle:
            texts[rel] = handle.read()
    patched = {rel: MARK in text for rel, text in texts.items()}
    if any(patched.values()) and not all(patched.values()):
        sys.exit("partially patched tree, refusing to continue: " + root)
    stale = sorted(rel for rel, text in texts.items() if MARK in text and "tail_insns" not in text)
    if stale:
        sys.exit("tree is patched with the OLD 4-argument qemu_plugin_runctl_event signature (no tail_insns) in "
                 + ", ".join(stale) + ": refusing to treat it as patched. Use a fresh QEMU clone "
                 "(for example build_qemu.sh with a new build directory) or restore those files from the "
                 "original source, then run this script again: " + root)
    header_path = os.path.join(root, "include", "qemu", "plugin-runctl.h")
    if not all(patched.values()):
        for rel, old, new in edits:
            if texts[rel].count(old) != 1:
                sys.exit("unexpected layout (QEMU 10.0.0 / 11.1.x only), nothing patched: %s: %r"
                         % (rel, old.strip()[:60]))
            texts[rel] = texts[rel].replace(old, new, 1)
        for rel, text in texts.items():
            with open(os.path.join(root, rel), "w", encoding="utf-8", newline="\n") as handle:
                handle.write(text)
        print("plugin runctl: patched " + ", ".join(sorted(texts)))
    existing = None
    if os.path.isfile(header_path):
        with open(header_path, encoding="utf-8") as handle:
            existing = handle.read()
    if existing != INTERNAL_HEADER:
        with open(header_path, "w", encoding="utf-8", newline="\n") as handle:
            handle.write(INTERNAL_HEADER)
        print("plugin runctl: wrote " + header_path)
    elif all(patched.values()):
        print("plugin runctl: already patched")
    apply_gen_fix(root)


if __name__ == "__main__":
    main()
