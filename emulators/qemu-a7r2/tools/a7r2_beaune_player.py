# SPDX-License-Identifier: GPL-2.0-or-later
"""Bounded PCI reads for firmware 4.01 PAL movie preroll."""

import struct

from a7r2_beaune_avc import DMA, DMA_CLEAR, DMA_STATUS, AvcProbe
from a7r2_beaune_vlc import HeaderReader, STREAM

VIDEO, AUDIO, VINFO, AINFO = 0x50D72000, 0x52D72000, 0x43EDF630, 0x43EE4650
CAPACITIES = (32 << 20, 512 << 10, 640 * 32, 640 * 32)
RINGS = (VIDEO, AUDIO, VINFO, AINFO)
VDO_STATUS = 0x5C020144
VDO_CLEAR = 0x5C0200A4
VDO_IRQ = 1 << 21
COMMAND = 0x5C04C010
ESP_DMA = DMA + 5 * 0x80
ESP_COMPLETE = 1 << (5 * 4)
AUDIO_PORT = 0x5C016010
AUDIO_MASK = AUDIO_PORT + 4
AUDIO_IRQ = 1 << 24
PCM_START, PCM_END = 0x5F9700, 0x61B700


class Read:
    """Reassemble one producer-owned range before committing any data."""

    def __init__(self, address, length, complete):
        self.address = address
        self.length = length
        self.complete = complete
        self.data = bytearray()
        self.pending = None

    def request(self, tag):
        if self.pending or len(self.data) >= self.length:
            raise ValueError("Overlapping or completed playback read")
        count = min(248, self.length - len(self.data))
        self.pending = struct.pack("<II", self.address + len(self.data), count)
        return b"PGET" + tag + self.pending + bytes(56)

    def receive(self, body):
        if not self.pending or len(body) != 256 or body[:8] != self.pending:
            raise ValueError("Unmatched playback response")
        count = struct.unpack_from("<I", body, 4)[0]
        if any(body[8 + count:]):
            raise ValueError("Unexpected playback padding")
        self.data.extend(body[8:8 + count])
        self.pending = None
        if len(self.data) == self.length:
            self.complete(bytes(self.data))
            return True
        return False


class Player:
    def __init__(self, controller):
        self.c = controller
        self.ends = list(RINGS)
        self.read = None
        self.active = False
        self.video = VIDEO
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
        self.output = controller.pcm_output
        # Pair JAL with its delay-slot store in both progress paths and
        # the VDEC trace writer. Unicorn can duplicate the callee prologue.
        for pc in (0x80004080, 0x80004234, 0x800B33B4, 0x80156BF8,
                   0x80027C14, 0x80027A18, 0x80027BA4, 0x80027AF0):
            controller.hook(pc, controller.jump_memory)
        for offset in range(0xB3A00, 0xB5B00, 4):
            if (controller.word(offset) == 0x0C0039E1 and
                    controller.word(offset + 4) >> 26 == 43):
                controller.hook(0x80000000 + offset, controller.jump_memory)
        # 0x715d0 already has an accumulator hook. Registering it twice
        # doubles the display advance and drops even-numbered pictures.
        controller.install_arithmetic(0x715D4, 0x72000)
        controller.hook(0x80027A84, self.audio_masked)
        controller.install_arithmetic(0x7D000, 0x7F000)
        controller.install_arithmetic(0x83000, 0x84000)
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
        if address not in (0x5F2A80, 0x5F2B00):
            raise ValueError(f"Unrecognized MBP decode descriptor {address:#x}")
        words = struct.unpack(">16I", self.c.cpu.mem_read(address, 64))
        if words[1:4] != (0x805D9000, 0x805F2A00, 0x805F2500):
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
        from a7r2_beaune_decode import Pictures, store_picture
        if len(self.decode) != 2 or self.video != self.ends[0]:
            return
        if self.frames is None:
            self.frames = Pictures(bytes(self.c.cpu.mem_read(0x37D0000, self.video - VIDEO)))
        c = self.c
        start, length = c.word(0x5F2A08) - STREAM, c.word(0x5F2A0C)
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
        op, _, info, last = struct.unpack_from("<4I", payload)
        if op == 0x0A300000:
            expected = (VIDEO - 0x40000000, 32 << 20, AUDIO - 0x40000000, 512 << 10,
                        VINFO - 0x40000000, 640, AINFO - 0x40000000, 640)
            if struct.unpack_from("<8I", payload, 8) != expected or self.active:
                raise ValueError("Unsupported PAL player rings")
            self.active = True
        elif op == 0x04320000:
            lane = info >> 24
            if lane > 1 or not self.active:
                raise ValueError("Invalid player ring publication")
            for i, end in ((lane, last + 1), (2 + lane, ((info & 65535) + 1) * 32)):
                if not self.ends[i] - RINGS[i] <= end <= CAPACITIES[i]:
                    raise ValueError("Unsupported player ring wrap")
                self.ends[i] = RINGS[i] + end
        elif op in (0x02040000, 0x0E000000):
            if self.output and self.active and op == 0x02040000:
                self.output.drain_close()
                print(f"PCM output blocks={self.output.blocks} queued={len(self.output.queue)}",
                      flush=True)
            self.close()

    def running(self):
        return self.active and self.ends[2] > VINFO and self.ends[3] > AINFO

    def pulse(self):
        c = self.c
        if not self.running() or self.read or c.word(0x10000030):
            raise ValueError("Overlapping VDO interrupt")
        # ESDMX publishes the input read cursors from a cyclic task, not
        # from the final ESP completion. Tick only between DMA batches.
        if self.units and not c.word(DMA + 0x44) and not c.word(ESP_DMA + 0x44):
            self.service_audio()
            # A controller can fill its entire decode queue before the
            # next display edge. Do not advance 40 ms between MBP jobs.
            for _ in range(6):
                if len(self.decode) != 2:
                    break
                self.reconstruct()
            if c.word(DMA + 0x44) or c.word(ESP_DMA + 0x44):
                return
            if c.word(0x5C02A000) != 27000 or not c.word(0x5C02A008):
                raise ValueError("Unexpected VDO timer")
            for _ in range(40):
                c.put(0x5C02A010, 1)
                c.high_irq(1)
        for status in (1, 2):
            c.put(VDO_STATUS, status)
            c.interrupt(VDO_IRQ, 0x1000, VDO_CLEAR)
            c.dispatch_workers()
            self.display()
        if self.output and self.pictures:
            self.output.advance(self.displayed)

    def descriptor(self):
        c = self.c
        words = struct.unpack(">16I", c.cpu.mem_read(DMA + 4, 64))
        src, dst, n, link = (words[i] for i in (0, 5, 11, 12))
        if words[:13] != (src, 0, 0x731, 1, 0, dst, 0, 0x731, 0, 0, 1, n, link):
            raise ValueError("Unsupported player DMA mode")
        continuation = None
        if dst in (0x5F8B00, 0x5F8D00) and 0 < n <= 512 and n % 32 == 0:
            lane = 2 if dst == 0x5F8B00 else 3
            if (src - RINGS[lane]) % 32:
                raise ValueError("Misaligned player index")
        elif n == 0x1680 and PCM_START <= dst and dst + n <= PCM_END:
            lane = 1
        elif (dst, n, link) == (PCM_END - 0x400, 0x400, 0x5F6E40):
            lane = 1
            # First local PCM wrap. The two linked descriptors draw
            # adjacent bytes from the same ARM packet.
            continuation = struct.unpack_from("<16I", c.cpu.beaune_ram, link)
            if continuation[:13] != (src + n, 0, 0x731, 1, 0, PCM_START, 0, 0x731,
                                      0, 0, 1, 0x1680 - n, link + 64):
                raise ValueError("Invalid PCM split descriptor")
            link += 64
        else:
            raise ValueError("Unexpected player DMA destination")
        links = (0x5F6E80,) if continuation else (0x5F6E40, 0x5F7040)
        if link not in links or src < RINGS[lane]:
            raise ValueError("Invalid player DMA source or fence")
        if lane == 1 and (dst - PCM_START != (src - AUDIO) % (PCM_END - PCM_START)
                          or (src - AUDIO) % 0x1680):
            raise ValueError("Discontinuous audio ring position")
        AvcProbe.check_fences(c.cpu.beaune_ram, link, link)
        total = 0x1680 if continuation else n
        if src + total > self.ends[lane]:
            return None

        def finish(data):
            if c.word(DMA + 0x44) != 1 or struct.unpack(">16I", c.cpu.mem_read(DMA + 4, 64)) != words:
                raise ValueError("Playback descriptor changed during transfer")
            if continuation:
                if struct.unpack_from("<16I", c.cpu.beaune_ram, link - 64) != continuation:
                    raise ValueError("PCM split descriptor changed during transfer")
                c.cpu.mem_write(PCM_START, data[n:])
            c.cpu.mem_write(dst, data[:n])
            AvcProbe.complete_dma(c, link)
            self.transfers += 1
            c.dispatch_workers()

        return Read(src, total, finish)

    def process(self, data):
        c = self.c
        # Channel 5 feeds the byte FIFO in 64-bit beats. The ESP command
        # carries the exact length. Never request padding from the producer.
        desc = struct.unpack(">16I", c.cpu.mem_read(ESP_DMA + 4, 64))
        expected = (self.video, 0, 0x431, 1, 0, 0x3F000000, 0, 0x430, 1, 1, 1,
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
        self.video += len(data)
        self.units += 1
        print(f"ESP unit {self.units} bytes={len(data)} DMA={self.transfers}", flush=True)

    def next_request(self, tag):
        if not self.running():
            return None
        if not self.read:
            if self.c.word(DMA + 0x44):
                self.read = self.descriptor()
            elif self.c.word(COMMAND) == 1 and self.c.word(ESP_DMA + 0x44) == 1:
                op = self.c.word(COMMAND + 0x70)
                n = op & 0xFFFFFF
                if op >> 24 != 0x30 or not 0 < n <= 2 << 20:
                    raise ValueError("Unsupported ESP stream request")
                if self.video + n <= self.ends[0]:
                    self.read = Read(self.video, n, self.process)
        if self.read and not self.read.pending:
            return self.read.request(tag)

    def receive(self, body):
        if self.read is None:
            raise ValueError("Unsolicited playback response")
        if self.read.receive(body):
            self.read = None
