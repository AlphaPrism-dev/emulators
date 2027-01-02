# SPDX-License-Identifier: GPL-2.0-or-later
"""4.01 MBP header reader for the observed PAL AVC playback path."""

import struct

START = b"\0\0\0\1"
BUS_OFFSET = 0x800000
STREAM = 0x2FD0000
STREAM_SIZE = 0xAD0000
TRAILER = 0x75CA000


class Bits:
    """MSB-first RBSP, bounded by the current NAL."""

    def __init__(self, payload):
        self.data = payload.replace(b"\0\0\3", b"\0\0")
        self.pos = 0

    def read(self, count, peek=False):
        end = self.pos + count
        if not 1 <= count <= 32 or end > 8 * len(self.data):
            raise ValueError("Out of range AVC bit read")
        raw = self.data[self.pos // 8:(end + 7) // 8]
        if not peek:
            self.pos = end
        return (int.from_bytes(raw, "big") >> (-end % 8)) & ((1 << count) - 1)

    def decode(self, op):
        start = self.pos
        if op in (62, 63):
            zeros = 0
            while not self.read(1):
                zeros += 1
                if zeros > 31:
                    raise ValueError("Oversized AVC Exp-Golomb prefix")
            value = (1 << zeros) - 1 + (self.read(zeros) if zeros else 0)
            if op == 63:
                value = (value + 1) // 2 if value & 1 else -(value // 2)
        elif op == 0x47:
            # more_rbsp_data peeks at the stop bit and alignment zeros.
            left = min(7, len(self.data) * 8 - self.pos)
            value = self.read(left, peek=True) << (7 - left)
        else:
            value = self.read(op)
        return value & 0xFFFFFFFF, self.pos - start


class HeaderReader:
    """Model the scanner and bit ports. The MBP owns all slice parsing."""

    def __init__(self, controller, worker):
        self.controller = controller
        self.worker = worker
        self.stream = None
        self.bits = None
        self.result = None
        self.drained = True
        self.location = 0
        self.irq = 0
        self.side = []
        self.part_pending = False
        self.parts = 0
        self.sequences = 0
        base = worker.halt - 0x1E4
        text = base & 0x1FFFFFFF
        worker.install_arithmetic(text + 0x15000, text + 0x18000)
        # enable_avc already registered the common IP4 hooks on MBP0.
        if not hasattr(worker, "expected_part"):
            for offset in (0xEF4, 0xF64):
                worker.hook(base + offset, worker.port_irq)
        worker.ready_sites.update({0x8001FE50: 0x400, 0x8002B618: 0x700})
        worker.put(worker.io + 0x30, 2)
        worker.cpu.hook_add(worker.uc.UC_HOOK_MEM_READ, self.side_status,
                            begin=worker.io + 0x30, end=worker.io + 0x30)
        self.parsed = 0
        self.header = None
        self.pending = None
        self.limit = 0
        # JAL + WAIT 0x360. Both calls consume a previously selected NAL.
        for pc in (0x80020F0C, 0x8002286C):
            worker.hook(pc, self.jump_wait)
        # BEQZ s1 with SB v0,0(s0) in the delay slot. The last byte of
        # the SEI payload must also be stored on the taken branch.
        worker.hook(0x80023B70, worker.jump_memory)

    def jump_wait(self, cpu, pc, size, user):
        w = self.worker
        if (not self.bits or w.word(pc & 0x1FFFFFFF) != 0x0C0085CD
                or w.word((pc & 0x1FFFFFFF) + 4) != 0x68006360):
            raise ValueError("Invalid AVC parser call")
        dest = w.jump_target(pc, 0x0C0085CD)
        w.write(w.reg.UC_MIPS_REG_PC, dest)

    def side_status(self, cpu, access, addr, size, value, user):
        self.collect_ticket()

    def collect_ticket(self):
        # MBP-to-MBP sequence tickets use a separate mailbox. Preserve the
        # old ticket if the sender polls for space before yielding.
        w = self.worker
        addr = w.io + 48
        if w.word(addr) == 1:
            pair = bytes(w.cpu.mem_read(w.io + 32, 8))
            if len(self.side) >= 8 or pair[:4] != struct.pack(">I", 0x20):
                raise ValueError("Unexpected MBP synchronization ticket")
            self.side.append(pair)
            w.put(addr, 2)

    def receive_ticket(self, data):
        w = self.worker
        status = w.read(w.reg.UC_MIPS_REG_CP0_STATUS)
        if (self.irq or w.cause or status & 0x4007 != 0x4001 or
                w.word(w.io + 80) not in (0, 4) or w.read(w.reg.UC_MIPS_REG_PC) != w.halt):
            raise ValueError("MBP peer mailbox busy")
        w.cpu.mem_write(w.io + 72, data)
        w.put(w.io + 80, 8)
        w.cause = 0x4000
        w.write(w.reg.UC_MIPS_REG_CP0_STATUS, status | 2)
        w.run(0x80000000, timeout=2_000_000, count=160_000)
        if w.word(w.io + 80) != 4 or w.read(w.reg.UC_MIPS_REG_PC) != w.halt:
            raise ValueError("Unacknowledged MBP sequence")
        w.cause = 0
        self.sequences += 1

    def port_irq(self, pc, op):
        w = self.worker
        if w.cause != 0x1000:
            raise ValueError("Invalid decode interrupt")
        if op == 0x68F20010:
            w.write(w.reg.UC_MIPS_REG_S2, self.irq)
        elif op == 0xB0E20011 and w.read(w.reg.UC_MIPS_REG_V0) == self.irq:
            w.cause = self.irq = 0
        else:
            raise ValueError("Invalid decode interrupt acknowledgement")
        w.write(w.reg.UC_MIPS_REG_PC, pc + 4)

    def interrupt(self, bit):
        w = self.worker
        status = w.read(w.reg.UC_MIPS_REG_CP0_STATUS)
        if (self.irq or w.cause or w.word(w.io + 16) != 2 or status & 0x1007 != 0x1001
                or not w.local[0x10] & bit or w.read(w.reg.UC_MIPS_REG_PC) != w.halt):
            raise ValueError("Decoder is not ready")
        w.cause, self.irq = 0x1000, bit
        w.write(w.reg.UC_MIPS_REG_CP0_STATUS, status | 2)
        w.run(0x80000000, timeout=2_000_000, count=160_000)
        if w.cause or self.irq or w.read(w.reg.UC_MIPS_REG_PC) != w.halt:
            raise ValueError("Unfinished decode interrupt")
        reply = {0x80: None, 0x40: 0x51, 0x10: None, 0x20: 0x61}[bit]
        if reply is None:
            if w.word(w.io + 16) != 2:
                raise ValueError("Premature decoder response")
            return
        data = bytes(w.cpu.mem_read(w.io, 8))
        if w.word(w.io + 16) != 1 or data != struct.pack(">II", reply, 0):
            raise ValueError(f"Unexpected MBP response {data.hex()}")
        w.put(w.io + 16, 2)
        self.controller.worker_reply(w.index, 0x5C012000 + w.index * 0x2000, data)

    def enqueue(self, fifo):
        source, length = fifo[0x601], fifo[0x602]
        if self.pending is None:
            if (not STREAM <= source < STREAM + STREAM_SIZE or
                    not 0 < length <= 2 << 20 or source + length > self.limit or
                    length > (self.limit - source - 1) % STREAM_SIZE + 1):
                raise ValueError("AVC parser range outside committed ESP data")
            self.pending = source, length
            return
        if source == STREAM and sum(self.pending) == STREAM + STREAM_SIZE:
            start, tail = self.pending
            if not 0 < length <= min((2 << 20) - tail, (self.limit - STREAM) % STREAM_SIZE):
                raise ValueError("Invalid wrapped AVC descriptor")
            self.pending = start, tail + length
            return
        if (source, length) != (TRAILER, 18):
            raise ValueError("Expected AVC end marker descriptor")
        read = self.controller.cpu.mem_read
        marker = bytes(read(source + BUS_OFFSET, length))
        if marker != b"\0\0\1\xff" + bytes(14):
            raise ValueError("Unexpected MBP end marker")
        source, length = self.pending
        self.pending = None
        tail = min(length, STREAM + STREAM_SIZE - source)
        self.stream = bytes(read(source + BUS_OFFSET, tail))
        if tail != length:
            self.stream += bytes(read(STREAM + BUS_OFFSET, length - tail))
        self.offset = source & 127
        self.pos = 0
        self.header = self.bits = self.result = None
        self.drained = False

    def scan(self):
        if self.stream is None or self.drained or self.pending:
            raise ValueError("AVC scan without input")
        start = self.stream.find(START, self.pos)
        if start < 0:
            # The next descriptor contains the firmware's 00 00 01 ff.
            self.header = 255
            self.location = self.offset + len(self.stream) + 3
            self.bits = None
            self.drained = True
            return
        header = start + len(START)
        if header >= len(self.stream) or self.stream[header] & 0x80:
            raise ValueError("Invalid MBP NAL header")
        self.header = self.stream[header]
        self.location = self.offset + header
        end = self.stream.find(START, header + 1)
        self.pos = end if end >= 0 else len(self.stream)
        self.bits = Bits(self.stream[header + 1:self.pos])

    def access(self, pc, op, rt, key):
        w = self.worker
        if op & 0xFFFFF000 == 0x68006000:
            if (key == 0x360 and self.bits) or (key == 0x361 and self.result is not None):
                return True
            return False
        if op & 0xFFE0F000 == 0xB0E00000:
            if key == 0x43F and pc == 0x8001FDC8:
                if self.part_pending:
                    raise ValueError("Overlapping MBP partition")
                self.part_pending = True
                self.parts += 1
            elif key == 0x605:
                self.enqueue(w.fifos[w.local[0]])
            elif key == 0x360:
                code = w.read(rt)
                if code and not self.bits:
                    raise ValueError("AVC bit command before start code")
                self.result = self.bits.decode(code) if code else None
            elif key == 0x361:
                self.result = None
            return False
        if op & 0xFFE0F000 != 0x68E00000:
            return False
        if key == 0:
            value = w.local[0]
        elif key == 0x370:
            self.scan()
            value = 1
        elif key in (0x371, 0x372) and self.header is not None:
            value = self.header if key == 0x371 else self.location
        elif key in (0x362, 0x363, 0x364) and self.result is not None:
            # No bit-reader fault on a successful bounded read.
            value = (*self.result, 0)[key - 0x362]
        elif pc == 0x8002B27C and key == 0x602 and self.pending is None:
            # Enqueue copied the input. The byte FIFO can become idle
            # independently of the parser consuming every NAL.
            value = 1 << 27
        elif pc == 0x8002B2AC and key == 0x380 and self.pending is None:
            value = self.location
        elif pc == 0x80021378 and key == 0x3F0:
            value = 0  # optional worker trace value
        elif pc == 0x8002B6E0 and key == 0x740 and self.drained:
            value = 1
        elif pc in (0x80020F40, 0x80020F44) and self.drained:
            # Final macroblock and end-of-part, consumed at 0x800215f8.
            value = {0x303: w.local[0x300] >> 16, 0x306: 1}[key]
        else:
            return False
        w.write(rt, value)
        return True

    def completed(self, request, reply):
        if reply != struct.pack(">II", 0x61, 0) or not self.drained:
            raise ValueError("Unfinished MBP header parse")
        self.parsed += 1
        print(f"MBP parse {self.parsed} request={request.hex()} reply={reply.hex()}", flush=True)
