# SPDX-License-Identifier: GPL-2.0-or-later
"""Experimental 4.01 PAL PCM capture and playback DMA."""

from contextlib import contextmanager
import struct
import wave

from a7r2_beaune_avc import AvcProbe, DMA

PCM = 0x5C01C000
PCM_OUT = 0x5C01C800
OUTPUT_IRQ = 1 << 26
SYNC = 0x11000040
CLOCK = 0x11000004
OUTPUT_CLOCK = 0x11000008
AUDIO_BUS = 0x52E10000
INDEX_BUS = 0x43EF56D0
FRAME_BYTES = 1440 * 4
RING_BYTES = 512 << 10


def swap_samples(data):
    """Convert between the external big-endian port and little-endian WAV."""
    if len(data) % 4:
        raise ValueError("Incomplete stereo pair")
    result = bytearray(len(data))
    result[::2], result[1::2] = data[1::2], data[::2]
    return bytes(result)


@contextmanager
def wave_source(path):
    """A new take always starts at pair zero. Pad short input with silence."""
    with wave.open(str(path), "rb") as src:
        if (src.getnchannels(), src.getsampwidth(), src.getframerate()) != (2, 2, 48000):
            raise ValueError("Expected a 48 kHz stereo 16-bit PCM WAV")

        def read(index):
            first = index * (FRAME_BYTES // 4)
            if first >= src.getnframes():
                return bytes(FRAME_BYTES)
            if src.tell() != first:
                src.setpos(first)
            n = min(FRAME_BYTES // 4, src.getnframes() - first)
            data = src.readframes(n)
            if len(data) != n * 4:
                raise ValueError("Truncated WAV input")
            return swap_samples(data).ljust(FRAME_BYTES, b"\0")

        yield read


@contextmanager
def wave_sink(path):
    """Collect the blocks consumed by the firmware's output port."""
    with path.open("xb") as dest, wave.open(dest, "wb") as out:
        out.setparams((2, 2, 48000, 0, "NONE", "not compressed"))
        yield lambda data: out.writeframesraw(swap_samples(data))


class PcmOutput:
    """Consume the firmware's ping-pong PAL output descriptors without host audio."""

    def __init__(self, core):
        self.core = core
        self.queue = []
        self.blocks = self.elapsed = 0
        self.started = self.primed = False
        self.on_samples = None
        # Firmware zeros two 0x3000-byte scratch regions at +0x400 and
        # +0x3400. The alternating output buffers end at +0x10a80.
        core.cpu.mem_map(0x1FC20000, 0x11000)
        for first, end in ((0x24928, 0x24A50), (0x25C28, 0x25D78),
                           (0x170F38, 0x171AE0)):
            core.install_arithmetic(first, end)
        # Pair memory slots with their JALs in the audio output task.
        # A repeated callee prologue shifts the stack by 0x50 and causes
        # the third buffer submission to return to the audio data.
        for addr in range(0x23C00, 0x27200, 4):
            if core.word(addr) >> 26 == 3 and core.word(addr + 4) >> 26 in (33, 35, 36, 40, 43):
                core.hook(0x80000000 + addr, core.jump_memory)
        # At 0x801a1a38 the BNEL/LW pair precedes the semaphore wait.
        # Re-entering the taken branch leaves SP one stack frame short.
        for pc in (0x80023898, 0x80023854, 0x800239EC, 0x80023A00, 0x80023A14,
                   0x801A1A38, 0x801A1A8C, 0x801A1AC0):
            core.hook(pc, core.jump_memory)
        core.put(PCM_OUT, 6)
        core.hook(0x801813DC, self.submit)
        core.cpu.hook_add(core.uc.UC_HOOK_MEM_READ, self.status, begin=PCM_OUT, end=PCM_OUT)
        core.cpu.hook_add(core.uc.UC_HOOK_MEM_WRITE, self.ack, begin=PCM_OUT, end=PCM_OUT)

    def submit(self, machine, pc, size, user):
        c = self.core
        self.enqueue(c.word(PCM_OUT + 32), c.word(PCM_OUT + 36), c.read(c.reg.UC_MIPS_REG_V0))

    def enqueue(self, base, size, samples):
        if (base not in (0x1FC26400, 0x1FC2F400) or base in self.queue or
                (size + 1) * 128 != FRAME_BYTES or (samples + 1) * 4 != FRAME_BYTES):
            raise ValueError(f"Invalid PCM output descriptor {base:#x} {size} {samples}")
        self.queue.append(base)

    def status(self, machine, access, addr, size, value, user):
        # The driver polls bits 1 and 2 inside the completion handler.
        # A write clearing bit 17 must not clear the available-slot bits.
        c = self.core
        c.put(PCM_OUT, 6 | (0x20000 if c.word(0x10000030) == OUTPUT_IRQ else 0))

    def ack(self, machine, access, addr, size, value, user):
        c = self.core
        if size != 4 or value != 0x20000 or c.word(0x10000030) != OUTPUT_IRQ:
            raise ValueError("Unexpected PCM output acknowledgement")
        c.put(0x10000030, 0)
        c.acks.append(addr)

    def advance(self, displayed):
        c = self.core
        if not self.primed:
            self.primed = True
            return
        c.pcm.timer()
        if not self.queue:
            return
        if not self.started:
            if displayed and c.word(SYNC + 4) & 2:
                c.put(SYNC, 2)
                c.interrupt(1 << 27, 0x2000, SYNC)
                c.dispatch_workers()
                self.started = True
            return
        self.elapsed += 40
        while self.queue and self.elapsed >= 30:
            self.elapsed -= 30
            base = self.queue.pop(0)
            samples = bytes(c.cpu.mem_read(base, FRAME_BYTES))
            if self.on_samples:
                self.on_samples(samples)
            # astc_checker reads the output latch at 0x8001e104. A
            # 1,440-pair block spans 2,700 ticks on the 90 kHz clock.
            c.put(OUTPUT_CLOCK, (c.word(OUTPUT_CLOCK) + 2700) & 0xFFFF)
            c.put(PCM_OUT, 0x20006)
            c.interrupt(OUTPUT_IRQ, 0x2000, PCM_OUT)
            c.put(PCM_OUT, 6)
            c.dispatch_workers()
            self.blocks += 1

    def drain_close(self):
        # The controller can finish asynchronously after the ARM closes.
        # Service both clocks only while enabled and stop at a real reply.
        c = self.core
        for i in range(120):
            if c.packets or not c.word(0x5C02A008):
                return
            c.put(0x5C02A010, 1)
            c.high_irq(1)
            if i % 10 == 0:
                c.pcm.timer()


class PcmInput:
    """Feed stereo blocks to the external port. The third MIPS core runs the codec."""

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
        self.source = None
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
        lane = 2 if c.player and c.player.running() else 1
        if (c.word(0x1E190) != 0x03E00008 or c.word(0x1E194) != 0xAC450000 or
                c.read(c.reg.UC_MIPS_REG_V0) != 0xB1000040 or
                c.read(c.reg.UC_MIPS_REG_A1) != lane or c.word(SYNC) != lane or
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
            # Latches observed on 4.01 at the three UHD input cadences.
            sync = {4800: (3600, 5400), 4004: (3003,), 5005: (7506,)}
            if (c.word(0x11000020) not in sync.get(c.frame_tick, ())
                    or not c.word(0x11000044) & 1):
                raise ValueError(f"Unexpected PCM sync {c.word(0x11000020)} for {c.frame_tick}")
            c.put(SYNC, 1)
            c.interrupt(1 << 27, 0x2000, SYNC)
            c.dispatch_workers()
            self.started = True
        while self.queue and self.elapsed >= 30 and not c.dma_pending():
            self.elapsed -= 30
            base = self.queue.pop(0)
            block = self.source(self.ticks // 2700) if self.source else bytes(FRAME_BYTES)
            if len(block) != FRAME_BYTES:
                raise ValueError("Short PCM input block")
            c.cpu.beaune_ram[base:base + FRAME_BYTES] = block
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
