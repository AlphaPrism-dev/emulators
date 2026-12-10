"""Focused tests for the E9490 host-speed patch scripts (run on synthetic QEMU file copies).

Covers emulators/qemu-a6700/patch_sd_inserted_fast.py and patch_plugin_icount_ff.py: the edits apply
once, a second run changes nothing, and a missing anchor or a missing prerequisite refuses without
writing.
"""
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
QDIR = QEMU_A6700
SD_PATCH = QDIR / "patch_sd_inserted_fast.py"
FF_PATCH = QDIR / "patch_plugin_icount_ff.py"

SD_C = """static size_t sd_write_data(SDState *sd, const void *buf, size_t length)
{
    const uint8_t *value = buf;

    if (!sd->blk || !blk_is_inserted(sd->blk)) {
        return length;
    }
    return length;
}

static size_t sd_read_data(SDState *sd, void *buf, size_t length)
{
    uint8_t *value = buf;

    if (!sd->blk || !blk_is_inserted(sd->blk)) {
        memset(buf, dummy_byte, length);
        return length;
    }
    return length;
}
"""
PLUGIN_H = """#define QEMU_PLUGIN_API
QEMU_PLUGIN_API
void qemu_plugin_runctl_event(const char *name, int kind, uint64_t icount,
                              uint64_t pc, unsigned tail_insns);

#endif /* QEMU_QEMU_PLUGIN_H */
"""
API_C = """#include "qemu/osdep.h"
#include "disas/disas.h"
#include "qemu/plugin-runctl.h"
#include "plugin.h"

void qemu_plugin_runctl_event(const char *name, int kind, uint64_t icount,
                              uint64_t pc, unsigned tail_insns)
{
}

bool qemu_plugin_bool_parse(const char *name, const char *value, bool *ret)
{
    return false;
}
"""


def run(script: Path, root: Path):
    return subprocess.run([sys.executable, str(script), str(root)], capture_output=True, text=True)


def snapshot(root: Path) -> dict:
    return {p: p.read_text() for p in root.rglob("*") if p.is_file()}


class SdInsertedFastPatchTests(unittest.TestCase):
    def make_tree(self, tmp: str, sd_c: str = SD_C) -> Path:
        root = Path(tmp)
        (root / "hw" / "sd").mkdir(parents=True)
        (root / "hw" / "sd" / "sd.c").write_text(sd_c)
        return root

    def test_both_paths_check_only_at_block_start_and_rerun_is_a_no_op(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp)
            first = run(SD_PATCH, root)
            self.assertEqual(first.returncode, 0, first.stderr)
            text = (root / "hw" / "sd" / "sd.c").read_text()
            self.assertEqual(
                text.count("(sd->data_offset == 0 && !blk_is_inserted(sd->blk))"), 2)
            self.assertNotIn("if (!sd->blk || !blk_is_inserted(sd->blk)) {", text)
            before = snapshot(root)
            second = run(SD_PATCH, root)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already applied", second.stdout)
            self.assertEqual(before, snapshot(root))

    def test_missing_anchor_refuses_and_writes_nothing(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp, SD_C.replace("uint8_t *value = buf;\n\n    if (!sd->blk || !blk_is_inserted(sd->blk)) {\n        memset",
                                                    "uint8_t *value = buf;\n    if (!sd->blk) {\n        memset"))
            before = snapshot(root)
            result = run(SD_PATCH, root)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(before, snapshot(root))


class PluginIcountFfPatchTests(unittest.TestCase):
    def make_tree(self, tmp: str, api_c: str = API_C, icount_h: bool = True) -> Path:
        root = Path(tmp)
        (root / "include" / "plugins").mkdir(parents=True)
        (root / "include" / "exec").mkdir(parents=True)
        (root / "include" / "system").mkdir(parents=True)
        (root / "plugins").mkdir()
        (root / "include" / "plugins" / "qemu-plugin.h").write_text(PLUGIN_H)
        (root / "plugins" / "api.c").write_text(api_c)
        (root / "include" / "system" / "cpu-timers-internal.h").write_text("extern TimersState timers_state;\n")
        if icount_h:
            (root / "include" / "exec" / "icount.h").write_text("#define icount_enabled() (use_icount)\n")
        return root

    def test_patch_applies_and_is_idempotent(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp)
            first = run(FF_PATCH, root)
            self.assertEqual(first.returncode, 0, first.stderr)
            header = (root / "include" / "plugins" / "qemu-plugin.h").read_text()
            self.assertIn("QEMU_PLUGIN_API\nuint64_t qemu_plugin_icount_ff(uint64_t unit, uint64_t max_units);",
                          header)
            self.assertTrue(header.rstrip().endswith("#endif /* QEMU_QEMU_PLUGIN_H */"))
            api = (root / "plugins" / "api.c").read_text()
            self.assertIn('#include "exec/icount.h"', api)
            self.assertLess(api.index("uint64_t qemu_plugin_icount_ff("), api.index("bool qemu_plugin_bool_parse("))
            # E9505: the read-only slice query comes with it, declared once and defined once
            self.assertEqual(header.count("bool qemu_plugin_icount_slice("), 1)
            self.assertEqual(api.count("bool qemu_plugin_icount_slice("), 1)
            self.assertIn('#include "system/cpu-timers-internal.h"', api)
            before = snapshot(root)
            second = run(FF_PATCH, root)
            self.assertEqual(second.returncode, 0, second.stderr)
            self.assertIn("already applied", second.stdout)
            self.assertEqual(before, snapshot(root))

    def test_tree_with_only_the_e9491_call_gets_the_slice_query(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp)
            self.assertEqual(run(FF_PATCH, root).returncode, 0)
            # simulate an E9491 tree: strip the second call from both files
            hdr = root / "include" / "plugins" / "qemu-plugin.h"
            api = root / "plugins" / "api.c"
            h = hdr.read_text()
            h = h[:h.index("/**\n * qemu_plugin_icount_slice()")] + "#endif /* QEMU_QEMU_PLUGIN_H */\n"
            a = api.read_text()
            a = a[:a.index("\n/*\n * icount slice query")] + "\n" + a[a.index("bool qemu_plugin_bool_parse("):]
            a = a.replace('#include "qemu/seqlock.h"\n#include "system/cpu-timers-internal.h"\n', "")
            hdr.write_text(h)
            api.write_text(a)
            result = run(FF_PATCH, root)
            self.assertEqual(result.returncode, 0, result.stderr)
            self.assertIn("slice query only", result.stdout)
            self.assertEqual(api.read_text().count("uint64_t qemu_plugin_icount_ff("), 1)
            self.assertEqual(api.read_text().count("bool qemu_plugin_icount_slice("), 1)
            self.assertEqual(hdr.read_text().count("#endif /* QEMU_QEMU_PLUGIN_H */"), 1)

    def test_refuses_without_the_runctl_patch(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp, api_c=API_C.replace("qemu_plugin_runctl_event", "other_fn")
                                  .replace('#include "qemu/plugin-runctl.h"\n', ""))
            before = snapshot(root)
            result = run(FF_PATCH, root)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(before, snapshot(root))

    def test_refuses_a_tree_without_the_icount_header(self):
        with tempfile.TemporaryDirectory() as tmp:
            root = self.make_tree(tmp, icount_h=False)
            before = snapshot(root)
            result = run(FF_PATCH, root)
            self.assertNotEqual(result.returncode, 0)
            self.assertEqual(before, snapshot(root))


if __name__ == "__main__":
    unittest.main()
