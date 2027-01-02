# SPDX-License-Identifier: GPL-2.0-or-later
"""Bounded PCI reads for firmware 4.01 PAL movie preroll."""

import struct

from a7r2_beaune_avc import DMA, DMA_CLEAR, DMA_STATUS, AvcProbe
from a7r2_beaune_vlc import HeaderReader, STREAM, STREAM_SIZE

VIDEO, AUDIO, VINFO, AINFO = 0x50D72000, 0x52D72000, 0x43EDF630, 0x43EE4650
CAPACITIES = (32 << 20, 512 << 10, 640 * 32, 640 * 32)
RINGS = (VIDEO, AUDIO, VINFO, AINFO)
VDO_STATUS = 0x5C020144
VDO_CLEAR = 0x5C0200A4
VDO_IRQ = 1 << 21
# Read-only observations of the 4.01 controller during PAL trick stop.
STOP_STATE, STOP_PENDING, STOP_COUNT = 0x29CC90, 0x29CDBC, 0x29CE48
COMMAND = 0x5C04C010
ESP_DMA = DMA + 5 * 0x80
ESP_COMPLETE = 1 << (5 * 4)
AUDIO_PORT = 0x5C016010
AUDIO_MASK = AUDIO_PORT + 4
AUDIO_IRQ = 1 << 24
PCM_START, PCM_END = 0x5F9700, 0x61B700
# The controller rotates 512-byte lists while audio, video and index
# descriptors overlap. Each link must still terminate in all four fences.
DMA_LISTS = (0x5F6E40, 0x5F7040, 0x5F7240)
# A5000 SA_AVCD_LOOKAHEAD. At preroll, reserve the six empty surface
# slots separately. The initial parameter transfer has no picture.
LOOKAHEAD = 30
SURFACE_COUNT = 6


class Read:
    """Reassemble one producer-owned range before committing any data."""

    def __init__(self, address, length, complete, ring=None):
        self.address = address
        self.length = length
        self.complete = complete
        self.data = bytearray()
        self.pending = []
        self.ring = ring

    def request(self, tag, batch=1):
        if self.pending or len(self.data) >= self.length or not 1 <= batch <= 16:
            raise ValueError("Overlapping or completed playback read")
        cursor = len(self.data)
        for _ in range(batch):
            count = min(248, self.length - cursor)
            if not count:
                break
            addr = self.address + cursor
            if self.ring:
                base, capacity = self.ring
                addr = base + (addr - base) % capacity
                count = min(count, base + capacity - addr)
            self.pending.append(struct.pack("<II", addr, count))
            cursor += count
        return b"".join(b"PGET" + tag + item + bytes(56) for item in self.pending)

    def receive(self, body):
        if not self.pending or len(body) != 256 or body[:8] != self.pending[0]:
            raise ValueError("Unmatched playback response")
        count = struct.unpack_from("<I", body, 4)[0]
        if any(body[8 + count:]):
            raise ValueError("Unexpected playback padding")
        self.data.extend(body[8:8 + count])
        self.pending.pop(0)
        if len(self.data) == self.length:
            self.complete(bytes(self.data))
            return True
        return False


class Player:
    def __init__(self, controller):
        self.c = controller
        self.ends = list(RINGS)
        self.taken = list(RINGS)
        self.read = None
        self.active = False
        self.video = VIDEO
        self.trick = False
        self.trick_end = False
        self.stopping = False
        self.awaiting_start = False
        self.clip_ended = False
        self.vdo_ticks = 0
        self.stop_at = None
        self.transfers = self.units = 0
        self.decode = {}
        self.frames = None
        self.pictures = 0
        self.surfaces = {}
        self.positions = {}
        self.displayed = 0
        self.last_display = None
        self.on_display = None
        self.audio_releases = 0
        self.elapsed_ticks = 0
        self.output = controller.pcm_output
        self.return_state = None
        # Pair JAL with its delay-slot store in both progress paths and
        # the VDEC trace writer. Unicorn can duplicate the callee prologue.
        for pc in (0x80004080, 0x80004234, 0x800B33B4, 0x80156BF8,
                   0x80027C14, 0x80027A18, 0x80027BA4, 0x80027AF0,
                   0x801954EC, 0x801954F8, 0x80195550, 0x801955C4,
                   0x8019556C, 0x801955E0, 0x80195574, 0x801955E8,
                   0x801807BC,  # PCM trace writer after the next refill
                   # Both exits from the ESDMX trace writer load the
                   # vtable in the delay slot. Re-entering the target
                   # pushed the 0xd0-byte frame at 0x8009c138 twice.
                   0x8009D768, 0x8009D788):
            controller.hook(pc, controller.jump_memory)
        for offset in range(0xB3A00, 0xB5B00, 4):
            if (controller.word(offset) == 0x0C0039E1 and
                    controller.word(offset + 4) >> 26 == 43):
                controller.hook(0x80000000 + offset, controller.jump_memory)
        # 0x715d0 already has an accumulator hook. Registering it twice
        # doubles the display advance and drops even-numbered pictures.
        controller.install_arithmetic(0x715D4, 0x72000)
        controller.hook(0x80027A84, self.audio_masked)
        controller.hook(0x80179ED0, self.wait_return)
        controller.hook(0x8004C36C, controller.jump_memory)  # J + LH before queue receive
        # Trick play uses Allegrex MADD for the field interval and
        # min/max when the IDR output queue is populated.
        controller.install_arithmetic(0x5B800, 0x5C900)
        controller.hook(0x8006D2D8, controller.jump_memory)  # JR + LBU on trick play
        controller.install_arithmetic(0x7D000, 0x7F000)
        controller.install_arithmetic(0x83000, 0x84000)
        # The VDO scheduling path for a refill uses an Allegrex MADD.
        controller.install_arithmetic(0x1C5AD8, 0x1C5B7C)
        controller.workers[2].install_arithmetic(0x39000, 0x43000)
        audio = controller.workers[2]
        for pc in (0x800045AC, 0x800412E0, 0x80041310):
            audio.hook(pc, audio.jump_memory)
        for worker in controller.workers[:2]:
            worker.reader = HeaderReader(controller, worker)
        self.reader = controller.workers[0].reader
        for port in (0x5C012010, 0x5C014010):
            controller.cpu.hook_add(controller.uc.UC_HOOK_MEM_READ, self.slot,
                                    begin=port, end=port)
        controller.cpu.hook_add(controller.uc.UC_HOOK_MEM_WRITE, self.ack,
                                begin=VDO_CLEAR, end=VDO_CLEAR)

    def wait_return(self, cpu, pc, size, user):
        # After a task switch Unicorn can execute JR with the old RA
        # (the address of this LW) and pop a second stack frame. Commit
        # the verified LW RA, JR RA and ADDIU SP delay slot together.
        c = self.c
        sp = c.read(c.reg.UC_MIPS_REG_SP)
        if (struct.unpack(">3I", cpu.mem_read(pc & 0x1FFFFFFF, 12)) !=
                (0x8FBF0010, 0x03E00008, 0x27BD0020) or sp & 3):
            raise ValueError("Unexpected queue wait return")
        target = c.word((sp + 16) & 0x1FFFFFFF)
        # An in-hook PC write alone still fell through to JR at 0x80179ed4
        # on PCM refill. That popped another 32 bytes and MemMgr passed
        # semaphore zero to sig_sem. Resume at a fresh translation boundary.
        if self.return_state or target & 3 or not 0x80000000 <= target < 0x80200000:
            raise ValueError("Invalid queue return target")
        self.return_state = target, sp + 32
        cpu.emu_stop()

    def slot(self, cpu, access, addr, size, value, user):
        # vdec_mbp_drv can submit another job in the same interrupt.
        # Reflect the ISR's write-one-to-ack before the next status poll.
        c = self.c
        if size == 4 and c.word(addr) == 4 and addr in c.acks and not c.word(0x10000030):
            c.put(addr, 2)

    def observe_decode(self, index, request):
        if request[:4] != struct.pack(">I", 0x41):
            return
        address = struct.unpack_from(">I", request, 4)[0] - 0x80000000
        # The stream context and the two jobs rotate across three slots
        # on a trick-play restart. Trust only the observed local records.
        slots = (0x5F2A00, 0x5F2A80, 0x5F2B00)
        if address not in slots:
            raise ValueError(f"Unrecognized MBP decode descriptor {address:#x}")
        words = struct.unpack(">16I", self.c.cpu.mem_read(address, 64))
        context = words[2] - 0x80000000
        if (words[1] != 0x805D9000 or words[3] != 0x805F2500 or
                context not in slots or context == address or
                any(job[2] != words[2] for job in self.decode.values())):
            raise ValueError("Unexpected MBP picture context")
        if index in self.decode and words != self.decode[index]:
            raise ValueError("MBP job overwritten before completion")
        if index not in self.decode:
            self.decode[index] = words
            print(f"MBP{index} decode pending request={request.hex()}", flush=True)

    def audio_masked(self, cpu, pc, size, user):
        # The delay-slot store in 0x80027c14 is emulated by jump_memory.
        # Observe the actual interrupt mask on return, before re-enabling.
        c = self.c
        if c.word(0x10000030) == AUDIO_IRQ and c.word(AUDIO_MASK) == 8:
            c.put(0x10000030, 0)
            c.acks.append(AUDIO_MASK)
            self.audio_releases += 1

    def service_audio(self):
        # The audio worker buffers the first 0x71 request. An empty input
        # slot (event 0x8572) can request more work without a 0x8580 reply.
        c = self.c
        for _ in range(16):
            if c.word(AUDIO_PORT) != 2 or not c.word(AUDIO_MASK) & 2:
                return
            c.interrupt(AUDIO_IRQ, 0x2000, AUDIO_MASK)
            c.dispatch_workers()

    def picture_info(self, tag, packet):
        address, = struct.unpack_from("<I", packet, 8)
        if address not in (0x5F2E00, 0x5F3000) or len(tag) != 4:
            raise ValueError("Unexpected picture information window")
        data = bytes(self.c.cpu.mem_read(address, 512))
        return b"".join(b"PINF" + tag + data[i:i + 64] for i in range(0, 512, 64))

    def service_parts(self):
        # The partition engine returns space via IP4, bit 7. The queue
        # task can program another 0x43f on the same interrupt. Deliver
        # peer tickets via IP6 before checking for more partition work.
        workers = self.c.workers[:2]
        for _ in range(24):
            for w in workers:
                w.reader.collect_ticket()
            for w in workers:
                if w.reader.side:
                    workers[1 - w.index].reader.receive_ticket(w.reader.side.pop(0))
                    break
            else:
                for w in workers:
                    if w.reader.part_pending:
                        w.reader.part_pending = False
                        w.reader.interrupt(0x80)
                        break
                else:
                    return
        raise ValueError("MBP partition service budget exhausted")

    def reconstruct(self):
        from a7r2_beaune_decode import store_picture
        if len(self.decode) != 2 or self.frames is None:
            return
        c = self.c
        context = self.decode[0][2] - 0x80000000
        start, length = c.word(context + 8) - STREAM, c.word(context + 12)
        if not 0 <= start < STREAM_SIZE:
            raise ValueError("Invalid MBP stream pointer")
        # A physical offset identifies one unit in the live ESP window.
        start += (self.frames.offset - 1 - start) // STREAM_SIZE * STREAM_SIZE
        frame = self.frames.picture(start, length)
        self.service_parts()
        slot, planes = store_picture(c, self.decode, frame)
        self.surfaces[slot] = planes
        self.positions[slot] = self.frames.positions[start, length]
        self.decode.clear()
        for worker in c.workers[:2]:
            worker.reader.drained = True
        for bit in (0x40, 0x10, 0x20):
            for worker in c.workers[:2]:
                worker.reader.interrupt(bit)
                self.service_parts()
        self.pictures += 1
        print(f"MBP picture {self.pictures} offset={start:#x}", flush=True)
        c.dispatch_workers()
        self.service_audio()

    def close(self):
        if self.frames:
            self.frames.close()
            self.frames = None
        self.surfaces.clear()
        self.positions.clear()
        self.last_display = None
        self.decode.clear()
        self.active = False
        self.read = None
        self.trick = self.trick_end = self.stopping = False
        self.awaiting_start = self.clip_ended = False
        self.stop_at = None
        self.vdo_ticks = self.elapsed_ticks = 0

    def display(self):
        # VDO uses units of 64 MBP address steps. Reassemble the actual
        # programmed banks in scan order, independent of coded order.
        c = self.c
        if not c.word(0x5C020040) & 1:
            return
        if (c.word(0x5C020060), c.word(0x5C02005C)) != (0x08700F00, 0x04400430):
            raise ValueError("Unsupported VDO geometry")
        bases = [c.word(0x5C020000 + offset) << 6 for offset in (0x54, 0x70, 0x58, 0x74)]
        slot, rest = divmod(bases[0], 0x7F800)
        if rest or slot not in self.surfaces:
            raise ValueError("VDO selected an unavailable luma plane")
        planes = self.surfaces[slot]
        order = [base + part * step for base, step in zip(bases, (0x3FC00, 0x3FC00,
                                                                  0x1FE00, 0x1FE00))
                 for part in range(2)]
        if set(order) != planes.keys():
            raise ValueError("VDO selected mismatched MBP partitions")
        position = self.positions[slot]
        if position == self.last_display:
            return
        self.last_display = position
        self.displayed += 1
        if self.on_display:
            self.on_display(position, b"".join(planes[key] for key in order))
        print(f"VDO picture {self.displayed} slot={slot} position={position}", flush=True)

    def ack(self, cpu, access, addr, size, value, user):
        c = self.c
        if c.word(0x10000030) == VDO_IRQ:
            if size != 4 or (c.word(VDO_STATUS), value) not in ((1, 0x55), (2, 0xAA)):
                raise ValueError("Wrong VDO edge acknowledgement")
            c.put(VDO_STATUS, 0)
            c.put(0x10000030, 0)
            c.acks.append(addr)

    def command(self, payload):
        op, stamp, info, last = struct.unpack_from("<4I", payload)
        if op == 0x0A300000:
            expected = (VIDEO - 0x40000000, 32 << 20, AUDIO - 0x40000000, 512 << 10,
                        VINFO - 0x40000000, 640, AINFO - 0x40000000, 640)
            if struct.unpack_from("<8I", payload, 8) != expected or self.active:
                raise ValueError("Unsupported PAL player rings")
            self.active = True
        elif op == 0x022A0000 and self.active:
            self.awaiting_start = False
            self.stopping = self.trick_end = False
            self.stop_at = None
        elif op == 0x032B0000 and self.active:
            self.awaiting_start = False
            self.stopping = True
            self.trick_end = self.trick and info == 1
            # On a manual speed change, ARM replaces the video ring after
            # the scheduled stop. Free-running VDO here can make the next
            # start arrive too late (0x13). Leave two edges for the stop.
            if not info and not self.clip_ended:
                self.stop_at = stamp + 2
        elif op == 0x0A210000 and self.active:
            if info != 0x01010000 or self.read:
                raise ValueError("Unsupported trick-play transition")
            self.trick = True
            self.trick_end = self.clip_ended = False
            self.stop_at = None
            self.awaiting_start = False
            self.stopping = False
            self.ends = list(RINGS)
            self.taken = list(RINGS)
            self.video = VIDEO
            self.units = self.pictures = 0
            self.decode.clear()
            if self.frames:
                self.frames.close()
                self.frames = None
        elif op == 0x04320000:
            lane = info >> 24
            if lane > 1 or not self.active:
                raise ValueError("Invalid player ring publication")
            for i, end in ((lane, last + 1), (2 + lane, ((info & 65535) + 1) * 32)):
                if not 0 < end <= CAPACITIES[i]:
                    raise ValueError("Invalid published cursor")
                delta = (RINGS[i] + end - self.ends[i]) % CAPACITIES[i]
                if not delta and self.ends[i] == RINGS[i] and end == CAPACITIES[i]:
                    delta = end
                if self.ends[i] + delta > self.taken[i] + CAPACITIES[i]:
                    raise ValueError("Playback producer overran unread data")
                self.ends[i] += delta
        elif op in (0x02040000, 0x0E000000):
            if self.output and self.active and op == 0x02040000:
                self.output.drain_close()
                print(f"PCM output blocks={self.output.blocks} queued={len(self.output.queue)}",
                      flush=True)
            self.close()

    def result(self, packet):
        if packet[:4] == struct.pack("<I", 0x03220000):
            self.clip_ended = True
            self.awaiting_start = False
            self.stop_at = None
        # ARM schedules a new display start relative to the ready result.
        # Keep the VDO clock at that boundary while ARM selects the start.
        if self.trick and not self.stopping and packet[:4] == struct.pack("<I", 0x04210000):
            self.awaiting_start = True

    def running(self):
        return self.active and self.ends[2] > VINFO and (self.trick or self.ends[3] > AINFO)

    def drain_trick_stop(self):
        # After the last IDR, ARM can leave the display path before the
        # controller has finished its scheduled stop. No AIF consumer is
        # left to release the next VSYN. Clock only the observed countdown
        # before delivering CLOSE. The firmware owns both state and reply.
        if not (self.trick_end and self.running() and self.stopping and
                self.pictures and self.last_display == self.pictures - 1):
            return
        c = self.c
        remaining = c.word(STOP_COUNT)
        if not 0 < remaining <= 8:
            return
        for expected in range(remaining, 0, -1):
            if (self.read or self.decode or c.packets or self.dma_ready() or
                    c.word(0x10000030) or c.word(STOP_STATE) != 14 or
                    c.word(STOP_PENDING) != 1 or c.word(STOP_COUNT) != expected):
                break
            self.pulse()
            if self.last_display != self.pictures - 1:
                raise ValueError("Unexpected VDO change during trick stop")

    def esp_ready(self):
        # Hold a programmed ESP read at the producer until MBP makes
        # space. Never suppress channel 0 (index and audio) or its IRQ.
        return (self.units <= max(SURFACE_COUNT, self.pictures) + LOOKAHEAD
                or (self.stopping and not self.decode))

    def dma_ready(self):
        return self.c.word(DMA + 0x44) or (self.esp_ready() and self.c.word(ESP_DMA + 0x44))

    def pulse(self):
        c = self.c
        if not self.running() or self.read or c.word(0x10000030):
            raise ValueError("Overlapping VDO interrupt")
        # ESDMX publishes the input read cursors from a cyclic task, not
        # from the final ESP completion. Tick only between DMA batches.
        if (self.units or self.trick) and not self.dma_ready():
            held_esp = c.word(ESP_DMA + 0x44)
            self.service_audio()
            # A controller can fill its entire decode queue before the
            # next display edge. Do not advance 40 ms between MBP jobs.
            for _ in range(SURFACE_COUNT):
                if len(self.decode) != 2:
                    break
                self.reconstruct()
            # A refill that was already parked at entry can resume after
            # this edge. Spending a second VSYN on it halves the VDO rate.
            if c.word(DMA + 0x44) or (not held_esp and c.word(ESP_DMA + 0x44)):
                return
            if c.word(0x5C02A000) != 27000 or not c.word(0x5C02A008):
                raise ValueError("Unexpected VDO timer")
            for _ in range(self.elapsed_ticks, 40):
                c.put(0x5C02A010, 1)
                c.high_irq(1)
            self.elapsed_ticks = 0
        for status in (1, 2):
            c.put(VDO_STATUS, status)
            c.interrupt(VDO_IRQ, 0x1000, VDO_CLEAR)
            c.dispatch_workers()
            self.display()
        self.vdo_ticks += 1
        if self.stop_at is not None and self.vdo_ticks >= self.stop_at:
            self.awaiting_start = True
        if self.output and self.pictures and not self.trick:
            self.output.advance(self.displayed)

    def descriptor(self):
        c = self.c
        words = struct.unpack(">16I", c.cpu.mem_read(DMA + 4, 64))
        src, dst, n, link = (words[i] for i in (0, 5, 11, 12))
        if words[:13] != (src, 0, 0x731, 1, 0, dst, 0, 0x731, 0, 0, 1, n, link):
            raise ValueError("Unsupported player DMA mode")
        continuation = None
        total = n
        if 0x5F8B00 <= dst < 0x5F8F00:
            # Each 16-entry cache can be filled in several publications.
            lane = 2 if dst < 0x5F8D00 else 3
            offset = self.taken[lane] - RINGS[lane]
            local = 0x5F8B00 + (lane - 2) * 512
            if (dst != local + offset % 512 or not 0 < n <= 512 - offset % 512
                    or n % 32 or offset % 32):
                raise ValueError(f"Invalid index refill {src:#x} -> {dst:#x} "
                                 f"length={n:#x} at {offset:#x}")
            if link in DMA_LISTS and dst + n == local + 512:
                entry = struct.unpack_from("<16I", c.cpu.beaune_ram, link)
                if entry[2] == 0x731:
                    second_src = RINGS[lane] + (offset + n) % CAPACITIES[lane]
                    second_dst, rest = local, entry[11]
                    if (not 0 < rest <= 512 - n or rest % 32 or
                            entry[:13] != (second_src, 0, 0x731, 1, 0, local, 0, 0x731,
                                           0, 0, 1, rest, link + 64)):
                        raise ValueError("Invalid split index refill")
                    continuation = entry
                    total += rest
                    link += 64
        elif PCM_START <= dst < PCM_END:
            lane = 1
            # Split where either the ARM or local PCM cursor wraps.
            offset = self.taken[1] - AUDIO
            if (src != AUDIO + offset % CAPACITIES[1] or
                    dst != PCM_START + offset % (PCM_END - PCM_START) or
                    n != min(0x1680, PCM_END - dst, AUDIO + CAPACITIES[1] - src)):
                raise ValueError(f"Invalid PCM cursors {src:#x} {dst:#x} {n:#x} at {offset:#x}")
            if n < 0x1680:
                if link not in DMA_LISTS:
                    raise ValueError(f"Invalid PCM list {link:#x}")
                continuation = struct.unpack_from("<16I", c.cpu.beaune_ram, link)
                second_src = AUDIO + (offset + n) % CAPACITIES[1]
                second_dst = PCM_START + (offset + n) % (PCM_END - PCM_START)
                if continuation[:13] != (second_src, 0, 0x731, 1, 0, second_dst, 0, 0x731,
                                          0, 0, 1, 0x1680 - n, link + 64):
                    raise ValueError(f"Invalid PCM split descriptor {continuation[:13]}")
                total = 0x1680
                link += 64
        else:
            raise ValueError(f"Unexpected player DMA {src:#x} -> {dst:#x} "
                             f"length={n:#x} link={link:#x} "
                             f"cursors={[hex(t - r) for t, r in zip(self.taken, RINGS)]}")
        if link - (64 if continuation else 0) not in DMA_LISTS or src < RINGS[lane]:
            raise ValueError(f"Invalid player DMA source {src:#x} or fence {link:#x}")
        AvcProbe.check_fences(c.cpu.beaune_ram, link, link)
        base, cap = RINGS[lane], CAPACITIES[lane]
        if src != base + (self.taken[lane] - base) % cap:
            raise ValueError(f"Discontinuous player DMA {lane} {src:#x} {self.taken[lane]:#x}")
        if self.taken[lane] + total > self.ends[lane]:
            return None

        def finish(data):
            if c.word(DMA + 0x44) != 1 or struct.unpack(">16I", c.cpu.mem_read(DMA + 4, 64)) != words:
                raise ValueError("Playback descriptor changed during transfer")
            if continuation:
                if struct.unpack_from("<16I", c.cpu.beaune_ram, link - 64) != continuation:
                    raise ValueError("Split descriptor changed during transfer")
                c.cpu.mem_write(second_dst, data[n:])
            c.cpu.mem_write(dst, data[:n])
            self.taken[lane] += total
            AvcProbe.complete_dma(c, link)
            self.transfers += 1
            c.dispatch_workers()

        return Read(src, total, finish, (base, cap))

    def process(self, data):
        c = self.c
        # Channel 5 feeds the byte FIFO in 64-bit beats. The ESP command
        # carries the exact length. Never request padding from the producer.
        desc = struct.unpack(">16I", c.cpu.mem_read(ESP_DMA + 4, 64))
        expected = (VIDEO + (self.video - VIDEO) % CAPACITIES[0],
                    0, 0x431, 1, 0, 0x3F000000, 0, 0x430, 1, 1, 1,
                    (len(data) + 7) & ~7, 0)
        if (c.word(ESP_DMA + 0x44) != 1 or desc[:13] != expected
                or not c.word(DMA_STATUS - 8) & ESP_COMPLETE or c.word(DMA_STATUS)):
            raise ValueError(f"Unexpected ESP DMA descriptor {desc[:13]}")
        c.put(ESP_DMA + 0x44, 0)
        c.put(DMA_STATUS + 8, 0)
        c.put(DMA_STATUS, ESP_COMPLETE)
        c.interrupt(0x100, 0x800, DMA_CLEAR)
        c.dispatch_workers()
        for worker in c.workers[:2]:
            worker.reader.limit = STREAM + self.video - VIDEO + len(data)
        c.esp.process(data)
        if self.frames is None:
            from a7r2_beaune_decode import Pictures
            self.frames = Pictures()
        self.frames.append(bytes(c.esp.output))
        self.video += len(data)
        self.taken[0] = self.video
        self.units += 1
        print(f"ESP unit {self.units} bytes={len(data)} DMA={self.transfers}", flush=True)

    def next_request(self, tag, batch=1):
        if not self.running():
            return None
        if not self.read:
            if self.c.word(DMA + 0x44):
                self.read = self.descriptor()
            elif self.esp_ready() and self.c.word(COMMAND) == 1 and self.c.word(ESP_DMA + 0x44) == 1:
                op = self.c.word(COMMAND + 0x70)
                n = op & 0xFFFFFF
                if op >> 24 != 0x30 or not 0 < n <= 2 << 20:
                    raise ValueError("Unsupported ESP stream request")
                if self.video + n <= self.ends[0]:
                    self.read = Read(self.video, n, self.process, (VIDEO, CAPACITIES[0]))
        if self.read and not self.read.pending:
            return self.read.request(tag, batch)

    def receive(self, body):
        if self.read is None:
            raise ValueError("Unsolicited playback response")
        if self.read.receive(body):
            self.read = None
