"""plan AX: the Adam GPIO port 3 interrupt block (0x01006000) and the Adam SRAM / DDR range checks.

No QEMU, camera or firmware image. The two ``test-block-begin/end`` blocks (``adam-range``, ``adam-hif``) in
sony-a6700-cp.c are compiled with the host C compiler and driven from stdin. The QEMU glue (GIC lines, the CP wires,
the page ops) is not covered; it needs a QEMU build. Skipped when no C compiler is found.
"""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "hw/arm/sony-a6700-cp.c"


def block(src: str, name: str) -> str:
    start = src.index(f"/* test-block-begin: {name} */")
    return src[start:src.index(f"/* test-block-end: {name} */")]


def define(src: str, name: str) -> str:
    return re.search(rf"^#define {name}\s+\S+", src, re.M).group(0)


HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
@DEFINES@
@RANGE@
@HIF@
int main(void)
{
    char cmd[32];
    uint32_t w[8] = { 0 }, level = 0, a, b, i;

    while (scanf("%31s", cmd) == 1) {
        if (!strcmp(cmd, "sram") || !strcmp(cmd, "ddr")) {   /* sram|ddr addr size */
            scanf("%x %u", &a, &b);
            printf("%d\n", cmd[0] == 's' ? cp_adam_in_sram(a, b) : cp_adam_in_ddr(a, b));
        } else if (!strcmp(cmd, "pin")) {                    /* pin n level: a CP wire changes */
            scanf("%u %u", &a, &b);
            level = b ? level | (1u << a) : level & ~(1u << a);
            printf("%d\n", cp_adam_hif_eval(w, level));
        } else if (!strcmp(cmd, "w")) {                      /* w word value */
            scanf("%u %x", &a, &b);
            printf("%d\n", cp_adam_hif_write(w, level, a, b));
        } else if (!strcmp(cmd, "r")) {
            scanf("%u", &a);
            printf("%x\n", cp_adam_hif_read(w, level, a));
        } else if (!strcmp(cmd, "irq")) {
            printf("%x\n", cp_adam_hif_irq(w));
        } else if (!strcmp(cmd, "rdata")) {
            scanf("%x", &a);
            printf("%x\n", cp_adam_hif_rdata(a, level));
        }
    }
    (void)i;
    return 0;
}
"""

# the attach sequence of the firmware for pin n, mode 1 (fn 0xFE3C57C): MASK 1, +0x04 0, type0 1, type1 0, CLEAR, MASK 0
def attach(pins):
    """Commands of the firmware's attach for (pin, mode) in order; every word is read-modify-write as in the driver.
    An unconfigured wired pin (type 0 = low, mask 0) latches at the first block write; its own CLEAR drops it."""
    mask = type0 = 0
    cmds = []
    for n, mode in pins:
        bit = 1 << n
        type0 = type0 | bit if mode else type0 & ~bit
        cmds += [f"w 0 {mask | bit:x}", "w 1 0", f"w 5 {type0:x}", "w 6 0", f"w 4 {bit:x}", f"w 0 {mask:x}"]
    return cmds


ATTACHED = attach([(5, 1), (4, 1)])   # the firmware's order (user main 0xFE1EDCC..0xFE1EE4C)


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class AdamHif(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        src = SRC.read_text(encoding="utf-8")
        defines = "\n".join(define(src, n) for n in ("CP_ADAM_FE_BASE", "CP_ADAM_FE_SIZE", "CP_ADAM_DDR_BASE"))
        text = (HARNESS.replace("@DEFINES@", defines).replace("@RANGE@", block(src, "adam-range"))
                .replace("@HIF@", block(src, "adam-hif")))
        (d / "h.c").write_text(text, encoding="utf-8")
        cls.exe = d / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-Wall", "-Werror=implicit-function-declaration", "-o", str(cls.exe),
                        str(d / "h.c")], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cmds(self, cmds):
        res = subprocess.run([str(self.exe)], input="\n".join(cmds) + "\n", capture_output=True, text=True,
                             check=True)
        return res.stdout.splitlines()

    def test_a_pulse_shorter_than_the_isr_latency_stays_latched(self):
        out = self.run_cmds(ATTACHED + ["irq", "pin 5 1", "pin 5 0", "irq", "r 3", "r 2"])
        self.assertEqual(out[-3:], ["20", "20", "0"])   # the line is up after the pin fell again; raw level low

    def test_clear_of_one_bit_leaves_the_others(self):
        out = self.run_cmds(ATTACHED + ["pin 5 1", "pin 5 0", "irq", "w 4 10", "irq", "r 4"])
        self.assertEqual([out[-4], out[-2], out[-1]], ["20", "20", "0"])    # the read-OR-write of the driver clears only pin 4

    def test_mask_holds_the_line_low_and_keeps_the_status(self):
        out = self.run_cmds(ATTACHED + ["w 0 20", "pin 5 1", "pin 5 0", "irq", "r 3", "w 0 0", "irq"])
        self.assertEqual([out[-4], out[-3], out[-1]], ["0", "20", "20"])  # masked: line low, status kept, then up

    def test_an_unwired_pin_never_fires(self):
        # pin 1 mode 0 (type low) is attached and its pin reads low, as at the real attach; pin 4 has no wire
        out = self.run_cmds(attach([(5, 1), (4, 1), (1, 0)]) + ["pin 1 0", "pin 4 1", "irq", "r 3"])
        self.assertEqual(out[-2:], ["0", "0"])

    def test_high_type_does_not_fire_while_the_pin_is_low(self):
        out = self.run_cmds(ATTACHED + ["pin 5 0", "irq"])
        self.assertEqual(out[-1], "0")

    def test_a_clear_while_the_condition_holds_latches_again(self):
        out = self.run_cmds(ATTACHED + ["pin 5 1", "w 4 20", "irq"])
        self.assertEqual(out[-1], "20")

    def test_an_unknown_type_on_a_wired_pin_is_reported(self):
        out = self.run_cmds(["w 6 20", "w 5 0"])
        self.assertEqual(out, ["0", "0"])

    def test_rdata_returns_the_wire_level_for_pin_5_only(self):
        out = self.run_cmds(["pin 4 1", "pin 5 1", "rdata 0", "pin 5 0", "rdata ff"])
        self.assertEqual(out[-3:], ["20", "1", "df"])   # the middle value is the pulse's latched status

    def test_sram_and_ddr_ranges_refuse_a_crossing_access(self):
        out = self.run_cmds(["sram fe00000 16", "sram ffffff0 16", "sram ffffff0 17", "sram fdffffc 8",
                             "ddr 10000000 4", "ddr 1ffffffc 4", "ddr 1ffffffc 8", "ddr ffffffc 8"])
        self.assertEqual(out, ["1", "1", "0", "0", "1", "1", "0", "0"])


if __name__ == "__main__":
    unittest.main()
