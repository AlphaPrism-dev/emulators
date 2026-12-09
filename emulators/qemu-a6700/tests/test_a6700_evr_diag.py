"""E9634 cp-evr-diag-pulse: a default-off DIAGNOSTIC STAND-IN, not a hardware model.

Source contracts (no QEMU, camera, USB or SD) for ``sony-a6700-cp.c``:
 - the two properties exist and are described as DIAGNOSTIC STAND-IN;
 - the default is off (-1) and is set only in the instance defaults, never by a preset or a default-on list;
 - the pulse reuses the cp-vph-sync status path (``cp_vphs_set_status``) and creates its snapshot blob only
   when the option is on, so the default vmstate is unchanged;
 - the banner names the option as a diagnostic stand-in.

Receipt check (only with ``A6700_QEMU_TESTS=1`` and ``QBIN`` naming a binary built from these sources):
invalid input numbers are refused by the machine, and -1 is accepted.
"""

import os
import re
import subprocess
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
CP = (QEMU_A6700 / "hw/arm/sony-a6700-cp.c").read_text(encoding="utf-8")


def _function(signature: str) -> str:
    start = CP.index(signature)
    end = CP.index("\n}\n", start)
    return CP[start:end]


class EvrDiagSourceTests(unittest.TestCase):
    def test_both_properties_are_declared_as_diagnostic_stand_ins(self):
        self.assertIn('object_class_property_add(oc, "cp-evr-diag-pulse", "int32",', CP)
        self.assertIn('object_class_property_add(oc, "cp-evr-diag-period-ns", "uint32",', CP)
        for name in ("cp-evr-diag-pulse", "cp-evr-diag-period-ns"):
            desc = CP[CP.index(f'object_class_property_set_description(oc, "{name}",'):]
            self.assertIn("DIAGNOSTIC STAND-IN", desc[:400])

    def test_default_is_off_and_set_only_in_instance_defaults(self):
        init = _function("static void sony_a6700_cp_instance_init(Object *obj)")
        self.assertRegex(init, r"evr_diag_input = -1;")
        # no other site assigns the default-off value to a true default
        self.assertEqual(len(re.findall(r"evr_diag_input = -1;", CP)), 1)
        self.assertNotIn("evr_diag_input = 1", CP)

    def test_pulse_reuses_the_vph_sync_status_path(self):
        tick = _function("static void cp_evr_diag_tick(void *opaque)")
        self.assertIn("cp_vphs_set_status(d->vph, d->input)", tick)
        self.assertNotIn("cp_vphs_event(", tick)
        event = _function("static void cp_vphs_event(CpVphSync *m, uint32_t in, int64_t now)")
        self.assertIn("cp_vphs_set_status(m, in)", event)

    def test_blob_exists_only_with_the_option_on(self):
        create = _function("static void cp_evr_diag_create(")
        self.assertIn('a6700_snap_register("cp-evr-diag", 0, d, sizeof(*d))', create)
        # the call site is inside the cp-vph-sync branch and guarded by the option
        self.assertRegex(CP, r"if \(s->evr_diag_input >= 0\) \{\s*cp_evr_diag_create\(")
        # the existing cp-vph-sync blob layout is unchanged
        self.assertIn("sizeof(*m));", CP)

    def test_banner_names_the_stand_in(self):
        create = _function("static void cp_evr_diag_create(")
        self.assertIn("DIAGNOSTIC STAND-IN (E9634, not a hardware", create)


@unittest.skipUnless(os.environ.get("A6700_QEMU_TESTS") == "1" and os.environ.get("QBIN"),
                     "receipt test: set A6700_QEMU_TESTS=1 and QBIN to a binary built from these sources")
class EvrDiagMachineTests(unittest.TestCase):
    def _run(self, value: str) -> subprocess.CompletedProcess:
        return subprocess.run(
            [os.environ["QBIN"], "-machine", f"sony-a6700-cp,cp-evr-diag-pulse={value}",
             "-nodefaults", "-S", "-display", "none", "-monitor", "none", "-serial", "null"],
            capture_output=True, text=True, timeout=60)

    def test_out_of_range_inputs_are_refused(self):
        for value in ("32", "-2"):
            with self.subTest(value=value):
                res = self._run(value)
                self.assertNotEqual(res.returncode, 0)
                self.assertIn("cp-evr-diag-pulse", res.stderr + res.stdout)

    def test_minus_one_is_accepted_as_off(self):
        res = self._run("-1")
        self.assertNotIn("cp-evr-diag-pulse must be", res.stderr + res.stdout)
        self.assertNotIn("DIAGNOSTIC STAND-IN", res.stderr + res.stdout)


if __name__ == "__main__":
    unittest.main()
