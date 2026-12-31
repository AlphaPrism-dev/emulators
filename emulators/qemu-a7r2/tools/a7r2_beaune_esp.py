# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the external stream processor loaded by the 4.01 playback controller."""

import struct

from a7r2_beaune_vlc import BUS_OFFSET, STREAM, STREAM_SIZE

STREAM_BASE = STREAM + BUS_OFFSET

IMAGE = 0x5C040000
MASK = 0x5C058008
STATUS = 0x5C058010
ENABLE = 0x5C05A010
CLEAR = 0x5C05A030
EVENTS = 0x5C05A040
PENDING = 0x10000030
IRQ = 1 << 9
POLL = 0x114
SCANNER = 0x1B400


def avc_match(nal):
    """Return the active 4.01 scanner slot and the last matched byte."""
    if not nal:
        raise ValueError("Missing NAL header")
    if nal[0] == 9:
        if len(nal) < 2:
            raise ValueError("Truncated AVC access unit delimiter")
        # Match 00 01 09 xx. ESP extracts primary_pic_type from xx[7:5].
        return 15, nal[1]
    # Four masked slots match 00 01 xx with nal_ref_idc ignored.
    return {7: 0, 8: 1, 10: 2, 11: 3}.get(nal[0] & 0x9F), nal[0]


class StreamProcessor:
    """Local big-endian MIPS core for reset and length-prefixed AVC preroll."""

    def __init__(self, controller):
        self.controller = controller
        uc = controller.uc
        self.cpu = uc.Uc(uc.UC_ARCH_MIPS, uc.UC_MODE_MIPS32 | uc.UC_MODE_BIG_ENDIAN)
        self.cpu.mem_map(0, 0x20000)
        for addr, offset, size in ((0x4FD000, 0, 0x1838), (0x4FF000, 0x8000, 0x198)):
            data = bytes(controller.cpu.mem_read(IMAGE + offset, size))
            if controller.word(addr) != size or controller.cpu.mem_read(addr + 4, size) != data:
                raise ValueError("ESP program differs from the controller's loaded image")
            self.cpu.mem_write(offset, data)
        self.events = []
        self.cpu.hook_add(uc.UC_HOOK_CODE, self.reset_return, begin=0x70, end=0x70)
        from a7r2_beaune_link import MipsCore
        self.core = MipsCore(self.cpu, uc, controller.reg)
        self.resume = False
        self.core.hook(POLL, self.poll)
        for pc in (0x6B4, 0xE2C, 0x1228):
            self.core.hook(pc, self.core.jump_memory)
        self.cpu.hook_add(uc.UC_HOOK_MEM_READ | uc.UC_HOOK_MEM_WRITE, self.stream_io,
                          begin=0x1A100, end=0x1B43C)
        self.cpu.hook_add(uc.UC_HOOK_MEM_WRITE, self.signal, begin=0x1A008, end=0x1A008)
        for addr in (MASK, CLEAR):
            controller.cpu.hook_add(uc.UC_HOOK_MEM_WRITE, self.ack, begin=addr, end=addr)

    def reset_return(self, cpu, pc, size, user):
        # The firmware sets EPC to 0x90. Keep the low RAM identity
        # mapping in Unicorn, which would otherwise require a mapped TLB.
        if (struct.unpack(">4I", cpu.mem_read(0x64, 16)) !=
                (0x409A7000, 0x3C1F0000, 0x27FF0074, 0x42000018)
                or cpu.reg_read(self.controller.reg.UC_MIPS_REG_K0) != 0x90):
            raise ValueError("Unexpected ESP reset vector")
        cpu.reg_write(self.controller.reg.UC_MIPS_REG_PC, 0x90)

    def signal(self, cpu, access, addr, size, value, user):
        # The payload (5) and index (7) rollover notifications are
        # independent of exhaustion (4/6) and command completion (1).
        # Check the actual mask and producer PC before filtering either.
        pc = cpu.reg_read(self.controller.reg.UC_MIPS_REG_PC)
        if (size == 4 and (value, pc) in ((5, 0xB58), (5, 0x1020), (7, 0xDEC))
                and not self.controller.word(ENABLE) & (1 << value)):
            return
        if size != 4 or value >= 32 or self.events:
            raise ValueError(f"Unexpected ESP notification {value} at {pc:#x}")
        self.events.append((pc, value))

    def ack(self, cpu, access, addr, size, value, user):
        c = self.controller
        if size != 4:
            raise ValueError("Invalid ESP register width")
        if addr == MASK and not value and c.word(PENDING) == IRQ:
            c.put(PENDING, 0)
            c.acks.append(addr)
        elif addr == CLEAR:
            c.put(EVENTS, c.word(EVENTS) & ~value)
            if not c.word(EVENTS):
                c.put(STATUS, c.word(STATUS) & ~1)

    def start(self):
        c = self.controller
        if (self.events or c.word(MASK) != 1 or c.word(ENABLE) != 1 or c.word(STATUS)
                or c.word(EVENTS) or c.word(PENDING) or c.word(0x5C058C84) != 1):
            raise ValueError("ESP startup is masked, pending or already active")
        self.cpu.emu_start(0, 0x20000, count=200_000, timeout=2_000_000)
        if (self.cpu.reg_read(c.reg.UC_MIPS_REG_PC) != POLL or self.events != [(0x110, 0)]
                or any(self.cpu.mem_read(0xC004, 8))):
            raise ValueError("ESP failed to reach its initial command poll")
        # Hypothesis: the value written to +8 selects a latched event bit.
        # The IP3 handler masks the line. Task 11 clears the event and
        # programs the four DMA fences before re-enabling the interrupt.
        self.notify()

    def notify(self):
        c = self.controller
        c.put(EVENTS, 1 << self.events[0][1])
        c.put(STATUS, 1)
        c.interrupt(IRQ, 0x800, MASK)
        c.dispatch_workers()
        if c.word(EVENTS) or c.word(STATUS) or c.word(MASK) != 1:
            raise ValueError("Incomplete ESP acknowledgement")

    def poll(self, cpu, *args):
        if self.resume:
            self.resume = False
        else:
            cpu.emu_stop()

    def stream_io(self, cpu, access, addr, size, value, user):
        # The 4.01 ESP reads four length bytes, emits a start code through
        # the byte port and schedules the payload as a single bulk copy.
        if size != 4:
            raise ValueError("Unsupported ESP port width")
        if access == self.controller.uc.UC_MEM_READ:
            if addr == 0x1A298:
                if self.pos >= len(self.input):
                    raise ValueError("Truncated ESP NAL size")
                self.core.put(addr, self.input[self.pos])
                self.pos += 1
            elif addr == 0x1B424:
                self.core.put(addr, self.scan_status if self.done else 0)
            elif addr == 0x1A1A8:
                self.core.put(addr, int(self.done))
            return

        if addr == 0x1A1A4:
            dest = self.core.word(0x1A190)
            if 0x5F8380 <= dest < 0x5F8B00:
                n = value & 0x7FFFFFFF
                if not 0 < n <= 0x5F8B00 - dest or n % 8 or len(self.index) >= 2:
                    raise ValueError("Invalid ESP index destination")
                self.index.append((dest, n))
                self.done = False
            elif len(self.fences) < 4 and dest == self.fence_order[len(self.fences)]:
                if value != (0x80000001 if len(self.fences) == 3 else 1) or self.remaining:
                    raise ValueError("Invalid ESP fence")
                self.fences.append(dest)
            else:
                pos = (self.offset + len(self.output) + self.remaining) % STREAM_SIZE
                n = value & 0x7FFFFFFF
                if (self.fences or dest != STREAM_BASE + pos or (self.remaining and pos)
                        or not 0 < n <= len(self.input) - len(self.output) - self.remaining):
                    raise ValueError(f"Invalid ESP stream destination {dest:#x}, expected "
                                     f"{STREAM_BASE + pos:#x} size={n:#x}")
                self.remaining += n
                self.done = False
        elif addr == 0x1A2A4:
            literal = self.core.word(0x1A2A0)
            if value != 1 or literal not in (0x40000, 0x40001):
                raise ValueError("Unexpected ESP start code")
            self.append(bytes([literal & 255]))
        elif addr == 0x1A28C and not value & 0x80000000:
            if self.remaining != value or self.pos + value > len(self.input):
                raise ValueError("Unexpected ESP payload size")
            # Bit 0 completes the transfer. Bit 1 is a separate pattern hit.
            # 0xa94 reads the selected slot. Slot 15 generates an AU marker
            # at 0xbf0, which ESDMX consumes at 0x800a6a4c. Slice and SEI
            # bytes still reach the FIFO even when they have no index entry.
            payload = self.input[self.pos:self.pos + value]
            slot, byte = avc_match(payload)
            self.scan_status = 1 if slot is None else 3
            if slot is not None:
                self.core.put(SCANNER + 0x200, slot)
                self.core.put(SCANNER + 0x34, byte)
            # ESDMX subtracts the four-byte start code from the header offset.
            self.core.put(0x1B43C, 1)
            self.append(payload)
            self.pos += value
        elif addr == 0x1A110:
            if self.index:
                src = self.core.word(0x1A10C)
                if (src != 0xA000 or sum(n for _, n in self.index) != value
                        or value != self.core.word(0xC01C) or value > 0x780):
                    raise ValueError(f"Unexpected ESP index source {src:#x}, length {value}")
                for dest, n in self.index:
                    self.controller.cpu.mem_write(dest, bytes(cpu.mem_read(src, n)))
                    src += n
                self.index.clear()
                self.done = True
                return
            if (value != 4 or self.core.word(0x1A10C) != 0xC030
                    or self.fences != list(self.fence_order)
                    or self.pos != len(self.input) or self.output != self.expected):
                raise ValueError("Incomplete ESP stream before fence")
            self.done = True
            self.fenced = True

    def append(self, data):
        if not 0 < len(data) <= self.remaining or len(self.output) + len(data) > len(self.input):
            raise ValueError("Invalid ESP output size")
        self.output.extend(data)
        self.remaining -= len(data)
        self.done = not self.remaining

    def process(self, data):
        from a7r2_beaune_avc import START, unpack_nals
        c = self.controller
        command = bytes(c.cpu.mem_read(IMAGE + 0xC000, 512))
        self.offset = c.word(IMAGE + 0xC050)
        if (c.word(IMAGE + 0xC010) != 1 or c.word(IMAGE + 0xC080) != 0x30000000 | len(data)
                or c.word(IMAGE + 0xC040) != STREAM_BASE or c.word(IMAGE + 0xC044) != STREAM_SIZE
                or self.offset >= STREAM_SIZE or not 0 < len(data) <= 2 << 20 or c.word(MASK) != 1
                or not c.word(ENABLE) & 2 or c.word(PENDING) or c.word(EVENTS) or c.word(STATUS)):
            raise ValueError("Invalid ESP input command or interrupt state")
        self.input = data
        self.scan_status = 0
        if (self.core.word(SCANNER + 4) != 0x800F or
                tuple(self.core.word(SCANNER + 0x84 + 8 * i) for i in (0, 1, 2, 3, 15))
                != (0x107, 0x108, 0x10A, 0x10B, 0x10900)):
            raise ValueError("Unexpected ESP AVC scanner configuration")
        self.expected = b"".join(START + nal for nal in unpack_nals(data))
        self.output = bytearray()
        self.fence_order = (0x47FFFC0, 0x7FFFFC0, 0x47FFFE0, 0x7FFFFE0)
        self.fences = []
        self.index = []
        self.remaining = self.pos = 0
        self.done = self.fenced = False
        self.cpu.mem_write(0xC000, command)
        for addr, value in ((0x1A284, 0x50001), (0x1A290, 1), (0x1A188, 1), (0x1A104, 1)):
            self.core.put(addr, value)
        self.events.clear()
        self.resume = True
        self.cpu.emu_start(POLL, 0x20000, count=200_000, timeout=2_000_000)
        if (self.cpu.reg_read(c.reg.UC_MIPS_REG_PC) != POLL or self.events != [(0x148, 1)]
                or not self.fenced or self.core.word(0xC010) or self.core.word(0xC004)
                or self.core.word(0xC050) != (self.offset + len(data)) % STREAM_SIZE):
            raise ValueError("Incomplete ESP stream command")
        # Make writes visible together before raising IP3.
        tail = min(len(data), STREAM_SIZE - self.offset)
        c.cpu.mem_write(STREAM_BASE + self.offset, bytes(self.output[:tail]))
        if tail < len(data):
            c.cpu.mem_write(STREAM_BASE, bytes(self.output[tail:]))
        for dest in self.fences:
            c.put(dest, self.core.word(0xC030))
        c.cpu.mem_write(IMAGE + 0xC000, bytes(self.cpu.mem_read(0xC000, 512)))
        self.notify()
