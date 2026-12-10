"""Option groups manifest and build-info struct hashes (P-004).  Sources only, no QEMU."""

import sys
import tempfile
import unittest
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))

import build_info  # noqa: E402
import options_manifest  # noqa: E402


class OptionsManifestTests(unittest.TestCase):
    def test_committed_manifest_is_current_and_every_option_grouped(self):
        # manifest() refuses a property without a known group tag
        self.assertEqual(options_manifest.main(["--check"]), 0,
                         "a6700_options.json is stale: run python3 options_manifest.py")


class StructHashTests(unittest.TestCase):
    def _hashes(self, text):
        with tempfile.TemporaryDirectory() as tmp:
            p = Path(tmp) / "a.c"
            p.write_text(text, encoding="utf-8")
            return build_info.struct_hashes([p])

    def test_layout_text_counts_comments_and_option_structs_do_not(self):
        base = self._hashes("typedef struct Foo {\n    int a; /* x */\n} Foo;\nstruct Bar { char b[4]; };\n"
                            "typedef struct SonyA6700MachineState { bool opt; } SonyA6700MachineState;\n")
        self.assertEqual(sorted(base), ["Bar", "Foo"])
        same = self._hashes("typedef struct Foo { int a; // y\n } Foo;\nstruct Bar {char b[4];};\n")
        self.assertEqual(base, same)
        moved = self._hashes("typedef struct Foo { int a; int c; } Foo;\nstruct Bar { char b[4]; };\n")
        self.assertNotEqual(base["Foo"], moved["Foo"])
        self.assertEqual(base["Bar"], moved["Bar"])


if __name__ == "__main__":
    unittest.main()
