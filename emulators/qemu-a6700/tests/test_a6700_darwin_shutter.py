"""The Darwin compare timer's match distance and the ADC's software priority conversion.

No QEMU, camera or firmware image: the ``darwin-ocu``, ``darwin-adc-scan`` and ``darwin-adc-priority`` blocks of
``hw/arm/sony-a6700-darwin.c`` are compiled with the host C compiler against a stub device state. Skipped when no C
compiler is found.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "hw/arm/sony-a6700-darwin.c").read_text(encoding="utf-8")

HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define BIT(n) (1u << (n))
static struct {
    uint8_t io[0x28000];
    int adc_val[2][32];
    uint32_t adc_pfifo[2][4];
    unsigned adc_pn[2];
} dw;
static void dw_refuse(const char *fmt, ...) { (void)fmt; puts("refused"); }
@OCU@
@SCAN@
@PRIO@
int main(void)
{
    /* next match: ahead, behind (wraps), equal (a full period), a shorter counter */
    printf("%llu %llu %llu %llu\n",
           (unsigned long long)dw_ocu_delta(10, 25, 0xFFFFFFFFu), (unsigned long long)dw_ocu_delta(25, 10, 0xFFFFFFFFu),
           (unsigned long long)dw_ocu_delta(7, 7, 0xFFFFFFFFu), (unsigned long long)dw_ocu_delta(90, 10, 99));
    /* unit 0, software channel 7 (PCIS bits 7:3), one stage: result and PCIF; a second start overruns */
    memset(dw.adc_val, 0xFF, sizeof(dw.adc_val));
    dw.adc_val[0][7] = 0x85C;
    dw.io[0x27020] = 7 << 3;
    adc_convert_priority(0);
    printf("%08x %u %02x\n", dw.adc_pfifo[0][0], dw.adc_pn[0], dw.io[0x27001]);
    adc_convert_priority(0);
    printf("%u %02x\n", dw.adc_pn[0], dw.io[0x27019]);
    /* a channel without a value is refused */
    dw.io[0x27020] = 6 << 3;
    dw.adc_pn[0] = 0;
    adc_convert_priority(0);
    return 0;
}
"""


def _block(name: str) -> str:
    start = SRC.index(f"/* test-block-begin: {name} */")
    return SRC[start:SRC.index(f"/* test-block-end: {name} */")]


CURTAIN = r"""
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
@CURTAIN@
int main(void)
{
    for (unsigned k = 0; k < DW_CURTAIN_STEPS; k++) {
        int32_t adc;
        bool pulse;

        dw_curtain_step(k, &adc, &pulse);
        if (pulse) {
            printf("%d 1\n", adc >> 2);
        } else {
            puts("0");
        }
    }
    return 0;
}
"""


CAM = r"""
#include <stdint.h>
#include <stdio.h>
@CAM@
int main(void)
{
    int64_t pos = 0, next;
    unsigned lv = dw_cam_levels(0, &next);

    for (unsigned i = 0; i < 7; i++) {
        printf("%u ", lv);
        pos += next;
        lv = dw_cam_levels(pos, &next);
    }
    puts("");
    return 0;
}
"""


def _run(src: str) -> list:
    with tempfile.TemporaryDirectory() as tmp:
        (Path(tmp) / "h.c").write_text(src, encoding="utf-8")
        exe = Path(tmp) / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-o", str(exe), str(Path(tmp) / "h.c")], check=True, capture_output=True)
        return subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout.splitlines()


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class DarwinShutterPath(unittest.TestCase):
    def test_compare_distance_and_priority_conversion(self):
        src = (HARNESS.replace("@OCU@", _block("darwin-ocu")).replace("@SCAN@", _block("darwin-adc-scan"))
               .replace("@PRIO@", _block("darwin-adc-priority")))
        with tempfile.TemporaryDirectory() as tmp:
            (Path(tmp) / "h.c").write_text(src, encoding="utf-8")
            exe = Path(tmp) / "h"
            cc = shutil.which("gcc") or shutil.which("cc")
            subprocess.run([cc, "-O1", "-o", str(exe), str(Path(tmp) / "h.c")], check=True, capture_output=True)
            out = subprocess.run([str(exe)], capture_output=True, text=True, check=True).stdout.splitlines()
        self.assertEqual(out, ["15 4294967281 4294967296 20", "85c00007 1 40", "1 20", "refused"])

    def test_one_release_passes_the_firmware_thresholds(self):
        # pulses: up (>= 509), down (< 476), up, the last above 521; the drop steps in between carry no pulse
        out = _run(CURTAIN.replace("@CURTAIN@", _block("darwin-curtain")))
        self.assertEqual(out, ["768 1", "0", "256 1", "0", "768 1", "0"])

    def test_cam_turn_gives_the_switch_order_the_sequencer_waits_for(self):
        # bits P25, P26, P60: P25 rises, P26 low and high, P25 falls, then P60 low (stop: P25 also low) and high
        self.assertEqual(_run(CAM.replace("@CAM@", _block("darwin-cam"))), ["6 7 5 7 6 2 6 "])


if __name__ == "__main__":
    unittest.main()
