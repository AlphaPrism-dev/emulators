"""plan Z.2 (model X7..X12): the I2C devices on the Darwin MFS3 master: the PMBus rail controllers (0x60, 0x68), the
BQ25703A charger (0x6B), the CCG HPI (0x08) and its P06 interrupt.

No QEMU, camera or firmware image. The block between ``test-block-begin/end: darwin-fm3-core`` in
``hw/arm/sony-a6700-darwin.c`` is compiled with the host C compiler against stub hooks and driven from stdin. Each case
runs the transfers the Darwin driver makes through the real MFS3 I2C master (the register sequence of
test_a6700_darwin_mfs, the repeated START and the dummy-byte receive) and checks the bytes the device returns. The clock,
the battery value and the P06 pin are stubs. Skipped when no C compiler is found.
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
/* the glue hooks: the clock is set by the harness, the battery is 0xB00, the P06 level is recorded */
static int64_t t_now;
static unsigned t_p06 = 1;
static int64_t dw_clock_ns(void) { return t_now; }
static unsigned dw_board_adc12(unsigned unit, unsigned ch) { (void)unit; (void)ch; return 0xB00; }
static void dw_pin_set(unsigned port, unsigned pin, unsigned level)
{
    if (port == 0 && pin == 6) {
        t_p06 = level;
    }
}
@BODY@
static DwMfs mfs[DW_MFS_CH];

/* the glue's device registration, without the board: the five Z.2 devices and the 0x6B charger on the bus */
static void setup_devices(void)
{
    memset(mfs, 0, sizeof(mfs));
    for (unsigned ch = 0; ch < DW_MFS_CH; ch++) {
        mfs_reset(&mfs[ch]);
        mfs[ch].csio.fm3 = true;
    }
    memset(dw_i2c_logged, 0, sizeof(dw_i2c_logged));
    dw_i2c_nslots = 0;
    dw_i2c_register(0x60, &dw_pm_ops, true);
    dw_i2c_register(0x68, &dw_pm_ops, true);
    dw_i2c_register(0x6B, &dw_0x6b_ops, true);
    dw_i2c_register(0x08, &dw_ccg_ops, true);
    dw_i2c_register(0x40, &dw_pwrmon_ops, true);
    dw_pm_reset();
    dw_bq_reset_all();
    dw_ccg_reset();
    dw_pwr_reset();
    t_now = 0;
}

int main(void)
{
    char cmd[32];

    while (scanf("%31s", cmd) == 1) {
        unsigned ch = 0, off = 0, val = 0;
        long long clk;
        bool rx, tx, empty;

        if (!strcmp(cmd, "init")) {
            setup_devices();
            printf("ok\n");
        } else if (!strcmp(cmd, "reg")) {
            scanf("%u %x %x", &ch, &off, &val);
            printf("%s\n", mfs_write_reg(&mfs[ch].csio, &mfs[ch].x, off, (uint8_t)val) ? "ok" : "refuse");
        } else if (!strcmp(cmd, "tdr")) {
            scanf("%u %x", &ch, &val);
            printf("%s\n", csio_tdr_write(&mfs[ch].csio, (uint8_t)val) ? "ok" : "full");
        } else if (!strcmp(cmd, "rdr")) {
            uint8_t v;

            scanf("%u", &ch);
            v = csio_rdr_read(&mfs[ch].csio, &empty);
            printf("%02x %u\n", v, (unsigned)empty);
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
        } else if (!strcmp(cmd, "rmw")) {
            /* the driver's read-modify-write of one register: reg = (reg & and) | or */
            unsigned and_m = 0, or_m = 0;

            scanf("%u %x %x %x", &ch, &off, &and_m, &or_m);
            mfs_write_reg(&mfs[ch].csio, &mfs[ch].x, off, (uint8_t)((mfs_read_reg(&mfs[ch].csio, off) & and_m) | or_m));
            printf("ok\n");
        } else if (!strcmp(cmd, "pump")) {
            /* the glue's character timer: bytes start and end until the bus waits for an INT */
            unsigned n = 0;

            scanf("%u", &ch);
            while (mfs_tx_start(&mfs[ch])) {
                mfs_char_end(&mfs[ch], ch, 0xFF);
                n++;
            }
            printf("%u\n", n);
        } else if (!strcmp(cmd, "clk")) {
            scanf("%lld", &clk);
            t_now = clk;
            printf("ok\n");
        } else if (!strcmp(cmd, "p06")) {
            printf("%u\n", t_p06);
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


def crc8(data) -> int:
    """the PMBus PEC expected for a frame: CRC-8, poly 0x07, init 0 (the expectation, computed independently)"""
    crc = 0
    for b in data:
        crc ^= b
        for _ in range(8):
            crc = ((crc << 1) ^ 0x07) & 0xFF if crc & 0x80 else (crc << 1) & 0xFF
    return crc


def i2c_setup(ch=3):
    """the 0xC0C2 init (facts section 0): SMR I2C, ISMK 0, BGR, IBCR ACKE, ISBA 0, ISMK 0xFF (interface enabled [CM p.269])"""
    return ["init", f"reg {ch} 00 80", f"reg {ch} 11 00", f"reg {ch} 0c 63", f"reg {ch} 0d 00", f"reg {ch} 01 20",
            f"reg {ch} 10 00", f"reg {ch} 11 ff"]


def start_queue(ch=3):
    """the 0xBE92 start before its TDR loop: SSR 0, IBCR &= ~0x50 and |= 0x20, FCR0/FCR1 flush, FBYTE1/2 0, FCR0 = 3"""
    return [f"reg {ch} 05 00", f"rmw {ch} 01 af 00", f"rmw {ch} 01 ff 20", f"reg {ch} 14 00", f"reg {ch} 15 00",
            f"reg {ch} 14 0c", f"reg {ch} 18 00", f"reg {ch} 19 00", f"reg {ch} 14 03"]


def write_tx(data, ch=3):
    """the driver's queued write: [addr<<1, bytes...] are queued, START, the bus runs them to the INT of the empty send
    FIFO (no clear between bytes), then the completion STOP (IBCR = (IBCR & ~0xA0) | 0x08)"""
    ev = start_queue(ch) + [f"tdr {ch} {b:02x}" for b in data]
    ev += [f"rmw {ch} 01 ff 84", f"pump {ch}", f"rmw {ch} 01 5f 08"]
    return ev


def read_tx(tag, wdata, n, ch=3):
    """the 0xBFDE and 0xBF32 flow: the address and register bytes, the INT after the last one, then FBYTE2 = n, FCR0 |= 3,
    [addr<<1|1, 0xFF x n], IBCR |= 0xC4 (repeated START); the reply bytes are read as tag0..tagN-1, then FCR0 &= ~3 and STOP"""
    hdr = wdata[0] | 1
    ev = start_queue(ch) + [f"tdr {ch} {b:02x}" for b in wdata]
    ev += [f"rmw {ch} 01 ff 84", f"pump {ch}"]
    ev += [f"reg {ch} 19 {n:02x}", f"rmw {ch} 14 ff 03", f"tdr {ch} {hdr:02x}"] + [f"tdr {ch} ff"] * n
    ev += [f"rmw {ch} 01 ff c4", f"pump {ch}"]
    ev += [(f"rdr {ch}", f"{tag}{i}") for i in range(n)]
    ev += [f"rmw {ch} 14 fc 00", f"rmw {ch} 01 5f 08"]
    return ev


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class DarwinI2cDevices(unittest.TestCase):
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
    def byte(line):
        return int(line.split()[0], 16)

    # --- (a) PMBus rail controllers: PEC and STORE/RESTORE_DEFAULT_ALL -------------------------------------------

    def test_pmbus_status_word_read_carries_the_correct_pec_through_the_master(self):
        # [C0, 79], a repeated START, then [STATUS_WORD lo, hi, PEC] with the PEC over C0 79 C1 lo hi
        tags, _ = self.run_events(i2c_setup() + read_tx("sw", [0xC0, 0x79], 3))
        self.assertEqual(self.byte(tags["sw0"]), 0x00)                  # healthy rails: 0x0000 [A]
        self.assertEqual(self.byte(tags["sw1"]), 0x00)
        self.assertEqual(self.byte(tags["sw2"]), crc8([0xC0, 0x79, 0xC1, 0x00, 0x00]))

    def test_pmbus_store_and_restore_default_all_copy_the_nvm_image(self):
        def value_read(tag):
            return read_tx(tag, [0xC0, 0x21], 3)

        ev = i2c_setup()
        ev += write_tx([0xC0, 0x00, 0x01, crc8([0xC0, 0x00, 0x01])])                # PAGE 1
        ev += value_read("power")                                                    # the NVM image at power-on
        ev += write_tx([0xC0, 0x21, 0x34, 0x12, crc8([0xC0, 0x21, 0x34, 0x12])])   # VOUT_COMMAND 0x1234
        ev += write_tx([0xC0, 0x11, crc8([0xC0, 0x11])])                            # STORE_DEFAULT_ALL
        ev += write_tx([0xC0, 0x21, 0x78, 0x56, crc8([0xC0, 0x21, 0x78, 0x56])])   # VOUT_COMMAND 0x5678
        ev += write_tx([0xC0, 0x12, crc8([0xC0, 0x12])])                            # RESTORE_DEFAULT_ALL
        ev += value_read("restored")
        tags, _ = self.run_events(ev)
        # power-on: the programmed image of 0x60 page 1 (VOUT_COMMAND 0x013B [I]), with its own PEC
        self.assertEqual((self.byte(tags["power0"]), self.byte(tags["power1"])), (0x3B, 0x01))
        self.assertEqual(self.byte(tags["power2"]), crc8([0xC0, 0x21, 0xC1, 0x3B, 0x01]))
        # RESTORE brings back the value STORE put in the NVM, not the 0x5678 written after it
        self.assertEqual((self.byte(tags["restored0"]), self.byte(tags["restored1"])), (0x34, 0x12))
        self.assertEqual(self.byte(tags["restored2"]), crc8([0xC0, 0x21, 0xC1, 0x34, 0x12]))

    # --- (b) BQ25703A charger: 16-bit register with a mask and the ADC_START self-clear -----------------------

    def test_bq25703a_16bit_write_is_masked_and_read_back_low_byte_first(self):
        # ChargeCurrent (0x02) keeps 7 bits at bit 6 [O, Tables 23-24]: a write of FFFF reads back 1FC0
        tags, _ = self.run_events(i2c_setup() + write_tx([0xD6, 0x02, 0xFF, 0xFF]) + read_tx("cc", [0xD6, 0x02], 2))
        self.assertEqual(self.byte(tags["cc0"]), 0xC0)                  # low byte: bits 7..6 only
        self.assertEqual(self.byte(tags["cc1"]), 0x1F)                  # high byte: bits 12..8

    def test_bq25703a_adc_start_self_clears_after_the_conversion_time(self):
        # ADCOption: EN_ADC_VBAT in 0x3A, ADC_START and FULLSCALE in 0x3B; the one-shot takes 10 ms [O, Table 17]
        ev = i2c_setup() + write_tx([0xD6, 0x3A, 0x01, 0x60])
        ev += read_tx("busy", [0xD6, 0x3B], 1)                          # at once: still converting
        ev += [("clk 10000000", "clk")]
        ev += read_tx("done", [0xD6, 0x3B], 1)                          # 10 ms later: ADC_START has cleared
        ev += read_tx("vbat", [0xD6, 0x2C], 1)                          # VBAT of 0xB00 [A]: code 83 (64 mV from 2.88 V)
        tags, _ = self.run_events(ev)
        self.assertEqual(self.byte(tags["busy0"]) & 0x40, 0x40)
        self.assertEqual(self.byte(tags["done0"]) & 0x40, 0x00)
        self.assertEqual(self.byte(tags["vbat0"]), 83)

    # --- (c) CCG HPI: RESET_COMPLETE, P06 low, the W1C clear and P06 high --------------------------------------

    def test_ccg_reset_complete_drives_p06_low_until_intr_is_cleared(self):
        # HPI address 16 bits, low byte first: INTR 0x0006, RESPONSE 0x007E [O, cy_hpi_defines_default.h]
        ev = i2c_setup() + [("p06", "p06_reset")]
        ev += read_tx("intr", [0x10, 0x06, 0x00], 1) + read_tx("resp", [0x10, 0x7E, 0x00], 2)
        ev += [("p06", "p06_pending")]
        ev += write_tx([0x10, 0x06, 0x00, 0x01])                        # write-1-to-clear of INTR bit 0
        ev += [("p06", "p06_clear")] + read_tx("intr2", [0x10, 0x06, 0x00], 1)
        tags, _ = self.run_events(ev)
        self.assertEqual(tags["p06_reset"], "0")                        # INTR pending: P06 low
        self.assertEqual(self.byte(tags["intr0"]), 0x01)                # the device event bit
        self.assertEqual((self.byte(tags["resp0"]), self.byte(tags["resp1"])), (0x80, 0x00))   # RESET_COMPLETE
        self.assertEqual(tags["p06_pending"], "0")
        self.assertEqual(tags["p06_clear"], "1")                        # cleared: P06 high
        self.assertEqual(self.byte(tags["intr20"]), 0x00)


if __name__ == "__main__":
    unittest.main()
