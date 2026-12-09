"""E9619 GPIO key idle level: the live-verified key line starts released by default.

No QEMU, camera, USB or SD. Source-level checks of ``sony-a6700.c``:
 - the default reset-high list is the one live-verified key line (17.18);
 - it is applied only inside the gpio-model branch and only when gpio-reset-high is unset,
   so an explicit list (even empty) replaces it and gpio-key-idle-high=off restores the all-low reset;
 - the explanatory comment cites the live dump by relative name and holds no machine-local path.
"""

import re
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
AP = (QEMU_A6700 / "hw/arm/sony-a6700.c").read_text(encoding="utf-8")

CREATE_BRANCH = "    if (ms->gpio_model) {\n        /*\n         * An explicit gpio-reset-high"


def _block(start_marker: str, end_marker: str) -> str:
    start = AP.index(start_marker)
    return AP[start:AP.index(end_marker, start)]


class GpioKeyIdleTests(unittest.TestCase):
    def test_default_is_the_live_verified_key_line(self):
        self.assertRegex(AP, r'#define A6700_GPIO_KEY_IDLE_HIGH "17\.18"')

    def test_default_applies_only_without_an_explicit_reset_high(self):
        branch = _block(CREATE_BRANCH, "ms->gpio_dev = gpio;")
        self.assertIn("const char *reset_high = ms->gpio_reset_high;", branch)
        self.assertIn("if (!reset_high && ms->gpio_key_idle_high) {", branch)
        self.assertIn("reset_high = A6700_GPIO_KEY_IDLE_HIGH;", branch)
        self.assertIn("a6700_create_gpio(sysmem, gic, reset_high)", branch)
        # the defaulted list reaches the device only from inside the gpio-model branch
        self.assertLess(AP.index(CREATE_BRANCH), AP.index("a6700_create_gpio(sysmem, gic, reset_high)"))

    def test_property_is_a_bool_registered_on_the_machine(self):
        self.assertIn('object_class_property_add_bool(oc, "gpio-key-idle-high",', AP)
        self.assertRegex(AP, r"bool gpio_key_idle_high;")

    def test_key_comment_has_no_machine_local_path(self):
        block = _block("/*\n * E9619 default-on idle level", "#define A6700_GPIO_KEY_IDLE_HIGH")
        self.assertIn("udm_input.txt", block)
        self.assertIn("udm_gpio.txt", block)
        for bad in ("/home/", "/mnt/", "/Users/", "C:\\", "C:/", "\\Users\\"):
            self.assertNotIn(bad, block)
        self.assertIsNone(re.search(r"\b[A-Za-z]:[\\/]", block))


if __name__ == "__main__":
    unittest.main()
