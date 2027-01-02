#!/usr/bin/env python3
"""Prepare ILCE-7RM2 4.01 from the updater alone (--synthetic) or a logical NAND."""
from __future__ import annotations

import argparse
import binascii
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

ROOT = Path(__file__).resolve().parents[1]
ART = ROOT / "artifacts"
FW = ART / "fw/firmware.tar_unpacked"
DEV = FW / "0700_part_image/dev"
STATE = ART / "state"
RX_PA = 0x83342704  # adjacent slot A and B replies in the 4.01 WBI


def decode_frames(data: bytes) -> bytes:
    """Check both RX slots before changing the power-off bit in slot B."""
    if len(data) != 256 or (data[0], data[128]) != (0x20, 0x30):
        raise ValueError("expected two 128-byte RX frames (0x20, 0x30)")
    for start in (0, 128):
        frame = data[start:start + 128]
        if binascii.crc_hqx(frame[:126], 0xffff) != int.from_bytes(frame[126:], "little"):
            raise ValueError(f"bad CRC in RX slot at offset {start}")
    b = bytearray(data[128:])
    pos, end = 4, 4 + b[2]
    found = False
    while pos < end:
        if end > 126 or pos + 4 > end or pos + 4 + b[pos + 1] > end:
            raise ValueError("invalid slot B TLV length")
        if b[pos] == 3 and b[pos + 1] >= 2:
            b[pos + 5] &= ~0x40
            found = True
        pos += 4 + b[pos + 1]
    if not found:
        raise ValueError("slot B has no power TLV")
    b[126:] = binascii.crc_hqx(b[:126], 0xffff).to_bytes(2, "little")
    return data[:128] + b


def read_frames() -> bytes:
    sys.path.insert(0, str(ROOT / "tools/fwtool.py"))
    from fwtool.sony import wbi

    with (DEV / "nflasha5").open("rb") as src:
        for section in wbi.readWbi(src):
            block = section.contents.read()
            offset = RX_PA - section.physicalAddr
            if 0 <= offset <= len(block) - 256:
                return decode_frames(block[offset:offset + 256])
    raise ValueError("4.01 RX slots missing from nflasha5")


def provision(tmp: Path, dump: Path) -> Path:
    qemu = Path(os.environ.get("A7R2_QEMU", ROOT / "qemu/build/qemu-system-arm")).resolve()
    if dump.stat().st_size != 0x1e300000:
        raise ValueError("unexpected ILCE-7RM2 logical NAND size")
    tokens = (FW / "0800_appli/setting/kemco.txt").read_text().split()
    if tokens[0] != "kemco" or tokens[-1] != "*":
        raise ValueError("unexpected kemco.txt layout")
    args = tokens[1:-1]
    args[args.index("init=/sbin/init")] = "rdinit=/init"
    args[args.index("console=ttynull")] = "console=ttyAM0"
    args.append("amba2.console=1")
    log, image = tmp / "serial.log", tmp / "a7r2.nand"
    subprocess.run([sys.executable, ROOT / "tools/mkinitramfs_a7r2.py",
                    tmp / "prov.cpio", "init_a7r2.sh"], check=True)
    cmd = [qemu, "-M", f"sony-a7r2,research-hle=on,nand=a7r2.nand,provision={dump}",
           "-m", "1024M", "-kernel", DEV / "nflasha3_unpacked_unpacked/vmlinux.bin",
           "-initrd", "prov.cpio", "-append", " ".join(args),
           "-display", "none", "-serial", "file:serial.log", "-monitor", "stdio"]
    with subprocess.Popen(cmd, cwd=tmp, stdin=subprocess.PIPE, stdout=subprocess.DEVNULL) as vm:
        try:
            end = time.monotonic() + 240
            while vm.poll() is None and time.monotonic() < end:
                time.sleep(0.5)
                serial = log.read_bytes() if log.exists() else b""
                if b"a7r2-provision: OK" in serial:
                    vm.communicate(b"quit\n", timeout=15)
                    if vm.returncode == 0 and image.is_file():
                        return image
                    break
                if b"a7r2-provision: FAIL" in serial or b"Kernel panic" in serial:
                    break
            raise RuntimeError("NAND provisioning failed or timed out")
        finally:
            if vm.poll() is None:
                vm.kill()


def main() -> None:
    os.umask(0o077)
    print("Preparing private state with high-level emulation (research-hle=on).")
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--synthetic", action="store_true",
                        help="use only the 4.01 updater and a separate virtual card")
    parser.add_argument("--region", help="updater template name, e.g. CX79500_UC2")
    args = parser.parse_args()
    if args.region is not None and not args.synthetic:
        parser.error("--region requires --synthetic")
    state = STATE
    if args.synthetic:
        from synth_a7r2 import build, region_backup
        from a7r2_sd import mksd
        try:
            region = region_backup(FW, args.region).stem
        except (ValueError, OSError) as exc:
            parser.error(f"{exc}. Check the region and run tools/unpack_a7r2.py first.")
        state = STATE / "synthetic" / region
    state.mkdir(mode=0o700, parents=True, exist_ok=True)
    frames, nand = state / "submicro_frames.bin", state / "a7r2.nand"
    loader = (state if args.synthetic else ART) / "loader.cpio"
    with tempfile.TemporaryDirectory(dir=state) as tmpdir:
        tmp = Path(tmpdir)
        if frames.exists():
            saved = frames.read_bytes()
            if decode_frames(saved) != saved:
                raise ValueError(f"power-off bit still set in {frames}")
        else:
            rx = tmp / frames.name
            rx.write_bytes(read_frames())
            os.link(rx, frames)
        if not loader.exists():
            subprocess.run([sys.executable, ROOT / "tools/mkinitramfs_a7r2.py",
                            tmp / loader.name, "loader_a7r2.sh"], check=True)
            os.link(tmp / loader.name, loader)
        if not nand.exists():
            if args.synthetic:
                dump = tmp / "logical.bin"
                build(FW, dump, region)
            else:
                dump = ART / "dump/NAND.BIN"
                if not dump.is_file():
                    parser.error("For an updater-only boot, use --synthetic.")
            os.link(provision(tmp, dump), nand)
        if args.synthetic:
            card = state / "card.img"
            if not card.exists():
                mksd(tmp / card.name)
                os.link(tmp / card.name, card)
            print(f"Run: A7R2_SYNTHETIC={region} ./tools/run_a7r2.sh "
                  "-icount shift=1,sleep=off -M still-capture=on,sd-uhs-u3=on "
                  "-global cxd90014-aif.lv-source=ramp")
    print(f"Ready: {nand}, {frames}, {loader}")


if __name__ == "__main__":
    main()
