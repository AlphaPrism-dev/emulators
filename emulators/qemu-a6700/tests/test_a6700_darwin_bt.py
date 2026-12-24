"""plan AQ: the Darwin Base Timer block 0x40025000 (base-timer).

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-fm3-core`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler against stub hooks and driven from stdin: the
registers are written in the sequences the firmware's drivers use (0x1A9A4 reload timer, 0x1B092 PPG, 0x1B49C PWM), the
virtual clock is set by the harness, and the cases check the down count, the flags, the IRQ lines and IRQ031MON, the time of
the next armed edge, and the refusals. The QEMU glue (qemu_set_irq, the QEMUTimer, the dispatch) is not covered here; it
needs a QEMU build. Skipped when no C compiler is found.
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
#define error_printf(...) fprintf(stderr, __VA_ARGS__)
static int64_t dw_clock_ns(void) { return 0; }
static unsigned dw_board_adc12(unsigned unit, unsigned ch) { (void)unit; (void)ch; return 0xB00; }
static void dw_pin_set(unsigned port, unsigned pin, unsigned level) { (void)port; (void)pin; (void)level; }
@BODY@
static DwBt bt[DW_BT_CH];
static long long now;

static void sync_all(void)
{
    for (unsigned ch = 0; ch < DW_BT_CH; ch++) {
        bt_sync(&bt[ch], now);
    }
}

static const char *code(int r)
{
    switch (r) {
    case BT_OK:         return "ok";
    case BT_STORE:      return "store";
    case BT_R_SPAN:     return "span";
    case BT_R_RO:       return "ro";
    case BT_R_RUNNING:  return "running";
    case BT_R_FMD:      return "fmd";
    case BT_R_EXT:      return "ext";
    default:            return "cks";
    }
}

int main(void)
{
    char cmd[16];

    while (scanf("%15s", cmd) == 1) {
        unsigned ch, off, size, val, irq;
        long long t;

        if (!strcmp(cmd, "init")) {
            memset(bt, 0, sizeof(bt));
            now = 0;
        } else if (!strcmp(cmd, "t")) {
            scanf("%lld", &t);
            now = t;
        } else if (!strcmp(cmd, "mark")) {
            printf("--\n");
        } else if (!strcmp(cmd, "wr")) {
            scanf("%u %x %u %x", &ch, &off, &size, &val);
            printf("%s\n", code(bt_wr(&bt[ch], off, size, val, now)));
        } else if (!strcmp(cmd, "rd")) {
            uint32_t v = 0;
            int r;
            scanf("%u %x %u", &ch, &off, &size);
            r = bt_rd(&bt[ch], off, size, now, &v);
            if (r == BT_OK) {
                printf("%x\n", v);
            } else {
                printf("%s\n", code(r));
            }
        } else if (!strcmp(cmd, "line")) {
            scanf("%u", &irq);
            sync_all();         /* the glue's timer fires at each armed edge, so the line is current at any time */
            printf("%d\n", (int)bt_line(bt, irq));
        } else if (!strcmp(cmd, "mon")) {
            sync_all();         /* dw_bt_irq31mon */
            printf("%x\n", bt_irq31mon(bt));
        } else if (!strcmp(cmd, "next")) {
            scanf("%u", &ch);
            printf("%lld\n", (long long)bt_next(&bt[ch]));
        } else if (!strcmp(cmd, "chan")) {
            scanf("%x", &off);
            printf("%d\n", bt_chan(off));
        } else if (!strcmp(cmd, "iosel")) {
            scanf("%x %u %x", &off, &size, &val);
            printf("%d\n", (int)bt_iosel_nonzero(off, size, val));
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
    start = SRC.index("#define DW_FIFO")
    end = SRC.index("/* test-block-end: darwin-fm3-core */")
    return SRC[start:end]


def reload_timer(ch, cks, reload, stc, periodic=False):
    """The register sequence of the reload-timer driver: config 0x1A9A4, the reload 0x1A910, the trigger 0x1A940."""
    base = (cks << 12) | 0x30 | (0 if periodic else 4)
    return [f"wr {ch} 0c 2 0", f"wr {ch} 0c 2 {base:x}", f"wr {ch} 11 1 0", f"wr {ch} 10 1 {stc:x}",
            f"wr {ch} 00 2 400", f"wr {ch} 0c 2 {base | 2:x}", f"wr {ch} 00 2 {reload:x}", f"wr {ch} 0c 2 {base | 3:x}"]


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class DarwinBaseTimer(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "h.c").write_text(HARNESS.replace("@BODY@", _block_text()), encoding="utf-8")
        cls.exe = d / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-Wall", "-Werror=implicit-function-declaration", "-o", str(cls.exe),
                        str(d / "h.c")], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cmds(self, setup, queries):
        """Runs the setup (every write must be accepted), then the queries; returns the queries' output lines."""
        text = "\n".join(["init"] + setup + ["mark"] + queries) + "\n"
        res = subprocess.run([str(self.exe)], input=text, capture_output=True, text=True, check=True)
        before, _, after = res.stdout.partition("--\n")
        self.assertEqual(before.split(), ["ok"] * len(setup))
        return after.split()

    # --- the power sequencer's ch11 one-shot (0x2B1FC -> 0x3541A): 0x14C0 counts at 1.6 us, IRQ 39 -----------------

    def test_ch11_one_shot_underflow_raises_irq39_and_the_isr_write_drops_it(self):
        tick = 1600                     # CKS 2 = 10 MHz / 16 [I, 0x3541A]
        end = 0x14C1 * tick             # the underflow comes reload + 1 counts after the trigger
        out = self.run_cmds(reload_timer(11, 2, 0x14C0, 0x10), [
            "next 11", "rd 11 08 2", f"t {50 * tick}", "rd 11 08 2",
            f"t {end - 1}", "rd 11 10 1", "line 39",
            f"t {end}", "rd 11 10 1", "line 39", "line 31", "next 11", "rd 11 08 2", "rd 11 0c 2",
            "wr 11 10 1 14",            # the ISR 0x1A7EC: (STC & ~5) + 4 clears UDIR and keeps TGIR and the enable
            "rd 11 10 1", "line 39", "rd 11 08 2",
        ])
        self.assertEqual(out, [str(end), "14c0", format(0x14C0 - 50, "x"),
                               "14", "0",                   # TGIR from the trigger, no UDIR yet
                               "15", "1", "0",              # UDIR: IRQ 39, not the shared IRQ 31
                               "-1", "0", "2036",           # nothing left to arm; a one-shot holds 0; STRG reads 0
                               "ok", "14", "0", "0"])

    def test_enable_written_while_the_flag_is_set_raises_the_line_and_a_clear_drops_it(self):
        # ch9 periodic without UDIE (0x1030 -> 0x1032 -> 0x1033): reload 0x61A7 at CKS 1 = 10.000 ms [O arithmetic]
        ms = 1_000_000
        out = self.run_cmds(reload_timer(9, 1, 0x61A7, 0x00, periodic=True), [
            "next 9", f"t {10 * ms}", "rd 9 10 1", "line 29",
            "wr 9 10 1 15", "line 29",      # UDIE written while UDIR is set: the line rises
            "wr 9 10 1 14", "line 29",      # a written 0 clears UDIR: the line drops
            f"t {15 * ms}", "rd 9 08 2",
            f"t {20 * ms}", "rd 9 10 1", "line 29", "wr 9 10 1 14", "next 9",
        ])
        self.assertEqual(out, ["-1",                        # no enable: no timer
                               "5", "0",                    # UDIR and TGIR set, the line stays low without UDIE
                               "ok", "1", "ok", "0",
                               format(0x61A7 - 12500, "x"),     # periodic: the count wraps
                               "15", "1",                   # the second underflow set UDIR again
                               "ok", str(30 * ms)])         # armed for the third

    def test_a_trigger_restarts_the_count_and_a_stop_keeps_the_flags(self):
        us = 1000
        out = self.run_cmds(reload_timer(0, 0, 1000, 0x00, periodic=True), [
            f"t {40 * us}", "rd 0 08 2", "wr 0 0c 2 33", "rd 0 08 2",   # STRG again: the count restarts from 1000
            f"t {150 * us}", "rd 0 08 2", "wr 0 0c 2 30",               # 1100 counts later: one underflow, 901 left; CTEN 0
            f"t {10_000 * us}", "rd 0 08 2", "rd 0 10 1",
        ])
        self.assertEqual(out, ["258", "ok", "3e8", "385", "ok", "385", "5"])

    def test_external_clock_does_not_advance(self):
        out = self.run_cmds(reload_timer(13, 5, 0x100, 0x10), ["t 999999999", "rd 13 08 2", "rd 13 10 1", "next 13"])
        self.assertEqual(out, ["100", "14", "-1"])

    # --- PPG (ch6 0x202C -> 0x202F, 0x1B092) and PWM (ch2 0x0010 -> 0x0013, 0x1B49C) -------------------------------

    def test_ppg_one_shot_counts_prll_then_prlh_and_ends_at_zero(self):
        tick = 1600
        setup = ["wr 6 0c 2 0", "wr 6 0c 2 202c", "wr 6 11 1 0", "wr 6 10 1 10", "wr 6 00 2 0", "wr 6 04 2 37",
                 "wr 6 0c 2 202e", "wr 6 0c 2 202f"]
        out = self.run_cmds(setup, [
            "rd 6 08 2", f"t {10 * tick}", "rd 6 08 2", f"t {56 * tick}", "rd 6 08 2", "rd 6 10 1",
            f"t {57 * tick}", "rd 6 10 1", "rd 6 08 2", "line 31", "mon", "next 6",
        ])
        # PRLL = 0 is one low count; the last high count reads 0 and the underflow (UDIR) comes one count later;
        # ch6 is the pair bit 12 (IRQ0) / 13 of IRQ031MON on the shared IRQ 31
        self.assertEqual(out, ["0", format(0x37 - 9, "x"), "0", "14", "15", "0", "1", "1000", "-1"])

    def test_pwm_flags_without_enables_arm_no_timer_and_a_duty_write_waits_for_the_next_trigger(self):
        setup = ["wr 2 0c 2 0", "wr 2 0c 2 10", "wr 2 11 1 0", "wr 2 10 1 0", "wr 2 00 2 63", "wr 2 04 2 31",
                 "wr 2 0c 2 13"]
        out = self.run_cmds(setup, [
            "next 2", "t 4999", "rd 2 10 1", "t 5000", "rd 2 10 1", "t 10000", "rd 2 10 1", "rd 2 08 2",
            "wr 2 04 2 1f", "rd 2 04 2", "wr 2 00 2 10", "wr 2 0c 2 0", "wr 2 00 2 10", "rd 2 00 2",
        ])
        # PCSR 99 = 100 counts of 100 ns; DTIR when the count equals PDUT (PCSR - PDUT = 50 counts), UDIR at the end
        self.assertEqual(out, ["-1", "4", "6", "7", "63", "ok", "1f", "running", "ok", "ok", "10"])

    # --- IRQ031MON, the IRQ lines and the refusals -----------------------------------------------------------------

    def test_irq031mon_bit_2n_is_irq0_and_bit_2n_plus_1_irq1_and_line_31_is_shared(self):
        setup = reload_timer(2, 0, 3, 0x10) + reload_timer(5, 0, 3, 0x40) + reload_timer(11, 0, 3, 0x10)
        out = self.run_cmds(setup, [
            "mon", "line 31", "line 39",                    # ch5: TGIR (the trigger) and TGIE = IRQ1 = bit 11
            "t 400", "mon", "line 31", "line 39",           # the underflows: ch2 IRQ0 = bit 4; ch11 is IRQ 39 only
            "wr 5 10 1 0", "mon", "wr 2 10 1 14", "mon", "line 31", "line 39", "wr 11 10 1 14", "line 39",
        ])
        self.assertEqual(out, ["800", "1", "0", "810", "1", "1", "ok", "10", "ok", "0", "0", "1", "ok", "0"])

    def test_refused_cases(self):
        out = self.run_cmds([], [
            "wr 0 0c 2 2", "wr 0 0c 2 1", "wr 0 0c 2 43", "wr 0 0c 2 53", "wr 0 0c 2 63", "wr 0 0c 2 73",   # start: FMD 0, 4..7
            "wr 0 0c 2 40", "wr 0 0c 2 0",                                          # FMD 4 without a start: stored; reset
            "wr 0 0c 2 b4", "wr 0 0c 2 134", "wr 0 0c 2 834",                       # T32, EGS, RTGEN
            "wr 0 11 1 1", "wr 0 0c 2 3034", "wr 0 0c 2 34", "wr 0 11 1 0",         # CKS3 with CKS 3 is undefined, with CKS 0 /512
            "wr 0 08 2 5", "wr 0 00 4 0", "rd 0 10 2", "wr 0 02 2 5", "rd 0 12 1",   # TMR, across registers, the gaps
        ])
        self.assertEqual(out, ["fmd"] * 6 + ["ok", "ok", "ext", "ext", "ext", "ok", "cks", "ok", "ok",
                                             "ro", "span", "span", "store", "store"])

    def test_pcsr_and_pdut_written_while_a_reload_timer_counts_are_refused(self):
        out = self.run_cmds(reload_timer(4, 2, 0x100, 0x10, periodic=True), [
            "wr 4 00 2 200", "wr 4 04 2 5", "wr 4 0c 2 0", "wr 4 00 2 200", "rd 4 00 2",
        ])
        self.assertEqual(out, ["running", "running", "ok", "ok", "200"])

    def test_channel_windows_and_io_select(self):
        offsets = (0x000, 0x0C0, 0x0FF, 0x100, 0x101, 0x200, 0x2C0, 0x400, 0x4C0, 0x600, 0x640, 0x680, 0x701, 0x800)
        out = self.run_cmds([], [f"chan {o:x}" for o in offsets] +
                            ["iosel 101 1 10", "iosel 101 1 0", "iosel 100 2 100", "iosel 100 1 ff", "iosel 700 2 0"])
        self.assertEqual(out, ["0", "3", "3", "-1", "-1", "4", "7", "8", "11", "12", "13", "-1", "-1", "-1",
                               "1", "0", "1", "0", "0"])


if __name__ == "__main__":
    unittest.main()
