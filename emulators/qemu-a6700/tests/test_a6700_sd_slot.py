"""The SD slot of the built machine, through qtest: what a card image's size gives the guest (sd-card-uhs=auto) and
the Transfer Mode bits of the v4 host. Needs a built binary: A6700_QBIN=<qemu-system-aarch64>."""
import contextlib
import os
import subprocess
import tempfile
import threading
import unittest

QBIN = os.environ.get("A6700_QBIN")
SD = 0xF10D2000


@unittest.skipUnless(QBIN, "A6700_QBIN is not set")
class SdSlotTests(unittest.TestCase):
    @contextlib.contextmanager
    def slot(self, gib, machine=""):
        """A machine under qtest with a sparse card image: yields (send, image path, stderr file)."""
        with tempfile.NamedTemporaryFile(suffix=".img") as image, tempfile.NamedTemporaryFile() as kernel, \
                tempfile.TemporaryFile("w+") as log:
            image.truncate(gib << 30)          # sparse
            kernel.write(bytes(4096))          # never run: the CPUs stay stopped under qtest
            kernel.flush()
            proc = subprocess.Popen(
                [QBIN, "-M", "sony-a6700" + machine, "-display", "none", "-accel", "qtest", "-qtest", "stdio",
                 "-qtest-log", os.devnull, "-kernel", kernel.name,
                 "-drive", f"if=sd,index=1,format=raw,file={image.name}"],
                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=log, text=True)
            watchdog = threading.Timer(60, proc.kill)     # qtest does not exit at end of input
            watchdog.start()

            def send(command):
                proc.stdin.write(command + "\n")
                proc.stdin.flush()
                answer = proc.stdout.readline().split()
                self.assertEqual(answer[:1], ["OK"], command)
                return answer[1] if len(answer) > 1 else None

            try:
                yield send, image.name, log
            finally:
                watchdog.cancel()
                proc.kill()
                proc.communicate()

    def run_slot(self, gib, commands):
        with self.slot(gib) as (send, _, log):
            values = [int(v, 16) for v in map(send, commands) if v]
            log.seek(0)
            return values, log.read()

    def transfer_round_trip(self, gib, lbas, machine=""):
        """mmc_drv.ko's order: card init, then ADMA2-64 multi-block writes and reads on the v4 host, with Auto
        CMD23 for a card whose SCR reports CMD23 (the UHS card) and Auto CMD12 for the other."""
        table, buf = 0x408000000, 0x408100000
        with self.slot(gib, machine) as (send, path, _):
            def command(index, arg, flags=0x1A):
                send(f"writel {SD + 0x08:#x} {arg:#x}")
                send(f"writew {SD + 0x0E:#x} {index << 8 | flags:#x}")
                status = int(send(f"readl {SD + 0x30:#x}"), 16)
                send(f"writel {SD + 0x30:#x} {status:#x}")
                self.assertFalse(status & 0x8000, f"CMD{index}: status {status:#x}")
                return int(send(f"readl {SD + 0x10:#x}"), 16)

            send(f"writel {SD + 0x34:#x} 0x007f00ff")
            send(f"writeb {SD + 0x29:#x} 0x0f")           # bus power
            send(f"writew {SD + 0x2C:#x} 0x0005")         # clocks
            command(0, 0, 0)
            command(8, 0x1AA)
            command(55, 0)
            ocr = command(41, 0x51300000, 0x02)
            command(2, 0, 0x09)
            rca = command(3, 0) & 0xFFFF0000
            command(7, rca, 0x1B)
            command(55, rca)
            command(6, 2)
            send(f"writeb {SD + 0x28:#x} 0x12")           # 4-bit, ADMA2
            send(f"writew {SD + 0x3E:#x} 0x3000")         # v4, 64-bit addressing
            send(f"writew {SD + 0x04:#x} 0x200")
            uhs = gib > 32 and "uhs=off" not in machine
            auto = 0x08 if uhs else 0x04

            def data(index, lba, blocks, trnmod):
                send(f"writel {SD + 0x00:#x} {blocks:#x}")
                size = blocks * 512
                for n, offset in enumerate(range(0, size, 4096)):
                    length = min(4096, size - offset)
                    attr = 0x23 if offset + length == size else 0x21
                    entry = (attr.to_bytes(2, "little") + length.to_bytes(2, "little") +
                             (buf + offset).to_bytes(8, "little") + bytes(4))
                    send(f"write {table + 16 * n:#x} 16 0x{entry.hex()}")
                send(f"writel {SD + 0x58:#x} {table & 0xFFFFFFFF:#x}")
                send(f"writel {SD + 0x5C:#x} {table >> 32:#x}")
                send(f"writew {SD + 0x0C:#x} {trnmod:#x}")
                send(f"writel {SD + 0x08:#x} {lba if ocr & 1 << 30 else lba * 512:#x}")
                send(f"writew {SD + 0x0E:#x} {index << 8 | 0x3A:#x}")
                for _ in range(20):                       # descriptor batches run from a timer
                    status = int(send(f"readl {SD + 0x30:#x}"), 16)
                    if status & 0x8002:
                        break
                    send("clock_step 1000000")
                self.assertEqual(status & 0x8002, 0x0002, f"CMD{index} at {lba:#x}: status {status:#x}")
                send(f"writel {SD + 0x30:#x} {status:#x}")
                self.assertEqual(command(13, rca) >> 9 & 0xF, 4, f"after CMD{index}: not in transfer state")

            blocks = 64
            for number, lba in enumerate(lbas):
                pattern = bytes((number * 37 + i // 512 + i) & 0xFF for i in range(blocks * 512))
                send(f"write {buf:#x} {len(pattern):#x} 0x{pattern.hex()}")
                data(25, lba, blocks, 0x23 | auto)
                send(f"memset {buf:#x} {len(pattern):#x} 0")
                data(18, lba, blocks, 0x33 | auto)
                back = bytes.fromhex(send(f"read {buf:#x} {len(pattern):#x}")[2:])
                self.assertEqual(back, pattern, f"read back at {lba:#x}")
                with open(path, "rb") as raw:
                    raw.seek(lba * 512)
                    self.assertEqual(raw.read(len(pattern)), pattern, f"image at {lba:#x}")

    def test_multi_block_write_and_read(self):
        gib4, gib32 = (4 << 30) // 512 - 32, (32 << 30) // 512 - 32    # 64 blocks: across the boundary
        for gib, lbas, machine in ((1, (2048,), ""), (8, (2048, gib4), ""), (64, (2048, gib4, gib32), ""),
                                   (64, (2048, gib4, gib32), ",sd-card-uhs=off")):
            with self.subTest(gib=gib, machine=machine):
                self.transfer_round_trip(gib, lbas, machine)

    def test_capabilities_and_card_class_follow_the_image_size(self):
        for gib, uhs in ((4, False), (64, True)):
            with self.subTest(gib=gib):
                (high,), log = self.run_slot(gib, [f"readl {SD + 0x44:#x}"])
                self.assertEqual(high & 0x7, 7 if uhs else 0)      # SDR50, SDR104, DDR50
                self.assertEqual(high & 0xFF00, 0)                 # no re-tuning timer, mode 1
                self.assertEqual("UHS-I U3 / V30" in log, uhs)

    def test_v4_host_keeps_auto_cmd23(self):
        values, _ = self.run_slot(64, [f"writew {SD + 0x0C:#x} 0x3b", f"readw {SD + 0x0C:#x}"])
        self.assertEqual(values[-1], 0x3B)


if __name__ == "__main__":
    unittest.main()
