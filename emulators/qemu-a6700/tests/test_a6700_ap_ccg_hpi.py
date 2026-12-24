"""AP CCG HPI target (a6700-ccg-hpi, i2c0 0x08): the INT level and the RESET_COMPLETE event.

No QEMU, camera or firmware image. The block between ``test-block-begin/end: ap-ccg-hpi`` in ``hw/arm/sony-a6700.c``
is compiled with the host C compiler against a stub I2CSlave. The case follows the chip's life as the driver sees it:
after the reset INT is low and INTR is 0; after the boot the chip reports RESET_COMPLETE (RESPONSE 0x80, INTR bit 0) and
INT is high; the write-1-to-clear of INTR lowers INT and RESPONSE stays; a second reset clears everything again.
Skipped when no C compiler is found.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "hw/arm/sony-a6700.c").read_text(encoding="utf-8")

HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
typedef struct { int unused; } I2CSlave;
@DEFS@
@BODY@
int main(void)
{
    static A6700CcgHpiState s;

    a6700_ccg_hpi_reset_regs(&s);
    printf("reset int=%d intr=%02x resp=%02x mode=%02x\n", a6700_ccg_hpi_int_level(&s),
           a6700_ccg_hpi_get(&s, 0x0006), a6700_ccg_hpi_get(&s, 0x007E), a6700_ccg_hpi_get(&s, 0x0000));
    a6700_ccg_hpi_reset_complete(&s);
    printf("boot int=%d intr=%02x resp=%02x\n", a6700_ccg_hpi_int_level(&s),
           a6700_ccg_hpi_get(&s, 0x0006), a6700_ccg_hpi_get(&s, 0x007E));
    a6700_ccg_hpi_put(&s, 0x007E, 0x00);    /* RESPONSE is read-only */
    a6700_ccg_hpi_put(&s, 0x0006, 0x02);    /* a bit that is not set stays clear, bit 0 stays set */
    printf("w1c-other int=%d intr=%02x resp=%02x\n", a6700_ccg_hpi_int_level(&s),
           a6700_ccg_hpi_get(&s, 0x0006), a6700_ccg_hpi_get(&s, 0x007E));
    a6700_ccg_hpi_put(&s, 0x0006, 0x01);
    printf("w1c int=%d intr=%02x resp=%02x\n", a6700_ccg_hpi_int_level(&s),
           a6700_ccg_hpi_get(&s, 0x0006), a6700_ccg_hpi_get(&s, 0x007E));
    a6700_ccg_hpi_put(&s, 0x1024, 0x5A);    /* EVENT_MASK is stored */
    printf("mask %02x\n", a6700_ccg_hpi_get(&s, 0x1024));
    s.wreg = 0x1800; s.wn = 8;              /* write data memory: no command, no response */
    a6700_ccg_hpi_command_done(&s);
    printf("data int=%d intr=%02x\n", a6700_ccg_hpi_int_level(&s), a6700_ccg_hpi_get(&s, 0x0006));
    s.wreg = 0x1006; s.wn = 1;              /* port command: SUCCESS in the port response */
    a6700_ccg_hpi_command_done(&s);
    printf("port int=%d intr=%02x resp=%02x\n", a6700_ccg_hpi_int_level(&s),
           a6700_ccg_hpi_get(&s, 0x0006), a6700_ccg_hpi_get(&s, 0x1400));
    a6700_ccg_hpi_put(&s, 0x0006, 0x02);
    s.wreg = 0x002C; s.wn = 1;              /* device command: SUCCESS in RESPONSE */
    a6700_ccg_hpi_command_done(&s);
    printf("device int=%d intr=%02x resp=%02x\n", a6700_ccg_hpi_int_level(&s),
           a6700_ccg_hpi_get(&s, 0x0006), a6700_ccg_hpi_get(&s, 0x007E));
    a6700_ccg_hpi_reset_complete(&s);
    a6700_ccg_hpi_reset_regs(&s);
    printf("rereset int=%d intr=%02x resp=%02x mask=%02x\n", a6700_ccg_hpi_int_level(&s),
           a6700_ccg_hpi_get(&s, 0x0006), a6700_ccg_hpi_get(&s, 0x007E), a6700_ccg_hpi_get(&s, 0x1024));
    return 0;
}
"""


def _defs() -> str:
    """the #define lines of the block's constants (they sit above the block begin marker)"""
    start = SRC.index("#define A6700_CCG_HPI_SECTIONS")
    end = SRC.index("/* test-block-begin: ap-ccg-hpi */")
    return "\n".join(line for line in SRC[start:end].splitlines() if line.startswith("#define"))


def _body() -> str:
    start = SRC.index("/* test-block-begin: ap-ccg-hpi */")
    end = SRC.index("/* test-block-end: ap-ccg-hpi */")
    return SRC[start:end]


class ApCcgHpiTest(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "no C compiler")
    def test_reset_complete_raises_int_until_intr_is_cleared(self):
        with tempfile.TemporaryDirectory(dir=str(Path(__file__).resolve().parent)) as tmp:
            src = Path(tmp) / "h.c"
            exe = Path(tmp) / "h"
            src.write_text(HARNESS.replace("@DEFS@", _defs()).replace("@BODY@", _body()), encoding="utf-8")
            subprocess.run(["cc", "-Wall", "-Werror", "-o", str(exe), str(src)], check=True)
            out = subprocess.run([str(exe)], check=True, capture_output=True, text=True).stdout.splitlines()
        self.assertEqual(out, [
            "reset int=0 intr=00 resp=00 mode=01",
            "boot int=1 intr=01 resp=80",
            "w1c-other int=1 intr=01 resp=80",
            "w1c int=0 intr=00 resp=80",
            "mask 5a",
            "data int=0 intr=00",
            "port int=1 intr=02 resp=02",
            "device int=1 intr=01 resp=02",
            "rereset int=0 intr=00 resp=00 mask=00",
        ])


if __name__ == "__main__":
    unittest.main()
