"""Qtests for the optional ILCE-6400 BOOTED port and grouped result delivery."""

import os
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
import test_qemu_imola_cold_channel as cold
from test_qemu_imola_codec_limits import IMOLA, QEMU
from test_qemu_opengate_camcore_imola import Qtest

BOOT = 0x81221310
ACK = 0x80000000
RESULT = 0x20000000
STATUS = IMOLA + 0x4208
MASKED = IMOLA + 0x4200
BOOT_PORT = IMOLA + 0x4104
TABLE = cold.BASE + 0xC0


class Mailbox(cold.Mailbox):
    def __init__(self, q, firmware_boot):
        self.firmware_boot = firmware_boot
        q.writel(TABLE + 0x14, 0x01004004)
        super().__init__(q)

    def boot(self):
        self.q.writel(IMOLA + 0x80, 0)
        self.q.cmd("clock_step 500000")
        port = BOOT_PORT if self.firmware_boot else IMOLA + 0x4030
        if self.q.readl(port) != (BOOT if self.firmware_boot else ACK):
            raise ValueError("unexpected boot route")
        self.q.writel(port, 0)

    def stop(self, group, serial):
        # Distinguish every queued result by the command's sequence byte.
        return self.send(0x21, {4: group | ((serial & 0xFF) << 8)}, group=group)


@unittest.skipUnless(QEMU.is_file(), f"missing {QEMU}")
class ResultMailboxTests(unittest.TestCase):
    def setUp(self):
        self.directory = Path(self.enterContext(tempfile.TemporaryDirectory()))
        self.number = 0

    def device(self, boot="on", batch="on", *, channel=False, extra=()):
        self.number += 1
        args = ["-M", cold.MACHINE, "-smp", "1", "-qtest-log", os.devnull]
        if channel:
            for prop in ("codec-limits", "gop-fidelity", "movie-restart", "cold-channel"):
                args.extend(["-global", f"cxd90045-imola.{prop}=on"])
        for name, value in (("boot-mailbox", boot), ("result-batching", batch)):
            if value is not None:
                args.extend(["-global", f"cxd90045-imola.{name}={value}"])
        q = Qtest([*args, *extra], self.directory / f"case-{self.number}.log")
        self.addCleanup(q.close)
        return q

    def notice(self, q, group, index):
        port = IMOLA + 0x4030 + group * 4
        self.assertEqual(q.readl(port), RESULT | index)
        self.assertTrue(q.readl(STATUS) & (0x10 << group))
        q.writel(port, 0)
        self.assertFalse(q.readl(STATUS) & (0x10 << group))

    def test_existing_boot_and_ack_policy_stay_available(self):
        for mode in (None, "off"):
            with self.subTest(mode=mode):
                q = self.device(mode, mode)
                bus = Mailbox(q, False)
                self.assertEqual(q.readl(BOOT_PORT), 0)
                bus.stop(0, 7)
                bus.stop(0, 8)
                q.cmd("clock_step 200000")
                self.assertEqual(q.readl(IMOLA + 0x4030), RESULT)
                self.assertEqual(q.readl(STATUS), 0)
                self.assertEqual(q.read(cold.RES + 64, 64), bytes(64))
                q.writel(IMOLA + 0x4010, 1)
                q.cmd("clock_step 100000")
                self.assertEqual(q.readl(IMOLA + 0x4030), RESULT | 1)

    def test_version_word_waits_for_the_system_clear(self):
        q = self.device(batch="off")
        q.writel(IMOLA + 0x4204, 0xF0)
        q.writel(IMOLA + 0x80, 0)
        q.cmd("clock_step 499999")
        self.assertEqual(q.readl(STATUS), 0)
        q.cmd("clock_step 1")
        self.assertEqual((q.readl(STATUS), q.readl(MASKED)), (0x100, 0))
        q.writel(IMOLA + 0x4204, 0x1F0)
        self.assertEqual(q.readl(IMOLA + 0x4030), 0)
        q.writel(IMOLA + 0x4030, 0)
        self.assertEqual((q.readl(BOOT_PORT), q.readl(MASKED)), (BOOT, 0x100))
        q.writel(BOOT_PORT, 1)
        self.assertEqual(q.readl(BOOT_PORT), BOOT)
        q.writel(BOOT_PORT, 0)
        self.assertEqual((q.readl(BOOT_PORT), q.readl(STATUS)), (0, 0))
        q.writel(IMOLA + 0x80, 0)
        q.cmd("clock_step 1000000")
        self.assertEqual(q.readl(STATUS), 0)

    def test_reset_cancels_boot_and_restores_the_first_position(self):
        q = self.device()
        q.writel(IMOLA + 0x80, 0)
        q.cmd("clock_step 400000")
        q.writel(IMOLA + 0x80, 1)
        q.cmd("clock_step 500000")
        self.assertEqual((q.readl(STATUS), q.readl(BOOT_PORT)), (0, 0))
        bus = Mailbox(q, True)
        bus.stop(0, 3)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 0)
        bus.stop(0, 4)
        q.writel(IMOLA + 0x80, 1)
        q.cmd("clock_step 200000")
        bus.boot()
        bus.stop(0, 5)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 0)
        self.assertEqual(q.read(cold.RES + 8, 1), b"\x05")

    def test_independent_lanes_require_the_announced_ack(self):
        q = self.device(boot="off")
        bus = Mailbox(q, False)
        for group in (0, 1):
            for serial in range(3):
                self.assertEqual(bus.stop(group, serial), 0x10000)
        q.cmd("clock_step 200000")
        self.assertEqual(q.readl(STATUS), 0x30)
        q.writel(IMOLA + 0x4010, ACK)  # guest has not cleared index zero
        self.notice(q, 0, 0)
        self.notice(q, 1, 0)
        for wrong in (0, 1, ACK | 2, ACK | 256):
            q.writel(IMOLA + 0x4010, wrong)
            self.assertEqual(q.readl(STATUS), 0)
        for group in (1, 0):
            q.writel(IMOLA + 0x4010 + 4 * group, ACK)
            self.assertEqual(q.readl(STATUS), 0x10 << group)
            self.notice(q, group, 2)
            q.writel(IMOLA + 0x4010 + 4 * group, ACK | 2)
            self.assertEqual(q.readl(STATUS), 0)
            for i in range(3):
                record = q.read(cold.RES + 0x4040 * group + 64 * i, 64)
                self.assertEqual(record, bytes((group, group, 3)) + bytes(5) + bytes([i]) + bytes(55))

    def test_two_deferred_laps_keep_the_last_announced_position(self):
        q = self.device()
        bus = Mailbox(q, True)
        for first in (0, 151):
            for i in range(first, first + 151):
                self.assertEqual(bus.stop(1, i), 0x10000)
                if i % 32 == 31:
                    q.cmd("clock_step 200000")
            q.cmd("clock_step 200000")
            self.notice(q, 1, first)
            q.writel(IMOLA + 0x4014, ACK | first)
            end = (first + 150) & 255
            self.notice(q, 1, end)
            for i in range(first, first + 151):
                self.assertEqual(q.read(cold.RES + 0x4040 + 64 * (i & 255) + 8, 1), bytes([i & 255]))
            q.writel(IMOLA + 0x4014, ACK | end)
            self.assertEqual(q.readl(STATUS), 0)
        self.assertEqual(end, 45)

    def test_full_ring_keeps_one_empty_slot_until_ack(self):
        q = self.device()
        bus = Mailbox(q, True)
        q.write(cold.RES + 255 * 64, b"\x5a" * 64)
        for i in range(256):
            self.assertEqual(bus.stop(0, i), 0x10000)
            if i % 32 == 31:
                q.cmd("clock_step 200000")
        self.assertEqual(q.read(cold.RES + 255 * 64, 64), b"\x5a" * 64)
        self.notice(q, 0, 0)
        q.writel(IMOLA + 0x4010, ACK)
        self.notice(q, 0, 254)
        q.cmd("clock_step 100000")
        self.assertEqual(q.read(cold.RES + 255 * 64 + 8, 1), b"\xff")
        self.assertEqual(q.readl(STATUS), 0)
        q.writel(IMOLA + 0x4010, ACK | 254)
        self.notice(q, 0, 255)
        q.writel(IMOLA + 0x4010, ACK | 255)
        self.assertEqual(q.readl(STATUS), 0)

    def test_bad_layout_and_queue_pressure_leave_result_memory_intact(self):
        q = self.device()
        bus = Mailbox(q, True)
        q.write(cold.RES, b"\xa5" * 64)
        for offset, incorrect in (
            (20, 0x01004003),
            (20, 0x00804004),
            (24, cold.CMD + 64),
            (28, cold.RES + 64),
            (56, 0),
        ):
            with self.subTest(offset=offset):
                address = TABLE + offset
                saved = q.readl(address)
                q.writel(address, incorrect)
                self.assertEqual(bus.stop(0, 0), 0)
                q.cmd("clock_step 200000")
                self.assertEqual(q.readl(STATUS), 0)
                self.assertEqual(q.read(cold.RES, 64), b"\xa5" * 64)
                q.writel(address, saved)
        for i in range(64):
            self.assertEqual(bus.stop(0, i), 0x10000)
        self.assertEqual(bus.stop(0, 99), 0)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 0)
        q.writel(IMOLA + 0x4010, ACK)
        self.notice(q, 0, 63)
        self.assertEqual(q.read(cold.RES + 63 * 64 + 8, 1), b"\x3f")
        self.assertEqual(q.read(cold.RES + 64 * 64, 64), bytes(64))

    def terminal_picture(self):
        q = self.device(channel=True)
        bus = Mailbox(q, True)
        self.assertEqual(bus.send(0x0D, cold.INIT), 0x10000)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 0)
        q.writel(IMOLA + 0x4010, ACK)
        self.assertEqual(bus.send(0x0F, cold.CREATE), ACK)
        q.write(cold.OPA, cold.STOCK_W1)
        q.write(cold.OPA + 1024, cold.STOCK_W2)
        self.assertEqual(bus.send(0x1E, {8: 0x08000200, 12: cold.OPA, 16: cold.OPA + 1024}), 0x10000)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 1)
        q.writel(IMOLA + 0x4010, ACK | 1)
        self.assertEqual(bus.picture(0, final=True), 0x10000)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 2)
        self.assertEqual([q.read(cold.RES + n * 64 + 2, 1)[0] for n in range(5)], [14, 0, 1, 2, 3])
        for op in (0x23, 0x10, 0x11):
            self.assertEqual(bus.send(op), 0x10000)
        q.writel(IMOLA + 0x4010, ACK | 2)
        self.notice(q, 0, 4)
        return bus

    def test_cold_channel_terminal_picture_cannot_restart_before_last_ack(self):
        q = self.terminal_picture().q
        q.writel(IMOLA + 0x1004, 0)
        self.assertEqual(q.readl(IMOLA + 0x80), 0)
        q.writel(IMOLA + 0x4010, ACK | 4)
        self.assertEqual(q.readl(IMOLA + 0x80), 0)
        self.assertEqual(q.readl(STATUS), 0)

    def test_last_ack_allows_a_guest_restart_without_stale_positions(self):
        bus = self.terminal_picture()
        q = bus.q
        q.writel(IMOLA + 0x4010, ACK | 4)
        q.writel(IMOLA + 0x1004, 0)
        self.assertEqual(q.readl(IMOLA + 0x80), 1)
        self.assertEqual((q.readl(STATUS), q.readl(BOOT_PORT)), (0, 0))
        bus.boot()
        self.assertEqual(bus.send(0x0D, cold.INIT), 0x10000)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 0)
        q.writel(IMOLA + 0x4010, ACK)
        self.assertEqual(bus.send(0x0F, cold.CREATE), ACK)

    def test_vmstate_retains_boot_timer_and_unread_results(self):
        image = cold.QEMU.with_name("qemu-img")
        if not image.is_file():
            self.skipTest("build qemu-img for VMState tests")
        disk = self.directory / "results.qcow2"
        subprocess.run([str(image), "create", "-q", "-f", "qcow2", str(disk), "1M"], check=True, timeout=15)

        def machine(name):
            sock = self.directory / name
            guest = self.device(
                extra=[
                    "-qmp",
                    f"unix:{sock},server=on,wait=off",
                    "-drive",
                    f"if=none,id=case,file={disk},format=qcow2",
                ]
            )
            monitor = cold.Qmp(sock, guest.proc)
            self.addCleanup(monitor.close)
            return guest, monitor

        q, client = machine("source")
        q.writel(IMOLA + 0x80, 0)
        q.cmd("clock_step 200000")
        self.assertEqual(cold.hmp_cmd(client, "savevm before").strip(), "")
        q.writel(IMOLA + 0x80, 1)
        bus = Mailbox(q, True)
        bus.stop(0, 4)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 0)
        bus.stop(0, 5)
        bus.stop(0, 6)
        q.cmd("clock_step 200000")
        self.assertEqual(cold.hmp_cmd(client, "savevm unread").strip(), "")
        q.writel(IMOLA + 0x4010, ACK)
        self.notice(q, 0, 2)
        q.writel(IMOLA + 0x4010, ACK | 2)
        # Qtest time is process-local. A fresh process can check the
        # absolute deadline even after the source clock has advanced.
        client.close()
        q.close()
        q, client = machine("destination")
        bus.q = q
        self.assertEqual(cold.hmp_cmd(client, "loadvm before").strip(), "")
        q.cmd("clock_set 499999")
        self.assertEqual(q.readl(STATUS), 0)
        q.cmd("clock_step 1")
        self.assertEqual((q.readl(BOOT_PORT), q.readl(STATUS)), (BOOT, 0x100))
        self.assertEqual(cold.hmp_cmd(client, "loadvm unread").strip(), "")
        self.assertEqual((q.readl(BOOT_PORT), q.readl(STATUS)), (0, 0))
        q.writel(IMOLA + 0x4010, ACK | 2)
        self.assertEqual(q.readl(STATUS), 0)
        q.writel(IMOLA + 0x4010, ACK)
        self.notice(q, 0, 2)
        self.assertEqual(q.read(cold.RES + 128 + 8, 1), b"\x06")
        q.writel(IMOLA + 0x4010, ACK | 2)
        bus.stop(0, 7)
        q.cmd("clock_step 200000")
        self.notice(q, 0, 3)

    def test_unrelated_machine_clock_is_not_enough(self):
        for name in ("boot-mailbox", "result-batching"):
            args = [
                str(QEMU),
                "-M",
                "sony-a6400,movie-codec-hle=on",
                "-global",
                f"cxd90045-imola.{name}=on",
                "-display",
                "none",
                "-accel",
                "qtest",
                "-nodefaults",
            ]
            res = subprocess.run(args, check=False, capture_output=True, timeout=10)
            self.assertNotEqual(res.returncode, 0)
            self.assertIn(b"need the ILCE-6400 movie-60p-clock", res.stderr)


if __name__ == "__main__":
    unittest.main()
