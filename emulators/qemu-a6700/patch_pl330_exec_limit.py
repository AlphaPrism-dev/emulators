#!/usr/bin/env python3
"""Limit the per-instruction ``pl330-reg: exec`` line of the pl330_log research aid (idempotent).

Why (power-on speed-up, 2026-12-16): patch_pl330_log.py writes one ``-d unimp`` line per executed DMA330
instruction, and qemu_log() flushes every line, so each is one write syscall on the AP vCPU thread (the PL330
runs from a virtual-clock timer there).  A 0.46 s ROM power-on wrote 8.47 M exec lines (322 MB of ap-unimp.log),
and 76 % of the AP's busy tail was spent in that write (host sampling, run sp-b2).  Only 36 distinct
(pc, opcode) pairs occur; no tool or test parses the exec lines.

What: the exec line is written for the first A6700_PL330_EXEC_FIRST (64) executions of each (pc, opcode) pair;
later executions are only counted, and one summary line per process goes to stderr at exit in the a6700-log
form (``a6700-log: summary site=pl330-exec total=N shown=M suppressed=K``).  ``a6700_pl330_log_full`` (set by the
AP machine from ``log-level=full``, the existing diagnostic switch) writes every line exactly as before.  The
``pl330-args``, register read/write and FAULT lines are unchanged.  A full key table writes the line (fails
open).  Nothing is counted unless LOG_UNIMP is enabled.  No guest-visible state changes.

usage: patch_pl330_exec_limit.py <qemu-source-root>
Needs patch_pl330_log.py applied first.  The patched file stays under QEMU's GPL-2.0-or-later; only this script
is in the repository.
"""
import sys

MARK = "patch_pl330_exec_limit.py"

LIMITER = '''
/*
 * a6700 (patch_pl330_exec_limit.py): the per-instruction exec line of the pl330_log research aid is written
 * for the first A6700_PL330_EXEC_FIRST executions of each (pc, opcode); later ones are counted, and one
 * summary line per process goes to stderr at exit.  a6700_pl330_log_full (the AP machine's log-level=full)
 * writes every line as before.  A full key table shows the line (fails open).
 */
#define A6700_PL330_EXEC_FIRST 64
#define A6700_PL330_EXEC_SLOTS 4096

bool a6700_pl330_log_full;

typedef struct A6700Pl330ExecKey {
    uint32_t pc;
    uint8_t op;
    bool used;
    uint64_t count;
} A6700Pl330ExecKey;

static A6700Pl330ExecKey a6700_pl330_exec_tab[A6700_PL330_EXEC_SLOTS];
static uint64_t a6700_pl330_exec_total, a6700_pl330_exec_shown_n;
static bool a6700_pl330_exec_registered;

static void a6700_pl330_exec_summary(void)
{
    if (a6700_pl330_exec_total > a6700_pl330_exec_shown_n) {
        fprintf(stderr, "a6700-log: summary site=pl330-exec total=%" PRIu64 " shown=%" PRIu64
                " suppressed=%" PRIu64 "\\n", a6700_pl330_exec_total, a6700_pl330_exec_shown_n,
                a6700_pl330_exec_total - a6700_pl330_exec_shown_n);
        fflush(stderr);
    }
}

static bool a6700_pl330_exec_allow(uint32_t pc, uint8_t op)
{
    uint32_t h = (pc * 0x9E3779B1u) ^ op;
    unsigned i;

    if (a6700_pl330_log_full) {
        return true;
    }
    if (!a6700_pl330_exec_registered) {
        a6700_pl330_exec_registered = true;
        atexit(a6700_pl330_exec_summary);
    }
    a6700_pl330_exec_total++;
    for (i = 0; i < A6700_PL330_EXEC_SLOTS; i++) {
        A6700Pl330ExecKey *e = &a6700_pl330_exec_tab[(h + i) % A6700_PL330_EXEC_SLOTS];

        if (!e->used) {
            e->used = true;
            e->pc = pc;
            e->op = op;
        }
        if (e->pc == pc && e->op == op) {
            if (++e->count <= A6700_PL330_EXEC_FIRST) {
                a6700_pl330_exec_shown_n++;
                return true;
            }
            return false;
        }
    }
    a6700_pl330_exec_shown_n++;
    return true;
}
'''

EDITS = [
    (
        "static inline void pl330_exec_insn(PL330Chan *ch, const PL330InsnDesc *insn)\n",
        LIMITER.lstrip("\n") + "\n"
        "static inline void pl330_exec_insn(PL330Chan *ch, const PL330InsnDesc *insn)\n",
    ),
    (
        '    qemu_log_mask(LOG_UNIMP, "pl330-reg: exec pc 0x%x op 0x%02x\\n", (unsigned)ch->pc,\n'
        "                  (unsigned)buf[0]);\n",
        "    /* " + MARK + ": the first 64 per (pc, op) unless log-level=full */\n"
        "    if (qemu_loglevel_mask(LOG_UNIMP) && a6700_pl330_exec_allow(ch->pc, buf[0])) {\n"
        '        qemu_log_mask(LOG_UNIMP, "pl330-reg: exec pc 0x%x op 0x%02x\\n", (unsigned)ch->pc,\n'
        "                      (unsigned)buf[0]);\n"
        "    }\n",
    ),
]


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_pl330_exec_limit.py <qemu-source-root>")
    path = sys.argv[1] + "/hw/dma/pl330.c"
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if MARK in text:
        print(path + " already patched")
        return
    if "pl330-reg: exec" not in text:
        sys.exit("patch_pl330_log.py is not applied: " + path)
    for old, new in EDITS:
        if text.count(old) != 1:
            sys.exit("unexpected layout, not patched: " + old.strip().splitlines()[0])
    for old, new in EDITS:
        text = text.replace(old, new, 1)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    print(path + " patched")


if __name__ == "__main__":
    main()
