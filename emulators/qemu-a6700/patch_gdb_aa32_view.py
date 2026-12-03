#!/usr/bin/env python3
"""Research aid: an AArch32 register view for AArch64-capable ARM CPUs (gdbstub + plugin API), idempotent.

Why (E9516, E9517): QEMU builds the register list of an AArch64-capable CPU (cortex-a53) from the
`aarch64-core` gdb feature, whose reads serve env->xregs[] and env->pc. A vCPU that runs in AArch32
state (the ILCE-6700 CP cores) keeps r0..r15 in env->regs[]; QEMU copies them into xregs[] only on an
exception into an AArch64 exception level, which the CP never takes. Plugins therefore read stale
values (every CP gate logged x0 = 0x108000) and r-names do not exist ("unreadable").

What: one extra gdb feature `org.qemu.a6700.aarch32-view` (XML `a6700-aarch32-view.xml`), registered
after all other features of an AArch64-capable CPU, so every existing register number is unchanged.
Registers: `r0`..`r15` (r13/r14 = SP/LR of the current mode, as QEMU holds them in env->regs[13]/[14];
r15 = env->regs[15]) and `aa32_cpsr` (cpsr_read()). Fail closed: in AArch64 state every register of
the view returns no bytes, so a plugin read fails ("unreadable") instead of returning a stale value.
Writes are refused (0 bytes). A QEMU without this patch has no `r0` register, so the same plugin also
fails closed there. Read-only debug view: no guest-visible state, timing or snapshot layout changes.

usage: patch_gdb_aa32_view.py <qemu-source-root>
The patched file stays under QEMU's GPL-2.0-or-later; only this patch script is in the repository.
"""
import os
import sys

GDB_FILE = os.path.join("target", "arm", "gdbstub.c")
MARK = "patch_gdb_aa32_view.py"

HELPERS_ANCHOR = "void arm_cpu_register_gdb_regs_for_features(ARMCPU *cpu)\n{\n"
HELPERS = """/*
 * a6700 (patch_gdb_aa32_view.py, E9517): AArch32 view of an AArch64-capable CPU. The aarch64-core
 * feature serves env->xregs[], which are stale while the vCPU runs in AArch32 state. r0..r15 and
 * aa32_cpsr are served only in AArch32 state; in AArch64 state they return no bytes (fail closed).
 */
#define A6700_AA32_VIEW_REGS 17

static int a6700_aa32_view_get(CPUState *cs, GByteArray *buf, int reg)
{
    CPUARMState *env = cpu_env(cs);

    if (is_a64(env) || reg < 0 || reg >= A6700_AA32_VIEW_REGS) {
        return 0;
    }
    if (reg < 16) {
        return gdb_get_reg32(buf, env->regs[reg]);
    }
    return gdb_get_reg32(buf, cpsr_read(env));
}

static int a6700_aa32_view_set(CPUState *cs, uint8_t *buf, int reg)
{
    return 0;   /* read-only view */
}

static GDBFeature *a6700_aa32_view_feature(int base_reg)
{
    static const char *const names[A6700_AA32_VIEW_REGS] = {
        "r0", "r1", "r2", "r3", "r4", "r5", "r6", "r7", "r8", "r9", "r10", "r11", "r12",
        "r13", "r14", "r15", "aa32_cpsr",
    };
    GDBFeature *feature = g_new0(GDBFeature, 1);
    GDBFeatureBuilder builder;

    gdb_feature_builder_init(&builder, feature, "org.qemu.a6700.aarch32-view",
                             "a6700-aarch32-view.xml", base_reg);
    for (int i = 0; i < A6700_AA32_VIEW_REGS; i++) {
        gdb_feature_builder_append_reg(&builder, names[i], 32, i, "uint32", NULL);
    }
    gdb_feature_builder_end(&builder);
    return feature;
}

"""

REGISTER_ANCHOR = (
    "    gdb_register_coprocessor(cs, arm_gdb_get_sysreg, arm_gdb_set_sysreg,\n"
    "                             arm_gen_dynamic_sysreg_feature(cs, cs->gdb_num_regs));\n"
)
REGISTER = REGISTER_ANCHOR + (
    "    if (arm_feature(env, ARM_FEATURE_AARCH64)) {\n"
    "        /* a6700 (patch_gdb_aa32_view.py): registered last, existing numbers unchanged */\n"
    "        gdb_register_coprocessor(cs, a6700_aa32_view_get, a6700_aa32_view_set,\n"
    "                                 a6700_aa32_view_feature(cs->gdb_num_regs));\n"
    "    }\n"
)


def patch_text(text: str) -> str:
    for anchor in (HELPERS_ANCHOR, REGISTER_ANCHOR):
        if text.count(anchor) != 1:
            raise ValueError("anchor found %d times: %r" % (text.count(anchor), anchor[:60]))
    text = text.replace(HELPERS_ANCHOR, HELPERS + HELPERS_ANCHOR, 1)
    return text.replace(REGISTER_ANCHOR, REGISTER, 1)


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_gdb_aa32_view.py <qemu-source-root>")
    root = sys.argv[1]
    path = os.path.join(root, GDB_FILE)
    if not os.path.isfile(path):
        sys.exit("not a QEMU tree (no %s): %s" % (GDB_FILE, root))
    with open(path, encoding="utf-8") as fh:
        text = fh.read()
    if MARK in text:
        print("patch_gdb_aa32_view: already applied")
        return
    try:
        out = patch_text(text)
    except ValueError as exc:
        sys.exit("unexpected layout, nothing patched: %s" % exc)
    with open(path, "w", encoding="utf-8") as fh:
        fh.write(out)
    print("patch_gdb_aa32_view: applied to " + root)


if __name__ == "__main__":
    main()
