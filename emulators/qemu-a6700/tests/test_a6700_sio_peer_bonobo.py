"""E9873 cp-sio-peer-bonobo: the reply rule of ``cp_siop_exchange`` (sony-a6700-cp.c).

No QEMU, camera, USB or SD. The function text is cut out of the source, compiled with the host C
compiler against tiny stubs and driven with synthetic Bonobo download frames. The rule under test is
the one the CP parser 0xA50490 needs: the reply to a trailer frame carries the 16-bit word sum
(even byte << 8, odd byte) of all data frames received in EARLIER transfers; a header clears it; the
0x0D reply byte 3 is cmd << 4; unparsable frames are left to the idle fill.
Skipped when no C compiler is found.
"""

import random
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

SRC = (Path(__file__).resolve().parents[1] / "hw/arm/sony-a6700-cp.c").read_text(encoding="utf-8")

HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define error_printf(...) ((void)0)
typedef struct Notifier { int unused; } Notifier;
%(body)s
int main(void)
{
    CpSioPeer p;
    uint8_t w[256];
    unsigned len, i, ok;
    memset(&p, 0, sizeof(p));
    /* stdin: one frame per line "len hexbytes"; stdout: "ok len hexreply" */
    while (scanf("%%u", &len) == 1) {
        for (i = 0; i < len; i++) {
            unsigned v;
            if (scanf("%%02x", &v) != 1) return 2;
            w[i] = v;
        }
        ok = cp_siop_exchange(&p, w, len, 0x00);
        printf("%%u %%u ", ok, len);
        for (i = 0; i < len; i++) printf("%%02x", w[i]);
        printf("\n");
    }
    printf("frames %%u %%u %%u %%u sum %%04x\n", p.frames[0], p.frames[1], p.frames[2], p.frames[3], p.sum & 0xFFFF);
    return 0;
}
"""


def _function_text() -> str:
    start = SRC.index("#define CP_SIOP_CH")
    end = SRC.index("static void cp_siop_exit(")
    return SRC[start:end]


def _words_sum(data: bytes) -> int:
    return sum((b << 8) if i % 2 == 0 else b for i, b in enumerate(data)) & 0xFFFF


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class SioPeerBonobo(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        (d / "h.c").write_text(HARNESS % {"body": _function_text()}, encoding="utf-8")
        cls.exe = d / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-Wall", "-o", str(cls.exe), str(d / "h.c")], check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_frames(self, frames):
        text = "".join("%d %s\n" % (len(f), f.hex(" ")) for f in frames)
        out = subprocess.run([str(self.exe)], input=text, capture_output=True, text=True, check=True).stdout
        lines = out.strip().splitlines()
        res = []
        for ln in lines[:-1]:
            ok, ln_len, hx = ln.split()
            res.append((int(ok), bytes.fromhex(hx)))
        return res, lines[-1]

    def test_download_block_sum_and_lag(self):
        rnd = random.Random(9873)
        data = bytes(rnd.randrange(256) for _ in range(16 * 248 + 128))
        frames = [bytes([0x39, 0x0E, 0, 0, 0, 0, 0x36, 1])] * 2
        for k in range(17):
            chunk = data[k * 248:k * 248 + (248 if k < 16 else 128)]
            n = len(chunk) // 4
            frames.append(bytes([0x39, 0x0F, 0x54, 0, n >> 8, n & 0xFF]) + chunk + b"\x00\x00")
        frames += [bytes([0x39, 0x0D, 0, 0, 0, 0, 0x36, 2])] * 3
        res, tail = self.run_frames(frames)
        self.assertTrue(all(ok for ok, _ in res))
        total = _words_sum(data)
        for i, (_, rx) in enumerate(res):
            w = rx[4] << 8 | rx[5]
            self.assertEqual(rx[3] & 0x0F, 0)                      # no NAK nibble
            if i <= 2:                                             # headers, and the first data frame's reply
                self.assertEqual(w, 0)                             # (excludes its own data: full-duplex lag)
            if i >= 2 + 17:                                        # all three trailers: full block sum
                self.assertEqual(w, total)
        self.assertEqual(res[-2][1][4] << 8 | res[-2][1][5], total)  # reply to packet A7EC+3 (the one compared)
        self.assertIn("frames 2 17 3 0 sum %04x" % total, tail)

    def test_header_restarts_the_sum(self):
        hdr = bytes([0x39, 0x0E, 0, 0, 0, 0, 0x36, 1])
        dat = bytes([0x39, 0x0F, 0, 0, 0, 1, 0x12, 0x34, 0x56, 0x78, 0, 0])
        trl = bytes([0x39, 0x0D, 0, 0, 0, 0, 0x36, 2])
        res, _ = self.run_frames([hdr, dat, trl, hdr, trl])
        self.assertEqual(res[2][1][4] << 8 | res[2][1][5], _words_sum(dat[6:10]))
        self.assertEqual(res[4][1][4] << 8 | res[4][1][5], 0)

    def test_command_ack_and_unparsable_frames(self):
        cmd = bytes([0x39, 0x0D, 0, 0x04, 0x10, 0, 0x26, 0x06])
        res, tail = self.run_frames([cmd, b"\x00" * 8, bytes([0x39, 0x0F, 0, 0, 0xFF, 0xFF, 0, 0, 0, 0])])
        self.assertEqual(res[0][1][3], 0x40)                       # 0xA50922: (rx3 ^ cmd << 4) & 0x7F == 0
        self.assertEqual(res[1][0], 0)                             # not a frame: caller keeps the idle fill
        self.assertEqual(res[2][0], 0)                             # data count longer than the block
        self.assertIn("frames 0 0 1 2", tail)

    def test_status_reply_passes_the_cp_check(self):
        tx = bytes([0x39, 0x07, 0x07, 0x03, 0x4C, 0, 0xFF, 0]) + bytes(32)
        tx8 = bytes([0x39, 0x08, 0x08, 0x01]) + bytes(36)
        res, _ = self.run_frames([tx, tx8])
        for (ok, rx), kind in zip(res, (7, 8)):                    # 0xA8BFBA, 0xA8C31C: byte 2
            self.assertTrue(ok)
            half = [rx[i] | rx[i + 1] << 8 for i in range(0, 40, 2)]
            self.assertEqual(rx[2], kind)
            ck = half[19]
            for h in half[1:19 - rx[3]]:                           # halfwords 1 .. 18 - byte 3
                ck ^= h
            self.assertEqual(ck, 0x0F0F)
            self.assertEqual(half[2:5], [0, 0, 0])                 # carriage centred


if __name__ == "__main__":
    unittest.main()
