"""window_trace record streams (PO.0): the plugins build without warnings, and insn= splits instructions by CPU state.

Build test: needs a QEMU 11.1.4 source tree with include/plugins/qemu-plugin.h (A6700_QEMU_TREE); skipped without
it. The record sizes and field offsets of insn.bin, insn64.bin and insnm.bin are compile-time _Static_assert checks
in window_trace.c, so a clean build is the layout test.

Run tests (A6700_QEMU_TESTS=1, A6700_QEMU_TREE, A6700_QEMU_AARCH64 = a qemu-system-aarch64 with the AArch32 view of
patch_gdb_aa32_view.py, A6700_TEST_WORKDIR = a directory on the workspace volume for outputs; A6700_QEMU_ARM = a
qemu-system-arm for the M-profile test). They run hand-encoded synthetic programs (generic instruction encodings,
no firmware) for a few seconds each, so they are off by default.
"""
import os
import shutil
import struct
import subprocess
import time
import unittest
from pathlib import Path

E = Path(__file__).resolve().parents[1]     # emulators/qemu-a6700
BUILD_PLUGIN = E / "build_plugin.sh"


def env_path(name):
    v = os.environ.get(name)
    return Path(v) if v else None


def plugin_tree():
    tree = env_path("A6700_QEMU_TREE")
    if tree and (tree / "include" / "plugins" / "qemu-plugin.h").is_file():
        return tree
    return None


def build(tree, name, out):
    res = subprocess.run(["bash", str(BUILD_PLUGIN), str(tree), name, str(out)], capture_output=True, text=True)
    return res


def _w32(*words):
    return b"".join(struct.pack("<I", w) for w in words)


# A64: movz x0,#5; movz x1,#7; add x2,x0,x1; b .
A64_PROGRAM = _w32(0xD28000A0, 0xD28000E1, 0x8B010002, 0x14000000)

# A64 at the load address 0x40080000 sets SPSR_EL1 = 0x10 (AArch32 EL0) and ELR_EL1 = 0x40080100, then eret;
# AArch32 code at +0x100: mov r0,#3; mov r1,#4; add r2,r0,r1; b .
MIXED_PROGRAM = bytearray(0x200)
_mixed_a64 = _w32(0xD2802001,    # movz x1,#0x100
                  0xF2A80101,    # movk x1,#0x4008,lsl #16
                  0xD2800200,    # movz x0,#0x10
                  0xD5184000,    # msr spsr_el1,x0
                  0xD5184021,    # msr elr_el1,x1
                  0xD69F03E0)    # eret
MIXED_PROGRAM[0:len(_mixed_a64)] = _mixed_a64
_mixed_a32 = _w32(0xE3A00003, 0xE3A01004, 0xE0802001, 0xEAFFFFFE)
MIXED_PROGRAM[0x100:0x100 + len(_mixed_a32)] = _mixed_a32
MIXED_PROGRAM = bytes(MIXED_PROGRAM)

# M-profile (Thumb-2): vector table (SP, reset handler with the Thumb bit), then movs r0,#5; movs r1,#7;
# adds r2,r0,r1; movw r3,#0x1234 (32-bit); b .
THUMB_PROGRAM = (struct.pack("<II", 0x20008000, 0x00000009) +
                 struct.pack("<HHHHHH", 0x2005, 0x2107, 0x1842, 0xF241, 0x2334, 0xE7FE))

A64_BASE = 0x40080000       # virt -kernel load address


def read_stream(path):
    """(kind, version, record size, count, records) of a window_trace table or stream."""
    d = Path(path).read_bytes()
    magic, kind, ver, recsz, count = struct.unpack("<8s8sIIQ", d[:32])
    assert magic == b"A6700TR1", path
    body = d[32:]
    n = len(body) // recsz
    return kind.rstrip(b"\0").decode(), ver, recsz, count, [body[i * recsz:(i + 1) * recsz] for i in range(n)]


def run_qemu(argv, wait=3.0):
    """Run QEMU, let it execute for WAIT seconds, then quit from the monitor (the plugin writes its tables on exit)."""
    p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    time.sleep(wait)
    out, _ = p.communicate(b"quit\n", timeout=120)
    return p.returncode, out.decode(errors="replace")


class BuildTests(unittest.TestCase):
    """The plugins compile with the repository's warning flags and no new warnings."""

    def setUp(self):
        self.tree = plugin_tree()
        if self.tree is None:
            self.skipTest("set A6700_QEMU_TREE to a QEMU 11.1.4 tree (include/plugins/qemu-plugin.h)")
        self.out = env_path("A6700_TEST_WORKDIR")
        if self.out is None:
            self.skipTest("set A6700_TEST_WORKDIR to a directory on the workspace volume for the plugin build")

    def test_window_trace_builds_without_warnings(self):
        res = build(self.tree, "window_trace", self.out / "plugins")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stderr, "")

    def test_pc_gate_trace_builds_without_warnings(self):
        res = build(self.tree, "pc_gate_trace", self.out / "plugins")
        self.assertEqual(res.returncode, 0, res.stderr)
        self.assertEqual(res.stderr, "")


@unittest.skipUnless(os.environ.get("A6700_QEMU_TESTS") == "1", "real-QEMU tests: set A6700_QEMU_TESTS=1")
class RunTests(unittest.TestCase):
    """Synthetic programs under QEMU with window_trace (and pc_gate_trace) attached."""

    def setUp(self):
        self.tree = plugin_tree()
        self.qemu = env_path("A6700_QEMU_AARCH64")
        self.work = env_path("A6700_TEST_WORKDIR")
        if self.tree is None or self.qemu is None or self.work is None:
            self.skipTest("needs A6700_QEMU_TREE, A6700_QEMU_AARCH64 and A6700_TEST_WORKDIR")
        self.plugins = self.work / "plugins"
        for name in ("window_trace", "pc_gate_trace"):
            res = build(self.tree, name, self.plugins)
            self.assertEqual(res.returncode, 0, res.stderr)
        self.run_dir = self.work / "runs" / self.id().rsplit(".", 1)[-1]
        shutil.rmtree(self.run_dir, ignore_errors=True)      # a fresh run directory per test
        self.run_dir.mkdir(parents=True)
        self.synth = self.work / "synth"
        self.synth.mkdir(parents=True, exist_ok=True)

    def program(self, name, data):
        p = self.synth / name
        p.write_bytes(data)
        return p

    def aarch64_argv(self, kernel, plugin_args, extra=()):
        lib = self.plugins / "libwindow_trace.dylib"
        if not lib.is_file():
            lib = self.plugins / "libwindow_trace.so"
        return ([str(self.qemu), "-M", "virt", "-cpu", "cortex-a53", "-m", "128", "-nic", "none", "-display", "none",
                 "-serial", "null", "-monitor", "stdio", *extra, "-kernel", str(kernel),
                 "-plugin", f"{lib},out={self.run_dir},{plugin_args}"])

    def test_cp_mixed_run_splits_streams_by_cpu_state(self):
        kernel = self.program("mixed.bin", MIXED_PROGRAM)
        rc, out = run_qemu(self.aarch64_argv(kernel, "side=cp,insn=40080000-40090000,insn_cap=10"))
        self.assertEqual(rc, 0, out)
        kind, ver, recsz, count, a64 = read_stream(self.run_dir / "insn64.bin")
        self.assertEqual((kind, ver, recsz), ("insn64", 2, 288))
        self.assertEqual(count, len(a64))
        pcs64 = [struct.unpack("<Q", r[8:16])[0] for r in a64]
        self.assertEqual(pcs64, [A64_BASE + 4 * i for i in range(6)])
        for r in a64:
            self.assertEqual((struct.unpack("<I", r[272:276])[0] >> 2) & 3, 1)     # pstate EL1
        kind, ver, recsz, count, a32 = read_stream(self.run_dir / "insn.bin")
        self.assertEqual((kind, ver, recsz), ("insn", 2, 288))
        self.assertEqual(count, len(a32))
        self.assertEqual([struct.unpack("<Q", r[0:8])[0] for r in a32],
                         [A64_BASE + 0x100 + 4 * i for i in range(4)])
        self.assertEqual(struct.unpack("<I", a32[0][88:92])[0] & 0x1F, 0x10)    # cpsr mode: user (AArch32 EL0)
        kind, ver, recsz, count, m = read_stream(self.run_dir / "insnm.bin")
        self.assertEqual((kind, ver, recsz, count), ("insnm", 2, 84, 0))
        self.assertIn('"reg_views": {"aa32": true, "a64": true, "m": false}', (self.run_dir / "meta.json").read_text())

    def test_aarch64_side_ap_run_writes_insn64(self):
        kernel = self.program("a64.bin", A64_PROGRAM)
        rc, out = run_qemu(self.aarch64_argv(kernel, "side=ap,insn=40080000-40090000,insn_cap=4"))
        self.assertEqual(rc, 0, out)
        kind, ver, recsz, count, recs = read_stream(self.run_dir / "insn64.bin")
        self.assertEqual((kind, recsz, count), ("insn64", 288, 4))
        self.assertEqual(struct.unpack("<Q", recs[2][8:16])[0], A64_BASE + 8)
        self.assertEqual(struct.unpack("<Q", recs[2][16:24])[0], 5)              # x0 before the add
        self.assertEqual(struct.unpack("<Q", recs[2][24:32])[0], 7)              # x1 before the add
        self.assertEqual(read_stream(self.run_dir / "insn.bin")[3], 0)

    def test_dump_streams_txt_lists_record_sizes(self):
        kernel = self.program("mixed.bin", MIXED_PROGRAM)
        rc, out = run_qemu(self.aarch64_argv(kernel, "side=cp,insn=40080000-40090000,insn_cap=10,dump_every=1",
                                             extra=("-icount", "shift=1")), wait=3.0)
        self.assertEqual(rc, 0, out)
        dumps = sorted((self.run_dir / "dumps").glob("e*"))
        if not dumps:
            self.skipTest("no periodic dump: the QEMU binary has no icount slice (a6700 icount patch)")
        lines = (dumps[-1] / "streams.txt").read_text().split("\n")
        self.assertIn("size insn64 288", lines)
        self.assertIn("size insnm 84", lines)
        self.assertIn("size insn 288", lines)
        counts = {ln.split(" ")[0]: ln.split(" ")[1] for ln in lines if ln and not ln.startswith("size ")}
        self.assertIn("insn64", counts)
        self.assertIn("insnm", counts)

    def test_m_profile_run_and_pc_gate_names(self):
        arm = env_path("A6700_QEMU_ARM")
        if arm is None:
            self.skipTest("set A6700_QEMU_ARM to a qemu-system-arm for the M-profile test")
        kernel = self.program("thumb.bin", THUMB_PROGRAM)
        gates = self.run_dir / "gates.txt"
        gates.write_text("gate_b abs 12 regs=r2,lr\n")
        lib = self.plugins / "libwindow_trace.dylib"
        if not lib.is_file():
            lib = self.plugins / "libwindow_trace.so"
        gate_lib = self.plugins / "libpc_gate_trace.dylib"
        if not gate_lib.is_file():
            gate_lib = self.plugins / "libpc_gate_trace.so"
        argv = [str(arm), "-M", "mps2-an385", "-nic", "none", "-display", "none", "-serial", "null",
                "-monitor", "stdio", "-kernel", str(kernel),
                "-plugin", f"{lib},out={self.run_dir},side=darwin,insn=0-100000,insn_cap=5",
                "-plugin", f"{gate_lib},gates={gates},out={self.run_dir}/gates.log"]
        rc, out = run_qemu(argv)
        self.assertEqual(rc, 0, out)
        kind, ver, recsz, count, recs = read_stream(self.run_dir / "insnm.bin")
        self.assertEqual((kind, recsz, count), ("insnm", 84, 5))
        self.assertEqual([struct.unpack("<I", r[68:72])[0] for r in recs], [0x8, 0xA, 0xC, 0xE, 0x12])
        self.assertEqual([r[80] for r in recs], [2, 2, 2, 4, 2])                 # instruction sizes
        self.assertEqual(struct.unpack("<I", recs[4][8 + 4 * 3:8 + 4 * 4])[0], 0x1234)   # r3 after movw
        self.assertEqual(struct.unpack("<H", recs[4][82:84])[0], 1)              # flags: every read ok
        gate_log = (self.run_dir / "gates.log").read_text()
        self.assertIn("REGS name=gate_b hit=1 r2=0xc lr=0xffffffff", gate_log)


if __name__ == "__main__":
    unittest.main()
