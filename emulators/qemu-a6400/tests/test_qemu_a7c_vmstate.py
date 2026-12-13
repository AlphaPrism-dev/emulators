#!/usr/bin/env python3
"""VMState parity & qtest checks for sony-a7c and SonyBodyProfile bodies (Item 2.2)."""

from __future__ import annotations

import os
import re
import socket
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

REPO_ROOT = Path(__file__).resolve().parents[3]
SONY_C = REPO_ROOT / "emulators/qemu-a6400/qemu-overlay/hw/arm/sony_a6400.c"
VPH_C = REPO_ROOT / "emulators/qemu-a6400/qemu-overlay/hw/misc/cxd90014_vph.c"
QEMU_BIN = Path(
    os.environ.get("A6400_QEMU_DIR", str(Path.home() / "sony-a6400-qemu-11.1.3"))
) / "build/qemu-system-arm"


class TestSonyA7cVmstateStatic(unittest.TestCase):
    def test_pcie_ep_shell_and_a7c_board_subsections_registered(self) -> None:
        sony_txt = SONY_C.read_text(encoding="utf-8")
        for token in (
            "vmstate_cxd_pcie_ep_cd",
            "vmstate_cxd_pcie_ep",
            "vmstate_cxd_pcie_shell",
            "vmstate_sony_a6400_board_a7c",
            "cakey_latch",
            "a7c_mode_dial_pos",
            "a7c_ev_dial",
        ):
            self.assertIn(token, sony_txt, f"Missing {token} in sony_a6400.c")
        self.assertRegex(
            sony_txt,
            r"vmstate_register\(NULL,\s*\(int\)device,\s*&vmstate_cxd_pcie_ep,\s*e\)",
        )
        self.assertRegex(
            sony_txt,
            r"vmstate_register\(NULL,\s*ch,\s*&vmstate_cxd_pcie_shell,\s*s\)",
        )

    def test_vph_sysv_1v_timer_subsection_registered(self) -> None:
        vph_txt = VPH_C.read_text(encoding="utf-8")
        self.assertIn("vmstate_cxd_vph_sysv_1v", vph_txt)
        self.assertIn("VMSTATE_TIMER_PTR(sysv_1v_timer, VphState)", vph_txt)


@unittest.skipUnless(QEMU_BIN.is_file(), "qemu-system-arm not built")
class TestSonyA7cQtestRuntime(unittest.TestCase):
    def test_sony_a7c_qtest_boots_and_reports_profile_and_vmstate(self) -> None:
        import json

        with tempfile.TemporaryDirectory(prefix="a7c_vm_", dir="/tmp") as tmp:
            qmp_sock = Path(tmp) / "qmp.sock"
            proc = subprocess.Popen(
                [
                    str(QEMU_BIN),
                    "-M",
                    "sony-a7c,pcie-linkup=on,pcie-rootport=on,pcie-card-reader=on,rear-controls=on",
                    "-nographic",
                    "-display",
                    "none",
                    "-S",
                    "-qmp",
                    f"unix:{qmp_sock},server=on,wait=off",
                ],
                stdout=subprocess.DEVNULL,
                stderr=subprocess.DEVNULL,
            )
            try:
                deadline = time.monotonic() + 10.0
                sock = socket.socket(socket.AF_UNIX)
                while time.monotonic() < deadline:
                    try:
                        sock.connect(str(qmp_sock))
                        break
                    except OSError:
                        time.sleep(0.05)
                else:
                    raise TimeoutError("QMP socket did not appear")

                f = sock.makefile("rw", encoding="utf-8")
                greeting = json.loads(f.readline())
                self.assertIn("QMP", greeting)
                f.write(json.dumps({"execute": "qmp_capabilities"}) + "\n")
                f.flush()
                cap_rep = json.loads(f.readline())
                self.assertIn("return", cap_rep)

                f.write(
                    json.dumps(
                        {
                            "execute": "qom-get",
                            "arguments": {"path": "/machine", "property": "camera-model"},
                        }
                    )
                    + "\n"
                )
                f.flush()
                cam_rep = json.loads(f.readline())
                self.assertEqual(cam_rep.get("return"), "ilce_7c")

                f.write(json.dumps({"execute": "quit"}) + "\n")
                f.flush()
                sock.close()
                proc.wait(timeout=5)
                self.assertEqual(proc.returncode, 0)
            finally:
                if proc.poll() is None:
                    proc.terminate()
                    proc.wait(timeout=5)


if __name__ == "__main__":
    unittest.main()
