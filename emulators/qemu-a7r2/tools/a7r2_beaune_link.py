#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Run the ILCE-7RM2 4.01 Beaune boot and mailbox against a local QEMU peer."""

import argparse
from contextlib import contextmanager, nullcontext
import json
import os
from pathlib import Path
import socket
import struct

from a7r2_beaune_video import COMMIT, MES, VDI, BlockProbe, Scene, VideoInput
from a7r2_beaune_avc import DMA_CLEAR, DMA_STATUS, AvcProbe, check_cod, transfer_frames

HALT = 0x800005A4
PENDING = 0x10000030
BLOCK_RESET = 0x5C000040
CLOCK_GATE = 0x5C00A440
INBOX = 0x5C004000
OUTBOX = INBOX + 0x80
PENDING_HI = PENDING + 4
TIMER = 0x5C02A000
VCAP = 0x5C022000
CAP_CLOCK = VCAP + 0x1430
CAP_INPUT = VCAP + 0x1468
VDO_CLOCK = VCAP + 0x1C2C
VDO_RUN = VCAP + 0x1C68
VIDEO = 0x5C01E000
COMMAND_WINDOW = 16
PARAM_BASE = 0x7F0000


def check_boot(body):
    from a7r2_beaune_replay import HANDOFF, IMAGES
    digests = b"".join(bytes.fromhex(IMAGES[k][1]) for k in ("ipl.bin", "firmware.bin"))
    if body != (HANDOFF + digests).ljust(256, b"\0"):
        raise ValueError("The guest handoff or image digests do not match 4.01")


class MipsCore:
    def __init__(self, cpu, uc, reg):
        self.uc = uc
        self.cpu = cpu
        self.reg = reg
        self.read = cpu.reg_read
        self.write = cpu.reg_write
        self.filters = []
        self.filter_error = None

    def run(self, start, **limits):
        self.cpu.emu_start(start, 0, **limits)
        if self.filter_error is not None:
            raise self.filter_error

    def sites_hook(self, sites, handler):
        library = os.environ.get("A7R2_MBP_LOOP")
        if library:
            from a7r2_beaune_loop import SiteFilter
            hook = SiteFilter(self, library, sites, handler)
            self.filters.append(hook)
            return hook
        return self.cpu.hook_add(self.uc.UC_HOOK_CODE, handler, begin=min(sites), end=max(sites))

    def hook(self, pc, fn):
        self.cpu.hook_add(self.uc.UC_HOOK_CODE, fn, begin=pc, end=pc)

    def word(self, addr):
        return int.from_bytes(self.cpu.mem_read(addr, 4), "big")

    def put(self, addr, value, order="big"):
        self.cpu.mem_write(addr, value.to_bytes(4, order))

    def jump_target(self, pc, op):
        r = self.reg
        if op >> 26 in (2, 3):  # J / JAL
            dest = ((pc + 4) & 0xF0000000) | ((op & 0x3FFFFFF) << 2)
            link = op >> 26 == 3
        elif op >> 26 in (4, 5):  # BEQ/BNE execute the slot even on fall-through
            a = self.read(r.UC_MIPS_REG_0 + ((op >> 21) & 31))
            b = self.read(r.UC_MIPS_REG_0 + ((op >> 16) & 31))
            offset = ((op & 0xFFFF) ^ 0x8000) - 0x8000
            taken = (a == b) if op >> 26 == 4 else (a != b)
            dest = pc + 4 + offset * 4 if taken else pc + 8
            link = False
        elif op in (0x03E00008, 0x0040F809):  # JR ra / JALR v0
            dest = self.read(r.UC_MIPS_REG_0 + ((op >> 21) & 31))
            link = op == 0x0040F809
        else:
            raise ValueError(f"Unexpected jump at {pc:#x}")
        if link:
            self.write(r.UC_MIPS_REG_RA, pc + 8)
        return dest

    def jump_memory(self, machine, pc, size, user):
        # On Unicorn 2.1.4 a memory access in a delay slot can leave the
        # branch pending and execute the target's first instruction twice.
        # Execute just the verified instruction pair, including the access.
        addr = pc & 0x1FFFFFFF
        op, slot = self.word(addr), self.word(addr + 4)
        # Both BEQL and BNEL annul the memory slot on a fall-through.
        if op >> 26 in (20, 21):
            base = self.reg.UC_MIPS_REG_0
            equal = self.read(base + ((op >> 21) & 31)) == self.read(base + ((op >> 16) & 31))
            if equal != (op >> 26 == 20):
                self.write(self.reg.UC_MIPS_REG_PC, pc + 8)
                return
            delta = ((op & 0xFFFF) ^ 0x8000) - 0x8000
            dest = (pc + 4 + 4 * delta) & 0xFFFFFFFF
        else:
            dest = self.jump_target(pc, op)
        base = self.read(self.reg.UC_MIPS_REG_0 + ((slot >> 21) & 31))
        rt = self.reg.UC_MIPS_REG_0 + ((slot >> 16) & 31)
        offset = ((slot & 0xFFFF) ^ 0x8000) - 0x8000
        address = (base + offset) & 0xFFFFFFFF
        if 0x80000000 <= address < 0xC0000000:
            address &= 0x1FFFFFFF
        kind = slot >> 26
        width = {33: 2, 35: 4, 36: 1, 40: 1, 43: 4}.get(kind)
        if not width or address % width:
            raise ValueError(f"Unexpected delay slot at {pc:#x}")
        if kind == 40:
            machine.mem_write(address, bytes([self.read(rt) & 255]))
        elif kind == 43:
            self.put(address, self.read(rt))
        else:
            # LH sign extends. LW and LBU copy the unsigned value.
            value = int.from_bytes(machine.mem_read(address, width), "big", signed=kind == 33)
            self.write(rt, value & 0xFFFFFFFF)
        self.write(self.reg.UC_MIPS_REG_PC, dest)


    def install_arithmetic(self, start, stop):
        text = self.cpu.mem_read(start, stop - start)
        sites = {}
        previous = 0
        for i, (op,) in enumerate(struct.iter_unpack(">I", text)):
            pc = 0x80000000 + start + 4 * i
            if op & 0xFC00FFFF in (0x1C, 0x2E):
                fn = self.accumulate
            elif op & 0xFC0007FF in (0x2C, 0x2D):
                fn = self.clamp
            else:
                previous = op
                continue
            if previous >> 26 in (2, 3, 4, 5) or previous == 0x03E00008:
                sites[pc - 4] = self.jump_arithmetic
            sites[pc] = fn
            previous = op

        def dispatch(machine, pc, size, user):
            handler = sites.get(pc)
            if handler:
                handler(machine, pc, size, user)

        # Hundreds of separate hooks slow translation of unrelated code.
        if sites:
            return self.sites_hook(sites, dispatch)

    def jump_arithmetic(self, machine, pc, size, user):
        addr = pc & 0x1FFFFFFF
        dest = self.jump_target(pc, self.word(addr))
        slot = self.word(addr + 4)
        fn = self.accumulate if slot & 63 in (0x1C, 0x2E) else self.clamp
        fn(machine, pc + 4, size, user)
        self.write(self.reg.UC_MIPS_REG_PC, dest)

    def accumulate(self, machine, pc, size, user):
        # Allegrex signed MADD and MSUB, including the video rate remainder.
        r = self.reg
        op = self.word(pc & 0x1FFFFFFF)
        if op & 0xFC00FFFF not in (0x1C, 0x2E):
            raise ValueError("Unexpected multiply-accumulate instruction")

        def signed(reg):
            return (self.read(reg) ^ 0x80000000) - 0x80000000

        acc = self.read(r.UC_MIPS_REG_LO) | self.read(r.UC_MIPS_REG_HI) << 32
        product = signed(r.UC_MIPS_REG_0 + ((op >> 21) & 31)) * signed(
            r.UC_MIPS_REG_0 + ((op >> 16) & 31))
        acc += product if op & 63 == 0x1C else -product
        self.write(r.UC_MIPS_REG_LO, acc & 0xFFFFFFFF)
        self.write(r.UC_MIPS_REG_HI, (acc >> 32) & 0xFFFFFFFF)
        self.write(r.UC_MIPS_REG_PC, pc + 4)

    def clamp(self, machine, pc, size, user):
        op = self.word(pc & 0x1FFFFFFF)
        if op & 0xFC0007FF not in (0x2C, 0x2D):
            raise ValueError("Unexpected Allegrex MIN/MAX instruction")
        base = self.reg.UC_MIPS_REG_0
        a, b = ((self.read(base + ((op >> shift) & 31)) ^ 0x80000000) - 0x80000000
                for shift in (21, 16))
        result = min(a, b) if op & 1 else max(a, b)
        self.write(base + ((op >> 11) & 31), result & 0xFFFFFFFF)
        self.write(self.reg.UC_MIPS_REG_PC, pc + 4)


class Worker(MipsCore):
    """A live MBP or third worker, suspended on its firmware HALT."""

    # Availability ports in E3600010. Other reads depend on the phase.
    READY_PORTS = {0x300, 0x301, 0x302, 0x350, 0x360, 0x361, 0x390, 0x3C0,
                   0x3C1, 0x3D0, 0x3D9, 0x401, *range(0x408, 0x40C), 0x4B0,
                   0x500, 0x501, *range(0x520, 0x524), 0x600, 0x601, 0x800,
                   0x900, 0x901, 0xC00, 0xC01, *range(0xC20, 0xC24)}

    def __init__(self, cpu, uc, reg, index, io, halt, local):
        super().__init__(cpu, uc, reg)
        self.index = index
        self.io = io
        self.halt = halt
        self.local = local
        self.acked = False
        self.requests = 0
        self.waiting = None
        self.probe = None
        self.last_request = None
        self.reader = None
        self.cause = 0
        self.last_reply = None
        self.fifos = ({}, {})
        if index < 2:
            base = halt - 0x1E4
            # E3600008 observes other polarities for 0x400 and 0x700.
            # These specific 4.01 loops wait for bit 0 (0x700 tests == 1).
            self.ready_sites = {base + 0x5B28: 0x700, base + 0x66C8: 0x400,
                                0x8001AE2C: 0x405}
            image = base & 0x1FFFFFFF
            self.install_arithmetic(image, image + 0x15000)
            self.native = None
            self.arithmetic_hook = self.install_arithmetic(0x15000, 0x2F000)
            for offset in (0x62C, 0x638, 0xAFC):
                self.hook(base + offset, self.cp0)
            for offset in (0x1B90, 0x1BD4):
                self.hook(base + offset, self.jump_memory)
            self.hook(base + 0x11C74, self.ack)
            # MBP initialization and FIFO programming in the relocated text.
            self.install_ucp(base + 0x45C8, base + 0x15000)
            self.ucp_hook = self.install_ucp(0x80015000, 0x8002F000)
        else:
            for pc in (0x8000009C, 0x8000018C):
                self.hook(pc, self.cp0)
            for pc in (0x80046214, 0x80046234, 0x80046258):
                self.hook(pc, self.jump_memory)
            self.hook(0x80046200, self.ack)
            self.hook(0x80000160, self.eret)

    def cp0(self, machine, pc, size, user):
        op = self.word(pc & 0x1FFFFFFF)
        if op & 0xFFE0FFFF not in (0x40006800, 0x40007000):
            raise ValueError("Expected worker Cause or EPC read")
        value = self.halt + 4 if op & 0xFFFF == 0x7000 else self.cause
        self.write(self.reg.UC_MIPS_REG_0 + ((op >> 16) & 31), value)
        self.write(self.reg.UC_MIPS_REG_PC, pc + 4)

    def eret(self, machine, pc, size, user):
        # The third worker does not save EPC to RAM as the MBPs do.
        status = self.read(self.reg.UC_MIPS_REG_CP0_STATUS)
        if self.word(pc & 0x1FFFFFFF) != 0x42000018 or not status & 2 or not self.acked:
            raise ValueError("Unexpected worker exception return")
        self.write(self.reg.UC_MIPS_REG_CP0_STATUS, status & ~2)
        self.write(self.reg.UC_MIPS_REG_PC, self.halt + 4)

    def ack(self, machine, pc, size, user):
        dest = pc + 4
        if self.index < 2:
            # The MBP acknowledges in the JR delay slot.
            dest = self.jump_target(pc, self.word(pc & 0x1FFFFFFF))
            pc += 4
        op = self.word(pc & 0x1FFFFFFF)
        base = self.read(self.reg.UC_MIPS_REG_0 + ((op >> 21) & 31))
        value = self.read(self.reg.UC_MIPS_REG_0 + ((op >> 16) & 31))
        addr = (base + ((op & 0xFFFF) ^ 0x8000) - 0x8000) & 0x1FFFFFFF
        if op >> 26 != 43 or addr != self.io + 16 or value != 4 or self.acked:
            raise ValueError("Unexpected worker mailbox acknowledgement")
        self.acked = True
        self.cause = 0
        self.put(addr, 2)  # clear incoming strobe, keep outgoing slot available
        self.write(self.reg.UC_MIPS_REG_PC, dest)

    def install_ucp(self, first, end):
        if not os.environ.get("A7R2_MBP_LOOP"):
            return self.cpu.hook_add(self.uc.UC_HOOK_CODE, self.ucp, begin=first, end=end - 1)
        text = self.cpu.mem_read(first & 0x1FFFFFFF, end - first + 4)
        sites = set()
        previous = 0
        for i, (op,) in enumerate(struct.iter_unpack(">I", text)):
            pc = first + i * 4
            write = op & 0xFFE0F000 == 0xB0E00000
            if pc < end and (write or op & 0xFFE0F000 == 0x68E00000 or
                             op & 0xFFFFF000 == 0x68006000):
                sites.add(pc)
            if write and (previous >> 26 in (2, 3) or previous == 0x03E00008):
                sites.add(pc - 4)
            previous = op
        if sites:
            return self.sites_hook(sites, self.ucp)

    def ucp(self, machine, pc, size, user):
        addr = pc & 0x1FFFFFFF
        op = self.word(addr)
        dest = pc + 4
        if op >> 26 in (2, 3) or op == 0x03E00008:
            slot = self.word(addr + 4)
            if slot & 0xFFE0F000 != 0xB0E00000:
                return
            dest = self.jump_target(pc, op)
            op = slot
        rt = self.reg.UC_MIPS_REG_0 + ((op >> 16) & 31)
        key = op & 0xFFF
        if self.reader and self.reader.access(pc, op, rt, key):
            self.write(self.reg.UC_MIPS_REG_PC, dest)
            return
        if op & 0xFFFFF000 == 0x68006000:
            # The first 0x404 wait gates the parameter block at 0x460.
            # Accept it only after the two configuration strobes. A wait
            # for actual accelerator data keeps the PC on the instruction.
            primed = (pc == 0x8001B3E4 and key == 0x404 and
                      self.local.get(0x41F) == self.local.get(0x43F) == 1)
            if not primed and not (self.probe and self.probe.ready(self, pc, key)):
                self.waiting = key
                machine.emu_stop()
                return
        elif op & 0xFFE0F000 == 0xB0E00000:
            fifo = 0x500 <= key < 0x510 or 0x600 <= key < 0x606
            bank = self.fifos[self.local[0]] if fifo else self.local
            bank[key] = self.read(rt)
        elif op & 0xFFE0F000 == 0x68E00000:
            if self.probe and key in self.probe.results:
                self.write(rt, self.probe.results.pop(key))
            elif (key == 0x740 and pc == 0x800196E0
                  and isinstance(self.probe, AvcProbe) and self.probe.drained(self)):
                self.write(rt, 1)
            elif ((pc, key) in ((0x8002B73C, 0x3B1), (0x8002B9E0, 0x3B0))
                  and key in self.local):
                # AVC decoder setup writes both mode latches, then polls
                # for the requested value. This does not finish a picture.
                self.write(rt, self.local[key])
            elif key in self.READY_PORTS or self.ready_sites.get(pc) == key:
                self.write(rt, 1)
            else:
                raise ValueError(f"Unsupported MBP control read {key:#x}")
        else:
            return
        self.write(self.reg.UC_MIPS_REG_PC, dest)

    def request(self, data):
        status = self.read(self.reg.UC_MIPS_REG_CP0_STATUS)
        if (self.read(self.reg.UC_MIPS_REG_PC) != self.halt or status & 7 != 1
                or not status & 0x800 or not self.word(self.io + 20) & 8):
            raise ValueError(f"Worker {self.index} is not ready for an interrupt")
        self.acked = False
        self.cause = 0x800
        self.last_request = data
        self.last_reply = None
        self.cpu.mem_write(self.io + 8, data)
        self.put(self.io + 16, 10)
        self.write(self.reg.UC_MIPS_REG_CP0_STATUS, status | 2)
        full = isinstance(self.probe, AvcProbe) and data[:4] == struct.pack(">I", 0x20)
        self.run(0x80000000, timeout=120_000_000 if full else 4_000_000,
                 count=14_000_000 if full else 1_000_000)
        pc = self.read(self.reg.UC_MIPS_REG_PC)
        if full and self.native and self.native.status:
            raise ValueError(f"Unsupported MBP loop operation at {self.native.status:#x}")
        if not self.acked or (pc != self.halt and self.waiting is None):
            raise ValueError(f"Worker {self.index} stopped at {pc:#x} without completing the IRQ")
        self.requests += 1
        state = self.word(self.io + 16)
        if self.waiting is not None:
            if state != 2 or self.word(pc & 0x1FFFFFFF) != (0x68006000 | self.waiting):
                raise ValueError("Unexpected MBP result or wait instruction")
            return None
        if state == 2:
            return None
        if state != 1:
            raise ValueError("Invalid worker mailbox state")
        self.last_reply = bytes(self.cpu.mem_read(self.io, 8))
        return self.last_reply

    def enable_avc(self, probe):
        self.probe = probe
        library = os.environ.get("A7R2_MBP_LOOP")
        if library:
            from a7r2_beaune_loop import NativeLoop
            self.arithmetic_hook.remove(self)
            self.ucp_hook.remove(self)
            self.native = NativeLoop(self, library)
            for start, stop in ((0x15000, 0x18F8C), (0x1941C, 0x198BC), (0x19C28, 0x2F000)):
                self.install_arithmetic(start, stop)
                self.install_ucp(0x80000000 + start, 0x80000000 + stop)
            self.hook(0x80019BA4, self.ucp)
            self.hook(0x80019C20, self.ucp)
        self.expected_part = None
        self.hook(0x8FD25EF4, self.port_irq)
        self.hook(0x8FD25F64, self.port_irq)
        self.hook(0x8FD30854, self.part_start)

    def port_irq(self, machine, pc, size, user):
        # IP4 uses the UCP interrupt mask/status pair, independently of
        # the IP3 mailbox. One event must be acknowledged exactly once.
        op = self.word(pc & 0x1FFFFFFF)
        if self.reader and self.reader.irq:
            self.reader.port_irq(pc, op)
            return
        if self.cause != 0x1000 or not self.probe.pending:
            raise ValueError("Unexpected MBP IP4 access")
        if op == 0x68F20010:
            self.write(self.reg.UC_MIPS_REG_S2, self.probe.pending)
        elif op == 0xB0E20011 and self.read(self.reg.UC_MIPS_REG_V0) == self.probe.pending:
            self.cause = self.probe.pending = 0
        else:
            raise ValueError("Unexpected MBP IP4 acknowledgement")
        self.write(self.reg.UC_MIPS_REG_PC, pc + 4)

    def part_start(self, machine, pc, size, user):
        if self.expected_part is None:
            raise ValueError("AVC accounting outside a part interrupt")
        bank, part = self.expected_part
        if tuple(self.read(self.reg.UC_MIPS_REG_A0 + i) for i in range(3)) != (
                bank, int(part == 3), part):
            raise ValueError("Unexpected AVC part dispatch")
        self.probe.count_part(self, bank, part)
        self.expected_part = None

    def avc_interrupt(self, bit):
        status = self.read(self.reg.UC_MIPS_REG_CP0_STATUS)
        if (status & 0x1007 != 0x1001 or not self.local[0x10] & bit
                or self.cause or self.word(self.io + 16) != 2):
            raise ValueError("Masked or overlapping AVC interrupt")
        self.cause = 0x1000
        self.probe.pending = bit
        self.write(self.reg.UC_MIPS_REG_CP0_STATUS, status | 2)
        self.run(0x80000000, timeout=2_000_000, count=150_000)
        if (self.read(self.reg.UC_MIPS_REG_PC) != self.halt or self.cause
                or self.expected_part is not None or self.probe.results):
            raise ValueError("Incomplete AVC interrupt")

    def avc_reply(self, kind):
        self.last_reply = bytes(self.cpu.mem_read(self.io, 8))
        if self.word(self.io + 16) != 1 or self.last_reply != struct.pack(">II", kind, 0):
            raise ValueError(f"Missing AVC {kind:#x} reply")
        self.probe.replies.append(self.last_reply)
        return self.last_reply

    def finish_avc(self):
        probe = self.probe
        if self.last_reply != struct.pack(">II", 0x20, 0) or not probe.drained(self):
            raise ValueError("AVC work was not acknowledged")
        probe.replies.append(self.last_reply)
        probe.store(self)
        self.put(self.io + 16, 2)
        for part in range(4):
            for bank in (0, 1):
                self.expected_part = bank, part
                self.avc_interrupt(1 << bank)
        reply = self.avc_reply(0x30)
        probe.finish(self)
        yield reply
        # Only release both FIFOs after length accounting and readback.
        # The handlers at 0x8fd29b78 and 0x8fd29c30 use the final lengths.
        self.put(self.io + 16, 2)
        self.avc_interrupt(4)
        self.avc_interrupt(8)
        yield self.avc_reply(0x40)


@contextmanager
def pause_for_picture(path):
    """Pause only a running guest on a dedicated, opt-in local QMP socket."""
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as monitor:
        monitor.settimeout(5)
        monitor.connect(str(path))
        with monitor.makefile("rb") as stream:
            def execute(command):
                monitor.sendall(json.dumps({"execute": command}).encode() + b"\n")
                while True:
                    reply = json.loads(stream.readline())
                    if "event" in reply:
                        continue
                    if "return" not in reply:
                        raise ValueError(f"QMP {command} failed: {reply}")
                    return reply["return"]

            if "QMP" not in json.loads(stream.readline()):
                raise ValueError("Missing QMP greeting")
            execute("qmp_capabilities")
            running = execute("query-status")["running"]
            if running:
                execute("stop")
            try:
                yield
            finally:
                if running:
                    execute("cont")


class Controller(MipsCore):
    WORKER_BITS = (0x20000, 0x80000, 0x1000000)

    def __init__(self, cpu, uc, reg):
        super().__init__(cpu, uc, reg)
        self.workers = []
        self.cause = 0
        self.packets = []
        self.capture_events = 0
        self.video = None
        self.pcm = None
        self.pace_qmp = None
        self.take = 1
        self.rearmed = False
        self.closed = False
        self.vdo_initialized = False
        self.esp = None
        self.player = None
        self.pcm_output = None
        self.input_divider = 1
        self.frame_tick = 4800
        self.gop = 12
        self.edges = 0
        self.follow_parameters = False
        self.input_count = 0
        self.target = None
        self.on_consumed = None
        self.acks = []
        self.status = []
        self.hook(HALT, lambda m, *_: m.emu_stop())
        for pc in (0x800009F0, 0x800009FC):
            self.hook(pc, self.cp0)
        for pc in (0x80170894, 0x80171EE0, 0x8003597C, 0x800711E4, 0x80087760,
                   0x80087A04, 0x80087C6C, 0x80087FF4, 0x800715D0, 0x800580E0, 0x80014D78, 0x80014DE8,
                   0x80058294, 0x80058400, 0x80058640, 0x80059440, 0x80059488,
                   0x80059630, 0x800A7578, 0x800A760C, 0x800A76A0, 0x800A7734):
            self.hook(pc, self.accumulate)
        # The video statistics and rate control routines use these ops
        # throughout, including in branch delay slots. Decode only the
        # matching sites in the digest-checked 4.01 controller text.
        for start, stop in ((0x16000, 0x21000), (0x90000, 0x93000), (0xF0000, 0x160000),
                            (0x17E000, 0x17F000), (0x19B000, 0x19C000),
                            (0x1AD000, 0x1AE000), (0x1BE000, 0x1C0000)):
            self.install_arithmetic(start, stop)
        for pc in (0x8009A6D8, 0x8009A6DC):
            self.hook(pc, self.clamp)
        for pc in (0x80031A44, 0x80004314, 0x80004354, 0x80008990, 0x80003FB0, 0x80004154,
                   0x80021D7C, 0x80027BF4, 0x8003BB50, 0x8011B964, 0x80119A1C, 0x8004C9D8,
                   0x800E4474, 0x8010637C, 0x800E7B28, 0x800E7B58, 0x800699B8,
                   0x8003BD10, 0x800DAA40, 0x800E4454, 0x800E44B0,
                   0x8013DB14, 0x8013DB20, 0x800DB68C):
            self.hook(pc, self.jump_memory)
        self.hook(0x8011A228, self.jump_memory)  # close message, JAL with LH
        # VENC waits with JAL + LH. If Unicorn repeats the first ADDIU
        # after this slot, the receive frame moves by 0x30 while s3 still
        # points to the original message. The next dispatch reads saved RA.
        for pc in (0x80106268, 0x800E436C):  # VENC and its companion receive loop
            self.hook(pc, self.jump_memory)
        self.hook(0x8003E188, self.jump_memory)  # close trace, JAL + timestamp store
        # BEQL + LW before dispatching 0x840b and 0x8412. A stale
        # delay slot can execute the next handler's stack adjustment twice.
        for pc in (0x8010635C, 0x800E7A94, 0x800E4384, 0x800E439C,
                   0x800E43BC, 0x800E4434, 0x800E4490, 0x800E44C8):
            self.hook(pc, self.jump_memory)
        for pc in (0x800E4464, 0x800E44C0, 0x800E44E8, 0x800E44F8, 0x800E4520):
            self.hook(pc, self.jump_memory)  # selected handler in J delay slot
        for pc in (0x8016DDB0, 0x801C1A48, 0x8016AA28, 0x80069F28):
            # Timestamp stores before JR, including the next activation.
            self.hook(pc, self.jump_memory)
        for addr in (BLOCK_RESET, CLOCK_GATE + 4):
            cpu.hook_add(uc.UC_HOOK_MEM_READ, self.clock_status, begin=addr, end=addr)
        for addr in (INBOX + 12, OUTBOX + 4, 0x5C012010, 0x5C014010, 0x5C016010,
                     TIMER + 12, CAP_INPUT, VCAP, VIDEO + 0x78, DMA_CLEAR,
                     VDI + 0x2C, MES + 0x2C, MES + 0x2FC):
            cpu.hook_add(uc.UC_HOOK_MEM_WRITE, self.strobe, begin=addr, end=addr)
        # The guest tests four video lanes at 0x80094f40. The parameter
        # ports at 0x8009029c are tested again after zero-valued writes.
        for lane in range(4):
            self.put(VIDEO + 0x80 * lane, 1)
            port = VDI + 0x80 + 0x80 * lane
            cpu.hook_add(uc.UC_HOOK_MEM_READ, self.parameter_space, begin=port, end=port)

    def clock_status(self, machine, access, addr, size, value, user):
        # Ckg polls the reset mask at 0x80171ae4 and waits for the clock
        # gate at 0x80172030. Assume both transitions finish by first read.
        if size != 4:
            raise ValueError("Unexpected clock status access")
        if addr == BLOCK_RESET:
            self.put(addr, self.word(addr) & ~0x3E)
        else:
            stopped = 0 if self.word(CLOCK_GATE) & 1 else 0x100
            self.put(addr, (self.word(addr) & ~0x100) | stopped)

    def parameter_space(self, machine, access, addr, size, value, user):
        # Assume one slot available on each read. No frame completion.
        if size != 4:
            raise ValueError("Unexpected VCAP port access")
        self.put(addr, 1)

    def cp0(self, machine, pc, size, user):
        # The Unicorn MIPS API exposes Status but not Cause or EPC.
        # Supply them only for the external exception, never a task switch.
        if self.cause:
            self.write(self.reg.UC_MIPS_REG_K0, self.cause if pc == 0x800009F0 else HALT + 4)
            self.write(self.reg.UC_MIPS_REG_PC, pc + 4)
            if pc == 0x800009FC:
                self.cause = 0

    def strobe(self, machine, access, addr, size, value, user):
        if size != 4:
            raise ValueError("Invalid doorbell size")
        if addr == DMA_CLEAR and self.word(PENDING) == 0x100:
            if value != self.word(DMA_STATUS) or (value != 1 and not (
                    value == 1 << 20 and self.player and self.player.running())):
                raise ValueError("Unexpected DMA channel acknowledgement")
            self.put(DMA_STATUS, 0)
            self.put(PENDING, 0)
            self.acks.append(addr)
        elif addr == MES + 0x2FC and self.video:
            if value:
                raise ValueError("Unexpected MES strobe")
            self.video.submit(self)
        elif self.video and ((addr == VDI + 0x2C and value == 4) or
                             (addr == MES + 0x2C and value == 0x80)):
            bit = 1 << (20 if addr == VDI + 0x2C else 16)
            if self.word(PENDING) & bit:
                self.put(PENDING, self.word(PENDING) & ~bit)
                self.acks.append(addr)
        elif addr == VIDEO + 0x78 and value == 0xFFF and self.word(PENDING) & 0x400000:
            self.put(VIDEO + 12, self.word(VIDEO + 12) & ~0x20000000)
            self.put(PENDING, self.word(PENDING) & ~0x400000)
            self.acks.append(addr)
        elif addr == TIMER + 12 and value == 0:
            self.put(TIMER + 16, 0)
            self.put(PENDING_HI, self.word(PENDING_HI) & ~1)
        elif addr == CAP_INPUT:
            self.put(CAP_INPUT + 4, value & 1)
        elif addr == VCAP and value & 1:
            self.put(PENDING_HI, self.word(PENDING_HI) & ~0x200)
        elif addr == OUTBOX + 4 and value == 0x01000000:
            frame = bytes(machine.mem_read(0x5C005240, 64))
            if not 1 <= frame[3] <= 16 or len(self.packets) >= 32:
                raise ValueError("Unexpected Beaune result size or queue overflow")
            self.packets.append(frame[:frame[3] * 4].ljust(64, b"\0"))
        elif addr == INBOX + 12 and value == 0x01000000:
            self.put(INBOX + 8, 0)
            self.put(INBOX + 0x2C, 0)
            self.put(PENDING, 0)
            self.acks.append(addr)
            if self.on_consumed:
                self.on_consumed()
        elif value == 4 and addr in (0x5C012010, 0x5C014010, 0x5C016010):
            self.put(PENDING, 0)
            self.acks.append(addr)

    def resume(self, start):
        for _ in range(64):
            self.run(start, timeout=4_000_000, count=2_000_000)
            if not self.player or not self.player.return_state:
                break
            start, sp = self.player.return_state
            self.player.return_state = None
            self.write(self.reg.UC_MIPS_REG_RA, start)
            self.write(self.reg.UC_MIPS_REG_SP, sp)
        else:
            raise ValueError("Queue return budget exhausted")
        actual = self.read(self.reg.UC_MIPS_REG_PC)
        if actual != HALT or self.cause:
            raise ValueError(f"Controller did not return to HALT at {actual:#x}")

    def _enter_irq(self, pending, mask):
        status = self.read(self.reg.UC_MIPS_REG_CP0_STATUS)
        if status & 7 != 1 or not status & mask or not self.word(0x10000020) & pending:
            raise ValueError("Masked interrupt")
        self.cause = mask
        self.write(self.reg.UC_MIPS_REG_CP0_STATUS, status | 2)
        self.resume(0x80000000)

    def interrupt(self, pending, mask, ack):
        self.acks.clear()
        self.put(PENDING, pending)
        self._enter_irq(pending, mask)
        # During a burst the 4.01 ISR can mask the inbox while leaving the
        # command latched. Only the cyclic task can reopen it. Keep the same
        # command and pending level until the firmware writes the doorbell.
        if ((pending, mask, ack) == (4, 0x400, INBOX + 12) and self.player
                and self.player.running() and not self.acks
                and not self.word(INBOX + 0x20) & 0x04000000):
            self._wait_for_inbox()
        if self.acks != [ack]:
            raise ValueError(f"Expected acknowledgement {ack:#x}, got "
                             f"{[hex(a) for a in self.acks]}, pending={self.word(PENDING):#x}")

    def _wait_for_inbox(self):
        # Borrow at most one PAL period from the next VDO edge. Do not
        # dispatch workers over the still pending low-bank interrupt.
        while self.player.elapsed_ticks < 40:
            if (self.word(PENDING) != 4 or self.word(INBOX + 8) != 0x01000000
                    or self.word(INBOX + 0x2C) != 0x04000000
                    or self.word(TIMER) != 27000 or not self.word(TIMER + 8)):
                break
            self.put(TIMER + 16, 1)
            self.high_irq(1, dispatch=False)
            self.player.elapsed_ticks += 1
            if self.acks:
                break
            if self.word(INBOX + 0x20) & 0x04000000:
                if self.word(PENDING) == 4 and self.word(INBOX + 8) == 0x01000000:
                    self._enter_irq(4, 0x400)
                break

    def boot(self, run_worker):
        self.resume(0x8000057C)
        self.status.append(self.word(0x29DCCC))
        events = []
        for i, bit in enumerate(self.WORKER_BITS):
            bank = 0x5C012000 + 0x2000 * i
            if self.word(bank + 0x14) != 8 or self.packets:
                raise ValueError("Unexpected worker interrupt configuration or early reply")
            core = run_worker(self.cpu, i, self.uc, self.reg)
            self.workers.append(core)
            message = bytes(core.cpu.mem_read(core.io, 8))
            events.append(struct.unpack(">II", message))
            self.cpu.mem_write(bank + 8, message)
            self.put(bank + 0x10, 8)
            self.interrupt(bit, 0x1000 if i < 2 else 0x2000, bank + 0x10)
            self.put(bank + 0x10, 2)
            self.status.append(self.word(0x29DCCC))
        if (len(self.packets) != 1 or self.packets[0][:8] != struct.pack("<II", 0x06000000, 0)
                or self.word(0x29DCC8) != self.status[-1]):
            raise ValueError("Missing controller version reply")
        version = struct.pack(">4I", *struct.unpack_from("<4I", self.packets[0], 8))
        return {"worker_words": events, "masks": [hex(v) for v in self.status],
                "version": version.rstrip(b"\0").decode("ascii")}

    def swap_word(self, machine, pc, size, user):
        # Allegrex WSBW reverses all four bytes, unlike MIPS32 WSBH.
        op = self.word(pc & 0x1FFFFFFF)
        if op & 0xFFE007FF != 0x7C0000E0:
            raise ValueError(f"Unexpected WSBW opcode at {pc:#x}")
        base = self.reg.UC_MIPS_REG_0
        value = self.read(base + ((op >> 16) & 31))
        self.write(base + ((op >> 11) & 31), int.from_bytes(value.to_bytes(4, "big"), "little"))
        self.write(self.reg.UC_MIPS_REG_PC, pc + 4)

    def vdo_status(self, machine, access, addr, size, value, user):
        # GCS samples the first latch in its cyclic task at 0x8001df80.
        # The next poll at 0x8001d238 is synchronous. Assume no settling
        # delay for either latch. This does not assert decoder readiness.
        if size != 4 or addr not in (VDO_CLOCK + 4, VDO_RUN + 4):
            raise ValueError("Unexpected VDO status access")
        self.put(addr, (self.word(addr) & ~1) | (self.word(addr - 4) & 1))

    def prepare_vdo(self):
        if self.vdo_initialized:
            return
        self.cpu.mem_map(0x5E000000, 0x1000)
        for start, end in ((0x31000, 0x35000), (0x6E000, 0x71000), (0xAD000, 0xD0000),
                           (0x15D000, 0x169000), (0x192000, 0x193000)):
            self.install_arithmetic(start, end)
        self.install_arithmetic(0x9B000, 0x9F000)
        self.hook(0x800A1694, self.jump_memory)  # ESDMX re-enables ESP before JAL
        for pc in (0x800A1418, 0x8001DD70, 0x8003B71C, 0x8003B728, 0x800A6610,
                   0x800667E0, 0x800B2434, 0x8000404C, 0x800041FC, 0x800667B8,
                   0x800667A4, 0x800667CC, 0x80063F70, 0x800684E0, 0x800684F4):
            self.hook(pc, self.jump_memory)
        for pc in (0x800A133C, 0x800A1354, 0x800A1364):
            self.hook(pc, self.swap_word)
        for addr in (VDO_CLOCK + 4, VDO_RUN + 4):
            self.cpu.hook_add(self.uc.UC_HOOK_MEM_READ, self.vdo_status, begin=addr, end=addr)
        self.vdo_initialized = True

    def next_take(self):
        if not self.closed or self.clock_armed() or self.dma_pending() or self.packets:
            raise ValueError("Previous Beaune recording is still active")
        base = self.export
        output = take_path(base, self.take + 1)
        if output.exists():
            raise FileExistsError(output)
        self.take += 1
        self.rearmed = True
        previous = self.video
        self.video = VideoInput(previous.scene)
        self.video.motion_trace = previous.motion_trace
        self.video.motion_search = previous.motion_search
        self.workers[0].probe = AvcProbe(self.video, output)
        if self.pcm:
            self.pcm.reset_take()
        self.edges = 0
        self.input_count = 0
        self.target = None
        self.closed = False

    def command(self, payload):
        if len(payload) != 256 or not 2 <= payload[3] <= 64:
            raise ValueError("Invalid command size")
        if self.word(INBOX + 0x20) & 0x04000000 == 0:
            raise ValueError("Command interrupts disabled")
        command, = struct.unpack_from("<I", payload)
        if command == 0x10110000:
            # AVC num_units_in_tick, time_scale and the two GOP periods.
            # Observe the sender's timing. Never rewrite the ARM command.
            tick, scale, layout = struct.unpack_from("<III", payload, 24)
            gop = 15 if tick == 4004 else 12
            if (tick in (4004, 4800, 5005) and scale == 240000 and
                    layout == (0x03000000 | gop << 16 | 2 * gop)):
                self.frame_tick, self.gop = tick, gop
                if self.video and isinstance(self.workers[0].probe, AvcProbe):
                    self.workers[0].probe.gop = gop
        if command == 0x0F010000:
            self.prepare_vdo()
        if self.closed and command == 0x0E000000:
            self.next_take()
        if command == 0x03130000 and self.video:
            self.video.stopping = True
        if self.rearmed and not self.clock_armed() and self.word(TIMER + 8):
            # The cyclic task still services the mailbox between captures.
            # Supply a short interval before each setup command.
            for _ in range(6):
                self.put(TIMER + 16, 1)
                self.high_irq(1)
        # The output task starts during playback activation. Install its
        # scratch RAM and instruction hooks before Unicorn translates it.
        if (command == 0x0F010000 and self.pcm and self.pcm_output is None and
                struct.unpack_from("<I", payload, 8)[0] == 0x23030001):
            from a7r2_beaune_pcm import PcmOutput
            self.pcm_output = PcmOutput(self)
        self.cpu.mem_write(0x5C005100, payload)
        self.put(INBOX + 8, 1, "little")
        self.put(INBOX + 0x2C, 4, "little")
        self.interrupt(4, 0x400, INBOX + 12)
        self.dispatch_workers()
        if self.follow_parameters and command == 0x07150000 and not self.video.stopping:
            # The PAL sender dates a group of twelve pictures at a time.
            # Keep a three-event lead. Never replay a stale or unbounded gap.
            frame, = struct.unpack_from("<I", payload, 4)
            # Once locked, allow the next contiguous 12-picture target
            # even when the encoder is more than four groups behind.
            # A missing target or a different cadence cannot extend the gap.
            limit = self.input_count + 4 * self.gop
            if self.target is not None and frame == self.target + self.gop:
                limit = self.input_count + 16 * self.gop
            if 3 <= frame <= limit and (self.target is None or frame > self.target):
                self.target = frame
        if (command == 0x0F010000 and self.word(VDO_CLOCK) & 1
                and self.word(TIMER) == 27000 and self.word(TIMER + 8)):
            self.put(TIMER + 16, 1)
            self.high_irq(1)
            if self.esp is None and self.word(VDO_RUN) & 1 and self.word(0x5C058008) & 1:
                from a7r2_beaune_esp import StreamProcessor
                self.esp = StreamProcessor(self)
                self.esp.start()
                if struct.unpack_from("<I", payload, 8)[0] == 0x23030001:
                    from a7r2_beaune_player import Player
                    self.player = Player(self)
        if self.player:
            self.player.command(payload)
        self.start_capture()
        if (command == 0x02040000 and not self.clock_armed() and not self.dma_pending()
                and isinstance(self.workers[0].probe, AvcProbe) and self.packets
                and self.packets[-1] == struct.pack("<II", 0x02020000, 0) + bytes(56)):
            self.closed = True

    def parameters(self, body):
        if len(body) != 256:
            raise ValueError("Invalid BAR4 parameter size")
        offset, length = struct.unpack_from("<HH", body)
        if not 1 <= length <= 252 or offset + length > 65536 or any(body[4 + length:]):
            raise ValueError("Invalid BAR4 parameter write")
        self.cpu.mem_write(PARAM_BASE + offset, body[4:4 + length])

    def high_irq(self, bit, *, dispatch=True):
        # IP6 uses a different pending register from the mailbox IRQs.
        status = self.read(self.reg.UC_MIPS_REG_CP0_STATUS)
        if (status & 0x4007 != 0x4001 or not self.word(0x10000024) & bit
                or self.word(PENDING_HI) or self.cause):
            raise ValueError("Masked or overlapping IP6 interrupt")
        self.put(PENDING_HI, bit)
        self.cause = 0x4000
        self.write(self.reg.UC_MIPS_REG_CP0_STATUS, status | 2)
        self.resume(0x80000000)
        if self.word(PENDING_HI):
            raise ValueError("Missing IP6 acknowledgement")
        if dispatch:
            self.dispatch_workers()

    def start_capture(self):
        # Bounded startup only. The guest enables the clock, programs its
        # cyclic poll and waits for input sync. No frame DMA or frame-end.
        enabled = self.word(CAP_CLOCK) & 1
        if not enabled:
            self.put(CAP_CLOCK + 4, 0)
            return
        if self.word(CAP_CLOCK + 4) or not self.word(TIMER) or not self.word(TIMER + 8):
            return
        self.put(CAP_CLOCK + 4, enabled)
        self.put(TIMER + 16, 1)
        self.high_irq(1)
        if self.word(CAP_INPUT) & self.word(CAP_INPUT + 4) & 1:
            self.put(VCAP, self.word(VCAP) | 0x100)
            self.high_irq(0x200)
            self.put(VCAP, self.word(VCAP) & ~0x100)
            self.capture_events += 1

    def clock_armed(self):
        # Limit this hypothesis to the measured 4 x 960-column input.
        return bool(self.word(VIDEO + 0x74) & 1 and self.word(CAP_INPUT) & 1 and
                    all(self.word(VIDEO + 0x80 * i + 0x28) == (2160 << 16 | 960)
                        for i in range(4)))

    def video_armed(self):
        return (self.clock_armed() and (self.video is not None or not self.word(COMMIT))
                and not self.dma_pending()
                and all(w.waiting is None for w in self.workers))

    def dma_pending(self):
        if self.pcm and self.pcm.expected_ack:
            return True
        probe = self.workers[0].probe if self.workers else None
        return isinstance(probe, AvcProbe) and probe.finished

    def video_ack(self, ack):
        if not self.dma_pending():
            raise ValueError("No outstanding AVC transfer")
        if self.pcm and self.pcm.expected_ack:
            self.pcm.acknowledge(ack)
        else:
            self.workers[0].probe.acknowledge(self, ack)
        self.dispatch_workers()
        self.video.advance(self, resume=True)
        if self.pcm:
            self.pcm.advance()

    def set_scene(self, scene, block_probe=False, avc_probe=None, pcm=False):
        self.video = VideoInput(scene)
        self.workers[0].probe = BlockProbe(self.video) if block_probe else None
        if avc_probe is not None:
            self.export = Path(avc_probe)
            self.workers[0].enable_avc(AvcProbe(self.video, avc_probe))
            self.workers[0].probe.gop = self.gop
            if pcm:
                from a7r2_beaune_pcm import PcmInput
                self.pcm = PcmInput(self)
        self.put(MES + 0x280, 1)

    def video_sync(self):
        if self.clock_armed():
            # One millisecond per 27000 cycles. Carry fractional frame
            # intervals across edges, including 24000/1001 and 30000/1001.
            if self.word(TIMER) != 27000 or not self.word(TIMER + 8):
                raise ValueError("Unexpected Beaune cyclic timer configuration")
            for _ in range(frame_ms(self.edges, self.frame_tick)):
                self.put(TIMER + 16, 1)
                self.high_irq(1)
            # A stalled accelerator must not stop the separate cyclic
            # controller task which releases the next mailbox window.
            self.edges += 1
            divider = 1 if self.target is not None else self.input_divider
            if (self.edges - 1) % divider or not self.video_armed():
                return
            self.input_count += 1
            if self.pcm:
                self.pcm.timer()
            # ISR 0x8000278c posts message 0x105 to task 8 for bit 29.
            self.put(VIDEO + 12, self.word(VIDEO + 12) | 0x20000000)
            self.interrupt(0x400000, 0x1000, VIDEO + 0x78)
            self.dispatch_workers()
            if self.video:
                self.video.advance(self)
                if self.pcm:
                    self.pcm.advance(frame_ms(self.input_count - 1, self.frame_tick))
                for worker in self.workers:
                    if worker.waiting is not None:
                        samples = worker.probe.samples if worker.probe else []
                        print(f"MBP{worker.index} wait={worker.waiting:#x} "
                              f"pc={worker.read(self.reg.UC_MIPS_REG_PC):#x} "
                              f"request={worker.last_request.hex()} "
                              f"frames={self.video.frames} comparisons={self.video.comparisons} "
                              f"block_estimates={samples}",
                              flush=True)
            elif self.word(COMMIT):
                print("VDI is waiting for input. Use --scene to supply a fixed image.", flush=True)

    def catch_up(self):
        # A group may span several DACKs. Never schedule over a pending
        # descriptor or accumulate a burst behind a slow result reader.
        for _ in range(12):
            if (self.target is None or self.input_count >= self.target - 3
                    or self.video.stopping or len(self.packets) >= 4 or not self.video_armed()):
                return
            self.video_sync()

    def dispatch_workers(self):
        for _ in range(32):
            if self.dma_pending():
                return
            for i, core in enumerate(self.workers):
                bank = 0x5C012000 + 0x2000 * i
                if self.word(bank + 16) != 1 or core.waiting is not None:
                    continue
                request = bytes(self.cpu.mem_read(bank, 8))
                if self.player and self.player.running() and i < 2:
                    self.player.observe_decode(i, request)
                picture = (isinstance(core.probe, AvcProbe) and
                           request == struct.pack(">II", 0x20, 0x8035FB40))
                pace = self.pace_qmp if picture else None
                with pause_for_picture(pace) if pace else nullcontext():
                    reply = core.request(request)
                    self.put(bank + 16, 2)
                    if reply is not None:
                        if core.reader and request[:4] == struct.pack(">I", 0x31):
                            core.reader.completed(request, reply)
                        if picture:
                            # Check the COD result before delivering 0x20. A
                            # successful mailbox write alone proves no work.
                            if reply != struct.pack(">II", 0x20, 0) or not core.probe.drained(core):
                                raise ValueError("Incomplete COD reply")
                            core.probe.weights = check_cod(core, core.probe.job, core.probe.row_costs)
                        self.worker_reply(i, bank, reply)
                        if picture:
                            for result in core.finish_avc():
                                self.worker_reply(i, bank, result)
                            core.probe.collect(self)
                break
            else:
                return
        raise ValueError("Worker dispatch budget exceeded")

    def worker_reply(self, index, bank, data):
        if self.word(bank + 16) != 2:
            raise ValueError("Overlapping worker mailbox traffic")
        self.cpu.mem_write(bank + 8, data)
        self.put(bank + 16, 10)
        self.interrupt(self.WORKER_BITS[index], 0x1000 if index < 2 else 0x2000, bank + 16)
        if self.word(bank + 16) != 1:
            self.put(bank + 16, 2)


def vdo_packets(tag, pixels):
    """Transport a complete UHD surface without any peer-selected ARM address."""
    if len(tag) != 4 or len(pixels) != 3840 * 2160 * 3 // 2:
        raise ValueError("Invalid VDO epoch or surface size")
    yield from _surface_packets(tag, pixels, b"VDO1", b"VDAT")


def scene_packets(tag, scene):
    pixels = scene.monitor()
    if len(tag) != 4 or len(pixels) != 640 * 360 * 3 // 2:
        raise ValueError("Malformed monitor surface")
    yield from _surface_packets(tag, pixels, b"SCN1", b"SDAT")


def _surface_packets(tag, pixels, header, kind):
    import zlib
    data = zlib.compress(pixels, 1)
    yield header + tag + struct.pack("<II", len(data), len(pixels)) + bytes(56)
    prefix = kind + tag
    for offset in range(0, len(data), 65536):
        chunk = data[offset:offset + 65536]
        yield b"".join(prefix + chunk[i:i + 64].ljust(64, b"\0")
                       for i in range(0, len(chunk), 64))


def frame_ms(index, tick):
    return (index + 1) * tick // 120 - index * tick // 120


def take_path(base, number):
    return base if number == 1 else base.with_name(f"{base.stem}-{number:04d}{base.suffix}")


def serve(conn, directory, scene=None, block_probe=False, input_divider=1, avc_probe=None,
          pcm=False, pace_qmp=None, follow_parameters=False, motion_trace=None, motion_search=None,
          shared_scene=False, wav_input=None, wav_output=None):
    from contextlib import ExitStack
    from a7r2_beaune_replay import replay
    device = None
    epoch = None
    outstanding = False
    sync_requested = False
    player = None
    display = None
    preview = None
    output_number = 0

    def stage_picture(position, pixels):
        nonlocal display
        if display is not None:
            raise ValueError("Unsent VDO picture")
        display = pixels

    with conn.makefile("rb") as stream, ExitStack() as resources:
        while True:
            data = stream.read(264)
            if not data:
                break
            if len(data) != 264:
                raise ValueError("Short QEMU frame")
            kind, tag, body = data[:4], data[4:8], data[8:]
            if kind == b"BOOT":
                check_boot(body)
                resources.close()
                # ARM may reload the entire controller between takes. Carry
                # only the export ordinal across the new hardware epoch.
                ordinal = 1
                if device and avc_probe:
                    probe = device.workers[0].probe
                    ordinal = device.take + int(bool(probe.count))
                epoch = tag
                devices = []
                result = replay(directory, 0x20, workers=True, handoff=body[:36],
                                on_ready=devices.append)
                device, = devices
                player = None
                display = None
                preview = None
                device.input_divider = input_divider
                device.follow_parameters = follow_parameters
                device.pace_qmp = pace_qmp
                if scene:
                    output = take_path(avc_probe, ordinal) if avc_probe else None
                    device.set_scene(scene, block_probe, output, pcm)
                    if wav_input:
                        from a7r2_beaune_pcm import wave_source
                        device.pcm.source = resources.enter_context(wave_source(wav_input))
                    if motion_trace:
                        device.video.motion_trace = motion_trace
                    if motion_search is not None:
                        device.video.motion_search = motion_search
                    if avc_probe:
                        device.export = avc_probe
                        device.take = ordinal
                outstanding = False
                sync_requested = False
                print(json.dumps(result), flush=True)
            elif not device or tag != epoch:
                raise ValueError("Unexpected command before boot")
            elif kind == b"PARM":
                device.parameters(body)
            elif kind == b"SEND":
                print("command", body[:8].hex(), flush=True)
                if (player and player.trick_end and body[:4] == struct.pack("<I", 0x02040000)
                        and display is None and not outstanding):
                    with pause_for_picture(pace_qmp) if pace_qmp else nullcontext():
                        player.drain_trick_stop()
                # Return the command slot when the MIPS ISR releases it.
                # Running the downstream tasks can outlast an ARM poll loop.
                device.on_consumed = lambda: conn.sendall(b"FREE" + tag + bytes(64))
                try:
                    device.command(body)
                    if device.player and device.player is not player:
                        resources.callback(device.player.close)
                        device.player.on_display = stage_picture
                        if wav_output:
                            from a7r2_beaune_pcm import wave_sink
                            output_number += 1
                            sink = take_path(wav_output, output_number)
                            device.player.output.on_samples = resources.enter_context(wave_sink(sink))
                        display = None
                    player = device.player
                finally:
                    device.on_consumed = None
            elif kind == b"VSYN" and sync_requested:
                sync_requested = False
                if player and player.running():
                    with pause_for_picture(pace_qmp) if pace_qmp else nullcontext():
                        player.pulse()
                else:
                    device.video_sync()
            elif kind == b"PDAT" and player:
                # Hold virtual time only while the final chunk runs the
                # worker. ARM must stay runnable between requests to ACK
                # pending results and release the transport.
                final = (player.read and len(player.read.pending) == 1 and
                         player.read.length - len(player.read.data) <= 248)
                with pause_for_picture(pace_qmp) if pace_qmp and final else nullcontext():
                    player.receive(body)
            elif kind == b"DACK" and avc_probe and not any(body[8:]):
                device.video_ack(body[:8])
            elif kind == b"RACK" and outstanding:
                if body[:4] != outstanding or any(body[4:]):
                    raise ValueError("Mismatched Beaune result acknowledgement")
                outstanding = False
                print("result acknowledged", body[:4].hex(), flush=True)
            else:
                raise ValueError("Unexpected QEMU frame")
            if follow_parameters and kind in (b"VSYN", b"DACK", b"RACK"):
                device.catch_up()
            if kind == b"BOOT":
                features = b"AVC2" if avc_probe else bytes(4)
                if pcm:
                    features += b"PCM1"
                welcome = (struct.pack("<II", COMMAND_WINDOW, 1) + features).ljust(64, b"\0")
                conn.sendall(b"FREE" + tag + welcome)
                # The ARM can request both thumbnails before VDI commits
                # its first DMA. Prime from the exact same source at boot.
                if shared_scene:
                    initial = scene.at(0) if device.video.dynamic else scene
                    for packet in scene_packets(tag, initial):
                        conn.sendall(packet)
                    preview = (device.take, 0)
            if (shared_scene and not outstanding and not player and device.video.last_planes
                    and device.video.dynamic and not device.closed):
                video = device.video
                number, captured = video.captured[video.last_planes[:2]]
                key = (device.take, number)
                if key != preview:
                    for packet in scene_packets(tag, captured):
                        conn.sendall(packet)
                    preview = key
            if avc_probe and device.dma_pending():
                probe = device.pcm if device.pcm and device.pcm.expected_ack else device.workers[0].probe
                if probe.transfers:
                    for addr, payload in probe.transfers:
                        conn.sendall(b"".join(transfer_frames(tag, addr, payload)))
                    conn.sendall(b"VEND" + tag + probe.expected_ack + bytes(56))
                    probe.transfers = ()
            # The chardev stops reading while an ARM result is pending.
            # Never block on a surface transfer inside a QMP pause.
            if display is not None:
                if not player or not player.running():
                    display = None
                elif not outstanding:
                    for block in vdo_packets(tag, display):
                        conn.sendall(block)
                    display = None
            if device.packets and not outstanding:
                packet = device.packets.pop(0)
                if player and player.active:
                    player.result(packet)
                if player and player.running() and packet[:4] == struct.pack("<I", 0x06230000):
                    conn.sendall(player.picture_info(tag, packet))
                conn.sendall(b"RSLT" + tag + packet)
                outstanding = packet[:4]
                print("result", packet[:8].hex(), flush=True)
            if player and player.running() and not sync_requested:
                # Amortize chardev round trips within a single verified DMA.
                # Never pipeline past the end of the current descriptor.
                request = player.next_request(tag, batch=16)
                if request:
                    conn.sendall(request)
                elif (not player.read and not device.packets and not outstanding
                      and not player.awaiting_start):
                    try:
                        conn.sendall(b"VREQ" + tag + bytes(64))
                    except BrokenPipeError:
                        # A QMP quit may close an idle playback connection
                        # immediately after the last completed transfer.
                        return
                    sync_requested = True
            elif (not sync_requested and device.clock_armed() and not device.dma_pending()
                    and (not follow_parameters or len(device.packets) < 4)):
                conn.sendall(b"VREQ" + tag + bytes(64))
                sync_requested = True


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("directory", type=Path)
    parser.add_argument("socket", type=Path)
    traces = parser.add_mutually_exclusive_group()
    traces.add_argument("--record-link", type=Path,
                        help="save a private link journal including input media")
    traces.add_argument("--replay-link", type=Path,
                        help="verify a private journal offline, ignoring the socket and QMP")
    inputs = parser.add_mutually_exclusive_group()
    inputs.add_argument("--scene", type=Path, help="experimental static 4K input photo")
    inputs.add_argument("--frames", type=Path, help="loop a directory of images in filename order")
    inputs.add_argument("--moving-bars", action="store_true",
                        help="encode changing NV12 columns with the built-in CABAC encoder")
    parser.add_argument("--pcm", action="store_true", help="enable PAL PCM ports, silent by default")
    parser.add_argument("--wav-input", type=Path, help="48 kHz stereo PCM16 WAV to the capture port")
    parser.add_argument("--wav-output", type=Path, help="save the native player output as a new WAV")
    parser.add_argument("--shared-scene", action="store_true",
                        help="send VDI previews to the AIF and both movie JPEGs")
    parser.add_argument("--inter-bars", action="store_true",
                        help="use P-skip on unchanged columns, keeping half the lanes static")
    parser.add_argument("--motion-trace", type=Path, help="measure VDI motion using OpenCV DIS")
    parser.add_argument("--motion-costs", action="store_true",
                        help="feed measured preview SAD to MBP port 0x413 on P and B pictures")
    parser.add_argument("--pace-qmp", type=Path, metavar="SOCKET",
                        help="pause QEMU during AVC jobs and playback work via a dedicated QMP socket")
    probes = parser.add_mutually_exclusive_group()
    probes.add_argument("--block-probe", action="store_true",
                        help="estimate input activity and DC prediction costs for four blocks")
    probes.add_argument("--avc-probe", type=Path, metavar="CLIP.h264",
                        help="model UHD pictures and save the Annex B readback")
    parser.add_argument("--input-divider", type=int, choices=(1, 2), default=1,
                        help="experimental VDI pacing in SYSHS edges per image")
    parser.add_argument("--follow-parameters", action="store_true",
                        help="use the PAL frame targets to catch up after the initial divided input")
    args = parser.parse_args()
    if args.shared_scene and not args.avc_probe:
        parser.error("--shared-scene requires --avc-probe")
    if args.inter_bars and not args.moving_bars:
        parser.error("--inter-bars requires --moving-bars")
    if (args.wav_input or args.wav_output) and not args.pcm:
        parser.error("WAV ports require --pcm")
    if args.wav_input:
        from a7r2_beaune_pcm import wave_source
        with wave_source(args.wav_input):
            pass
    if args.wav_output and args.wav_output.exists():
        parser.error("WAV output already exists")
    if (args.pcm or args.pace_qmp) and not args.avc_probe:
        parser.error("--pcm and --pace-qmp require --avc-probe")
    dynamic = args.moving_bars or args.frames
    if dynamic and not args.avc_probe:
        parser.error("Dynamic sources require --avc-probe")
    if args.follow_parameters and not (dynamic and args.pcm and args.input_divider == 2):
        parser.error("--follow-parameters requires a dynamic source, --pcm and --input-divider 2")
    if (args.block_probe or args.avc_probe) and not (args.scene or dynamic):
        parser.error("AVC probes require --scene, --frames or --moving-bars")
    if args.avc_probe and args.avc_probe.exists():
        parser.error("--avc-probe output already exists")
    if args.motion_trace and not (dynamic or args.scene):
        parser.error("--motion-trace requires a scene source")
    search = None
    if args.motion_costs:
        if not args.avc_probe:
            parser.error("--motion-costs requires --avc-probe")
        from a7r2_beaune_motion import MotionSearch
        try:
            search = MotionSearch()
        except ImportError:
            parser.error("--motion-costs requires OpenCV and NumPy")
    scene = Scene.load(args.scene) if args.scene else None
    if args.frames:
        from a7r2_beaune_inter import Sequence
        try:
            scene = Sequence(args.frames)
        except (ValueError, OSError) as error:
            parser.error(str(error))
    if args.moving_bars:
        from a7r2_beaune_bars import MovingBars
        scene = MovingBars(inter=args.inter_bars)

    def session(conn):
        with open_motion_trace(args.motion_trace) as motion_trace:
            serve(conn, args.directory, scene, args.block_probe, args.input_divider,
                  args.avc_probe, args.pcm, None if args.replay_link else args.pace_qmp,
                  args.follow_parameters, motion_trace, search, args.shared_scene,
                  args.wav_input, args.wav_output)

    if args.replay_link:
        from a7r2_beaune_journal import Journal
        with args.replay_link.open("rb") as trace:
            session(Journal(trace))
        return
    if args.record_link and args.record_link.exists():
        parser.error("Link journal already exists")
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as server:
        server.bind(str(args.socket))
        try:
            args.socket.chmod(0o600)
            server.listen(1)
            print("Listening", args.socket, flush=True)
            conn, _ = server.accept()
            with conn:
                if args.record_link:
                    from a7r2_beaune_journal import Journal
                    with args.record_link.open("xb") as trace:
                        session(Journal(trace, conn))
                else:
                    session(conn)
        finally:
            args.socket.unlink(missing_ok=True)


def open_motion_trace(path):
    from contextlib import closing
    from a7r2_beaune_motion import MotionTrace
    return closing(MotionTrace(path)) if path else nullcontext()


if __name__ == "__main__":
    main()
