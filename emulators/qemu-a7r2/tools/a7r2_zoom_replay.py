#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Replay a private ILCE-7RM2 Zoom NR idle or stop snapshot with AlphaPrism E3600028.

Use a trusted prism-research checkout at 0dbc188 on PYTHONPATH. The optional
dependency is used only by this command. This process never connects to QEMU.
"""
import argparse
import hashlib
import json
from pathlib import Path
import struct

STARTUP = "sa_zima_startup_minna1.bin"
ENCODER = "sa_integenc.bin"
ZOOM = "sa_zoom_nr.bin"
IMAGES = {
    STARTUP: (3204, "bdfbebe617c6a6c3ae070ad7ed0c57af8ad64b749da36dc6cd031d995f0b7c38"),
    ENCODER: (393988, "435d09bc99bb0e32b4a20248e480dd5b842ca42aa92cc52a3c510f2700d5ad01"),
    ZOOM: (94212, "768a7744970941a1ae8e425ac16cf9a491d58e453c729d3f9123ec42a1644a1a"),
}


def require(condition, message):
    if not condition:
        raise ValueError(message)


def read_snapshot(raw, *, stop=False):
    require(len(raw) == 0x340, "expected 832 bytes starting at physical 0x83e81a00")
    table, share = raw[0x300:0x338], raw[:512]
    require(struct.unpack_from("<II", table, 44) == (0x40500200, 0x40399700),
            "unrecognized SA3 loader table")
    for field, expected in ((0x1c8, int(stop)), (0x1f8, 2 if stop else 0), (0x1fc, 0)):
        require(struct.unpack_from("<I", share, field)[0] == expected,
                f"expected {expected} at share +{field:#x}")
    if stop:
        require(struct.unpack_from("<I", share, 0x194)[0] == 1 and
                struct.unpack_from("<I", share, 0x1c4)[0] == 0 and
                all(struct.unpack_from("<II", share, pos) == (0xbd2f0800, 0x31800)
                    for pos in (0x1d0, 0x1e8)), "unexpected Zoom NR stop profile")
    return table, share


def programs(z, directory):
    # 4.01 uses SABIN v4. Parse its single image at +512 separately from
    # the ILCE-6400 v5 directory. Reuse the common compact DMA parser.
    def image(name):
        size, digest = IMAGES[name]
        raw = (directory / name).read_bytes()
        require(len(raw) == size and hashlib.sha256(raw).hexdigest() == digest,
                f"{name} differs from ILCE-7RM2 4.01")
        require(struct.unpack_from("<II", raw) == (0x91130aaa, 0x02000004) and
                z.zima.compute_sabin_sum32(raw) == z.word(raw, size - 4),
                f"invalid SABIN v4 header or checksum in {name}")
        return raw[512:]

    zoom = image(ZOOM)
    payload = z.word(zoom, 0x10)
    start, end = struct.unpack_from("<II", zoom, 0x30)
    segments, _ = z.zima.parse_dma_segment_table(
        zoom, z.word(zoom, 0x20), z.word(zoom, 0x24), payload)
    compact = [seg for seg in segments if seg.form == "sram_compact"]
    require([(s.dst_addr, s.size) for s in compact] ==
            [(0, 0x27f0), (0x1600, 0x4000), (0x2600, 0x330)], "unknown worker layout")
    parts = []
    for segment in compact:
        offset = payload + segment.src_offset
        parts.append(zoom[offset:offset + segment.size])
    worker, coeff, constants = parts
    return z.Programs(image(STARTUP), image(ENCODER), ENCODER, zoom,
                      zoom[start:end + 1], worker, (coeff, constants))


def boot(z, images, table, share):
    controller, worker = z.pair(images, z.Inputs(table, share))
    # This build places the Zoom NR state 16 bytes earlier than F01.
    # Replace the pair helper's two controller mappings and writable alias.
    ctrl = z.CTRL
    remove = {ctrl, ctrl + 0x1fe0, ctrl + 0x20001fe0}
    require(sum(r.base in remove for r in controller.regions) == 3,
            "unexpected AlphaPrism controller mapping")
    controller.regions[:] = [r for r in controller.regions if r.base not in remove]
    split = 0x1fd0
    controller.map_region(ctrl, split, images.controller[:split], False)
    controller.map_region(ctrl + split, 0x10000 - split, images.controller[split:])
    controller.regions.append(z.zima.MemoryRegion(
        ctrl + 0x20000000 + split, controller.regions[-1].data, True))
    z.check_regions(controller)
    waits = [0x105e8304, 0x105e8388, 0x5ff0034c, 0x5ff00448,
             0x5ff20148, 0x5ff201f8, 0x5de003ec]
    require([controller.pause() for _ in waits] == waits and worker.pause() == 0xc5c,
            "unexpected startup path")
    require(controller.read_u32(ctrl + 0x2028) == z.SHARE and not controller.stores,
            "unexpected shared memory binding or writes at startup")
    for register, expected in [(0x49e00, 0x03e81d00), (0x49d10, 0x40500280),
                               (0x49d00, 0x00399980), (0x49f20, 0x03e81a00)]:
        require(controller.mmio_reads[register + 12] == expected,
                f"unexpected source for DSP window {register:#x}")
    return controller, worker


def replay(z, images, table, share):
    # Use the measured mailbox values for each fresh pair. No firmware
    # byte or live guest state is changed. WAIT opportunities are inputs.
    controller, _ = boot(z, images, table, share)
    banks = []
    for bank in (1, 0, 1, 0):
        reads, writes = len(controller.loads), len(controller.stores)
        require(controller.pause() == z.CTRL + 0x3ec, "left the idle loop")
        require(controller.loads[reads:] == [(z.CTRL + 0xc0a, z.SHARE + 0x1c8, 0)],
                "unexpected idle request read")
        require(controller.stores[writes:] == [(z.CTRL + 0xbf2, z.SHARE + 0x1cc, bank)],
                "unexpected idle stores")
        banks.append(controller.read_u32(z.SHARE + 0x1cc))

    # Positive control using an independent, constructed mode-0x28 share
    # from E3600028. Neither the real snapshot nor the emulator receives it.
    replay_stop(z, images, table, z.fixture().share)
    return {"snapshot": {"start": 0, "stop": 0, "banks": banks},
            "synthetic_control": {"mode": 40, "start": 1, "stop": 2, "reply": 3}}


def replay_stop(z, images, table, share):
    ctrl, worker = boot(z, images, table, share)
    require(ctrl.pause() == z.CTRL + 0x1974 and ctrl.stores[-1][1:] == (z.COMMAND, 1),
            "missing worker request")
    require(worker.pause() == 0xc80 and worker.stores[-1] == (0xc04, z.RESULT, 0),
            "worker did not complete")
    require(ctrl.pause() == z.CTRL + 0x3ec, "controller did not return to WAIT")
    stores = [(pc - z.CTRL, addr - z.SHARE, value) for pc, addr, value in ctrl.stores
              if z.SHARE <= addr < z.SHARE + len(share)]
    require(stores == [(0xbf2, 0x1cc, 1), (0xc22, 0x1c8, 0), (0xc6a, 0x1f8, 3)],
            "unexpected Zoom NR stop stores")
    return {"start": 1, "stop": 2, "reply": 3, "store_pc": hex(z.CTRL + stores[-1][0])}


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("snapshot", type=Path)
    parser.add_argument("--sabin-dir", required=True, type=Path)
    parser.add_argument("--stop", action="store_true",
                        help="replay a captured pending start 1 and stop 2 from a fresh DSP boot")
    args = parser.parse_args()
    try:
        from tools.research import vcdcodec_sa_zoom as z
    except ImportError as exc:
        parser.error(f"set PYTHONPATH to prism-research 0dbc188 ({exc})")
    z.BOOT, z.TABLE, z.SHARE_PA = 0x105e8200, 0x03e81d00, 0x83e81a00
    try:
        table, share = read_snapshot(args.snapshot.read_bytes(), stop=args.stop)
        run = replay_stop if args.stop else replay
        print(json.dumps(run(z, programs(z, args.sabin_dir), table, share)))
    except (ValueError, OSError, z.zima.ZimaFault) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
