"""Focused tests for emulators/qemu-a6700/patch_rr_parallel_time.py (plan AF), on synthetic QEMU file copies
made from the script's own anchor texts (hermetic: no QEMU tree, no artifacts).

The edits apply once across all touched files; a second run changes nothing; a missing prerequisite or a
changed anchor refuses without writing.
"""
import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
PATCH = QEMU_A6700 / "patch_rr_parallel_time.py"
RR_REL = Path("accel") / "tcg" / "tcg-accel-ops-rr.c"


def load(name: str):
    spec = importlib.util.spec_from_file_location(name, QEMU_A6700 / (name + ".py"))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


PT = load("patch_rr_parallel_time")

PREREQ_RR = (
    "int rr_any_vcpu_stopped(void);\n"
    "/* patch_rr_cursor.py */\n"
    "rr_cursor_start()\n"
    "rr_resume_due\n"
)
PREREQ_COMMON = "icount_update_locked\nicount_get_raw_locked\n"


def fixtures() -> dict:
    """Each touched file: its prerequisite markers and every anchor of its edits, once."""
    out = {}
    for rel, edits in PT.all_edits().items():
        parts = [PREREQ_RR] if rel == str(RR_REL) else []
        if rel == PT.COMMON_FILE:
            parts = [PREREQ_COMMON]
        parts.extend(old for old, _new in edits)
        out[rel] = "\n".join(parts)
    return out


def make_tree(tmp: str, files: dict) -> Path:
    root = Path(tmp)
    for rel, text in files.items():
        path = root / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(text, encoding="utf-8")
    return root


def read_all(root: Path, files) -> dict:
    return {rel: (root / rel).read_text(encoding="utf-8") for rel in files}


def run(root: Path):
    return subprocess.run([sys.executable, str(PATCH), str(root)], capture_output=True, text=True)


class RrParallelTimePatchTests(unittest.TestCase):
    def test_applies_once_and_rerun_is_a_no_op(self):
        files = fixtures()
        with tempfile.TemporaryDirectory() as tmp:
            root = make_tree(tmp, files)
            first = run(root)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertIn("applied", first.stdout)
            text = read_all(root, files)
            rr = text[str(RR_REL)]
            self.assertIn("a6700-tcg-rr-pt", rr)
            self.assertIn("a6700_parallel_time", rr)
            self.assertIn("tcg_rr_pt_open_round(a6700_parallel_time", rr)
            self.assertIn(".needed = rr_pt_needed", rr)
            self.assertIn("icount_pt_end", text[PT.COMMON_FILE])
            self.assertIn("tcg_rr_pt_add", text[PT.COMMON_FILE])
            second = run(root)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already applied", second.stdout)
            self.assertEqual(read_all(root, files), text)

    def test_missing_prerequisite_refuses_without_writing(self):
        files = fixtures()
        files[str(RR_REL)] = files[str(RR_REL)].replace("rr_cursor_start()\n", "")
        with tempfile.TemporaryDirectory() as tmp:
            root = make_tree(tmp, files)
            res = run(root)
            self.assertNotEqual(res.returncode, 0)
            self.assertEqual(read_all(root, files), files)

    def test_missing_anchor_refuses_without_writing(self):
        files = fixtures()
        files[PT.OPS_FILE] = files[PT.OPS_FILE].replace(
            "void tcg_handle_interrupt(CPUState *cpu, int mask)\n", "void tcg_handle_interrupt_x(void)\n")
        with tempfile.TemporaryDirectory() as tmp:
            root = make_tree(tmp, files)
            res = run(root)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn("unexpected layout", res.stderr)
            self.assertEqual(read_all(root, files), files)

    def test_partly_applied_tree_refuses(self):
        files = fixtures()
        files[PT.OPS_FILE] = files[PT.OPS_FILE] + "/* patch_rr_parallel_time.py */\n"
        with tempfile.TemporaryDirectory() as tmp:
            root = make_tree(tmp, files)
            res = run(root)
            self.assertNotEqual(res.returncode, 0)
            self.assertEqual(read_all(root, files), files)


if __name__ == "__main__":
    unittest.main()
