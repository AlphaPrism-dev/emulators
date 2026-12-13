"""Focused tests for patch_sd_boot_op.py (E6700010), run on synthetic QEMU file copies.

The edits apply once to all three files, a second run changes nothing, a missing anchor refuses
without writing, and a tree without patch_sd_emmc.py's field refuses.
"""
import importlib.util
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

QDIR = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
PATCH = QDIR / "patch_sd_boot_op.py"
_spec = importlib.util.spec_from_file_location("patch_sd_boot_op", PATCH)
MOD = importlib.util.module_from_spec(_spec)
_spec.loader.exec_module(MOD)


def _write_tree(root, drop_first_sd_anchor=False):
    for rel, edits in MOD.FILES:
        olds = [old for old, _ in edits]
        if drop_first_sd_anchor and rel == "hw/sd/sd.c":
            olds = olds[1:] + ["    uint8_t ext_csd_rev;\n"]
        path = Path(root) / rel
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text("/* synthetic */\n" + "\n/* gap */\n".join(olds), encoding="utf-8")


def _run(root):
    return subprocess.run([sys.executable, str(PATCH), str(root)], capture_output=True, text=True)


class SdBootOpPatchTests(unittest.TestCase):
    def test_applies_once_then_reports_applied(self):
        with tempfile.TemporaryDirectory() as tmp:
            _write_tree(tmp)
            first = _run(tmp)
            self.assertEqual(first.returncode, 0, first.stderr)
            self.assertIn("applied to", first.stdout)
            texts = {rel: (Path(tmp) / rel).read_text(encoding="utf-8") for rel, _ in MOD.FILES}
            for rel, edits in MOD.FILES:
                for _, new in edits:
                    self.assertIn(new, texts[rel])
            second = _run(tmp)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already applied", second.stdout)
            for rel, _ in MOD.FILES:
                self.assertEqual((Path(tmp) / rel).read_text(encoding="utf-8"), texts[rel])

    def test_missing_anchor_refuses_without_writing(self):
        with tempfile.TemporaryDirectory() as tmp:
            _write_tree(tmp, drop_first_sd_anchor=True)
            before = {rel: (Path(tmp) / rel).read_text(encoding="utf-8") for rel, _ in MOD.FILES}
            result = _run(tmp)
            self.assertNotEqual(result.returncode, 0)
            for rel, _ in MOD.FILES:
                self.assertEqual((Path(tmp) / rel).read_text(encoding="utf-8"), before[rel])

    def test_needs_patch_sd_emmc_first(self):
        with tempfile.TemporaryDirectory() as tmp:
            _write_tree(tmp)
            sd = Path(tmp) / "hw/sd/sd.c"
            sd.write_text(sd.read_text(encoding="utf-8").replace("ext_csd_rev", "ext_csd_xx"),
                          encoding="utf-8")
            result = _run(tmp)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("patch_sd_emmc.py first", result.stderr)


if __name__ == "__main__":
    unittest.main()
