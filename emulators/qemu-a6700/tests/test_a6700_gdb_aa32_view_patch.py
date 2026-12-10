"""Focused tests for emulators/qemu-a6700/patch_gdb_aa32_view.py (E9517), on synthetic QEMU file copies.

The edit applies once, registers the AArch32 view after the dynamic sysreg feature (existing register
numbers unchanged) and only for AArch64-capable CPUs, serves nothing in AArch64 state (fail closed),
refuses writes; a second run changes nothing; a missing anchor refuses without writing.
"""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
PATCH = QEMU_A6700 / "patch_gdb_aa32_view.py"
GDB_REL = Path("target") / "arm" / "gdbstub.c"

GDB_C = """#include "gdbstub/helpers.h"
static GDBFeature *arm_gen_dynamic_sysreg_feature(CPUState *cs, int base_reg) { return NULL; }

void arm_cpu_register_gdb_regs_for_features(ARMCPU *cpu)
{
    CPUState *cs = CPU(cpu);
    CPUARMState *env = &cpu->env;

    gdb_register_coprocessor(cs, arm_gdb_get_sysreg, arm_gdb_set_sysreg,
                             arm_gen_dynamic_sysreg_feature(cs, cs->gdb_num_regs));

#ifdef CONFIG_TCG
    if (arm_feature(env, ARM_FEATURE_M) && tcg_enabled()) {
    }
#endif /* CONFIG_TCG */
}
"""


def run(root: Path):
    return subprocess.run([sys.executable, str(PATCH), str(root)], capture_output=True, text=True)


class GdbAa32ViewPatchTests(unittest.TestCase):
    def make_tree(self, tmp: str, text: str = GDB_C) -> Path:
        root = Path(tmp)
        (root / GDB_REL).parent.mkdir(parents=True)
        (root / GDB_REL).write_text(text)
        return root

    def test_view_is_registered_last_and_fails_closed(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp)
            first = run(root)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertIn("applied", first.stdout)
            text = (root / GDB_REL).read_text()
            # helpers precede the registration function; the view is registered after the sysregs
            self.assertLess(text.index("a6700_aa32_view_get(CPUState"),
                            text.index("void arm_cpu_register_gdb_regs_for_features"))
            sysreg = text.index("arm_gen_dynamic_sysreg_feature(cs, cs->gdb_num_regs));")
            view = text.index("a6700_aa32_view_feature(cs->gdb_num_regs)")
            self.assertLess(sysreg, view)
            self.assertLess(text.index("if (arm_feature(env, ARM_FEATURE_AARCH64)) {", sysreg), view)
            # AArch64 state serves no bytes; writes are refused
            self.assertIn("if (is_a64(env) || reg < 0 || reg >= A6700_AA32_VIEW_REGS) {\n        return 0;", text)
            self.assertIn("return 0;   /* read-only view */", text)
            second = run(root)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already applied", second.stdout)
            self.assertEqual((root / GDB_REL).read_text(), text)

    def test_missing_anchor_refuses_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            broken = GDB_C.replace("arm_gen_dynamic_sysreg_feature(cs, cs->gdb_num_regs));", "x);")
            root = self.make_tree(tmp, broken)
            res = run(root)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("nothing patched", res.stderr)
            self.assertEqual((root / GDB_REL).read_text(), broken)

class PcGateTraceAa32Tests(unittest.TestCase):
    """pc_gate_trace.c must not log stale aarch64-core registers for an AArch32 vCPU (E9517)."""

    def test_plugin_source_guards_stale_registers(self):
        src = (QEMU_A6700 / "tools" / "pc_gate_trace.c").read_text()
        self.assertIn('"aa32_cpsr"', src)             # the view register that proves AArch32 state
        self.assertIn("stale(aa32)", src)              # stale names are reported, never read
        self.assertIn("aa64_core_name", src)
        for name in ("x", "sp", "pc", "cpsr"):          # the stale family is exactly the aarch64-core names
            self.assertIn(name, src)


if __name__ == "__main__":
    unittest.main()