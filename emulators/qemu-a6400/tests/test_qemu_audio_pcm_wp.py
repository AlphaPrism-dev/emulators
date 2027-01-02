#!/usr/bin/env python3
"""CXD90045 PCM write pointer, movie timer and LPCM stop-position tests.

av-cam's AIP driver reads channel 0's write pointer (+0x1014, address of the
last 32-bit word written; the position reply at 0x63d64448 returns WP + 3)
once per video frame and builds 0x1800-byte audio pins from it.  The model
used to move WP in 1920-byte steps every 10 ms of virtual time; the per-frame
increments were then 5760 or 7680 bytes instead of 6400, and in about half of
the movie starts the pin stream stopped for one ring period
(0x10E000 / 192000 B/s = 5.76 s) and the clip was not written.

Checks (no firmware boot; -M sony-a6400,audio-io=on, channel 0 programmed the
way av-cam does it: base, size, init, ctl30 = 0x7c, apply, start):
  Q.start_wp       right after START, WP = base (unchanged contract)
  Q.one_ms         1 ms after START, WP = base + 48 * 4 - 4
  Q.frame_steps    30 frame periods of 1/30 s after the first: every increment
                   is 6400 +- 4 B (the 10 ms model gave 5760 / 7680)
  Q.pcm_written    the word at WP holds PCM (non-zero 440 Hz sine sample)
  Q.wrap           a 4 KiB ring wraps: WP = base + (frames * 4 - 4) % size

MovieClock checks the explicit ILCE-6400 experiment, its default-off
control, audio descriptors and transfer between two local qtest processes.

Run from the repository root:
  A6400_QEMU_DIR=~/sony-a6400-qemu-11.1.3 python3 -m unittest \\
      emulators/qemu-a6400/tests/test_qemu_audio_pcm_wp.py -q
"""
import array
import json
import os
import select
import shutil
import socket
import struct
import subprocess
import tempfile
import time
import unittest
from pathlib import Path

QEMU = Path(os.environ.get("A6400_QEMU_DIR",
                           str(Path.home() / "sony-a6400-qemu-11.1.3"))) / "build/qemu-system-arm"
AIP = 0xF3420000
CH0 = AIP + 0x1000
RING = 0x3E842400          # ring base av-cam uses for movie capture
RING_SIZE = 0x0010E000
FRAME_NS = 1000000000 // 30
SHM, ES, DESCRIPTORS = 0x08000000, 0x08100000, 0x08200000
SA = 0xF35C0000
PERIOD = 60_000_000
CLOCK_ON = "sony-a6400,movie-codec-hle=on,audio-io=on,movie-60p-clock=on"


class Qtest:
    def __init__(self, machine, *extra, pass_fds=()):
        self.proc = subprocess.Popen(
            [str(QEMU), "-M", machine, "-accel", "qtest", "-display", "none",
             "-monitor", "none", "-serial", "none", "-net", "none", "-qtest", "stdio",
             "-qtest-log", os.devnull, *extra],
            stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
            bufsize=0, pass_fds=pass_fds)
        self.buf = b""

    def cmd(self, line):
        self.proc.stdin.write(line.encode() + b"\n")
        deadline = time.monotonic() + 20
        while b"\n" not in self.buf:
            left = deadline - time.monotonic()
            if left <= 0 or not select.select([self.proc.stdout], [], [], left)[0]:
                raise RuntimeError("qtest timeout: " + line)
            chunk = os.read(self.proc.stdout.fileno(), 4096)
            if not chunk:
                raise RuntimeError("QEMU exited: " + self.proc.stderr.read().decode(errors="replace"))
            self.buf += chunk
        reply, self.buf = self.buf.split(b"\n", 1)
        reply = reply.decode()
        if not reply.startswith("OK"):
            raise RuntimeError(line + ": " + reply)
        return reply

    def writel(self, addr, val):
        self.cmd("writel %#x %#x" % (addr, val))

    def readl(self, addr):
        return int(self.cmd("readl %#x" % addr).split()[1], 16)

    def step(self, ns):
        self.cmd("clock_step %d" % ns)

    def start_ch0(self, base, size):
        self.writel(CH0 + 0x00, base)
        self.writel(CH0 + 0x04, size)
        self.writel(CH0 + 0x0C, base)
        self.writel(CH0 + 0x30, 0x7C)
        self.writel(CH0 + 0x2C, 1)
        self.writel(CH0 + 0x38, 1)

    def send(self, *commands, kick=True):
        words = [1, 0, len(commands)]
        for op, *args in commands:
            words.extend([op, (len(args) + 2) * 4, *args])
        data = struct.pack(f"<{len(words)}I", *words)
        self.cmd(f"write {SHM + 0x100:#x} {len(data)} 0x{data.hex()}")
        if kick:
            self.writel(SA + 0x210, SHM)
            self.writel(SA + 0x00C, 2)
            if self.readl(SHM + 0x100):
                raise AssertionError("SA did not consume the command")

    def encoder(self, start=0, first=RING, slots=128):
        self.writel(SHM + 8, ES)
        self.writel(SHM + 16, DESCRIPTORS)
        self.send((1, RING, RING_SIZE), (3, ES, 0x10000), (5, DESCRIPTORS, 32 * slots),
                  (0x41, first, start & 0xFFFFFFFF, start >> 32, 6))

    def wp(self):
        return self.readl(CH0 + 0x14)

    def close(self):
        self.proc.kill()
        self.proc.wait(5)
        for pipe in (self.proc.stdin, self.proc.stdout, self.proc.stderr):
            pipe.close()


class MovieDeadline(unittest.TestCase):
    @unittest.skipUnless(shutil.which("cc"), "C compiler required")
    def test_deadlines_preserve_phase_without_catch_up_bursts(self):
        include = Path(__file__).resolve().parents[1] / "qemu-overlay" / "include"
        with tempfile.TemporaryDirectory() as folder:
            exe = Path(folder) / "deadline"
            program = r"""
#include <assert.h>
#include "hw/misc/cxd90045_movie_clock.h"

int main(void)
{
    const int64_t frame = 33367000, width = 200000, audio = 60000000;
    int64_t vd = frame, au = audio;
    for (int64_t n = 1; n <= 2000; n++) {
        int64_t now = vd + n % 5 * 523000;
        vd = cxd90045_movie_deadline(now, vd, frame, width);
        au = cxd90045_movie_deadline(au + 900000, au, audio, 0);
        assert(vd == (n + 1) * frame);
        assert(au == (n + 1) * audio);
    }
    assert(cxd90045_movie_deadline(70, 0, 60, 0) == 130);
    assert(cxd90045_movie_deadline(70, 75, 60, 0) == 130);
    assert(cxd90045_movie_deadline(70, 10, 60, 0) == 130);
    assert(cxd90045_movie_deadline(70, 11, 60, 0) == 71);
    assert(cxd90045_movie_deadline(70, 12, 60, 2) == 130);
    assert(cxd90045_movie_deadline(70, 13, 60, 2) == 73);
    return 0;
}
"""
            subprocess.run(["cc", "-std=c11", "-Wall", "-Wextra", "-Werror",
                            "-I", str(include), "-x", "c", "-", "-o", str(exe)],
                           input=program, text=True, timeout=30, check=True)
            subprocess.run([str(exe)], timeout=5, check=True)


@unittest.skipUnless(QEMU.is_file(), "built qemu-system-arm not found (set A6400_QEMU_DIR)")
class MovieClock(unittest.TestCase):
    def with_monitor(self, machine, *args):
        # Local descriptor pairs keep QMP and the migration stream off the network.
        sock, other = socket.socketpair()
        self.addCleanup(sock.close)
        sock.settimeout(10)
        with other:
            fd = other.fileno()
            q = Qtest(machine, "-chardev", f"socket,id=qmp,fd={fd}",
                      "-object", "monitor-qmp,id=ctrl,chardev=qmp", *args, pass_fds=(fd,))
        self.addCleanup(q.close)
        file = sock.makefile("rb")
        self.addCleanup(file.close)
        self.assertIn("QMP", json.loads(file.readline()))

        def call(command, descriptor=None, **options):
            payload = json.dumps({"execute": command, "arguments": options}).encode() + b"\n"
            if descriptor is None:
                sock.sendall(payload)
            else:
                rights = (socket.SOL_SOCKET, socket.SCM_RIGHTS, array.array("i", [descriptor]))
                self.assertEqual(sock.sendmsg([payload], [rights]), len(payload))
            while True:
                response = json.loads(file.readline())
                if "event" not in response:
                    self.assertIn("return", response)
                    return response["return"]

        call("qmp_capabilities")
        return q, call

    @unittest.skipUnless(hasattr(socket, "SCM_RIGHTS"), "Unix file descriptor passing required")
    def test_device_global_cannot_enable_the_experiment_on_other_machines(self):
        for machine, active in ((CLOCK_ON, True), ("sony-a6400", False), ("sony-a6400a", False)):
            with self.subTest(machine=machine):
                _, qmp = self.with_monitor(machine, "-global", "cxd90014-sa.movie-60p-clock=on")
                states = {}
                for child in qmp("qom-list", path="/machine/unattached"):
                    if child["type"] == "child<cxd90014-sa>":
                        path = "/machine/unattached/" + child["name"]
                        index = qmp("qom-get", path=path, property="index")
                        states[index] = qmp("qom-get", path=path, property="movie-60p-clock")
                self.assertEqual(states, {0: False, 1: False, 2: False, 3: active})

    @unittest.skipUnless(hasattr(socket, "SCM_RIGHTS"), "Unix file descriptor passing required")
    def test_migration_restores_running_cold_sysv_and_both_delayed_deadlines(self):
        machine = CLOCK_ON + ",sysv-cold=on,dfe-sensor=on"
        src, send = self.with_monitor(machine)
        dst, receive = self.with_monitor(machine, "-incoming", "defer")
        src.writel(0xF3402010, 1)
        src.encoder()
        # Restore just after both first deadlines. An elapsed interval
        # must not reset either subsequent deadline to now + period.
        dst.step(61_000_000)
        rx, tx = socket.socketpair()
        with rx, tx:
            receive("getfd", rx.fileno(), fdname="migration")
            send("getfd", tx.fileno(), fdname="migration")
            receive("migrate-incoming", uri="fd:migration")
            send("migrate", uri="fd:migration")
        deadline = time.monotonic() + 15
        while time.monotonic() < deadline:
            status = send("query-migrate")["status"]
            self.assertNotIn(status, ("failed", "cancelled"))
            if status == "completed" and receive("query-status")["status"] != "inmigrate":
                break
            time.sleep(0.01)
        else:
            self.fail("qtest migration timed out")
        self.assertEqual(dst.readl(0xF3402098), 1)
        self.assertEqual(dst.readl(SHM + 0x30), DESCRIPTORS + 32)
        dst.cmd("clock_set 66733999")
        self.assertEqual(dst.readl(0xF3402098), 1)
        dst.step(1)
        self.assertEqual(dst.readl(0xF3402098), 2)
        dst.cmd("clock_set 119999999")
        self.assertEqual(dst.readl(SHM + 0x30), DESCRIPTORS + 32)
        dst.step(1)
        self.assertEqual(dst.readl(SHM + 0x30), DESCRIPTORS + 64)
        self.assertEqual(dst.readl(0xFC080104), 1)  # DFE received SYSV 1V

    def test_sa_stop_uses_exclusive_64_bit_pcm_position(self):
        # Cross the 32-bit sample boundary and wrap the input ring.
        start = (1 << 32) - 7
        first = RING + RING_SIZE - 4
        q = Qtest(CLOCK_ON)
        try:
            q.writel(first, 0x1234ABCD)
            q.writel(RING, 0x11223344)
            q.writel(RING + (1440 + 528 - 2) * 4, 0x55667788)
            q.encoder(start, first)
            self.assertEqual(q.readl(SHM + 0x204), 0x42)
            q.step(PERIOD - 1)
            self.assertEqual(q.readl(SHM + 0x28), ES)
            q.step(1)
            self.assertEqual(q.readl(SHM + 0x28), ES + 1440 * 4)
            self.assertEqual((q.readl(DESCRIPTORS + 4), q.readl(DESCRIPTORS + 8)), (start, 0))
            self.assertEqual((q.readl(ES), q.readl(ES + 4)), (0x3412CDAB, 0x22114433))
            stop = start + 1440 + 528
            q.send((0x43, stop & 0xFFFFFFFF, stop >> 32))
            q.step(PERIOD)
            self.assertEqual(q.readl(SHM + 0x28), ES + (1440 + 528) * 4)
            self.assertEqual(q.readl(SHM + 0x30), DESCRIPTORS + 64)
            self.assertEqual(q.readl(DESCRIPTORS + 32), 0x80000000)
            self.assertEqual(q.readl(DESCRIPTORS + 36), 1440 - 7)
            self.assertEqual(q.readl(DESCRIPTORS + 40), 1)
            self.assertEqual(q.readl(DESCRIPTORS + 52), 528 * 4)
            self.assertEqual(q.readl(ES + (1440 + 528 - 1) * 4), 0x66558877)
            self.assertEqual(q.readl(SHM + 0x224), 0)
            q.writel(SHM + 16, DESCRIPTORS + 64)
            q.step(PERIOD)
            self.assertEqual(q.readl(SHM + 0x224), 0x44)
            self.assertEqual(q.readl(SHM + 0x30), DESCRIPTORS + 64)
        finally:
            q.close()

    def test_exact_stop_neither_wraps_into_an_unread_slot_nor_times_out_as_drained(self):
        q = Qtest(CLOCK_ON)
        try:
            q.encoder(slots=2)
            q.step(PERIOD)
            q.send((0x43, 1440, 0))
            # A repeated SET_AAUGI_BUFF must not reset WP to the old RP
            # while the original descriptor is still in the queue.
            q.send((5, DESCRIPTORS, 64))
            q.step(PERIOD * 12)
            self.assertEqual(q.readl(SHM + 0x28), ES + 1440 * 4)
            self.assertEqual(q.readl(SHM + 0x30), DESCRIPTORS + 32)
            self.assertEqual(q.readl(DESCRIPTORS + 32 + 20), 0)
            self.assertEqual(q.readl(SHM + 0x224), 0)
            q.writel(SHM + 16, DESCRIPTORS + 32)
            q.step(PERIOD)
            self.assertEqual(q.readl(SHM + 0x224), 0x44)
        finally:
            q.close()

    def test_rejects_late_out_of_ring_and_incomplete_stop(self):
        for stop in ((0x43, 1439, 0), (0x43, 1441 + RING_SIZE // 4, 0), (0x43,)):
            with self.subTest(stop=stop):
                q = Qtest(CLOCK_ON)
                try:
                    q.encoder()
                    q.step(PERIOD)
                    q.send(stop)
                    q.writel(SHM + 16, DESCRIPTORS + 32)
                    q.step(PERIOD * 12)
                    self.assertEqual(q.readl(SHM + 0x28), ES + 1440 * 4)
                    self.assertEqual(q.readl(SHM + 0x30), DESCRIPTORS + 32)
                    self.assertEqual(q.readl(SHM + 0x224), 0)
                finally:
                    q.close()

    def test_polled_restart_owns_a_full_new_period(self):
        q = Qtest(CLOCK_ON)
        try:
            q.encoder()
            q.step(PERIOD)
            q.send((0x23,))
            q.step(PERIOD - 1)
            q.send((0x41, RING, 10000, 0, 6), kick=False)
            q.step(1)
            self.assertEqual(q.readl(SHM + 0x100), 0)
            q.step(PERIOD - 1)
            self.assertEqual(q.readl(SHM + 0x30), DESCRIPTORS + 32)
            q.step(1)
            self.assertEqual(q.readl(SHM + 0x30), DESCRIPTORS + 64)
            self.assertEqual(q.readl(DESCRIPTORS + 36), 10000)
        finally:
            q.close()

    def test_live_dma_keeps_the_latest_unit_until_stop_or_more_input(self):
        for delay in (0, 1, 1_000_000):
            with self.subTest(dma_delay=delay):
                q = Qtest(CLOCK_ON + ",audio-input=silence")
                try:
                    q.cmd(f"memset {RING:#x} 11520 0xa5")
                    q.cmd(f"memset {ES:#x} 11520 0xa5")
                    q.encoder()
                    if delay:
                        q.step(delay)
                    q.start_ch0(RING, RING_SIZE)
                    q.step(2 * PERIOD - delay)
                    # A late DMA START can postpone the first full unit.
                    self.assertEqual(q.readl(SHM + 0x28), ES if delay else ES + 5760)
                    q.send((0x43, 1440 + 528, 0))
                    q.step(2 * PERIOD)
                    size = (1440 + 528) * 4
                    self.assertEqual(q.readl(SHM + 0x28), ES + size)
                    self.assertEqual(q.cmd(f"read {ES:#x} {size}").split()[1], "0x" + "00" * size)
                    self.assertEqual(q.readl(ES + size), 0xA5A5A5A5)
                finally:
                    q.close()

    def test_invalid_start_is_not_acknowledged(self):
        for address, es_size, fmt in ((RING + RING_SIZE, 65536, 6), (RING, 5760, 6),
                                      (RING, 65536, 1), (RING + 1, 65536, 6)):
            with self.subTest(address=address, es_size=es_size, fmt=fmt):
                q = Qtest(CLOCK_ON)
                try:
                    q.send((1, RING, RING_SIZE), (3, ES, es_size), (5, DESCRIPTORS, 64),
                           (0x41, address, 0, 0, fmt))
                    q.step(2 * PERIOD)
                    self.assertEqual(q.readl(SHM + 0x204), 0)
                    self.assertEqual(q.readl(SHM + 0x30), 0)
                finally:
                    q.close()

    def test_stop_straddling_an_au_deadline_with_real_dma(self):
        # At VD 570 + 810 us a complete 1440-frame AU would commit
        # 24 samples past the media endpoint. Keep the final AU editable
        # until the guest sets its exclusive position.
        for frames, delay in ((570, 809999), (570, 810000), (4170, 0)):
            with self.subTest(frames=frames, delay=delay):
                q = Qtest(CLOCK_ON + ",sysv-cold=on")
                try:
                    def drain():
                        q.writel(SHM + 8, q.readl(SHM + 0x28))
                        q.writel(SHM + 16, q.readl(SHM + 0x30))

                    def end_position():
                        last = (q.readl(SHM + 0x30) - DESCRIPTORS - 32) % 4096
                        addr = DESCRIPTORS + last
                        return q.readl(addr + 4) + q.readl(addr + 20) // 4

                    q.start_ch0(RING, RING_SIZE)
                    q.step(100_000_000)
                    q.writel(0xF3402010, 1)
                    q.encoder(2400, RING + 2400 * 4)
                    remaining = frames * 33_367_000 + delay
                    while remaining > 8 * PERIOD:
                        q.step(8 * PERIOD)
                        drain()
                        remaining -= 8 * PERIOD
                    q.step(remaining)
                    self.assertEqual(q.readl(0xF3402098), frames)
                    target = 2400 + frames * 4004 // 5
                    self.assertLessEqual(end_position(), target)
                    drain()
                    q.send((0x43, target, 0))
                    for _ in range(4):
                        q.step(PERIOD)
                        drain()
                    self.assertEqual(q.readl(SHM + 0x224), 0x44)
                    self.assertEqual(end_position(), target)
                finally:
                    q.close()

    def test_stock_60p_pcm_clock_is_opt_in(self):
        for body, option, rate in (
            ("sony-a6400", "", 48000),
            ("sony-a6400", ",movie-60p-clock=off", 48000),
            ("sony-a6400", ",movie-60p-clock=on", 24000),
            ("sony-a7c", "", 24000),
        ):
            with self.subTest(body=body, option=option):
                q = Qtest(body + ",movie-codec-hle=on,audio-io=on" + option)
                try:
                    q.start_ch0(RING, RING_SIZE)
                    q.step(1000000)
                    self.assertEqual(q.wp(), RING + (rate // 1000) * 4 - 4)
                    q.step(999000000)
                    self.assertEqual(q.wp(), RING + rate * 4 - 4)
                finally:
                    q.close()

    def test_cold_sysv_waits_for_guest_start(self):
        q = Qtest("sony-a6400,movie-codec-hle=on,peripherals=on,sysv-cold=on,movie-60p-clock=on")
        try:
            q.step(100000000)
            self.assertEqual(q.readl(0xF3402098), 0)
            q.writel(0xF3402010, 1)
            q.step(33367000 - 1)
            self.assertEqual(q.readl(0xF3402098), 0)
            q.step(1)
            self.assertEqual(q.readl(0xF3402098), 1)
            q.step(33367000 * 9)
            self.assertEqual(q.readl(0xF3402098), 10)
        finally:
            q.close()

    def test_rejects_other_bodies_or_missing_components(self):
        for args in ("sony-a6400,audio-io=on", "sony-a6400,movie-codec-hle=on",
                     "sony-a7c,movie-codec-hle=on,audio-io=on",
                     "sony-a7c,camera-model=ilce_6400,movie-codec-hle=on,audio-io=on",
                     "sony-a6400,camera-model=ilce_7c,movie-codec-hle=on,audio-io=on",
                     "sony-a6400a,movie-codec-hle=on,peripherals=on"):
            with self.subTest(options=args):
                p = subprocess.run([str(QEMU), "-M", args + ",movie-60p-clock=on",
                                    "-accel", "qtest", "-display", "none", "-serial", "none",
                                    "-net", "none", "-monitor", "none", "-qtest", "stdio"],
                                   input=b"", capture_output=True, timeout=10)
                self.assertNotEqual(p.returncode, 0)
                self.assertIn(b"movie-60p-clock=on requires ILCE-6400", p.stderr)


@unittest.skipUnless(QEMU.is_file(), "built qemu-system-arm not found (set A6400_QEMU_DIR)")
class AudioPcmWritePointer(unittest.TestCase):
    def setUp(self):
        self.q = Qtest("sony-a6400,audio-io=on")

    def tearDown(self):
        self.q.close()

    def test_start_and_one_ms(self):
        self.q.start_ch0(RING, RING_SIZE)
        self.assertEqual(self.q.wp(), RING)
        self.q.step(1000000)
        self.assertEqual(self.q.wp(), RING + 48 * 4 - 4)

    def test_frame_steps_and_pcm(self):
        self.q.start_ch0(RING, RING_SIZE)
        self.q.step(FRAME_NS)
        prev = self.q.wp()
        steps = []
        for _ in range(30):
            self.q.step(FRAME_NS)
            cur = self.q.wp()
            steps.append((cur - prev) % RING_SIZE)
            prev = cur
        for inc in steps:
            self.assertLessEqual(abs(inc - 6400), 4, "per-frame WP increments %s" % steps)
        self.assertNotEqual(self.q.readl(prev), 0, "no PCM at the write pointer")

    def test_wrap(self):
        size = 0x1000
        self.q.start_ch0(RING, size)
        self.q.step(50000000)
        frames = 50000000 * 48000 // 1000000000
        self.assertEqual(self.q.wp(), RING + (frames * 4 - 4) % size)


if __name__ == "__main__":
    unittest.main()
