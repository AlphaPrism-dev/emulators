#!/usr/bin/env python3
"""Open Gate IMX284 P2S + FE / CAMOUT_V contract tests.

Covers the upgraded contracts in:
  - emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90045_cam.c
  - emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90045_fe.c

Checks:
  1. Static source & VMStateDescription compatibility:
     - cxd90045_cam.c preserves vmstate_cxd90045_campig v1 wire format and
       computes sgc1_hmax, sgc1_vmax, sgc1_frame_ns from +0x220 in post_load.
     - cxd90045_fe.c preserves vmstate_cxd90045_fe v1 wire format via an
       opt-in subsection (fe_sensor_timing_needed) that stays false by default.
     - IMX284 P2S tracking covers reg 0x0000, reg 0x0001 (0x40 vs 0x41),
       Y_START (0x000A/B), Y_SIZE (0x000C/D), and (HMAX, VMAX) timing.
     - CAMOUT_V check enforces FE max V <= 3445 when reg 0x0001 == 0x41,
       allows >= 4000 lines when reg 0x0001 == 0x40 and Y_SIZE >= 4000,
       and logs/blocks on Lost CAMOUT_V for line-count or period mismatch.
  2. WSL2 C compilation check (-Wall -Werror) against the QEMU build tree
     /home/administrator/sony-a6400-qemu-11.1.3 when available.
  3. Live qtest checks when qemu-system-arm in A6400_QEMU_DIR includes the
     upgraded cxd90045-fe properties.

Run from the repository root:
  python -m unittest emulators/qemu-a6400/tests/test_qemu_opengate_sensor_fe.py -q
"""

import os
import re
import select
import shutil
import struct
import subprocess
import time
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
CAM_C = REPO_ROOT / "emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90045_cam.c"
FE_C = REPO_ROOT / "emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90045_fe.c"
WSL_QEMU_DIR = "/home/administrator/sony-a6400-qemu-11.1.3"
QEMU_BIN = Path(
    os.environ.get("A6400_QEMU_DIR", str(Path.home() / "sony-a6400-qemu-11.1.3"))
) / "build/qemu-system-arm"

P2S1_BASE = 0xFC088000
SGC1_BASE = 0xF3120000
FE_IMG_INTC_BASE = 0xFC0A0000


def _build_p2s_imx284_packet(writes):
    """Encode (reg, val) pairs into P2S1 32-bit payload words (0x81 sync)."""
    raw = bytearray()
    for reg, val in writes:
        raw.extend([0x81, 0x04, 0x81, (reg >> 8) & 0xFF, reg & 0xFF, val & 0xFF])
    raw.append(0x00)
    return list(raw)


def _fe_camout_v_model(reg0001, y_size, fe_v_lines, fe_hmax=0, fe_vmax=0,
                       sgc1_hmax=0, sgc1_vmax=0):
    """Reference model matching cxd90045_fe.c fe_check_camout_v()."""
    if reg0001 is not None and fe_v_lines > 0:
        if reg0001 == 0x41 and fe_v_lines > 3445:
            return False, "16:9 window FE max V > 3445"
        if reg0001 == 0x40 and fe_v_lines > 3445:
            if y_size is None or y_size < 4000 or fe_v_lines > y_size:
                return False, "full-gate 3:2 Y_SIZE < FE V"
    if fe_hmax > 0 and fe_vmax > 0 and sgc1_hmax > 0 and sgc1_vmax > 0:
        fe_ns = (fe_hmax * fe_vmax * 1_000_000_000 + 35_999_999) // 36_000_000
        sgc_ns = (sgc1_hmax * sgc1_vmax * 1_000_000_000 + 35_999_999) // 36_000_000
        if abs(fe_ns - sgc_ns) > fe_ns // 100:
            return False, "frame-period mismatch"
    return True, "ok"


def _wsl_path(p: Path) -> str:
    s = str(p.resolve())
    if len(s) >= 3 and s[1] == ":":
        drive = s[0].lower()
        rest = s[2:].replace("\\", "/")
        return f"/mnt/{drive}{rest}"
    return s.replace("\\", "/")


def _has_wsl_qemu_tree() -> bool:
    if os.name == "nt":
        if not shutil.which("wsl"):
            return False
        res = subprocess.run(
            ["wsl", "-e", "test", "-d", f"{WSL_QEMU_DIR}/build"],
            capture_output=True,
        )
        return res.returncode == 0
    return Path(f"{WSL_QEMU_DIR}/build").is_dir()


def _qemu_has_fe_props() -> bool:
    if not QEMU_BIN.exists():
        return False
    res = subprocess.run(
        [str(QEMU_BIN), "-M", "sony-a6400", "-device", "cxd90045-fe,help"],
        capture_output=True, text=True,
    )
    return res.returncode == 0 and "fe-v-lines" in res.stdout


class _Qtest:
    def __init__(self, extra):
        self.proc = subprocess.Popen(
            [str(QEMU_BIN), "-M", "sony-a6400,movie-codec-hle=on", *extra,
             "-accel", "qtest", "-display", "none", "-monitor", "none",
             "-serial", "none", "-net", "none", "-d", "guest_errors",
             "-qtest", "stdio"],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE,
            stderr=subprocess.PIPE, bufsize=0,
        )
        self.buf = b""

    def cmd(self, line):
        self.proc.stdin.write(line.encode() + b"\n")
        deadline = time.monotonic() + 30
        while True:
            while b"\n" in self.buf:
                out, self.buf = self.buf.split(b"\n", 1)
                text = out.decode()
                if text.startswith("IRQ"):
                    continue
                if not text.startswith("OK"):
                    raise RuntimeError(f"{line}: {text}")
                return text
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.proc.stdout], [], [], left)[0]:
                raise RuntimeError("qtest timeout: " + line)
            chunk = os.read(self.proc.stdout.fileno(), 1 << 16)
            if not chunk:
                raise RuntimeError(
                    "QEMU exited: " + self.proc.stderr.read().decode(errors="replace")
                )
            self.buf += chunk

    def writel(self, addr, val):
        self.cmd(f"writel {addr:#x} {val:#x}")

    def readl(self, addr):
        return int(self.cmd(f"readl {addr:#x}").split()[1], 16)

    def close(self):
        self.proc.kill()
        self.proc.wait(5)
        stderr = self.proc.stderr.read().decode(errors="replace")
        for f in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
            f.close()
        return stderr


class TestOpenGateSensorFeContracts(unittest.TestCase):
    def test_cam_vmstate_compatibility_preserved(self):
        text = CAM_C.read_text(encoding="utf-8")
        m = re.search(
            r"static const VMStateDescription vmstate_cxd90045_campig = \{(.*?)\n\};",
            text, re.S,
        )
        self.assertIsNotNone(m)
        body = m.group(1)
        self.assertIn(".version_id = 1,", body)
        self.assertIn(".minimum_version_id = 1,", body)
        self.assertIn(".post_load = campig_post_load,", body)
        self.assertNotIn("sgc1_hmax", body)
        self.assertNotIn("sgc1_vmax", body)
        self.assertIn("sgc1_update_timing_cache", text)
        self.assertIn('"sgc1-hmax"', text)
        self.assertIn('"sgc1-vmax"', text)
        self.assertIn('"sgc1-frame-ns"', text)

    def test_fe_vmstate_compatibility_and_subsection(self):
        text = FE_C.read_text(encoding="utf-8")
        m = re.search(
            r"static const VMStateDescription vmstate_cxd90045_fe = \{(.*?)\n\};",
            text, re.S,
        )
        self.assertIsNotNone(m)
        body = m.group(1)
        self.assertIn(".version_id = 1,", body)
        self.assertIn(".minimum_version_id = 1,", body)
        self.assertIn("&vmstate_cxd90045_fe_sensor_timing", body)
        self.assertIn("fe_sensor_timing_needed", text)
        for field in (
            "imx_reg0000", "imx_reg0001", "imx_y_start", "imx_y_size",
            "fe_v_lines", "fe_hmax", "fe_vmax", "lost_camout_v",
        ):
            self.assertIn(field, text)

    def test_fe_camout_v_contract_and_logging(self):
        text = FE_C.read_text(encoding="utf-8")
        self.assertIn("FE_IMX284_WIN16_9_MAX_V 3445u", text)
        self.assertIn("FE_IMX284_FULLGATE_V    4000u", text)
        self.assertIn("Lost CAMOUT_V", text)
        self.assertIn("if (!fe_check_camout_v(s))", text)

    def test_camout_v_line_and_period_boundaries(self):
        # Default / unconfigured always passes
        self.assertEqual(_fe_camout_v_model(None, None, 0)[0], True)
        # Stock col 11 (reg 0x0001 = 0x41): FE max V <= 3445 passes, >= 3453 fails
        self.assertEqual(
            _fe_camout_v_model(0x41, 3396, 3445, 862, 1740, 862, 1740)[0], True
        )
        self.assertEqual(
            _fe_camout_v_model(0x41, 3396, 3453, 862, 1740, 862, 1740)[0], False
        )
        # 6K full-gate 3:2 (reg 0x0001 = 0x40, Y_SIZE = 4020): 4000 & 4016 pass
        self.assertEqual(
            _fe_camout_v_model(0x40, 4020, 4000, 731, 2052, 731, 2052)[0], True
        )
        self.assertEqual(
            _fe_camout_v_model(0x40, 4020, 4016, 731, 2052, 731, 2052)[0], True
        )
        # Full-gate flag with undersized Y_SIZE fails at 4000 lines
        self.assertEqual(
            _fe_camout_v_model(0x40, 3396, 4000, 731, 2052, 731, 2052)[0], False
        )
        # Lockstep 24p vs 25p frame-period mismatch fails
        self.assertEqual(
            _fe_camout_v_model(0x40, 4020, 4000, 731, 2052, 701, 2052)[0], False
        )

    @unittest.skipUnless(_has_wsl_qemu_tree(), "WSL2 QEMU build tree not available")
    def test_wsl2_compile_cam_and_fe(self):
        cam_wsl = _wsl_path(CAM_C)
        fe_wsl = _wsl_path(FE_C)
        cflags = (
            "-m64 -Ilibsystem_arm.a.p -I. -I.. -Itarget/arm -I../target/arm "
            "-Iqapi -Itrace -Iui -Iui/shader -I/usr/include/glib-2.0 "
            "-I/usr/lib/x86_64-linux-gnu/glib-2.0/include -I/usr/include/pixman-1 "
            "-Wall -Werror -std=gnu11 -O2 -D_GNU_SOURCE -D_FILE_OFFSET_BITS=64 "
            "-D_LARGEFILE_SOURCE -fno-strict-aliasing -fno-common -fwrapv "
            "-Wempty-body -Wendif-labels -Wexpansion-to-defined "
            "-Wformat-overflow=2 -Wformat-security -Wformat-y2k "
            "-Wignored-qualifiers -Wimplicit-fallthrough=2 -Winit-self "
            "-Wmissing-format-attribute -Wmissing-prototypes -Wnested-externs "
            "-Wold-style-declaration -Wold-style-definition -Wredundant-decls "
            "-Wshadow=local -Wstrict-prototypes -Wtype-limits -Wundef -Wvla "
            "-Wwrite-strings -Wno-missing-include-dirs -Wno-psabi "
            "-Wno-shift-negative-value "
            f"-isystem {WSL_QEMU_DIR}/linux-headers -isystem linux-headers "
            f"-iquote . -iquote {WSL_QEMU_DIR} -iquote {WSL_QEMU_DIR}/include "
            f"-iquote {WSL_QEMU_DIR}/host/include/x86_64 "
            f"-iquote {WSL_QEMU_DIR}/host/include/generic "
            f"-iquote {WSL_QEMU_DIR}/tcg/x86_64 "
            "-pthread -fPIE -D_REENTRANT -DCPU_DEFS_H -DCOMPILING_SYSTEM_VS_USER "
            "-DCONFIG_SOFTMMU"
        )
        cmd = (
            f"cd '{WSL_QEMU_DIR}/build' && "
            f"cc {cflags} -c '{cam_wsl}' -o /tmp/test_cxd90045_cam.o && "
            f"cc {cflags} -c '{fe_wsl}' -o /tmp/test_cxd90045_fe.o"
        )
        if os.name == "nt":
            res = subprocess.run(
                ["wsl", "-e", "bash", "-lc", cmd],
                capture_output=True, text=True,
            )
        else:
            res = subprocess.run(
                ["bash", "-lc", cmd], capture_output=True, text=True,
            )
        self.assertEqual(
            res.returncode, 0,
            f"WSL2 compile failed:\nstdout={res.stdout}\nstderr={res.stderr}",
        )

    @unittest.skipUnless(_qemu_has_fe_props(), "qemu-system-arm lacks upgraded cxd90045-fe")
    def test_qtest_camout_v_modes(self):
        def run_scenario(extra, p2s_writes, hmax, vmax):
            q = _Qtest(extra)
            try:
                words = _build_p2s_imx284_packet(p2s_writes)
                for i, w in enumerate(words):
                    q.writel(P2S1_BASE + 0x340 + 4 * i, w)
                q.writel(P2S1_BASE + 0xF08, 1)
                q.cmd("clock_step 1000000")
                q.writel(SGC1_BASE + 0x220, ((vmax - 1) << 16) | (hmax - 1))
                q.writel(FE_IMG_INTC_BASE + 0x18, 0x1)
                q.cmd("clock_step 10000000")
                st = q.readl(FE_IMG_INTC_BASE + 0x10)
            finally:
                stderr = q.close()
            return st, stderr

        # Stock 4K24p (reg 0x0001=0x41, FE V=3445): fires cleanly
        st, err = run_scenario(
            ["-global", "cxd90045-fe.fe-v-lines=3445",
             "-global", "cxd90045-fe.fe-hmax=862",
             "-global", "cxd90045-fe.fe-vmax=1740"],
            [(0x0000, 0x0C), (0x0001, 0x41), (0x000A, 0x56), (0x000B, 0x01),
             (0x000C, 0x44), (0x000D, 0x0D)],
            862, 1740,
        )
        self.assertEqual(st, 0x1)
        self.assertNotIn("Lost CAMOUT_V", err)

        # Stock 4K24p with FE V=3453: stalls with Lost CAMOUT_V
        st, err = run_scenario(
            ["-global", "cxd90045-fe.fe-v-lines=3453",
             "-global", "cxd90045-fe.fe-hmax=862",
             "-global", "cxd90045-fe.fe-vmax=1740"],
            [(0x0000, 0x0C), (0x0001, 0x41), (0x000A, 0x56), (0x000B, 0x01),
             (0x000C, 0x44), (0x000D, 0x0D)],
            862, 1740,
        )
        self.assertEqual(st, 0x0)
        self.assertIn("Lost CAMOUT_V", err)

        # 6K Full-Gate 24p (reg 0x0001=0x40, Y_SIZE=4020, FE V=4000): fires cleanly
        st, err = run_scenario(
            ["-global", "cxd90045-fe.fe-v-lines=4000",
             "-global", "cxd90045-fe.fe-hmax=731",
             "-global", "cxd90045-fe.fe-vmax=2052"],
            [(0x0000, 0x0C), (0x0001, 0x40), (0x000A, 0x1E), (0x000B, 0x00),
             (0x000C, 0xB4), (0x000D, 0x0F)],
            731, 2052,
        )
        self.assertEqual(st, 0x1)
        self.assertNotIn("Lost CAMOUT_V", err)


if __name__ == "__main__":
    unittest.main()
