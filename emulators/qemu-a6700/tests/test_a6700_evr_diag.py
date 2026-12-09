"""E9634 cp-evr-diag-pulse: default-off property check (emulators AGENTS.md section 3).

Source-level only (no QEMU, camera, USB or SD): the option is declared and its default is off (-1),
set only in the instance defaults.
"""

import re
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
CP = (QEMU_A6700 / "hw/arm/sony-a6700-cp.c").read_text(encoding="utf-8")


class EvrDiagDefaultOffTests(unittest.TestCase):
    def test_option_is_declared(self):
        self.assertIn('object_class_property_add(oc, "cp-evr-diag-pulse", "int32",', CP)

    def test_default_is_off_and_set_only_in_instance_defaults(self):
        start = CP.index("static void sony_a6700_cp_instance_init(Object *obj)")
        init = CP[start:CP.index("\n}\n", start)]
        self.assertRegex(init, r"evr_diag_input = -1;")
        self.assertEqual(len(re.findall(r"evr_diag_input = -1;", CP)), 1)
        self.assertNotRegex(CP, r"evr_diag_input = [0-9]")


if __name__ == "__main__":
    unittest.main()
