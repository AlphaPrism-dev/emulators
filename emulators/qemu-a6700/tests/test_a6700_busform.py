"""Focused test of the AP <-> CP PCIe bus address forms, header `a6700-busform.h` (plan AO, G4/G11/G12), no QEMU.

The C header is compiled with the host C compiler and run on a table of bus addresses; the table is the expected
outcome of every row of the forms (AP -> CP: seg 8, seg 5, seg 0xB, seg 0 and 4, the refused high words; CP -> AP:
seg 8 and seg 4), including the whole-range refusals at each limit.  The python side holds data only.  Skips
without a C compiler.
"""

import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
HEADER_DIR = QEMU_A6700 / "hw/misc"

HARNESS = r"""
#include <stdio.h>
#include "a6700-busform.h"
int main(void)
{
    char op[4];
    unsigned cls, flag;
    unsigned long long bus, len;

    while (scanf("%3s %u %u %llx %llx", op, &cls, &flag, &bus, &len) == 5) {
        if (op[0] == 'c') {
            uint32_t cp = 0;

            if (a6700_busform_to_cp(cls, flag, bus, len, &cp)) {
                printf("ok %x\n", (unsigned)cp);
            } else {
                printf("no\n");
            }
        } else {
            uint64_t ap = 0;

            if (a6700_busform_to_ap(flag, bus, len, &ap)) {
                printf("ok %llx\n", (unsigned long long)ap);
            } else {
                printf("no\n");
            }
        }
    }
    return 0;
}
"""

GPL, DW, OB = 0, 1, 2

# (name, class, cp_map, bus, len, expected: CP PA or None)
TO_CP = [
    # seg 8: offset < 2 GiB, CP PA = offset
    ("loader DMA dst", GPL, 1, 0x804000000, 0x159FD9, 0x04000000),
    ("Icdt dst", GPL, 1, 0x83A793000, 0x1000, 0x3A793000),
    ("seg 8 DW", DW, 1, 0x81B87D500, 0x1D2300, 0x1B87D500),
    ("seg 8 OB", OB, 1, 0x800107F10, 4, 0x00107F10),
    ("seg 8 ends at 2 GiB", GPL, 1, 0x87FFFF000, 0x1000, 0x7FFFF000),
    ("seg 8 crosses 2 GiB", GPL, 1, 0x87FFFF000, 0x1001, None),
    ("seg 8 at 2 GiB", GPL, 1, 0x880000000, 4, None),
    ("seg 8 crosses 2 GiB DW", DW, 1, 0x87FFFFFF0, 0x20, None),
    ("seg 8 crosses 2 GiB OB", OB, 1, 0x87FFFFFFE, 4, None),
    ("seg 8 without cp-map GPL", GPL, 0, 0x804000000, 4, None),
    ("seg 8 without cp-map DW", DW, 0, 0x804000000, 4, None),
    ("seg 8 without cp-map OB", OB, 0, 0x804000000, 4, None),
    # seg 5: offset < 0x7E000000, CP PA = 0x80000000 + offset
    ("seg 5 start", GPL, 1, 0x500000000, 4, 0x80000000),
    ("seg 5 inside", GPL, 1, 0x500001000, 0x1000, 0x80001000),
    ("seg 5 DW", DW, 1, 0x50000A000, 0x800, 0x8000A000),
    ("seg 5 OB", OB, 1, 0x500000010, 4, 0x80000010),
    ("seg 5 ends at 0x7E000000", GPL, 1, 0x57DFFF000, 0x1000, 0xFDFFF000),
    ("seg 5 crosses 0x7E000000", GPL, 1, 0x57DFFF000, 0x1001, None),
    ("seg 5 at 0x7E000000", GPL, 1, 0x57E000000, 4, None),
    ("seg 5 without cp-map", GPL, 0, 0x500000000, 4, None),
    ("seg 5 without cp-map DW", DW, 0, 0x500000000, 4, None),
    # seg 0xB: CP PA = low 32 bits, with or without cp-map, every class
    ("seg B loader image", GPL, 1, 0xBFE049000, 0x1000, 0xFE049000),
    ("seg B mailbox DW", DW, 1, 0xBFE0B0000, 0x10, 0xFE0B0000),
    ("seg B OB", OB, 1, 0xBFE0B0000, 4, 0xFE0B0000),
    ("seg B without cp-map", OB, 0, 0xBFE0B0000, 4, 0xFE0B0000),
    ("seg B ends at 4 GiB", GPL, 1, 0xBFFFFF000, 0x1000, 0xFFFFF000),
    ("seg B crosses 4 GiB", GPL, 1, 0xBFFFFF000, 0x1001, None),
    # seg 0 and seg 4: the GPL slot's peer side only, convention [I]
    ("seg 0 bank-B pull src", GPL, 1, 0x001E1FFC0, 0x14, 0x01E1FFC0),
    ("seg 4 ring page word", GPL, 1, 0x403F82020, 0x20, 0x03F82020),
    ("seg 0 without cp-map", GPL, 0, 0x001E1FFC0, 4, 0x01E1FFC0),
    ("seg 4 without cp-map", GPL, 0, 0x403F82020, 4, 0x03F82020),
    ("seg 4 crosses 4 GiB", GPL, 1, 0x4FFFFFFF0, 0x20, None),
    ("seg 0 crosses 4 GiB", GPL, 1, 0x0FFFFFFF0, 0x20, None),
    ("seg 0 DW", DW, 1, 0x001E1FFC0, 4, None),
    ("seg 4 DW", DW, 1, 0x403F82020, 4, None),
    ("seg 0 OB (OB0 identity, log-only)", OB, 1, 0x0DFFE0000, 4, None),
    ("seg 4 OB", OB, 1, 0x403F82020, 4, None),
    # every other high word is refused for every class
    ("seg 1", GPL, 1, 0x100000000, 4, None),
    ("seg 2", DW, 1, 0x200000000, 4, None),
    ("seg 3", OB, 1, 0x300000000, 4, None),
    ("seg 6", GPL, 1, 0x600000000, 4, None),
    ("seg 7", GPL, 1, 0x700000000, 4, None),
    ("seg 9", DW, 1, 0x900000000, 4, None),
    ("seg A", GPL, 1, 0xA00000000, 4, None),
    ("seg C", GPL, 1, 0xC00000000, 4, None),
    ("seg F", OB, 1, 0xF00000000, 4, None),
    ("seg 0x10", GPL, 1, 0x1000000000, 4, None),
]

# (name, dmac forms, bus, len, expected: AP PA or None)
TO_AP = [
    ("ring peer word", 0, 0x803F80020, 0x20, 0x403F80020),
    ("ring peer word, dmac", 1, 0x803F80020, 0x20, 0x403F80020),
    ("seg 8 crosses 4 GiB", 0, 0x8FFFFFFF0, 0x20, None),
    ("seg 8 ends at 4 GiB", 0, 0x8FFFFF000, 0x1000, 0x4FFFFF000),
    ("request descriptor payload (seg 4), dmac", 1, 0x408A1E000, 0x5E0, 0x408A1E000),
    ("seg 4, link form only", 0, 0x408A1E000, 0x5E0, None),
    ("seg 4 crosses 4 GiB, dmac", 1, 0x4FFFFFFF0, 0x20, None),
    ("seg 0, dmac", 1, 0x001E1FFC0, 4, None),
    ("seg 5, dmac", 1, 0x500000000, 4, None),
    ("seg B, dmac", 1, 0xB00000000, 4, None),
    ("seg 0, link form", 0, 0x000000000, 4, None),
    ("seg 5, link form", 0, 0x500000000, 4, None),
]


@unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
class BusFormTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        src = Path(cls.tmp.name) / "harness.c"
        src.write_text(HARNESS, encoding="utf-8")
        cls.exe = Path(cls.tmp.name) / "harness"
        subprocess.run(["cc", "-std=gnu11", "-Wall", "-Werror", "-I", str(HEADER_DIR), "-o", str(cls.exe), str(src)],
                       check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_rows(self, rows):
        text = "".join(rows)
        done = subprocess.run([str(self.exe)], input=text, capture_output=True, text=True, check=True)
        return done.stdout.splitlines()

    @staticmethod
    def expect(value):
        return "no" if value is None else "ok %x" % value

    def test_ap_to_cp_forms(self):
        rows = ["c %d %d %x %x\n" % (cls, cp_map, bus, length) for _, cls, cp_map, bus, length, _ in TO_CP]
        out = self.run_rows(rows)
        self.assertEqual(len(out), len(TO_CP))
        for (name, _, _, _, _, want), got in zip(TO_CP, out):
            self.assertEqual(got, self.expect(want), name)

    def test_cp_to_ap_forms(self):
        rows = ["a 0 %d %x %x\n" % (dmac, bus, length) for _, dmac, bus, length, _ in TO_AP]
        out = self.run_rows(rows)
        self.assertEqual(len(out), len(TO_AP))
        for (name, _, _, _, want), got in zip(TO_AP, out):
            self.assertEqual(got, self.expect(want), name)


if __name__ == "__main__":
    unittest.main()
