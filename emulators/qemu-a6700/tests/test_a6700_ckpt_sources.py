"""Boot checkpoint (hw/arm/a6700-ckpt.c): a machine source is only covered when it includes a6700-ckpt.h after QEMU's
headers and before the machine's own ones, because the header moves all variables that follow it into the saved sections."""
import re
import unittest
from pathlib import Path

E = Path(__file__).resolve().parents[1]     # emulators/qemu-a6700


class CkptSourcesTest(unittest.TestCase):
    def test_every_machine_source_keeps_its_state_in_the_saved_sections(self):
        for line in (E / "sources.txt").read_text(encoding="utf-8").splitlines():
            src = line.split()[0] if line.strip() else ""
            if not src.endswith(".c") or src.endswith("a6700-ckpt.c"):
                continue
            with self.subTest(src):
                text = (E / src).read_text(encoding="utf-8")
                self.assertIn('a6700-ckpt.h"', text)
                before = text[:text.index('a6700-ckpt.h"')]
                early = [before] + [((E / src).parent / name).read_text(encoding="utf-8")
                                    for name in re.findall(r'#include "([./a-z]*a6700-[a-z0-9-]+\.h)"', before)]
                for part in early:      # the source itself and the machine's headers above the include
                    self.assertIsNone(re.search(r"^static (?!const|inline)[^(\n]*[;=]", part, re.M))


if __name__ == "__main__":
    unittest.main()
