# SPDX-License-Identifier: GPL-2.0-or-later
"""Experimental 4.01 PAL external PCM input and firmware-authored audio DMA."""

import struct

from a7r2_beaune_avc import AvcProbe, DMA

PCM = 0x5C01C000
SYNC = 0x11000040
CLOCK = 0x11000004
AUDIO_BUS = 0x52E10000
INDEX_BUS = 0x43EF56D0
FRAME_BYTES = 1440 * 4
RING_BYTES = 512 << 10


class PcmInput:
    """Model silence on the external input. The third MIPS core runs the codec."""

    def reset_take(self):
        self.data = AUDIO_BUS
        self.index = INDEX_BUS
        self.transfers = ()
        self.expected_ack = None
        self.queue = []
        self.elapsed = 0
        self.ticks = 0
        self.started = self.ended = False

    def __init__(self, core):
        self.reset_take()
        self.core = core
        worker = core.workers[2]
        worker.install_arithmetic(0x3D000, 0x46000)
        worker.install_arithmetic(0x7000, 0x7600)
        worker.hook(0x80041310, worker.jump_memory)
        core.install_arithmetic(0x16B000, 0x16C000)
        core.hook(0x80022B44, core.accumulate)
        for pc in (0x80023314, 0x8001E180, 0x8016A918, 0x8002244C,
                   0x8017F99C, 0x8017FA14, 0x8017FAD0, 0x8017FB64):
            core.hook(pc, core.jump_memory)
        core.hook(0x8001E190, self.clear_sync)
        core.hook(0x800232E4, self.submit)
        core.put(PCM, 6)
        core.cpu.hook_add(core.uc.UC_HOOK_MEM_READ, self.status, begin=PCM, end=PCM)
        core.cpu.hook_add(core.uc.UC_HOOK_MEM_WRITE, self.strobe, begin=PCM, end=PCM)

    def timer(self):
        # The cyclic IP6 timer cannot wake the timed wait at 0x80021d7c.
        # IP7 runs the stock scheduler tick at 0x8000475c.
        c = self.core
        status = c.read(c.reg.UC_MIPS_REG_CP0_STATUS)
        if status & 0x8007 != 0x8001 or c.cause:
            raise ValueError("Masked or overlapping Count interrupt")
        c.cause = 0x8000
        c.write(c.reg.UC_MIPS_REG_CP0_STATUS, status | 2)
        c.resume(0x80000000)
        c.dispatch_workers()

    def status(self, machine, access, addr, size, value, user):
        self.core.put(PCM, self.core.word(PCM) | 6)

    def clear_sync(self, machine, pc, size, user):
        # JR ra with SW in the delay slot. This port is write-one-to-clear.
        c = self.core
        if (c.word(0x1E190) != 0x03E00008 or c.word(0x1E194) != 0xAC450000 or
                c.read(c.reg.UC_MIPS_REG_V0) != 0xB1000040 or
                c.read(c.reg.UC_MIPS_REG_A1) != 1 or c.word(SYNC) != 1 or
                c.word(0x10000030) != 1 << 27):
            raise ValueError("Unexpected PCM sync acknowledgement")
        c.put(SYNC, 0)
        c.put(0x10000030, 0)
        c.acks.append(SYNC)
        c.write(c.reg.UC_MIPS_REG_PC, c.read(c.reg.UC_MIPS_REG_RA))

    def strobe(self, machine, access, addr, size, value, user):
        c = self.core
        if size != 4 or value != 0x10000 or c.word(0x10000030) != 1 << 25:
            raise ValueError("Unexpected PCM interrupt acknowledgement")
        c.put(0x10000030, 0)
        c.acks.append(PCM)

    def submit(self, machine, pc, size, user):
        # The commit store is in the JAL delay slot. Host mem_write
        # bypasses Unicorn's memory hooks, so capture it here.
        c = self.core
        if c.word(0x232E8) != 0xAC22C028 or c.read(c.reg.UC_MIPS_REG_AT) != 0x5C020000:
            raise ValueError("Unexpected PCM commit instruction")
        c.jump_memory(machine, pc, size, user)
        value = c.word(PCM + 0x28)
        base = c.word(PCM + 0x20)
        length = (c.word(PCM + 0x24) + 1) * 128
        # PCM capture starts twelve records into a 96-record input ring.
        # Slot 83 from the initial position ends at 0x5c8200.
        if (length != FRAME_BYTES or value != 1439 or
                not 0x541200 <= base <= 0x5C8200 - length or (base - 0x541200) % length or
                len(self.queue) >= 2):
            raise ValueError(f"Unsupported PCM input {base:#x} {length} {value}")
        self.queue.append(base)

    def advance(self, elapsed=0):
        c = self.core
        if self.ended or not self.queue:
            return
        self.elapsed += elapsed
        if not self.started:
            # PAL starts observed at two or three field intervals (90 kHz).
            if c.word(0x11000020) not in (3600, 5400) or not c.word(0x11000044) & 1:
                raise ValueError("Expected the PAL audio sync configuration")
            c.put(SYNC, 1)
            c.interrupt(1 << 27, 0x2000, SYNC)
            c.dispatch_workers()
            self.started = True
        while self.queue and self.elapsed >= 30 and not c.dma_pending():
            self.elapsed -= 30
            base = self.queue.pop(0)
            c.cpu.beaune_ram[base:base + FRAME_BYTES] = bytes(FRAME_BYTES)
            self.ticks += 2700
            c.put(CLOCK, self.ticks & 0xFFFF)
            c.put(PCM, 0x10006)
            c.interrupt(1 << 25, 0x2000, PCM)
            c.put(PCM, 6)
            c.dispatch_workers()
            self.collect()
            if self.expected_ack:
                return

    def collect(self):
        c = self.core
        if not c.word(DMA + 0x44):
            return
        ram = c.cpu.beaune_ram
        first = struct.unpack(">16I", c.cpu.mem_read(DMA + 4, 64))
        if (c.word(DMA + 0x44) != 1 or not AUDIO_BUS <= self.data < AUDIO_BUS + RING_BYTES
                or not INDEX_BUS <= self.index <= INDEX_BUS + 511 * 32):
            raise ValueError("Invalid audio DMA cursor")
        info = bytes(ram[0x65E8C0:0x65E8E0])
        size, flags = struct.unpack_from(">II", info)
        if not 0 < size <= FRAME_BYTES or size % 4 or flags not in (0x01040000, 0x01050000):
            raise ValueError(f"Unsupported audio record {size} {flags:#x}")

        # The controller emits a second sample descriptor at ring wrap.
        # Require both fragments and the relocated information and fence list.
        tail = min(size, AUDIO_BUS + RING_BYTES - self.data)
        samples = [(0x65F0C0, self.data, tail)]
        if tail < size:
            samples.append((0x65F0C0 + tail, AUDIO_BUS, size - tail))
        chain = samples + [(0x65E8C0, self.index, 32)]
        entry = first
        for i, (source, dest, length) in enumerate(chain):
            link = 0x626900 + i * 64
            if entry[:13] != (source, 0, 0x731, 0, 0, dest, 0, 0x731, 1, 0, 1, length, link):
                raise ValueError("Unexpected audio DMA chain")
            entry = struct.unpack_from("<16I", ram, link)
        AvcProbe.check_fences(ram, link, link)
        self.fences = link
        self.ended = flags == 0x01050000
        self.transfers = tuple((dest, bytes(ram[src:src + n])) for src, dest, n in chain)
        end = AUDIO_BUS + (self.data - AUDIO_BUS + size) % RING_BYTES
        next_index = INDEX_BUS + (self.index - INDEX_BUS + 32) % (512 * 32)
        self.expected_ack = struct.pack("<II", end, next_index)
        print(f"PCM {(self.index - INDEX_BUS) // 32} bytes={size} end={self.ended}", flush=True)

    def acknowledge(self, ack):
        if not self.expected_ack or self.expected_ack != ack:
            raise ValueError("Unexpected audio DMA acknowledgement")
        AvcProbe.complete_dma(self.core, self.fences)
        self.data, self.index = struct.unpack("<II", ack)
        self.expected_ack = None
        self.transfers = ()
