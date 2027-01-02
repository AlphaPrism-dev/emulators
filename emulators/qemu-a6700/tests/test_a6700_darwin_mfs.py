"""plan Z.1 and Z.3 (model X6, X13): the generic Darwin MFS core for the I2C master (MFS3 mode) and the CSIO master
(MFS2), with the MFS2 wire.

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-fm3-core`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler against stub macros and driven from stdin. The I2C
cases replay the Darwin driver's register sequence (facts section 0: the 0xC0C2 init, the 0xBE92 start, the address
handler 0xBFDE and the data handler 0xBF32). The driver's read-modify-write steps are ``rmw`` commands; ``pump`` lets the
bus run its bytes until an INT, which is what the glue's character timer does. The CSIO cases replay the MFS2 open and
close. The 17 MFS5 cases of test_a6700_darwin_fm3.py cover the CSIO slave. Skipped when no C compiler is found.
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
/* the glue hooks of the I2C devices (plan Z.2): stubs, the device cases are in test_a6700_darwin_i2c_devices.py */
static int64_t dw_clock_ns(void) { return 0; }
static unsigned dw_board_adc12(unsigned unit, unsigned ch) { (void)unit; (void)ch; return 0xB00; }
static void dw_pin_set(unsigned port, unsigned pin, unsigned level) { (void)port; (void)pin; (void)level; }
@BODY@
static DwMfs mfs[DW_MFS_CH];
static bool wire_single = true, pull_hi = true;
static bool t_nack;
static uint8_t t_store[64], t_rd[16];
static unsigned t_nstore, t_stops, t_rdn, t_rdi;

/* a test device at 0x50: ACKs both directions, stores the written bytes, serves t_rd, counts STOPs */
static bool t_start(uint8_t a7, bool rd)
{
    (void)rd;
    return a7 == 0x50;
}

static bool t_write(uint8_t b)
{
    if (t_nstore < sizeof(t_store)) {
        t_store[t_nstore++] = b;
    }
    return !t_nack;
}

static uint8_t t_read(void)
{
    return t_rdi < t_rdn ? t_rd[t_rdi++] : 0xFF;
}

static void t_stop(void)
{
    t_stops++;
}

static const DwI2cOps t_ops = { t_start, t_write, t_read, t_stop };

int main(void)
{
    char cmd[32];

    while (scanf("%31s", cmd) == 1) {
        unsigned ch = 0, off = 0, val = 0, v2 = 0, v3 = 0, n, i;
        bool rx, tx, empty;
        char a[16], b[16];

        if (!strcmp(cmd, "init")) {
            memset(mfs, 0, sizeof(mfs));
            for (ch = 0; ch < DW_MFS_CH; ch++) {
                mfs_reset(&mfs[ch]);
                mfs[ch].csio.fm3 = true;
            }
            memset(dw_i2c_logged, 0, sizeof(dw_i2c_logged));
            dw_i2c_nslots = 0;
            memset(&dw_0x6b, 0, sizeof(dw_0x6b));
            dw_i2c_register(0x6B, &dw_0x6b_ops, true);
            dw_i2c_register(0x50, &t_ops, true);
            t_nack = false;
            t_nstore = t_stops = t_rdn = t_rdi = 0;
            wire_single = true;
            pull_hi = true;
            printf("ok\n");
        } else if (!strcmp(cmd, "reg")) {
            scanf("%u %x %x", &ch, &off, &val);
            printf("%s\n", mfs_write_reg(&mfs[ch].csio, &mfs[ch].x, off, (uint8_t)val) ? "ok" : "refuse");
        } else if (!strcmp(cmd, "rmw")) {
            /* the driver's read-modify-write of one register: reg = (reg & and) | or */
            scanf("%u %x %x %x", &ch, &off, &v2, &v3);
            mfs_write_reg(&mfs[ch].csio, &mfs[ch].x, off,
                          (uint8_t)((mfs_read_reg(&mfs[ch].csio, off) & v2) | v3));
            printf("ok\n");
        } else if (!strcmp(cmd, "rd")) {
            scanf("%u %x", &ch, &off);
            printf("%02x\n", mfs_read_reg(&mfs[ch].csio, off));
        } else if (!strcmp(cmd, "tdr")) {
            scanf("%u %x", &ch, &val);
            printf("%s\n", csio_tdr_write(&mfs[ch].csio, (uint8_t)val) ? "ok" : "full");
        } else if (!strcmp(cmd, "rdr")) {
            uint8_t v;

            scanf("%u", &ch);
            v = csio_rdr_read(&mfs[ch].csio, &empty);
            printf("%02x %u\n", v, (unsigned)empty);
        } else if (!strcmp(cmd, "pump")) {
            /* the glue's character timer: each byte starts and ends until the bus waits for an INT */
            n = 0;
            scanf("%u", &ch);
            while (mfs_tx_start(&mfs[ch])) {
                mfs_char_end(&mfs[ch], ch, 0xFF);
                n++;
            }
            printf("%u\n", n);
        } else if (!strcmp(cmd, "start")) {
            scanf("%u", &ch);
            printf("%d\n", mfs_tx_start(&mfs[ch]) ? 1 : 0);
        } else if (!strcmp(cmd, "end")) {
            scanf("%u %x", &ch, &val);
            mfs_char_end(&mfs[ch], ch, (uint8_t)val);
            printf("ok\n");
        } else if (!strcmp(cmd, "irq")) {
            scanf("%u", &ch);
            mfs_irq_lines(&mfs[ch], &rx, &tx);
            printf("%d %d\n", rx ? 1 : 0, tx ? 1 : 0);
        } else if (!strcmp(cmd, "wirecfg")) {
            scanf("%15s %15s", a, b);
            wire_single = !strcmp(a, "single");
            pull_hi = !strcmp(b, "hi");
            printf("ok\n");
        } else if (!strcmp(cmd, "sin2")) {
            scanf("%x %x %x", &val, &v2, &v3);
            printf("%02x\n", mfs2_sin_byte(val, v2, v3, &mfs[2].csio, mfs[2].x.sh, wire_single, pull_hi));
        } else if (!strcmp(cmd, "trd")) {
            scanf("%u", &n);
            for (i = 0; i < n && i < sizeof(t_rd); i++) {
                scanf("%x", &val);
                t_rd[i] = (uint8_t)val;
            }
            t_rdn = n < sizeof(t_rd) ? n : sizeof(t_rd);
            t_rdi = 0;
            printf("ok\n");
        } else if (!strcmp(cmd, "tdump")) {
            printf("%u %u", t_nstore, t_stops);
            for (i = 0; i < t_nstore; i++) {
                printf(" %02x", t_store[i]);
            }
            printf("\n");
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


def fw_init(ch=3):
    """the 0xC0C2 init: SMR I2C, ISMK 0, BGR 99 (400 kHz), IBCR ACKE, ISBA 0, ISMK 0xFF (interface enabled [CM p.269])"""
    return [f"reg {ch} 00 80", f"reg {ch} 11 00", f"reg {ch} 0c 63", f"reg {ch} 0d 00", f"reg {ch} 01 20",
            f"reg {ch} 10 00", f"reg {ch} 11 ff"]


def fw_start_queue(ch=3):
    """the 0xBE92 start before its TDR loop: SSR 0, IBCR &= ~0x50, IBCR |= 0x20, FCR0/FCR1 flush, FBYTE1/2 0, FCR0 = 3"""
    return [f"reg {ch} 05 00", f"rmw {ch} 01 af 00", f"rmw {ch} 01 ff 20", f"reg {ch} 14 00", f"reg {ch} 15 00",
            f"reg {ch} 14 0c", f"reg {ch} 18 00", f"reg {ch} 19 00", f"reg {ch} 14 03"]


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class DarwinMfsChannels(unittest.TestCase):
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

    def run_events(self, events):
        """events: command strings, or (command, tag) pairs; returns (tag -> reply line, stderr)"""
        cmds, tags = [], {}
        for ev in events:
            cmd, tag = ev if isinstance(ev, tuple) else (ev, None)
            if tag:
                tags[tag] = len(cmds)
            cmds.append(cmd)
        res = subprocess.run([str(self.exe)], input="\n".join(cmds) + "\n", capture_output=True, text=True,
                             check=True)
        lines = res.stdout.splitlines()
        self.assertEqual(len(lines), len(cmds), res.stdout)
        return {t: lines[i] for t, i in tags.items()}, res.stderr

    @staticmethod
    def csio_open(ch=2):
        """the MFS2 open: CSIO master (SMR 0x40, MS 0, RXE TXE), FIFOs flushed and enabled, FBYTE2 = 4, SOE on"""
        return ["init", f"reg {ch} 00 40", f"reg {ch} 01 03", f"reg {ch} 0c 0f", f"reg {ch} 14 0c",
                f"reg {ch} 14 03", f"reg {ch} 19 04", f"reg {ch} 00 41"]

    # --- I2C master: the firmware sequence (facts section 0) ----------------------------------------------------

    def test_i2c_write_runs_the_queued_bytes_without_an_interrupt_per_byte(self):
        # 0xC48E: [addr<<1, 0x10, 0x20] queued by 0xBE92, START, the bus runs all three bytes (no INT between them;
        # INT only when the send FIFO empties), then the completion STOP
        ev = ["init"] + fw_init() + fw_start_queue() + ["tdr 3 a0", "tdr 3 10", "tdr 3 20", "rmw 3 01 ff 84",
                                                       ("pump 3", "sent"), ("rd 3 01", "ibcr"),
                                                       ("rd 3 04", "ibsr"), ("irq 3", "irq_before"),
                                                       "rmw 3 01 5f 08", ("rd 3 04", "spc"), ("irq 3", "irq"),
                                                       ("tdump", "dump")]
        tags, _ = self.run_events(ev)
        self.assertEqual(tags["sent"], "3")                              # all three bytes, no INT clear between them
        self.assertEqual(int(tags["ibcr"], 16) & 0x01, 0x01)             # INT: the send FIFO is empty after the last byte
        self.assertEqual(int(tags["ibsr"], 16) & 0x40, 0)                # the device ACKed the last byte
        self.assertEqual(int(tags["ibsr"], 16) & 0x01, 0x01)             # BB: the bus is busy
        self.assertEqual(tags["irq_before"], "1 0")                      # INTE with INT: the interrupt is requested
        self.assertEqual(int(tags["spc"], 16) & 0x03, 0x02)              # STOP: SPC set, BB clear
        self.assertEqual(tags["irq"], "1 0")                             # CNDE with SPC: the completion interrupt
        self.assertEqual(tags["dump"], "2 1 10 20")                      # the device's two data bytes and one STOP

    def test_i2c_write_then_repeated_start_then_read_with_dummy_bytes(self):
        # 0xBFDE (INT after the register byte): FBYTE2 = 2, FCR0 |= 3, [addr<<1|1, 0xFF, 0xFF], IBCR |= 0xC4 (SCC);
        # the bus then runs the read header and the two dummy bytes to the INT of the empty send FIFO; 0xBF32 reads RDR
        # and STOPs (IBCR = (IBCR & ~0xA0) | 0x08)
        ev = ["init"] + fw_init() + fw_start_queue() + ["trd 2 11 22", "tdr 3 a0", "tdr 3 10", "rmw 3 01 ff 84",
                                                       ("pump 3", "sent_wr"), ("rd 3 01", "int_wr"),
                                                       ("rd 3 04", "rack_wr"),
                                                       "reg 3 19 02", "rmw 3 14 ff 03", "tdr 3 a1", "tdr 3 ff",
                                                       "tdr 3 ff", "rmw 3 01 ff c4", ("pump 3", "sent_rd"),
                                                       ("rd 3 19", "rx_count"), ("rd 3 04", "ibsr_rd"),
                                                       ("rdr 3", "rx0"), ("rd 3 05", "rdrf_mid"),
                                                       ("rdr 3", "rx1"), ("rd 3 05", "rdrf_end"),
                                                       "rmw 3 14 fc 00", "rmw 3 01 5f 08",
                                                       ("rd 3 04", "spc"), ("tdump", "dump")]
        tags, _ = self.run_events(ev)
        self.assertEqual(tags["sent_wr"], "2")                           # the register byte, then the INT
        self.assertEqual(int(tags["int_wr"], 16) & 0x01, 0x01)
        self.assertEqual(int(tags["rack_wr"], 16) & 0x40, 0)             # the register byte was ACKed
        self.assertEqual(tags["sent_rd"], "3")                           # header and both dummies on one run
        self.assertEqual(tags["rx_count"], "02")                         # FBYTE2 = rx length
        self.assertEqual(int(tags["ibsr_rd"], 16) & 0x04, 0x04)          # RSC at the repeated START [CM p.259]
        self.assertEqual(int(tags["ibsr_rd"], 16) & 0x40, 0x40)          # the last dummy byte: NACK (TX FIFO empty)
        self.assertEqual(tags["rx0"], "11 0")                            # the device's read bytes
        self.assertEqual(tags["rx1"], "22 0")
        self.assertEqual(int(tags["rdrf_mid"], 16) & 0x04, 0x04)         # RDRF stays while the FIFO is drained
        self.assertEqual(int(tags["rdrf_end"], 16) & 0x04, 0)            # read empty: clear
        self.assertEqual(int(tags["spc"], 16) & 0x02, 0x02)              # STOP
        self.assertEqual(tags["dump"], "1 1 10")                         # the device stored the register byte; one STOP

    def test_i2c_address_nack_is_logged_and_the_interrupt_stops_the_bus(self):
        # an absent address (0x51): the NACK raises INT at once, so the bus waits after one byte; the STOP ends it
        ev = ["init"] + fw_init() + fw_start_queue() + ["tdr 3 a2", "tdr 3 10", "rmw 3 01 ff 84",
                                                       ("pump 3", "sent"), ("rd 3 04", "nack"),
                                                       "rmw 3 01 5f 08", ("rd 3 04", "spc")]
        tags, err = self.run_events(ev)
        self.assertEqual(tags["sent"], "1")                              # the address only
        self.assertEqual(int(tags["nack"], 16) & 0x40, 0x40)             # RACK 1: no device at 0x51
        self.assertIn("i2c address 0x51", err)
        self.assertEqual(int(tags["spc"], 16) & 0x03, 0x02)              # SPC set, BB clear

    # --- CSIO master and the MFS2 wire -----------------------------------------------------------------------

    def test_csio_master_tx_and_rx_fifo_counts(self):
        ev = self.csio_open() + ["tdr 2 a5", "tdr 2 a5", "tdr 2 a5", "tdr 2 a5", ("rd 2 18", "tx0"),
                                 ("start 2", "go"), ("rd 2 18", "tx1"), "end 2 5a", ("rd 2 19", "rx1"),
                                 ("rd 2 05", "rdrf1")]
        for _ in range(3):
            ev += ["start 2", "end 2 5a"]
        ev += [("rd 2 19", "rx4"), ("rd 2 05", "rdrf4"), ("rdr 2", "r0"), ("rdr 2", "r1")]
        tags, _ = self.run_events(ev)
        self.assertEqual(tags["tx0"], "04")                              # four characters held in FIFO1
        self.assertEqual(tags["go"], "1")
        self.assertEqual(tags["tx1"], "03")                              # the first left FIFO1 at its start
        self.assertEqual(tags["rx1"], "01")
        self.assertEqual(int(tags["rdrf1"], 16) & 0x04, 0)               # below the FBYTE2 threshold
        self.assertEqual(tags["rx4"], "04")
        self.assertEqual(int(tags["rdrf4"], 16) & 0x04, 0x04)            # threshold reached: RDRF
        self.assertEqual(tags["r0"], "5a 0")                             # RX holds the TX bytes, inverted
        self.assertEqual(tags["r1"], "5a 0")

    def test_csio_close_path_at_0x1b618_releases_the_channel(self):
        # the 0x1B5E2 sequence after a transfer: FBYTE1, SSR, FBYTE2, the SCR read at PC 0x1B618, SCR &= ~0x1F,
        # FCR0 &= ~3, SCR |= 0x80 (UPCL) [W CM p.113-114, p.128]
        ev = self.csio_open() + ["reg 2 19 01", "tdr 2 a5", "start 2", "end 2 5a", ("rd 2 18", "fbyte1"),
                                 ("rd 2 05", "ssr"), ("rd 2 19", "fbyte2"), ("rd 2 01", "scr_read"),
                                 ("reg 2 01 00", "scr_clr"), ("rd 2 14", "fcr0_read"),
                                 ("reg 2 14 00", "fcr0_clr"), ("reg 2 01 80", "upcl"), ("rd 2 01", "scr_after")]
        tags, _ = self.run_events(ev)
        self.assertEqual(tags["fbyte1"], "00")
        self.assertEqual(int(tags["ssr"], 16) & 0x04, 0x04)              # RDRF: one character held
        self.assertEqual(tags["fbyte2"], "01")
        self.assertEqual(int(tags["scr_read"], 16) & 0x03, 0x03)         # TXE and RXE set
        self.assertEqual(tags["scr_clr"], "ok")
        self.assertEqual(tags["fcr0_clr"], "ok")
        self.assertEqual(tags["upcl"], "ok")
        self.assertEqual(tags["scr_after"], "00")                        # UPCL is a write-only trigger

    def test_mfs2_single_wire_echo_is_the_inverse_of_the_sot_bits(self):
        # single wire [I]: SIN samples the wire, which the inverting SOT driver holds at the inverse of the byte shifted
        # out; with no character shifting the wire is at the pull level (high) [A]
        ev = self.csio_open() + ["tdr 2 a5", "start 2", ("sin2 200 0 0", "echo"), ("sin2 0 0 0", "idle")]
        tags, _ = self.run_events(ev)
        self.assertEqual(tags["echo"], "5a")
        self.assertEqual(tags["idle"], "ff")

    def test_mfs2_released_pins_drive_the_wire_from_p49_through_the_inverting_driver(self):
        # PFR4.9 = 0, DDR4.9 = 1, PDOR4.9 = 0: P49 drives the wire through the inverting driver, so the wire is ~0 = high
        # and SIN2 (P48, DDR4.8 = 0: the peripheral input stays valid, MP Table 2-2 p.492 footnote *1) reads ~out & pull.
        # With pull low the line reads 0x00. With DDR4.8 = 1 (a GPIO output) SIN2 reads the pin's own output level
        # ("(FB)" in MP Table 2-2): PDOR4.8 = 0 -> 0x00, PDOR4.8 = 1 -> 0xFF, whatever the wire does.
        ev = ["init", "wirecfg single hi", ("sin2 0 300 0", "fb_low"), ("sin2 0 300 100", "fb_high"),
              "wirecfg single lo", ("sin2 0 200 0", "connected")]
        tags, _ = self.run_events(ev)
        self.assertEqual(tags["connected"], "00")
        self.assertEqual(tags["fb_low"], "00")
        self.assertEqual(tags["fb_high"], "ff")


if __name__ == "__main__":
    unittest.main()
