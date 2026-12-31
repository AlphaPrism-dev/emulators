#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay the ILCE-7RM2 4.01 Beaune boot sequence offline. See docs/MOVIES.md."""

import argparse
import ctypes
from hashlib import sha256
import json
import mmap
from pathlib import Path
import struct


IMAGES = {
    "ipl.bin": (18892, "acdd031e508b90aa6054ca2dbb42d5ea08d61eda017aa42716149e4855a8bbb6"),
    "firmware.bin": (2953492, "a57aa8b4b717f9040dc9d761aa0ae92da4121a2a52b866669c5f73d58d49c504"),
}
ENTRY = 0x80000300
LOADER = 0x1FC00000
DMA = 0x5C018000
BOOT_BUSY = 0x5C00A408
MAILBOX = 0x5C004080
# ARM little-endian words captured in BAR4 after bdrv_driver_boot_beaune.
HANDOFF = struct.pack("<9I", 0x94000000, 0, 0x4000000, 0, 0x80000000, 0, 0x20000000, 0, 0)


def load_image(directory, name):
    length, digest = IMAGES[name]
    with (directory / name).open("rb") as stream:
        data = stream.read(length + 1)
    if len(data) != length or sha256(data).hexdigest() != digest:
        raise ValueError(f"Expected the ILCE-7RM2 4.01 version of {name}")
    return data


def transfers(firmware):
    """Independently decode the header to check every IPL DMA request."""
    if len(firmware) < 256 or firmware[-4:] != b"EndM":
        raise ValueError("Invalid Beaune image trailer or size")
    yield 0, 0x07000000, 256
    pos = 256
    for offset in range(16, 256, 12):
        src, size, dest = struct.unpack_from(">III", firmware, offset)
        if src != pos:
            raise ValueError("Unexpected Beaune section offset")
        if not size:
            if dest or pos != len(firmware) - 4:
                raise ValueError("Unexpected end of section table")
            return
        pos += size
        if pos > len(firmware) - 4 or not 0x80000000 <= dest <= 0x80500000 - size:
            raise ValueError("Invalid Beaune section range")
        yield src, dest - 0x80000000, size
    raise ValueError("Missing section terminator")


def map_ram(cpu, uc, ram, offset=0):
    # Each MIPS core sees its image at physical zero. Keep the backing
    # allocation alive for the lifetime of every Unicorn mapping.
    cpu.beaune_ram = ram
    buf = ctypes.c_char.from_buffer(ram, offset)
    cpu.mem_map_ptr(0, len(ram) - offset, uc.UC_PROT_ALL, ctypes.addressof(buf))


def worker(cpu, index, uc, reg):
    """Run one of the three programs selected by the controller's reset registers."""
    bank = 0x5C012000 + 0x2000 * index
    loader, image = struct.unpack(">II", cpu.mem_read(bank + 0x84, 8))
    if (loader, image) != ((0x2BA000, 0x2BB000), (0x335000, 0x336000),
                           (0x3B0000, 0x3B2000))[index]:
        raise ValueError("Unexpected worker image selection")
    if any(cpu.mem_read(bank + 0x80, 4)):
        raise ValueError("Worker held in reset")

    mbp = index < 2
    base = 0x18000000 if mbp else 0x10000000
    core = new_cpu(uc)
    map_ram(core, uc, cpu.beaune_ram, image)
    core.mem_map(LOADER, 0x10000)
    core.mem_map(base, 0x10000)
    core.mem_write(LOADER, bytes(cpu.mem_read(loader, 0x8A8 if mbp else 0x89C)))
    # Bit 1 is tested before the two outgoing words and send strobe.
    core.mem_write(base + 0x10, struct.pack(">I", 2))
    local = {}

    def control(machine, pc, size, user):
        op = int.from_bytes(machine.mem_read(pc & 0x1FFFFFFF, 4), "big")
        value = machine.reg_read(reg.UC_MIPS_REG_0 + ((op >> 16) & 31))
        if mbp and op & 0xFFE0F000 == 0xB0E00000:
            local[op & 0xFFF] = value  # UCP_WR, E3600003
        elif not mbp and op & 0xFFE0FFFF == 0x70000026:
            local["ic"] = value
        else:
            raise ValueError(f"Unexpected control instruction at {pc:#x}")
        machine.reg_write(reg.UC_MIPS_REG_PC, pc + 4)

    if mbp:
        # Each MBP relocates its own first 96 KiB into local memory.
        target = (0x8FD25000, 0x8FCAA000)[index]
        if index == 1:
            # CP0 register 22 selects the MBP-local view of shared RAM.
            # 0x8002ba70 selects 0x336000 for MBP1, 0x2bb000 for MBP0.
            def worker_id(machine, pc, size, user):
                op, = struct.unpack(">I", machine.mem_read(pc & 0x1FFFFFFF, 4))
                if op & 0xFFE0FFFF != 0x4000B000:
                    raise ValueError("Unexpected MBP identity register")
                machine.reg_write(reg.UC_MIPS_REG_0 + ((op >> 16) & 31), 2)
                machine.reg_write(reg.UC_MIPS_REG_PC, pc + 4)

            for pc in (0x800205A8, 0x8002A818, 0x80020B80):
                core.hook_add(uc.UC_HOOK_CODE, worker_id, begin=pc, end=pc)
        core.mem_map(target & 0x1FFFFFFF, 0x18000)
        custom = (target + 0xE3C, target + 0xE84)
        halt = target + 0x1E4
    else:
        custom = (0x80042E44, 0x80042E5C)
        halt = 0x80042E2C
    for pc in custom:
        core.hook_add(uc.UC_HOOK_CODE, control, begin=pc, end=pc)
    core.hook_add(uc.UC_HOOK_CODE, stop_at_halt, begin=halt, end=halt)
    core.emu_start(0xBFC00000, 0, timeout=4_000_000, count=1_000_000)
    if (core.reg_read(reg.UC_MIPS_REG_PC) != halt or
            core.mem_read(halt & 0x1FFFFFFF, 4) != struct.pack(">I", 0x70000000) or
            core.mem_read(base + 0x10, 4) != struct.pack(">I", 1)):
        raise ValueError(f"Worker {index} did not issue a boot strobe and halt")
    from a7r2_beaune_link import Worker
    return Worker(core, uc, reg, index, base, halt, local)


def stop_at_halt(machine, pc, size, user):
    machine.emu_stop()


def new_cpu(uc):
    def translate(machine, addr, access, entry, user):
        if 0x80000000 <= addr < 0xC0000000:
            addr &= 0x1FFFFFFF
        entry.paddr = addr & ~4095
        entry.perms = uc.UC_PROT_ALL
        return True

    cpu = uc.Uc(uc.UC_ARCH_MIPS, uc.UC_MODE_MIPS32 | uc.UC_MODE_BIG_ENDIAN)
    cpu.ctl_set_tlb_mode(uc.UC_TLB_VIRTUAL)
    cpu.hook_add(uc.UC_HOOK_TLB_FILL, translate)
    return cpu


def replay(directory, strap, *, workers=False, handoff=HANDOFF, on_ready=None):
    if strap not in (0, 0x20):
        raise ValueError("Unknown boot experiment")
    ipl = load_image(directory, "ipl.bin")
    fw = load_image(directory, "firmware.bin")
    expected = list(transfers(fw))
    import unicorn as uc
    from unicorn import mips_const as reg

    if handoff != HANDOFF or (workers and strap != 0x20):
        raise ValueError("Unsupported Beaune handoff or worker configuration")
    cpu = new_cpu(uc)
    stages = []
    seen = []
    ic = []
    busy_reads = 0

    if workers:
        map_ram(cpu, uc, mmap.mmap(-1, 128 << 20))
    else:
        cpu.mem_map(0, 128 << 20)
    cpu.mem_map(LOADER, 0x10000)
    cpu.mem_map(0x10000000, 0x10000)
    cpu.mem_map(0x11000000, 0x10000)
    cpu.mem_map(0x5C000000, 0x100000)
    cpu.mem_map(0x60000000, 4 << 20)
    cpu.mem_write(LOADER, ipl)
    cpu.mem_write(LOADER + 0x5FD0, handoff)
    cpu.mem_write(0x60000000, fw)
    cpu.mem_write(0x5C006200, struct.pack(">I", strap))
    cpu.mem_write(MAILBOX, struct.pack("<I", 64))  # Assumed transmit capacity

    def word(addr):
        return int.from_bytes(cpu.mem_read(addr, 4), "big")

    def poll_boot(machine, access, addr, size, value, user):
        nonlocal busy_reads
        if word(addr) & 1:
            busy_reads += 1
            if busy_reads == 2:  # Estimated self-clear latency
                cpu.mem_write(addr, struct.pack(">I", word(addr) & ~1))

    def dma_status(machine, access, addr, size, value, user):
        if word(DMA + 0x2C4) != 1:
            raise ValueError("DMA status read without a channel 0 start")
        src = word(DMA + 0x284) - 0x40000000
        dst = word(DMA + 0x298)
        count = word(DMA + 0x2B0)
        if len(seen) >= len(expected) or (src, dst, count) != expected[len(seen)]:
            raise ValueError(f"Unexpected transfer {src:#x} -> {dst:#x}, {count} bytes")
        cpu.mem_write(dst, bytes(cpu.mem_read(0x60000000 + src, count)))
        seen.append((src, dst, count))
        cpu.mem_write(DMA + 0x2C4, bytes(4))
        cpu.mem_write(addr, struct.pack(">I", 1))

    def progress(machine, access, addr, size, value, user):
        stages.append(value)

    cpu.hook_add(uc.UC_HOOK_MEM_READ, poll_boot, begin=BOOT_BUSY, end=BOOT_BUSY)
    cpu.hook_add(uc.UC_HOOK_MEM_READ, dma_status, begin=DMA + 0x30, end=DMA + 0x30)
    cpu.hook_add(uc.UC_HOOK_MEM_WRITE, progress, begin=0x10000004, end=0x10000004)

    # CXD MTIC and WSBW semantics follow AlphaPrism E3600003. Instructions
    # remain in the original image. Handle a JAL and its delay slot together.
    def custom(machine, pc, size, insn):
        op, target = insn
        source = cpu.reg_read(reg.UC_MIPS_REG_0 + ((op >> 16) & 31))
        if op & 63 == 0x26:
            ic.append(source)  # No asynchronous interrupts during this replay
        else:
            rd = reg.UC_MIPS_REG_0 + ((op >> 11) & 31)
            cpu.reg_write(rd, int.from_bytes(source.to_bytes(4, "big"), "little"))
        if target is not None:
            cpu.reg_write(reg.UC_MIPS_REG_RA, pc + 8)
        cpu.reg_write(reg.UC_MIPS_REG_PC, target if target is not None else pc + 4)

    def install(base, data, start, end):
        for offset in range(start, end, 4):
            op = struct.unpack_from(">I", data, offset)[0]
            if op & 0xFFE0FFFF != 0x70000026 and op & 0xFFE007FF != 0x7C0000E0:
                continue
            address = base + offset
            prev = struct.unpack_from(">I", data, offset - 4)[0] if offset else 0
            target = None
            if prev >> 26 == 3:
                target = (address & 0xF0000000) | ((prev & 0x3FFFFFF) << 2)
                address -= 4
            cpu.hook_add(uc.UC_HOOK_CODE, custom, (op, target), begin=address, end=address)

    def execute(start, stop, budget):
        # A concurrent QEMU run can leave the IPL midway through its
        # copies at the old wall timeout. Keep the instruction cap.
        cpu.emu_start(start, stop, timeout=60_000_000, count=budget)
        actual = cpu.reg_read(reg.UC_MIPS_REG_PC)
        if actual != stop:
            raise ValueError(f"Replay stopped at {actual:#x}, expected {stop:#x}")

    install(0x9FC00000, ipl, 0, 0x4200)
    execute(0xBFC00000, ENTRY, 16_000_000)
    if seen != expected or len(seen) != 10 or not stages or stages[-1] != 0x55:
        raise ValueError("Incomplete IPL transfer sequence")
    if not ic or ic != [0, 1] * (len(ic) // 2):
        raise ValueError("Unexpected interrupt control sequence")
    for src, dst, size in seen:
        if cpu.mem_read(dst, size) != fw[src:src + size]:
            raise ValueError(f"Content mismatch at {dst:#x}")

    # Unicorn 2.1.4 can execute the target prologue twice after a store
    # in a jump delay slot. Execute the JAL and progress store as a pair.
    def notify(machine, pc, size, user):
        target = (pc & 0xF0000000) | ((word(pc & 0x1FFFFFFF) & 0x3FFFFFF) << 2)
        value = cpu.reg_read(reg.UC_MIPS_REG_S0)
        cpu.mem_write(0x10000004, struct.pack(">I", value))
        stages.append(value)
        cpu.reg_write(reg.UC_MIPS_REG_RA, pc + 8)
        cpu.reg_write(reg.UC_MIPS_REG_PC, target)

    cpu.hook_add(uc.UC_HOOK_CODE, notify, begin=0x80004388, end=0x80004388)
    text = memoryview(fw)[256:]
    install(0x80000000, text, 0, 0x22000)
    install(0x80000000, text, 0x39600, 0x39800)
    install(0x80000000, text, 0x170960, 0x170AE0)
    execute(ENTRY, 0x80006A0C, 3_000_000)
    if stages[-2:] != [0x30, 0x31]:
        raise ValueError("Missing main firmware progress markers")
    if strap == 0:
        execute(0x80006A0C, 0x8001B0F4, 4_000_000)
        payload = cpu.mem_read(0x5C005240, 32)
        if (cpu.mem_read(MAILBOX + 4, 4) != struct.pack("<I", 1) or
                struct.unpack_from("<I", payload)[0] != 0x08400000 or
                struct.unpack_from("<I", payload, 12)[0] & 0xffff != 0x1a5):
            raise ValueError("Missing diagnostic packet or mailbox strobe")
        outcome = "diagnostic mailbox write"
    else:
        execute(0x80006A0C, 0x8000057C, 4_000_000)
        if word(0x5A4) != 0x70000000 or word(MAILBOX + 4):
            raise ValueError("Unexpected scheduler state")
        outcome = "scheduler idle path"
    details = {}
    if workers:
        from a7r2_beaune_link import Controller
        device = Controller(cpu, uc, reg)
        details = device.boot(worker)
        outcome = "version packet"
        if on_ready:
            on_ready(device)
    return {"strap": hex(strap), "dma_transfers": len(seen), "verified_segments": len(seen) - 1,
            "entry": hex(ENTRY), "mtic_writes": len(ic), "stages": [hex(v) for v in stages],
            "outcome": outcome, **details}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--workers", action="store_true", help="Run the three worker images too")
    parser.add_argument("directory", type=Path, help="Local 4.01 beaune directory")
    args = parser.parse_args()
    try:
        for strap in (0, 0x20):
            print(json.dumps(replay(args.directory, strap, workers=args.workers and strap != 0)))
    except (OSError, ValueError, ImportError) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
