"""plan X (model X1): the Darwin MFS5 CSIO slave (darwin-mfs-fm3) and the EXTI routing (darwin-exti-fm3).

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-fm3-core`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler against stub macros and driven from
stdin. The block holds the register rules (CM section 5, MP chapter 8) and the shared shift (csio_shift)
that the answer and the apply of an XFER both call, so the cases test those rules. The QEMU glue
(qemu_set_irq, the idle timer, the QOM properties) is not covered here; it needs a QEMU build.
Skipped when no C compiler is found.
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
/* the glue hooks of the I2C devices (plan Z.2): no clock, no battery, no pin in this harness */
static int64_t dw_clock_ns(void) { return 0; }
static unsigned dw_board_adc12(unsigned unit, unsigned ch) { (void)unit; (void)ch; return 0xB00; }
static void dw_pin_set(unsigned port, unsigned pin, unsigned level) { (void)port; (void)pin; (void)level; }
@BODY@
static DwCsio c;
static DwExti e;
static uint16_t inp[16];

int main(void)
{
    char cmd[32], hx[1024];

    while (scanf("%31s", cmd) == 1) {
        unsigned a = 0, b = 0, i;
        uint8_t in[DW_FIFO], out[DW_FIFO];
        uint32_t lost = 0, under = 0;

        if (!strcmp(cmd, "init")) {
            scanf("%u", &a);
            memset(&c, 0, sizeof(c));
            memset(&e, 0, sizeof(e));
            memset(inp, 0, sizeof(inp));
            memset(e.lvl, 0xFF, sizeof(e.lvl));
            c.fm3 = a;
            printf("ok\n");
        } else if (!strcmp(cmd, "wr")) {
            scanf("%x %x", &a, &b);
            printf("%s\n", csio_write_byte(&c, a, (uint8_t)b) ? "ok" : "refuse");
        } else if (!strcmp(cmd, "rd")) {
            scanf("%x", &a);
            printf("%02x\n", csio_read_byte(&c, a));
        } else if (!strcmp(cmd, "tdr")) {
            scanf("%x", &a);
            printf("%s\n", csio_tdr_write(&c, (uint8_t)a) ? "ok" : "full");
        } else if (!strcmp(cmd, "rdr")) {
            bool empty;
            uint8_t v = csio_rdr_read(&c, &empty);
            printf("%02x %u\n", v, (unsigned)empty);
        } else if (!strcmp(cmd, "shift") || !strcmp(cmd, "peek")) {
            DwCsio tmp;
            scanf("%1023s", hx);
            unsigned n = strlen(hx) / 2;
            for (i = 0; i < n; i++) {
                sscanf(hx + 2 * i, "%2hhx", &in[i]);
            }
            if (!strcmp(cmd, "peek")) {
                tmp = c;
                csio_shift(&tmp, in, n, out, &lost, &under);
            } else {
                csio_shift(&c, in, n, out, &lost, &under);
            }
            for (i = 0; i < n; i++) {
                printf("%02x", out[i]);
            }
            printf(" %u %u\n", lost, under);
        } else if (!strcmp(cmd, "idle")) {
            if (csio_idle_wanted(&c)) {
                c.idle = true;
                printf("fired\n");
            } else {
                printf("no\n");
            }
        } else if (!strcmp(cmd, "ticks")) {
            printf("%u\n", csio_idle_ticks(&c));
        } else if (!strcmp(cmd, "irq")) {
            printf("%u %u\n", (unsigned)csio_rx_irq(&c), (unsigned)csio_tx_irq(&c));
        } else if (!strcmp(cmd, "cstart")) {
            uint8_t v = csio_char_start(&c, &under);
            printf("%02x %u\n", v, (unsigned)under);
        } else if (!strcmp(cmd, "fcut")) {
            scanf("%u %1023s", &a, hx);
            unsigned n = strlen(hx) / 2;
            for (i = 0; i < n; i++) {
                sscanf(hx + 2 * i, "%2hhx", &out[i]);
            }
            csio_frame_cut(&c, a, n, out);
            for (i = 0; i < n; i++) {
                printf("%02x", out[i]);
            }
            printf(" %u %u\n", (unsigned)c.shifting, (unsigned)csio_tbi(&c));
        } else if (!strcmp(cmd, "cend")) {
            scanf("%x", &a);
            csio_char_end(&c, (uint8_t)a, &lost);
            printf("%u\n", (unsigned)lost);
        } else if (!strcmp(cmd, "ew")) {
            unsigned long off, val;
            scanf("%lx %lx", &off, &val);
            exti_reg_write(&e, (uint32_t)off, (uint32_t)val);
            exti_sample(&e, inp);
            printf("ok\n");
        } else if (!strcmp(cmd, "er")) {
            scanf("%x", &a);
            printf("%08x\n", exti_reg_read(&e, a));
        } else if (!strcmp(cmd, "pin")) {
            unsigned port, pn, lv;
            scanf("%x %x %u", &port, &pn, &lv);
            inp[port] = (uint16_t)((inp[port] & ~(1u << pn)) | (lv << pn));
            exti_sample(&e, inp);
            printf("ok\n");
        } else if (!strcmp(cmd, "eintns")) {
            unsigned long w0, w1;
            scanf("%lx %lx", &w0, &w1);
            e.eintns[0] = (uint32_t)w0;
            e.eintns[1] = (uint32_t)w1;
            exti_routing_changed(&e);
            printf("ok\n");
        } else if (!strcmp(cmd, "line")) {
            scanf("%u", &a);
            printf("%u\n", (unsigned)exti_line(&e, a));
        } else if (!strcmp(cmd, "batch")) {
            scanf("%u", &a);
            printf("%08x\n", exti_batch(&e, a));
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


def _csio_line(text: str):
    """'hex lost under' -> (bytes, lost, under) for a shift or peek reply."""
    hx, lost, under = text.split()
    return bytes.fromhex(hx), int(lost), int(under)


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class DarwinFm3Core(unittest.TestCase):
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

    def run_cmds(self, cmds):
        text = "\n".join(cmds) + "\n"
        res = subprocess.run([str(self.exe)], input=text, capture_output=True, text=True, check=True)
        return res.stdout.splitlines(), res.stderr

    # --- MFS5 CSIO slave, darwin-mfs-fm3 = on (CM rules) ------------------------------------------

    def run_slave(self, cmds, fm3=1):
        """run the slave setup (SMR mode 2, FBYTE2 0x80, FE2, SCR 0x5B last) then cmds; returns cmds' replies"""
        setup = [f"init {fm3}", "wr 0 41", "wr 19 80", "wr 14 02", "wr 1 5B"]
        out, err = self.run_cmds(setup + cmds)
        return out[len(setup):], err

    def test_ore_when_fifo2_full_then_rec_and_upcl_clear_it(self):
        out, _ = self.run_slave([
            "shift " + "00" * 128,     # fills FIFO2: RDRF; TX empty: 128 underrun bytes [A]
            "rd 5",                    # RDRF + TDRE/TBI = 0x07
            "shift 00",                # full FIFO2 and one more character: ORE, FE2 cleared, dropped
            "rd 5", "rd 14", "rd 19",
            "shift 00",                # ORE held: the character is not stored
            "wr 5 80",                 # SSR REC clears ORE [W CM p.119]
            "rd 5",
            "shift 00",                # FIFO2 still disabled: a character with RDRF set overruns again
            "rd 5",
            "wr 1 80",                 # SCR UPCL initialises the factors [W CM p.113]
            "rd 5",
        ])
        self.assertEqual(_csio_line(out[0]), (b"\xff" * 128, 0, 128))
        self.assertEqual(out[1], "07")
        self.assertEqual(_csio_line(out[2]), (b"\xff", 1, 1))
        self.assertEqual(out[3], "0f")          # ORE + RDRF + TDRE/TBI
        self.assertEqual(out[4], "00")          # FE2 cleared by the overrun
        self.assertEqual(out[5], "80")          # 128 characters still held
        self.assertEqual(_csio_line(out[6]), (b"\xff", 1, 1))
        self.assertEqual(out[7], "ok")
        self.assertEqual(out[8], "07")          # REC cleared ORE
        self.assertEqual(_csio_line(out[9]), (b"\xff", 1, 1))
        self.assertEqual(out[10], "0f")         # the next overrun sets ORE again
        self.assertEqual(out[11], "ok")
        self.assertEqual(out[12], "07")         # UPCL cleared ORE

    def test_legacy_off_keeps_the_ore_lock(self):
        # darwin-mfs-fm3=off: the pre-X.1 slave; REC and UPCL do not clear ORE (regression control)
        out, _ = self.run_slave(["shift " + "00" * 129, "rd 5", "wr 5 80", "rd 5", "wr 1 80", "wr 1 5B", "rd 5"],
                                fm3=0)
        self.assertEqual(_csio_line(out[0])[1:], (1, 129))
        self.assertEqual(out[1], "0f")
        self.assertEqual(out[3], "0f")
        self.assertEqual(out[6], "0f")

    def test_answer_and_apply_agree_under_overrun(self):
        out, _ = self.run_slave([
            "tdr 11", "tdr 22", "tdr 33",
            "peek 0102030405",         # the answer: the shift of a copy
            "rd 18",                   # the peek did not pop FIFO1
            "shift 0102030405",        # the apply at the stamp: the same shift on the real state
            "rd 18",
        ])
        answer, apply_ = _csio_line(out[3]), _csio_line(out[5])
        self.assertEqual(answer, apply_)                       # no sio-stale-answer
        self.assertEqual(answer, (bytes.fromhex("112233ffff"), 0, 2))
        self.assertEqual(out[4], "03")
        self.assertEqual(out[6], "00")

    def test_idle_detection_needs_frii_and_fires_rdrf_below_threshold(self):
        out, _ = self.run_slave([
            "shift 0102030405",        # five characters held, below the 128 threshold
            "rd 5",                    # no RDRF yet
            "idle",                    # FRIIE clear: not wanted
            "wr 15 08",                # FCR1 FRIIE [W CM p.127]
            "idle",                    # wanted: the 8-clock count ends with RDRF
            "rd 5",
            "rdr",                     # RDR read restarts the count and pops one
            "rd 5",
        ])
        self.assertEqual(out[1], "03")
        self.assertEqual(out[2], "no")
        self.assertEqual(out[4], "fired")
        self.assertEqual(out[5], "07")
        self.assertEqual(out[6], "01 0")
        self.assertEqual(out[7], "03")

    def test_idle_count_is_eight_baud_clocks(self):
        out, _ = self.run_cmds(["init 1", "ticks", "wr 0c 00", "wr 0d 01", "ticks"])
        self.assertEqual(out[1], "8")                          # BGR 0: 8 * (0 + 1)
        self.assertEqual(out[4], str(8 * (0x100 + 1)))         # BGR 0x0100: 8 * 257 (BGR0 +0x0C, BGR1 +0x0D [A])

    def test_tx_fifo_empty_sets_fdrq_and_the_tx_interrupt(self):
        out, _ = self.run_cmds(["init 1", "wr 0 41", "wr 19 80", "wr 14 03", "wr 15 02", "wr 1 5B",
                                "irq",                 # TIE with an empty FIFO
                                "tdr 01", "irq",       # data held: no TX interrupt
                                "shift 00", "irq", "rd 15"])
        self.assertEqual(out[6], "0 1")
        self.assertEqual(out[8], "0 0")
        self.assertEqual(_csio_line(out[9]), (b"\x01", 0, 0))
        self.assertEqual(out[10], "0 1")                       # FDRQ set (FIFO ran empty) and TIE
        self.assertEqual(int(out[11], 16) & 0x04, 0x04)

    def test_fcr1_write_does_not_set_fdrq(self):
        # plan Y.2.4: FDRQ is set by the hardware (FIFO1 empty), not by an FCR1 write [W CM p.129]
        out, _ = self.run_cmds(["init 1", "wr 15 04", "rd 15", "wr 15 02", "rd 15"])
        self.assertEqual(out[2], "00")
        self.assertEqual(out[4], "02")

    # --- MFS5 per-character apply (plan Y.2, Y.3): the events of one 128-byte frame ----------------

    @staticmethod
    def frame_script(events):
        """SioStart's FIFO (128 status bytes, FBYTE2 0x80, FE2, SCR 0x5B) then the per-character events.
        events: a list of (command, tag); returns the command lines and the line index of each tag."""
        cmds = ["init 1", "wr 0 41", "wr 19 80", "wr 14 02", "wr 1 5B"]
        cmds += [f"tdr {k:02x}" for k in range(128)]
        tags = {}
        for cmd, tag in events:
            if tag:
                tags[tag] = len(cmds)
            cmds.append(cmd)
        return cmds, tags

    def test_per_character_events_raise_tx_one_character_before_rx(self):
        # the TX start of the last character raises TDRE/TBI-low; RDRF and TBI rise only at the last RX end [W CM p.84-87]
        events = []
        for k in range(128):
            events.append(("cstart", f"start{k}"))
            if k == 127:
                events.append(("rd 5", "ssr_last_start"))
                events.append(("irq", "irq_last_start"))
            events.append((f"cend {k ^ 0xA5:02x}", None))
            if k == 127:
                events.append(("rd 5", "ssr_last_end"))
                events.append(("irq", "irq_last_end"))
        cmds, tags = self.frame_script(events)
        out, _ = self.run_cmds(cmds)
        for k in range(128):
            self.assertEqual(out[tags[f"start{k}"]], f"{k:02x} 0")     # character k leaves TDR at its start
        self.assertEqual(out[tags["ssr_last_start"]], "02")          # TDRE, shifting: TBI low, RDRF low
        self.assertEqual(out[tags["irq_last_start"]], "0 1")         # TX line only
        self.assertEqual(out[tags["ssr_last_end"]], "07")            # RDRF (128 held) and TBI (after the last bit)
        self.assertEqual(out[tags["irq_last_end"]], "1 1")           # RX line at the last RX end

    def test_disable_inside_a_frame_truncates_it_at_the_character_in_progress(self):
        # plan AV: 4-character frame; characters 0 and 1 complete, character 2 started (ev = 5) when the slave is disabled
        out, _ = self.run_slave(["tdr 11", "tdr 22", "tdr 33",
                                 "cstart", "cend a0", "cstart", "cend a1", "cstart",
                                 "fcut 5 112233ff", "rdr", "rdr", "rdr"])
        self.assertEqual(out[7], "33 0")                # character 2 left TDR before the disable
        self.assertEqual(out[8], "1122ffff 0 1")        # 0 and 1 stay, 2 (dropped) and 3 read 0xFF; nothing in the shifter
        self.assertEqual(out[9:12], ["a0 0", "a1 0", "00 1"])  # only the two completed characters entered FIFO2

    def test_disable_between_characters_keeps_the_completed_ones(self):
        out, _ = self.run_slave(["tdr 11", "cstart", "cend a0", "fcut 2 11ff"])
        self.assertEqual(out[-1], "11ff 0 1")

    def test_firmware_two_flag_completion_once_under_the_equal_priority_tie(self):
        # The TX ISR has not run when the last RX end comes: TDRE stays set and TIE is never cleared, so both lines
        # are pending. The RX ISR (IRQ 21 wins the equal-priority tie) sets FA2 and returns without completing (FA3 is
        # 0), so RDRF and RIE stay set and IRQ 21 re-pends. The TX ISR then sets FA3; the next RX ISR sees FA2 and FA3
        # and completes once (0xBB46, 0xBBF2, 0xBAD4: RDR read x128, RIE and TIE cleared).
        events = []
        for k in range(128):
            events.append(("cstart", None))
            events.append((f"cend {k:02x}", None))
        events += [("irq", "pending_both"), ("irq", "rx_isr_no_complete")]
        events += [("irq", "tx_isr_flag")]
        cmds, tags = self.frame_script(events)
        fa2, fa3, completions = 1, 0, 0                     # RX ISR #1 set FA2; FA3 is 0, so it does not complete
        fa3 = 1                                             # TX ISR: sets FA3, never clears TIE
        if fa2 and fa3:                                     # RX ISR #2: completes once
            completions += 1
            cmds += ["rdr"] * 128
            tags["rdr_end"] = len(cmds)
            cmds += ["wr 1 43", "irq", "rd 5"]
        out, _ = self.run_cmds(cmds)
        self.assertEqual(out[tags["pending_both"]], "1 1")
        self.assertEqual(out[tags["rx_isr_no_complete"]], "1 1")   # RX re-pended: RDRF and RIE still set
        self.assertEqual(out[tags["tx_isr_flag"]], "1 1")
        self.assertEqual(completions, 1)
        self.assertEqual(out[tags["rdr_end"] + 1], "0 0")          # RIE and TIE cleared by the completion
        self.assertEqual(out[tags["rdr_end"] + 2], "03")           # RDRF cleared by the 128 reads

    def test_whole_frame_apply_raises_both_lines_at_once(self):
        # darwin-mfs-fm3=on, sio-xfer-time=off or the =off control: the frame is one shift, so RX and TX rise together
        out, _ = self.run_slave(["shift " + "00" * 128, "irq"])
        self.assertEqual(out[-1], "1 1")

    # --- EXTI, darwin-exti-fm3 (MP chapter 8, the firmware pin table) ------------------------------

    def test_high_level_is_held_and_relatched_until_the_level_ends(self):
        # ELVR INT06 = H level (01 at bits 13:12); P2A (port 2, pin A) is the power switch (ON = 0) [I]
        out, _ = self.run_cmds([
            "init 1", "ew c 1000", "ew 0 40",     # ELVR H, ENIR INT06 only; the level is low: no factor
            "er 4", "line 12",
            "pin 2 a 1",                          # power switch released: the H level is detected
            "er 4", "line 12",
            "ew 8 ffffffbf",                      # EICL clear while the level is still high
            "er 4",                               # re-latched while the level holds [W MP p.430]
            "pin 2 a 0",                          # the level ends: the factor is held until EICL
            "er 4",
            "ew 8 ffffffbf",                      # EICL clear with the level low: gone
            "er 4",
        ])
        self.assertEqual(int(out[3], 16) & 0x40, 0)
        self.assertEqual(out[4], "0")
        self.assertEqual(int(out[6], 16) & 0x40, 0x40)
        self.assertEqual(out[7], "1")
        self.assertEqual(int(out[9], 16) & 0x40, 0x40)
        self.assertEqual(int(out[11], 16) & 0x40, 0x40)
        self.assertEqual(int(out[13], 16) & 0x40, 0)

    def test_level_active_at_power_on_fires_when_enabled(self):
        # L level (the reset ELVR) with P2A = 0: latched at power-on; the line rises when ENIR enables it [MP p.429]
        out, _ = self.run_cmds(["init 1", "pin 2 a 0", "er 4", "line 12", "ew 0 40", "line 12"])
        self.assertEqual(int(out[2], 16) & 0x40, 0x40)
        self.assertEqual(out[3], "0")
        self.assertEqual(out[5], "1")

    def test_rising_and_falling_edges_latch_once(self):
        out, _ = self.run_cmds([
            "init 1", "ew c 2000", "ew 0 40",           # rising on INT06 (10 at bits 13:12), enabled
            "pin 2 a 1", "er 4", "line 12",            # 0 -> 1 (the seed was 0): latched
            "ew 8 ffffffbf", "er 4",                    # EICL clears; no level, so no re-latch
            "pin 2 a 1", "er 4",                        # no transition
            "pin 2 a 0", "er 4",                        # 1 -> 0 is not rising
            "ew c 3000", "pin 2 a 1", "er 4",           # falling (11): 0 -> 1 is not falling
            "pin 2 a 0", "er 4",                        # 1 -> 0 latches
        ])
        self.assertEqual(int(out[4], 16) & 0x40, 0x40)
        self.assertEqual(out[5], "1")
        self.assertEqual(int(out[7], 16) & 0x40, 0)
        self.assertEqual(int(out[9], 16) & 0x40, 0)
        self.assertEqual(int(out[11], 16) & 0x40, 0)
        self.assertEqual(int(out[14], 16) & 0x40, 0)
        self.assertEqual(int(out[16], 16) & 0x40, 0x40)

    def test_routing_follows_eintns(self):
        # INT06 with EINTnS 10 (INT06_1): no firmware pin is known, so P2A does not reach it
        out, err = self.run_cmds(["init 1", "eintns 2000 0", "ew 0 40", "pin 2 a 0", "ew c 2000",
                                  "pin 2 a 1", "er 4"])
        self.assertEqual(int(out[-1], 16) & 0x40, 0)
        self.assertIn("INT6 alternative 2 pin unknown [U]", err)
        # EINTnS 01 reads as 00 (INT06_0): P2A reaches INT06 again
        out, _ = self.run_cmds(["init 1", "eintns 1000 0", "ew 0 40", "pin 2 a 0", "ew c 2000",
                                "pin 2 a 1", "er 4"])
        self.assertEqual(int(out[-1], 16) & 0x40, 0x40)

    def test_nvic_lines_follow_the_firmware_stub_table(self):
        # reset ELVR = L: a low pad level latches an enabled channel. INT06 (P2A), INT15 (P3F), INT18 (P62), INT24 (P59)
        # are enabled with their pads low, so each raises exactly one line (IRQ12, 13, 11, 41)
        out, _ = self.run_cmds(["init 1", "pin 2 a 0", "pin 3 f 0", "pin 6 2 0", "pin 5 9 0", "ew 0 01048040",
                                "line 12", "line 13", "line 11", "line 41", "line 4", "line 8",
                                "batch 12", "batch 13", "batch 11", "batch 41"])
        self.assertEqual(out[6:12], ["1", "1", "1", "1", "0", "0"])
        self.assertEqual(out[12:16], ["00000002", "00000080", "00000004", "00000001"])

    def test_int05_high_level_raises_irq8_not_irq4(self):
        # P29 (INT05) high at H level (ELVR field 5 = 01 at bits 11:10)
        out, _ = self.run_cmds(["init 1", "ew c 400", "pin 2 9 1", "ew 0 20", "line 8", "line 4", "line 12"])
        self.assertEqual(out[-3:], ["1", "0", "0"])

    def test_setup_table_pins_reach_their_channels(self):
        # INT16 is P60 and INT01 is P25 in the firmware's EPFR setup list (0x369DC); both rising, both enabled
        out, _ = self.run_cmds([
            "init 1", "ew 10 2", "ew 0 ffffffff",     # ELVR1: INT16 rising
            "pin 6 0 0", "er 4",                      # seed INT16 at 0
            "pin 6 0 1", "er 4",                      # P60 rises: INT16 latches
            "ew c 8", "pin 2 5 0", "pin 2 5 1", "er 4",  # ELVR: INT01 rising; P25 rises: INT01 latches
        ])
        self.assertEqual(int(out[4], 16) & 0x10000, 0)
        self.assertEqual(int(out[6], 16) & 0x10000, 0x10000)
        self.assertEqual(int(out[10], 16) & 0x2, 0x2)

    def test_channel_without_a_firmware_pin_has_no_input(self):
        out, err = self.run_cmds(["init 1", "ew 0 ffffffff", "er 4"])
        self.assertEqual(int(out[-1], 16) & 0x01, 0)           # INT00 has no firmware pin: no factor
        self.assertIn("INT0 alternative 0 pin unknown [U]", err)


if __name__ == "__main__":
    unittest.main()
