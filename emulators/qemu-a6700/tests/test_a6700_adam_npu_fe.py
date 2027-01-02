"""plan BJ: the Adam NPU command front end (INTID 94 source) accepts only buffers without compute work.

No QEMU, camera or firmware image. The ``test-block-begin/end: adam-npu-fe`` block (and ``adam-range``) in
sony-a6700-cp.c is compiled with the host C compiler and driven from stdin. The register page and the GIC line are not
covered. Skipped when no C compiler is found.
"""

import re
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "hw/arm/sony-a6700-cp.c"


def block(src: str, name: str) -> str:
    start = src.index(f"/* test-block-begin: {name} */")
    return src[start:src.index(f"/* test-block-end: {name} */")]


def define(src: str, name: str) -> str:
    return re.search(rf"^#define {name}\s+\S+", src, re.M).group(0)


HARNESS = r"""
#include <stdint.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define le32_to_cpu(x) (x)
#define cpu_to_le32(x) (x)
@DEFINES@
static uint8_t mem[0x10000];            /* Adam SRAM from 0x0FE00000 */
static bool cp_adam_npu_fetch(uint32_t addr, void *buf, unsigned len)
{
    if (addr < CP_ADAM_FE_BASE || addr - CP_ADAM_FE_BASE + len > sizeof(mem)) {
        return false;
    }
    memcpy(buf, mem + (addr - CP_ADAM_FE_BASE), len);
    return true;
}
@RANGE@
@FE@
int main(void)
{
    char cmd[16];
    uint32_t pending = 0, a, v;

    while (scanf("%15s", cmd) == 1) {
        if (!strcmp(cmd, "w")) {                         /* w offset word: a word of the buffer */
            scanf("%x %x", &a, &v);
            memcpy(mem + a, &v, 4);
        } else if (!strcmp(cmd, "run")) {                /* run address: the buffer is submitted */
            scanf("%x", &a);
            cp_adam_npu_fe_apply(a, &pending);
            printf("%x\n", pending);
        } else if (!strcmp(cmd, "ack")) {                /* read of +0x010 */
            printf("%x\n", cp_adam_npu_ack(&pending));
        }
        fflush(stdout);
    }
    return 0;
}
"""

BASE = 0x0FE00000
LOAD = 0x08010000      # LOAD_STATE, count 1
END = 0x10000000
LINK = 0x40000000


def buf(words, off=0):
    """Commands writing the words at the offset into the buffer."""
    return [f"w {off + 4 * i:x} {w:x}" for i, w in enumerate(words)]


# the driver's submit appends this to a buffer without an event (fn 0xFE3AE9C), then END
EVENT = [LOAD | 0xE01, 0x44, END, 0]


@unittest.skipUnless(shutil.which("gcc") or shutil.which("cc"), "no C compiler")
class AdamNpuFe(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory()
        d = Path(cls.tmp.name)
        src = SRC.read_text(encoding="utf-8")
        defines = "\n".join(define(src, n) for n in ("CP_ADAM_FE_BASE", "CP_ADAM_FE_SIZE", "CP_ADAM_DDR_BASE"))
        text = (HARNESS.replace("@DEFINES@", defines).replace("@RANGE@", block(src, "adam-range"))
                .replace("@FE@", block(src, "adam-npu-fe")))
        (d / "h.c").write_text(text, encoding="utf-8")
        cls.exe = d / "h"
        cc = shutil.which("gcc") or shutil.which("cc")
        subprocess.run([cc, "-O1", "-Wall", "-Werror=implicit-function-declaration", "-o", str(cls.exe),
                        str(d / "h.c")], check=True, capture_output=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def run_cmds(self, cmds):
        res = subprocess.run([str(self.exe)], input="\n".join(cmds) + "\n", capture_output=True, text=True,
                             check=True)
        return res.stdout.splitlines()

    def test_the_init_buffer_raises_its_event_and_a_read_clears_it(self):
        # the network init buffer (5 loads), then the driver's event and END
        init = [LOAD | 0x28A, 0x11, LOAD | 0xE13, 2, LOAD | 0xE4E, 0, LOAD | 0xE4F, 0, LOAD | 0xE50, 0x100000]
        out = self.run_cmds(buf(init + EVENT) + [f"run {BASE:x}", "ack", "ack"])
        self.assertEqual(out, ["10", "10", "0"])

    def test_a_link_to_another_accepted_buffer_is_followed(self):
        cmds = buf([LINK | 2, BASE + 0x100], 0) + buf(EVENT, 0x100) + [f"run {BASE:x}"]
        self.assertEqual(self.run_cmds(cmds), ["10"])

    def test_compute_kicks_raise_nothing(self):
        for state in (0x248, 0x428, 0x429, 0x42E):
            cmds = buf([LOAD | state, 1] + EVENT) + [f"run {BASE:x}"]
            self.assertEqual(self.run_cmds(cmds), ["0"], hex(state))

    def test_a_state_outside_the_init_set_raises_nothing(self):
        cmds = buf([LOAD | 0xE4C, 0x2140] + EVENT) + [f"run {BASE:x}"]
        self.assertEqual(self.run_cmds(cmds), ["0"])

    def test_an_unknown_opcode_raises_nothing_even_after_an_event(self):
        cmds = buf(EVENT[:2] + [0x28000000, 0] + EVENT) + [f"run {BASE:x}"]    # opcode 5 follows the event
        self.assertEqual(self.run_cmds(cmds), ["0"])

    def test_addresses_outside_adam_memory_or_misaligned_raise_nothing(self):
        out = self.run_cmds(buf(EVENT) + [f"run {0x30000000:x}", f"run {BASE + 4:x}"])
        self.assertEqual(out, ["0", "0"])
        out = self.run_cmds(buf([LINK | 2, 0x30000000] + EVENT, 0) + [f"run {BASE:x}"])   # LINK target outside
        self.assertEqual(out, ["0"])
        out = self.run_cmds(buf([LINK | 2, BASE + 0x104], 0) + buf(EVENT, 0x100) + [f"run {BASE:x}"])
        self.assertEqual(out, ["0"])

    def test_a_link_loop_ends_at_the_cap_without_an_event(self):
        cmds = buf([LOAD | 0xE01, 0x44, LINK | 2, BASE]) + [f"run {BASE:x}"]
        self.assertEqual(self.run_cmds(cmds), ["0"])


if __name__ == "__main__":
    unittest.main()
