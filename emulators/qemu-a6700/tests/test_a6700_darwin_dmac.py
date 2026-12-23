"""plan AR: the Darwin FM3 DMAC (0x40060000) as the firmware's driver programs it.

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-dmac`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler against stub hooks (a small RAM, a TDR that
swallows bytes, an RDR that hands out bytes) and driven from stdin with the register writes of the setup worker 0x6392
(DMACSA, DMACDA, DMACB, then DMACA with EB). The cases check the transfer, TC, the SS status, the interrupt line and
its clear (the handler 0x64C6 writes DMACB with SS = 0), the stop by DE, and the refusal of modes no driver uses.
The QEMU glue (address space, NVIC line, MFS request lines) needs a QEMU build. Skipped when no C compiler is found.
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
#define TDR 0x40038508u
#define RDR 0x4003850Cu
static bool refused;
static bool irq_level;
static uint8_t ram[0x1000];
static uint8_t tdr_out[512];
static unsigned tdr_n, rdr_next;
static void dw_refuse(const char *fmt, ...)
{
    (void)fmt;
    refused = true;
}
static bool dw_dmac_bus(bool write, uint32_t addr, uint8_t *buf, unsigned size);
static void dw_dmac_irq(bool level) { irq_level = level; }
static bool dw_dmac_refused(void) { return refused; }
@BODY@
static bool dw_dmac_bus(bool write, uint32_t addr, uint8_t *buf, unsigned size)
{
    if (addr == TDR && write) {
        tdr_out[tdr_n++] = buf[0];
        dw_drq[23] = false;
        return true;
    }
    if (addr == RDR && !write) {
        buf[0] = 0xA0 + rdr_next++;
        dw_drq[22] = false;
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
        unsigned off, size, val, n;

        if (!strcmp(cmd, "wr")) {
            scanf("%x %u %x", &off, &size, &val);
            dmac_write(off, size, val);
        } else if (!strcmp(cmd, "rd")) {
            scanf("%x", &off);
            printf("%x\n", dmac_read_word(off));
        } else if (!strcmp(cmd, "req")) {                 /* a request line and a service pass, like dw_mfs_irq */
            scanf("%u", &n);
            dw_drq[n] = true;
            dw_dmac_service();
        } else if (!strcmp(cmd, "ram")) {
            scanf("%x %x", &off, &val);
            ram[off] = val;
        } else if (!strcmp(cmd, "get")) {
            scanf("%x", &off);
            printf("%x\n", ram[off]);
        } else if (!strcmp(cmd, "tdr")) {
            for (unsigned i = 0; i < tdr_n; i++) {
                printf("%02x", tdr_out[i]);
            }
            printf("\n");
        } else if (!strcmp(cmd, "irq")) {
            printf("%d\n", irq_level);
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


def _block_text() -> str:
    start = SRC.index("/* test-block-begin: darwin-dmac */")
    end = SRC.index("/* test-block-end: darwin-dmac */")
    return SRC[start:end]


def setup(ch, sa, da, dmacb, dmaca):
    """The worker 0x6392's order: DMACSA, DMACDA, DMACB, DMACA last."""
    base = 0x10 + 0x10 * ch
    return [f"wr {base + 8:x} 4 {sa:x}", f"wr {base + 0xC:x} 4 {da:x}", f"wr {base + 4:x} 4 {dmacb:x}",
            f"wr {base:x} 4 {dmaca:x}"]


# DMACB of the entry 3 descriptors (flags 0x06800000 TX, 0x05800000 RX): MS 2 demand, TW byte, EI and CI; TX fixes the
# destination (FD, bit 24), RX the source (FS, bit 25)
TX_B = 0x20000000 | (1 << 24) | (1 << 20) | (1 << 19)
RX_B = 0x20000000 | (1 << 25) | (1 << 20) | (1 << 19)


def dmaca(is_, tc):
    return 0x80000000 | (is_ << 23) | tc


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class DarwinDmac(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "h.c").write_text(HARNESS.replace("@BODY@", _block_text()), encoding="utf-8")
        cls.exe = d / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-Wall", "-o", str(cls.exe), str(d / "h.c")], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cmds(self, cmds):
        res = subprocess.run([str(self.exe)], input="\n".join(cmds) + "\n", capture_output=True, text=True, check=True)
        return res.stdout.split()

    def test_tx_channel_moves_one_byte_per_request_then_completes_with_ss_5_and_the_interrupt(self):
        cmds = ["wr 0 4 80000000"]                                    # DMACR.DE, the init 0x62C0
        cmds += [f"ram {i:x} {0x10 + i:x}" for i in range(4)]
        cmds += setup(0, 0x20000000, 0x40038508, TX_B, dmaca(0x37, 3))
        cmds += ["req 23"] * 3 + ["rd 10", "irq", "req 23", "rd 10", "rd 14", "irq", "tdr",
                                   "wr 14 4 80000", "irq", "rd 14"]    # the handler's clear: SS = 0
        out = self.run_cmds(cmds)
        self.assertEqual(out[0], "9b800000")                           # EB, IS 0x37, TC 0 after three units of four
        self.assertEqual(out[1], "0")                                   # no interrupt yet
        self.assertEqual(out[2], "1b800000")                            # the fourth unit completes: EB cleared
        self.assertEqual(out[3], "211d0000")                            # SS 5 with the EI/CI bits kept
        self.assertEqual(out[4], "1")                                   # interrupt line high
        self.assertEqual(out[5], "10111213")                            # bytes in order
        self.assertEqual(out[6], "0")                                   # SS cleared by the handler's DMACB write
        self.assertEqual(int(out[7], 16) & 0x70000, 0)

    def test_completion_clears_eb_sets_ss_5_and_keeps_ci_ei(self):
        cmds = ["wr 0 4 80000000"] + setup(0, 0x20000000, 0x40038508, TX_B, dmaca(0x37, 0))
        cmds += ["req 23", "rd 10", "rd 14", "irq"]
        out = self.run_cmds(cmds)
        self.assertEqual(int(out[0], 16) & 0x80000000, 0)               # EB cleared (EM = 0)
        self.assertEqual((int(out[1], 16) >> 16) & 7, 5)                 # successful completion
        self.assertEqual(out[2], "1")

    def test_rx_channel_stores_to_incrementing_destination_from_a_fixed_source(self):
        cmds = ["wr 0 4 80000000"] + setup(1, 0x4003850C, 0x20000100, RX_B, dmaca(0x36, 2))
        cmds += ["req 22"] * 3 + ["get 100", "get 101", "get 102", "rd 20", "rd 24", "rd 28", "rd 2c", "irq"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[:3], ["a0", "a1", "a2"])
        self.assertEqual(int(out[3], 16) & 0x80000000, 0)
        self.assertEqual((int(out[4], 16) >> 16) & 7, 5)
        self.assertEqual(out[5], "4003850c")                             # FS: the source stays
        self.assertEqual(out[6], "20000103")
        self.assertEqual(out[7], "1")

    def test_no_transfer_without_de_and_a_clear_of_de_stops_with_ss_2(self):
        cmds = setup(0, 0x20000000, 0x40038508, TX_B, dmaca(0x37, 3)) + ["req 23", "tdr", "wr 0 4 80000000", "req 23",
                                                                             "tdr", "wr 0 4 0", "rd 10", "rd 14"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[0], "0000")        # the level held since before DE moves one byte at DE, the next request one more
        self.assertEqual(int(out[1], 16) & 0x80000000, 0)
        self.assertEqual((int(out[2], 16) >> 16) & 7, 2)

    def test_modes_no_driver_uses_are_refused(self):
        block = setup(0, 0x20000000, 0x40038508, 0x00000000 | (1 << 24), dmaca(0x37, 3))     # MS 0: block transfer
        self.assertEqual(self.run_cmds(["wr 0 4 80000000"] + block + ["refused"])[-1], "1")
        soft = setup(0, 0x20000000, 0x40038508, TX_B, 0x80000000 | (1 << 29) | 3)              # software trigger
        self.assertEqual(self.run_cmds(["wr 0 4 80000000"] + soft + ["refused"])[-1], "1")


if __name__ == "__main__":
    unittest.main()
