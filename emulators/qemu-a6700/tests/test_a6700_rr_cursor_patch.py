"""Focused tests for emulators/qemu-a6700/patch_rr_cursor.py and patch_plugin_vcpu_index.py (E9613), on
synthetic QEMU file copies made from the scripts' own anchor texts (hermetic: no QEMU tree, no artifacts).

The edits apply once; a second run changes nothing; a missing prerequisite or a changed anchor refuses
without writing.
"""
import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
PATCH_DIR = QEMU_A6700
RR_REL = Path("accel") / "tcg" / "tcg-accel-ops-rr.c"
GEN_REL = Path("accel") / "tcg" / "plugin-gen.c"


def load(name: str):
    spec = importlib.util.spec_from_file_location(name, PATCH_DIR / (name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


CURSOR = load("patch_rr_cursor")
VCPU = load("patch_plugin_vcpu_index")

PREREQS = (
    "int rr_any_vcpu_stopped(void);\n"
    "bool icount_det_warp(void);\n"
    "/* patch_rr_rcu_det.py */\n"
)


def rr_fixture() -> str:
    """Every RR anchor once (the edits do not overlap), plus the prerequisite markers."""
    parts = [PREREQS]
    for old, _new in CURSOR.EDITS:
        parts.append(old)
    return "\n".join(parts)


def run(script: Path, root: Path):
    return subprocess.run([sys.executable, str(script), str(root)], capture_output=True, text=True)


class RrCursorPatchTests(unittest.TestCase):
    def make_tree(self, tmp: str, text: str) -> Path:
        root = Path(tmp)
        (root / RR_REL).parent.mkdir(parents=True)
        (root / RR_REL).write_text(text, encoding="utf-8")
        return root

    def test_applies_once_and_rerun_is_a_no_op(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp, rr_fixture())
            first = run(PATCH_DIR / "patch_rr_cursor.py", root)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertIn("applied", first.stdout)
            text = (root / RR_REL).read_text(encoding="utf-8")
            self.assertIn("patch_rr_cursor.py", text)
            self.assertIn("a6700-tcg-rr-cursor", text)
            self.assertIn("rr_cursor_start()", text)
            second = run(PATCH_DIR / "patch_rr_cursor.py", root)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already applied", second.stdout)
            self.assertEqual((root / RR_REL).read_text(encoding="utf-8"), text)

    def test_missing_prerequisite_refuses_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            text = rr_fixture().replace("bool icount_det_warp(void);\n", "")
            root = self.make_tree(tmp, text)
            res = run(PATCH_DIR / "patch_rr_cursor.py", root)
            self.assertNotEqual(res.returncode, 0)
            self.assertEqual((root / RR_REL).read_text(encoding="utf-8"), text)

    def test_missing_anchor_refuses_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            # drop the anchor of the RRResume state: the edit cannot be placed, nothing is written
            text = rr_fixture().replace(CURSOR.EDITS[1][0], "", 1)
            root = self.make_tree(tmp, text)
            res = run(PATCH_DIR / "patch_rr_cursor.py", root)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("nothing patched", res.stderr)
            self.assertEqual((root / RR_REL).read_text(encoding="utf-8"), text)


class PluginVcpuIndexPatchTests(unittest.TestCase):
    OLD_BLOCK = VCPU.EDITS[0][0]

    def fixture(self) -> str:
        return ("static TCGv_i32 gen_cpu_index(void)\n{\n"
                + self.OLD_BLOCK
                + "    TCGv_i32 cpu_index = tcg_temp_ebb_new_i32();\n    return cpu_index;\n}\n")

    def test_applies_once_and_rerun_is_a_no_op(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / GEN_REL).parent.mkdir(parents=True)
            (root / GEN_REL).write_text(self.fixture(), encoding="utf-8")
            first = run(PATCH_DIR / "patch_plugin_vcpu_index.py", root)
            self.assertEqual(first.returncode, 0, first.stderr)
            text = (root / GEN_REL).read_text(encoding="utf-8")
            self.assertNotIn("tcg_constant_i32(current_cpu->cpu_index)", text)
            self.assertIn("TCGv_i32 cpu_index = tcg_temp_ebb_new_i32();", text)
            second = run(PATCH_DIR / "patch_plugin_vcpu_index.py", root)
            self.assertIn("already applied", second.stdout)
            self.assertEqual((root / GEN_REL).read_text(encoding="utf-8"), text)

    def test_missing_anchor_refuses_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / GEN_REL).parent.mkdir(parents=True)
            text = "static void other(void) {}\n"
            (root / GEN_REL).write_text(text, encoding="utf-8")
            res = run(PATCH_DIR / "patch_plugin_vcpu_index.py", root)
            self.assertNotEqual(res.returncode, 0)
            self.assertEqual((root / GEN_REL).read_text(encoding="utf-8"), text)


if __name__ == "__main__":
    unittest.main()
