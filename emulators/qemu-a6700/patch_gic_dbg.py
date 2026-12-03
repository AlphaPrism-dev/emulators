#!/usr/bin/env python3
"""Research aid: GIC debug prints of QEMU 10.0.0's arm_gic.c, opt-in via A6700_GICDBG=1 (idempotent).

The `A6700GICDBG` stderr prints (set line 22/200-203/232/233, INTID 54 state, distributor
writes to the enable/pending/priority/target ranges) were first added as unconditional
edits of the shared build tree (E9209) and then copied into every private tree. This
script makes the repository the source of truth: it inserts the prints when absent, and
gates them behind the environment variable A6700_GICDBG (read once, first use) when they
exist unconditionally. Without the variable nothing is printed; with A6700_GICDBG=1 the
output is byte-identical to the old behaviour.

usage: patch_gic_dbg.py <qemu-source-root>
The patched file stays under QEMU's GPL-2.0-or-later; only this patch script is in the repository.
"""
import sys

MARK = "a6700_gicdbg()"
HELPER_ANCHOR = '#include "system/qtest.h"\n'
HELPER = (
    HELPER_ANCHOR
    + """
/* A6700 research aid: GIC debug prints are opt-in via A6700_GICDBG=1 (read once). */
static bool a6700_gicdbg(void)
{
    static int enabled = -1;
    if (enabled < 0) {
        const char *v = getenv("A6700_GICDBG");
        enabled = (v && *v && strcmp(v, "0") != 0) ? 1 : 0;
    }
    return enabled;
}
"""
)

# (old, new) for a tree that carries the old unconditional prints.
GATE_EDITS = [
    ("    if (irq == 22) {\n        fprintf(stderr, \"A6700GICDBG set line 22",
     "    if (a6700_gicdbg() && irq == 22) {\n        fprintf(stderr, \"A6700GICDBG set line 22"),
    ("    if (irq == 200 || irq == 201 || irq == 202 || irq == 203 ||\n        irq == 232 || irq == 233) {",
     "    if (a6700_gicdbg() && (irq == 200 || irq == 201 || irq == 202 || irq == 203 ||\n        irq == 232 || irq == 233)) {"),
    ("    if (irq == 54) {\n        fprintf(stderr, \"A6700GICDBG intid54",
     "    if (a6700_gicdbg() && irq == 54) {\n        fprintf(stderr, \"A6700GICDBG intid54"),
    ("    if ((offset >= 0x100 && offset < 0x124) ||\n        (offset >= 0x180 && offset < 0x1a4) ||\n"
     "        (offset >= 0x830 && offset < 0x838) ||\n        (offset >= 0xc00 && offset < 0xc10)) {\n"
     "        fprintf(stderr, \"A6700GICDBG dist write",
     "    if (a6700_gicdbg() &&\n        ((offset >= 0x100 && offset < 0x124) ||\n        (offset >= 0x180 && offset < 0x1a4) ||\n"
     "        (offset >= 0x830 && offset < 0x838) ||\n        (offset >= 0xc00 && offset < 0xc10))) {\n"
     "        fprintf(stderr, \"A6700GICDBG dist write"),
]

# (anchor, replacement) for a pristine tree; each replacement is the anchor plus gated prints.
INSERT_EDITS = [
    ("    GICState *s = (GICState *)opaque;\n    int cm, target;\n",
     "    GICState *s = (GICState *)opaque;\n    int cm, target;\n"
     "    if (a6700_gicdbg() && irq == 22) {\n"
     "        fprintf(stderr, \"A6700GICDBG set line 22 level %d\\n\", level);\n    }\n"
     "    if (a6700_gicdbg() && (irq == 200 || irq == 201 || irq == 202 || irq == 203 ||\n"
     "        irq == 232 || irq == 233)) {\n"
     "        fprintf(stderr, \"A6700GICDBG set line %d (INTID %d) level %d\\n\",\n"
     "                irq, irq + 32, level);\n    }\n"),
    ("    trace_gic_set_irq(irq, level, cm, target);\n\n    gic_update(s);\n",
     "    trace_gic_set_irq(irq, level, cm, target);\n\n    gic_update(s);\n"
     "    if (a6700_gicdbg() && irq == 54) {\n"
     "        fprintf(stderr, \"A6700GICDBG intid54 enabled=%d pending=%d level=%d target=%x ctlr=%x\\n\",\n"
     "                GIC_DIST_TEST_ENABLED(54, ALL_CPU_MASK),\n"
     "                gic_test_pending(s, 54, ALL_CPU_MASK),\n"
     "                GIC_DIST_TEST_LEVEL(54, ALL_CPU_MASK),\n"
     "                GIC_DIST_TARGET(54), s->ctlr);\n    }\n"),
    ("    int irq;\n    int i;\n    int cpu;\n\n    cpu = gic_get_current_cpu(s);\n    if (offset < 0x100) {",
     "    int irq;\n    int i;\n    int cpu;\n\n"
     "    if (a6700_gicdbg() &&\n        ((offset >= 0x100 && offset < 0x124) ||\n        (offset >= 0x180 && offset < 0x1a4) ||\n"
     "        (offset >= 0x830 && offset < 0x838) ||\n        (offset >= 0xc00 && offset < 0xc10))) {\n"
     "        fprintf(stderr, \"A6700GICDBG dist write off=%x val=%x\\n\",\n                (unsigned)offset, value);\n    }\n"
     "    cpu = gic_get_current_cpu(s);\n    if (offset < 0x100) {"),
]


def main():
    path = sys.argv[1] + "/hw/intc/arm_gic.c"
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if MARK in text and "static bool a6700_gicdbg" in text:
        print(path + " already patched")
        return
    if text.count(HELPER_ANCHOR) != 1:
        sys.exit("unexpected layout, helper anchor missing: " + path)
    edits = GATE_EDITS if "A6700GICDBG" in text else INSERT_EDITS
    for old, new in edits:
        if text.count(old) != 1:
            sys.exit("unexpected layout, not patched: " + old.splitlines()[0].strip())
        text = text.replace(old, new, 1)
    text = text.replace(HELPER_ANCHOR, HELPER, 1)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    print(path + " patched")


if __name__ == "__main__":
    main()
