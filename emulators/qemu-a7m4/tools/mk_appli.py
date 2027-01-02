#!/usr/bin/env python3
"""Extract the 0800_appli tree from a decrypted Sony UDTRFIRM plaintext image (plain.bin).

The updater writes these files onto the camera's VFAT partitions:
  tmp/     -> nflasha10 (/tmp, /etc, /var: fonts, /etc/passwd, sshd config)
  setting/ -> nflasha2  (/setting)
  lens/    -> nflasha18 (/lens)

Usage:
  tools/mk_appli.py [plain.bin] [out-dir]
"""
import struct
import sys
import tarfile
import zlib
from pathlib import Path

HERE = Path(__file__).resolve().parents[1]
PREFIX = "0800_appli/"


def read_udtrfirm_tar_bounds(stream, file_size: int) -> tuple[int, int]:
    hdr = stream.read(512)
    if len(hdr) != 512 or hdr[:8] != b"UDTRFIRM":
        raise SystemExit("error: input is not a decrypted UDTRFIRM image (expected 'UDTRFIRM' magic)")
    if struct.unpack_from("<I", hdr, 8)[0] != (zlib.crc32(hdr[12:]) & 0xFFFFFFFF):
        raise SystemExit("error: UDTRFIRM header CRC32 mismatch")
    offset, length, _ = struct.unpack_from("<III", hdr, 48)
    if not (512 <= offset <= offset + length <= file_size):
        raise SystemExit(f"error: invalid tar bounds offset={offset} length={length} size={file_size}")
    return offset, length


def main() -> int:
    plain = Path(sys.argv[1]) if len(sys.argv) > 1 else HERE / "inputs/fw602/plain.bin"
    out = Path(sys.argv[2]) if len(sys.argv) > 2 else HERE / "inputs/fw602/appli"
    if not plain.is_file():
        raise SystemExit(f"error: {plain} not found")

    file_size = plain.stat().st_size
    n = 0
    with plain.open("rb") as f:
        offset, length = read_udtrfirm_tar_bounds(f, file_size)
        f.seek(offset)
        with tarfile.open(fileobj=f, mode="r|") as archive:
            for member in archive:
                name = member.name.removeprefix("./")
                if not member.isfile():
                    continue
                if not name.startswith(PREFIX) or name.startswith(PREFIX + "usr/"):
                    continue
                rel = Path(name[len(PREFIX):])
                if rel.is_absolute() or ".." in rel.parts:
                    continue
                if member.offset_data + member.size > length:
                    raise SystemExit(f"error: member {name} exceeds firmware region")
                src = archive.extractfile(member)
                if src is None:
                    continue
                dst = out / rel
                dst.parent.mkdir(parents=True, exist_ok=True)
                dst.write_bytes(src.read())
                n += 1
    print(f"{n} files -> {out}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
