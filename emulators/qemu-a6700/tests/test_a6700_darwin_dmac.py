"""plan AR: the Darwin FM3 DMAC (0x40060000) as the firmware's driver programs it.

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-dmac`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler against stub hooks (a small RAM, a TDR that
swallows bytes, an RDR that hands out bytes) and driven from stdin with the register writes of the setup worker 0x6392
(DMACSA, DMACDA, DMACB, then DMACA with EB). The cases check the transfer, TC, the SS status, the interrupt line and
its clear (the handler 0x64C6 writes DMACB with SS = 0), the stop by DE, software block copy and fixed-source fill,
hardware block against burst (BC and TC above 0, one request edge each), pause by PB and DMACR.DH with resume, and the
refusal of the combinations the manual prohibits.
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
static uint8_t irq_pending;
static uint8_t ram[0x1000];
static uint8_t tdr_out[512];
static unsigned tdr_n, rdr_next;
static void dw_refuse(const char *fmt, ...)
{
    (void)fmt;
    refused = true;
}
static bool dw_dmac_bus(bool write, uint32_t addr, uint8_t *buf, unsigned size);
static void dw_dmac_irq(uint8_t pending) { irq_pending = pending; }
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
        } else if (!strcmp(cmd, "lvl")) {                 /* a request line rises, no service pass */
            scanf("%u", &n);
            dw_drq[n] = true;
        } else if (!strcmp(cmd, "rel")) {                 /* a request line drops */
            scanf("%u", &n);
            dw_drq[n] = false;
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
            printf("%d\n", irq_pending != 0);
        } else if (!strcmp(cmd, "mask")) {                /* one bit per channel: 0..3 are IRQ 38, 4..7 IRQ 42..45 */
            printf("%x\n", irq_pending);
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

    def test_software_block_copy_runs_bc_plus_1_times_tc_plus_1_units_and_ends_with_ss_5(self):
        cmds = ["wr 0 4 80000000"] + [f"ram {i:x} {0x10 + i:x}" for i in range(12)]
        # MS 0 block, TW half-word, CI; ST with EB, BC 1, TC 2: 2 * 3 half-words
        cmds += setup(2, 0x20000000, 0x20000100, (1 << 26) | (1 << 19), 0xA0010002)
        cmds += ["rd 30", "rd 34", "rd 38", "rd 3c", "get 100", "get 10b", "get 10c", "irq"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[0], "0")                                    # EB and ST cleared, BC and TC 0 (no reload)
        self.assertEqual(out[1], "40d0000")                              # SS 5, CI kept
        self.assertEqual(out[2:4], ["2000000c", "2000010c"])
        self.assertEqual(out[4:7], ["10", "1b", "0"])
        self.assertEqual(out[7], "1")

    def test_interrupt_is_reported_per_channel(self):
        ci = (1 << 26) | (1 << 19)                                       # half-word block, CI; ST with EB
        cmds = ["wr 0 4 80000000"] + setup(2, 0x20000000, 0x20000100, ci, 0xA0000000) + ["mask"]
        cmds += setup(6, 0x20000000, 0x20000200, ci, 0xA0000000) + ["mask", "wr 34 4 80000", "mask"]
        self.assertEqual(self.run_cmds(cmds), ["4", "44", "40"])

    def test_software_fill_with_a_fixed_source_repeats_the_word(self):
        cmds = ["wr 0 4 80000000"] + [f"ram {i:x} {0xAA + i:x}" for i in range(4)]
        # MS 0, TW word, FS, CI; ST, BC 0, TC 3: four words from one address
        cmds += setup(3, 0x20000000, 0x20000200, (2 << 26) | (1 << 25) | (1 << 19), 0xA0000003)
        cmds += ["get 200", "get 20f", "get 210", "get 20d", "rd 48", "rd 4c", "rd 44"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[:4], ["aa", "ad", "0", "ab"])
        self.assertEqual(out[4:6], ["20000000", "20000210"])              # FS: the source stays
        self.assertEqual((int(out[6], 16) >> 16) & 7, 5)

    def test_hardware_block_takes_one_block_per_request_edge_and_burst_all_blocks_on_one_edge(self):
        cmds = ["wr 0 4 80000000"] + [f"ram {i:x} {0x10 + i:x}" for i in range(6)]
        # channel 0: IS 0x25 (IDREQ 5) block, BC 1, TC 2; channel 1: IS 0x26 (IDREQ 6) burst, same BC and TC
        cmds += setup(0, 0x20000000, 0x20000100, 0, 0x92810002)
        cmds += setup(1, 0x20000000, 0x20000300, 1 << 28, 0x93010002)
        cmds += ["req 5", "rd 10", "get 101", "get 102", "req 5", "rd 10", "rel 5", "req 5", "rd 10", "rel 5", "req 5",
                 "rd 10", "rd 14", "get 105", "get 106", "rd 20", "rd 24", "get 300"]
        cmds += ["req 6", "rd 20", "rd 24", "get 300", "get 305", "get 306"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[0:3], ["92810001", "11", "0"])               # one block of 2 bytes, TC 1
        self.assertEqual(out[3], "92810001")                              # the level held: no second edge
        self.assertEqual(out[4], "92810000")
        self.assertEqual(out[5], "12800000")                              # the third block ends it, EB cleared
        self.assertEqual(out[6], "50000")                                 # SS 5
        self.assertEqual(out[7:9], ["15", "0"])
        self.assertEqual(out[9:12], ["93010002", "10000000", "0"])        # channel 1 waits for its request
        self.assertEqual(out[12], "13000000")
        self.assertEqual(out[13], "10050000")
        self.assertEqual(out[14:17], ["10", "15", "0"])                   # (BC + 1) * (TC + 1) = 6 bytes at once

    def test_a_request_already_high_at_enable_needs_a_new_edge_with_or_without_a_service_pass_in_between(self):
        # MP p.467: moving from Disable to Wait-1st-trigger with the request high does not detect an edge
        for first in ("req 5", "lvl 5"):                                  # a service pass ran, or none
            cmds = ["wr 0 4 80000000", "ram 0 55", first]
            cmds += setup(0, 0x20000000, 0x20000100, 0, 0x92800000)      # IS 0x25 block, BC 0, TC 0
            cmds += ["rd 10", "get 100", "rel 5", "req 5", "get 100", "rd 10"]
            out = self.run_cmds(cmds)
            self.assertEqual(out[:2], ["92800000", "0"], first)           # still waiting, nothing moved
            self.assertEqual(out[2:], ["55", "12800000"], first)          # the next edge starts it and ends it

    def test_pause_by_pb_and_dh_stops_a_started_transfer_and_resume_needs_a_new_request_edge(self):
        cmds = ["wr 0 4 80000000"] + [f"ram {i:x} {0x10 + i:x}" for i in range(4)]
        cmds += setup(0, 0x20000000, 0x20000100, 0, 0x92800003)         # IS 0x25 block, BC 0, TC 3
        cmds += ["req 5", "rd 10", "wr 10 4 d2800002", "rd 14", "rel 5", "req 5", "get 101",
                 "wr 10 4 92800002", "rd 14", "get 101", "rel 5", "req 5", "get 101", "rd 10",
                 "wr 0 4 81000000", "rd 14", "rd 0", "wr 0 4 80000000", "rd 14", "rd 0"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[:2], ["92800002", "70000"])                  # paused after the first block: SS 7
        self.assertEqual(out[2], "0")                                     # the edge during the pause is ignored
        self.assertEqual(out[3:5], ["0", "0"])                            # resume: SS 0, no transfer without an edge
        self.assertEqual(out[5:7], ["11", "92800001"])
        self.assertEqual(out[7:9], ["70000", "c1000000"])                 # DH != 0: SS 7 and DMACR.DS
        self.assertEqual(out[9:11], ["0", "80000000"])

    def test_software_transfer_enabled_with_pb_waits_and_runs_when_the_pause_is_cancelled(self):
        cmds = ["wr 0 4 80000000"] + [f"ram {i:x} {0x10 + i:x}" for i in range(2)]
        cmds += setup(2, 0x20000000, 0x20000100, 0, 0xE0000001)         # EB, PB and ST, TC 1
        cmds += ["rd 34", "get 100", "wr 30 4 a0000001", "get 100", "get 101", "rd 34", "rd 30"]
        out = self.run_cmds(cmds)
        self.assertEqual(out[:2], ["0", "0"])                             # nothing started, SS unchanged
        self.assertEqual(out[2:4], ["10", "11"])
        self.assertEqual(out[4:], ["50000", "0"])

    def test_combinations_the_manual_prohibits_are_refused(self):
        cases = [
            (0x30000000, dmaca(0x37, 3)),                                 # MS 3
            (0x0C000000, dmaca(0x37, 3)),                                 # TW 3
            (0, dmaca(0x05, 3)),                                          # IS 1..0x1F
            (0, 0xA0000000 | (0x37 << 23)),                               # ST with a hardware IS
            (0x20000000, 0xA0000003),                                     # software demand transfer
            (1, 0xA0000003),                                              # software transfer with EM
            (TX_B, dmaca(0x37, 3) | (1 << 16)),                           # demand with BC
        ]
        for b, a in cases:
            with self.subTest(b=hex(b), a=hex(a)):
                cmds = ["wr 0 4 80000000"] + setup(0, 0x20000000, 0x40038508, b, a) + ["refused"]
                self.assertEqual(self.run_cmds(cmds)[-1], "1")
        ok = setup(0, 0x20000000, 0x20000100, 0, dmaca(0x37, 3))         # hardware block is accepted
        self.assertEqual(self.run_cmds(["wr 0 4 80000000"] + ok + ["refused"])[-1], "0")


if __name__ == "__main__":
    unittest.main()
