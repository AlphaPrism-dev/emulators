"""The Darwin ADC scan FIFO (the 12-bit A/DC at 0x40027000) and its DMA request.

No QEMU, camera or firmware image. The blocks between ``test-block-begin/end: darwin-adc-scan`` and ``darwin-dmac`` in
``hw/arm/sony-a6700-darwin.c`` are compiled with the host C compiler against stub hooks (a small RAM, a bus that serves
the SCFD high halfword 0x4002710E from the scan FIFO) and driven from stdin. The cases check the FIFO stage count, the
SEMP/SFUL/SOVR flags (a result with the FIFO full is lost), the result format, and the request of DMAC channel 6 (IDREQ[6],
the scan of ADC unit 1): it follows the FIFO level and drops when a read brings the FIFO below it, so a demand channel moves
one halfword per result into the buffer, in the firmware's configuration (0x15ADA: fixed source and destination, EM,
reloads) and with an incrementing destination.
The QEMU glue (DRQSEL, the NVIC line, the guest-time pacing of a repeat scan) needs a QEMU build. Skipped when no C compiler is
found.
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
#include <stdlib.h>
#include <stdarg.h>
#define BIT(n) (1u << (n))
#define SCFD_HI 0x4002710Eu
static bool refused;
static uint8_t ram[0x1000];
static void dw_refuse(const char *fmt, ...)
{
    (void)fmt;
    refused = true;
}
static bool dw_dmac_bus(bool write, uint32_t addr, uint8_t *buf, unsigned size);
static void dw_dmac_irq(bool level) { (void)level; }
static bool dw_dmac_refused(void) { return refused; }
@DMAC@
@ADC@
static uint32_t fifo[16];
static unsigned n;
static uint8_t sfns;
static bool sovr;
/* the glue: the IDREQ[6] level is the FIFO level, a service pass follows every change */
static void req_update(void)
{
    dw_drq[6] = adc_fifo_level(n, sfns);
    dw_dmac_service();
}
static bool dw_dmac_bus(bool write, uint32_t addr, uint8_t *buf, unsigned size)
{
    if (addr == SCFD_HI && !write && size == 2) {
        uint32_t v;

        adc_scfd_read(fifo, &n, 0x0E, 2, &v);
        buf[0] = v;
        buf[1] = v >> 8;
        dw_drq[6] = adc_fifo_level(n, sfns);
        return true;
    }
    if (addr >= 0x20000000u && addr + size <= 0x20001000u) {
        if (write) {
            memcpy(ram + (addr - 0x20000000u), buf, size);
        } else {
            memcpy(buf, ram + (addr - 0x20000000u), size);
        }
        return true;
    }
    return false;
}

int main(void)
{
    char cmd[16];

    while (scanf("%15s", cmd) == 1) {
        unsigned a, b, c;

        if (!strcmp(cmd, "wr")) {
            scanf("%x %u %x", &a, &b, &c);
            dmac_write(a, b, c);
        } else if (!strcmp(cmd, "rd")) {
            scanf("%x", &a);
            printf("%x\n", dmac_read_word(a));
        } else if (!strcmp(cmd, "sfns")) {
            scanf("%x", &a);
            sfns = a;
            req_update();
        } else if (!strcmp(cmd, "push")) {                /* channel, 12-bit value, FDAS */
            scanf("%u %x %u", &a, &b, &c);
            if (!adc_fifo_push(fifo, &n, sfns, adc_result(c, b, a))) {
                sovr = true;
            }
            req_update();
        } else if (!strcmp(cmd, "word")) {                /* a word read of SCFD */
            uint32_t v;

            adc_scfd_read(fifo, &n, 0x0C, 4, &v);
            printf("%08x\n", v);
            req_update();
        } else if (!strcmp(cmd, "flags")) {               /* SCCR bits 7..5 */
            printf("%02x\n", adc_sccr_flags(n, sfns) | (sovr ? 0x20 : 0));
        } else if (!strcmp(cmd, "next")) {
            scanf("%x %d", &a, &b);
            printf("%d\n", adc_next_ch(a, (int)b));
        } else if (!strcmp(cmd, "req")) {
            printf("%d\n", dw_drq[6]);
        } else if (!strcmp(cmd, "get")) {
            scanf("%x", &a);
            printf("%x\n", ram[a]);
        } else if (!strcmp(cmd, "refused")) {
            printf("%d\n", refused);
        } else {
            printf("unknown %s\n", cmd);
            return 2;
        }
        fflush(stdout);
    }
    return 0;
}
"""


def _block(name: str) -> str:
    start = SRC.index(f"/* test-block-begin: {name} */")
    return SRC[start:SRC.index(f"/* test-block-end: {name} */")]


def setup(ch, sa, da, dmacb, dmaca):
    """The worker 0x6392's order: DMACSA, DMACDA, DMACB, DMACA last."""
    base = 0x10 + 0x10 * ch
    return [f"wr {base + 8:x} 4 {sa:x}", f"wr {base + 0xC:x} 4 {da:x}", f"wr {base + 4:x} 4 {dmacb:x}",
            f"wr {base:x} 4 {dmaca:x}"]


# DMACB: MS 2 demand (bits 29:28), TW halfword (27:26), FS 25, FD 24
DEMAND_HALF = (2 << 28) | (1 << 26)
# the firmware's channel 6 (0x15ADA): fixed source and destination, EM, RC/RS/RD reloads
FIRMWARE_B = DEMAND_HALF | (1 << 25) | (1 << 24) | (1 << 23) | (1 << 22) | (1 << 21) | 1
SCFD_HI = 0x4002710E
IS_ADC1 = 0x26


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class DarwinAdcScan(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "h.c").write_text(HARNESS.replace("@DMAC@", _block("darwin-dmac")).replace("@ADC@", _block("darwin-adc-scan")),
                               encoding="utf-8")
        cls.exe = d / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-Wall", "-o", str(cls.exe), str(d / "h.c")], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cmds(self, cmds):
        res = subprocess.run([str(self.exe)], input="\n".join(cmds) + "\n", capture_output=True, text=True, check=True)
        return res.stdout.split()

    def test_fifo_stage_count_flags_overrun_and_result_format(self):
        # SFS 1 = two stages (the firmware's idx 8): empty, one result, full, a third result is lost
        out = self.run_cmds(["sfns 1", "flags", "req", "push 0 b00 0", "flags", "req", "push 0 b00 0", "flags", "req",
                             "push 0 b00 0", "flags", "word", "word", "flags", "req", "word"])
        self.assertEqual(out[0:2], ["80", "0"])                  # SEMP, no request
        self.assertEqual(out[2:4], ["00", "0"])                  # one of two stages: neither empty nor full, below the level
        self.assertEqual(out[4:6], ["40", "1"])                  # SFUL, request at the level
        self.assertEqual(out[6], "60")                           # SOVR: the third result did not fit
        self.assertEqual(out[7:9], ["b0000000", "b0000000"])     # SD in bits 31:20, INVL 0, RS 0, CS 0; two results only
        self.assertEqual(out[9:11], ["a0", "0"])                 # empty again, SOVR kept until it is written 0, request dropped
        self.assertEqual(out[11], "00001000")                    # an empty FIFO reads INVL

    def test_fdas_places_the_result_and_the_channel_is_in_the_low_bits(self):
        out = self.run_cmds(["sfns 1", "push 8 800 1", "push 8 800 0", "word", "word"])
        self.assertEqual(out, ["08000008", "80000008"])

    def test_scan_channels_ascending_and_the_end_of_the_round(self):
        out = self.run_cmds(["next 120 -1", "next 120 5", "next 120 8", "next 0 -1"])
        self.assertEqual(out, ["5", "8", "-1", "-1"])

    def test_request_moves_one_halfword_per_result_into_an_incrementing_buffer(self):
        cmds = ["wr 0 4 80000000"] + setup(6, SCFD_HI, 0x20000040, DEMAND_HALF | (1 << 25), 0x80000000 | (IS_ADC1 << 23) | 3)
        cmds += ["push 8 800 0", "req", "push 8 b00 0", "req", "flags", "get 40", "get 41", "get 42", "get 43", "refused"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[0], "0")                            # the DMA read the result and the request dropped
        self.assertEqual(out[1:3], ["0", "80"])                  # flags: empty, request low
        self.assertEqual(out[3:7], ["0", "80", "0", "b0"])       # 0x8000 then 0xB000, little endian halfwords
        self.assertEqual(out[7], "0")

    def test_firmware_channel_6_configuration_keeps_the_last_result_and_stays_armed(self):
        cmds = ["wr 0 4 80000000"] + setup(6, SCFD_HI, 0x20000046, FIRMWARE_B, 0x80000000 | (IS_ADC1 << 23))
        cmds += ["push 8 800 0", "push 8 e00 0", "push 8 900 0", "get 46", "get 47", "rd 70", "refused"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[0:2], ["0", "90"])                  # the destination holds the last result, 0x9000
        self.assertEqual(int(out[2], 16) >> 31, 1)               # EB stays set (EM), the channel keeps collecting
        self.assertEqual(out[3], "0")


if __name__ == "__main__":
    unittest.main()
