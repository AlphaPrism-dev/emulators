"""Focused tests for emulators/qemu-a6700/patch_plugin_runctl.py (run on synthetic QEMU file copies)."""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
PATCH = QEMU_A6700 / "patch_plugin_runctl.py"

PLUGIN_H = """#define QEMU_PLUGIN_API
QEMU_PLUGIN_API
uint64_t qemu_plugin_u64_sum(qemu_plugin_u64 entry);

#endif /* QEMU_QEMU_PLUGIN_H */
"""
API_C = """#include "qemu/osdep.h"
#include "disas/disas.h"
#include "plugin.h"

void qemu_plugin_outs(const char *string)
{
}

bool qemu_plugin_bool_parse(const char *name, const char *value, bool *ret)
{
    return false;
}
"""


def run_patch(root: Path):
    return subprocess.run([sys.executable, str(PATCH), str(root)], capture_output=True, text=True)


class PluginRunctlPatchTests(unittest.TestCase):
    def make_tree(self, tmp: str, plugin_h=PLUGIN_H, api_c=API_C) -> Path:
        root = Path(tmp)
        (root / "include" / "qemu").mkdir(parents=True)
        (root / "plugins").mkdir()
        (root / "include" / "qemu" / "qemu-plugin.h").write_text(plugin_h)
        (root / "plugins" / "api.c").write_text(api_c)
        return root

    def test_patch_applies_and_is_idempotent(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp)
            first = run_patch(root)
            self.assertEqual(first.returncode, 0, first.stderr)
            snapshot = {p: p.read_text() for p in root.rglob("*") if p.is_file()}
            header = (root / "include" / "qemu" / "qemu-plugin.h").read_text()
            self.assertIn("QEMU_PLUGIN_API\nvoid qemu_plugin_runctl_event(", header)
            self.assertTrue(header.rstrip().endswith("#endif /* QEMU_QEMU_PLUGIN_H */"))
            api = (root / "plugins" / "api.c").read_text()
            self.assertIn('#include "qemu/plugin-runctl.h"', api)
            self.assertIn("cpu_exit(current_cpu)", api)
            self.assertLess(api.index("qemu_plugin_runctl_event"), api.index("qemu_plugin_bool_parse"))
            internal = (root / "include" / "qemu" / "plugin-runctl.h").read_text()
            self.assertIn("qemu_plugin_runctl_set_hook", internal)
            self.assertIn("unsigned vcpu_index", internal)
            second = run_patch(root)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already patched", second.stdout)
            self.assertEqual(snapshot, {p: p.read_text() for p in root.rglob("*") if p.is_file()})

    def test_missing_anchor_fails_and_changes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp, api_c=API_C.replace("bool qemu_plugin_bool_parse", "bool other_fn"))
            before = {p: p.read_text() for p in root.rglob("*") if p.is_file()}
            result = run_patch(root)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("unexpected layout", result.stderr)
            self.assertEqual(before, {p: p.read_text() for p in root.rglob("*") if p.is_file()})

    def test_duplicate_anchor_fails(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp, plugin_h=PLUGIN_H + "#endif /* QEMU_QEMU_PLUGIN_H */\n")
            result = run_patch(root)
            self.assertNotEqual(result.returncode, 0)
            self.assertFalse((root / "include" / "qemu" / "plugin-runctl.h").exists())

    def test_partially_patched_tree_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp, plugin_h=PLUGIN_H + "/* qemu_plugin_runctl_event */\n")
            result = run_patch(root)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("partially patched", result.stderr)

    def test_old_four_argument_signature_is_refused(self):
        with tempfile.TemporaryDirectory() as tmp:
            old_decl = "QEMU_PLUGIN_API\nvoid qemu_plugin_runctl_event(const char *name, int kind, uint64_t icount, uint64_t pc);\n"
            root = self.make_tree(
                tmp,
                plugin_h=PLUGIN_H.replace("#endif", old_decl + "\n#endif"),
                api_c=API_C.replace("bool qemu_plugin_bool_parse",
                                    "void qemu_plugin_runctl_event(const char *name, int kind, uint64_t icount, uint64_t pc)\n{\n}\n\nbool qemu_plugin_bool_parse"))
            before = {p: p.read_text() for p in root.rglob("*") if p.is_file()}
            result = run_patch(root)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("OLD 4-argument", result.stderr)
            self.assertEqual(before, {p: p.read_text() for p in root.rglob("*") if p.is_file()})

    def test_cpu_index_const_temp_fix_applies_once(self):
        gen = (
            "static TCGv_ptr gen_plugin_u64_ptr(qemu_plugin_u64 entry)\n{\n"
            "    TCGv_i32 cpu_index = gen_cpu_index();\n"
            "    tcg_gen_muli_i32(cpu_index, cpu_index, entry_size);\n"
            "    tcg_gen_ext_i32_ptr(ptr, cpu_index);\n"
            "    tcg_temp_free_i32(cpu_index);\n}\n")
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp)
            (root / "accel" / "tcg").mkdir(parents=True)
            target = root / "accel" / "tcg" / "plugin-gen.c"
            target.write_text(gen)
            self.assertEqual(run_patch(root).returncode, 0)
            fixed = target.read_text()
            self.assertIn("tcg_gen_muli_i32(cpu_off, cpu_index, entry_size);", fixed)
            self.assertNotIn("muli_i32(cpu_index, cpu_index", fixed)
            self.assertEqual(run_patch(root).returncode, 0)
            self.assertEqual(fixed, target.read_text())

    def test_qemu_11_header_location(self):
        # QEMU 11.x moved the public plugin header to include/plugins/; the internal header stays.
        with tempfile.TemporaryDirectory() as tmp:
            root = Path(tmp)
            (root / "include" / "plugins").mkdir(parents=True)
            (root / "include" / "qemu").mkdir(parents=True)
            (root / "plugins").mkdir()
            (root / "include" / "plugins" / "qemu-plugin.h").write_text(PLUGIN_H)
            (root / "plugins" / "api.c").write_text(API_C)
            result = run_patch(root)
            self.assertEqual(result.returncode, 0, result.stderr)
            header = (root / "include" / "plugins" / "qemu-plugin.h").read_text()
            self.assertIn("void qemu_plugin_runctl_event(", header)
            self.assertFalse((root / "include" / "qemu" / "qemu-plugin.h").exists())
            self.assertTrue((root / "include" / "qemu" / "plugin-runctl.h").is_file())

    def test_unsupported_qemu_version_is_refused(self):
        sd_patch = QEMU_A6700 / "patch_sd_emmc.py"
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "VERSION").write_text("10.2.0\n")
            result = subprocess.run([sys.executable, str(sd_patch), tmp], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("unsupported QEMU version", result.stderr)

    def test_not_a_qemu_tree(self):
        with tempfile.TemporaryDirectory() as tmp:
            self.assertNotEqual(run_patch(Path(tmp)).returncode, 0)

if __name__ == "__main__":
    unittest.main()
