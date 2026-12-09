"""Focused tests for emulators/qemu-a6700/patch_rr_rcu_det.py (E9498), on synthetic QEMU file copies.

The edit applies once and guards the round-robin force-RCU kick with icount_det_active(); a second run
changes nothing; a missing prerequisite patch or a missing anchor refuses without writing.
"""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
PATCH = QEMU_A6700 / "patch_rr_rcu_det.py"
RR_REL = Path("accel") / "tcg" / "tcg-accel-ops-rr.c"

RR_C = """#include "exec/icount.h"
static bool rr_any_vcpu_stopped(void) { return false; }   /* patch_rr_resume.py */

static void rr_force_rcu(Notifier *notify, void *data)
{
    rr_kick_next_cpu();
}

static void rr_wait_io_event(void)
{
    if (icount_det_warp()) {   /* patch_icount_det.py */
        return;
    }
}
"""


def run(root: Path):
    return subprocess.run([sys.executable, str(PATCH), str(root)], capture_output=True, text=True)


class RrRcuDetPatchTests(unittest.TestCase):
    def make_tree(self, tmp: str, text: str = RR_C) -> Path:
        root = Path(tmp)
        (root / RR_REL).parent.mkdir(parents=True)
        (root / RR_REL).write_text(text)
        return root

    def test_kick_is_guarded_and_rerun_is_a_no_op(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp)
            first = run(root)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertIn("applied", first.stdout)
            text = (root / RR_REL).read_text()
            self.assertIn("patch_rr_rcu_det.py", text)
            self.assertIn('getenv("A6700_RR_RCU_KICK")', text)
            guard = text.index("if (icount_det_active() && !rr_rcu_kick_upstream())")
            self.assertLess(guard, text.index("    rr_kick_next_cpu();\n}"))
            second = run(root)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already applied", second.stdout)
            self.assertEqual((root / RR_REL).read_text(), text)

    def test_missing_icount_det_refuses_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            text = RR_C.replace("icount_det_warp", "icount_other")
            root = self.make_tree(tmp, text)
            res = run(root)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("patch_icount_det.py must be applied first", res.stderr)
            self.assertEqual((root / RR_REL).read_text(), text)

    def test_missing_rr_resume_refuses_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            text = RR_C.replace("rr_any_vcpu_stopped", "rr_other")
            root = self.make_tree(tmp, text)
            res = run(root)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("patch_rr_resume.py must be applied first", res.stderr)
            self.assertEqual((root / RR_REL).read_text(), text)

    def test_changed_anchor_refuses_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            text = RR_C.replace("    rr_kick_next_cpu();\n", "    rr_kick_all_cpus();\n")
            root = self.make_tree(tmp, text)
            res = run(root)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("unexpected layout", res.stderr)
            self.assertEqual((root / RR_REL).read_text(), text)

    def test_not_a_tree_refuses(self):
        with tempfile.TemporaryDirectory() as tmp:
            res = run(Path(tmp))
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("not a QEMU tree", res.stderr)

    def test_install_machine_applies_it_after_icount_det_for_11_1_trees(self):
        text = (QEMU_A6700 / "install_machine.sh").read_text()
        det = text.index('patch_icount_det.py" "$SRC"')
        rcu = text.index('patch_rr_rcu_det.py" "$SRC"')
        self.assertLess(det, rcu)
        self.assertLess(text.index('if [ "$QVER" != "10.0" ]; then'), rcu)
        self.assertLess(rcu, text.index("fi", rcu))


if __name__ == "__main__":
    unittest.main()
