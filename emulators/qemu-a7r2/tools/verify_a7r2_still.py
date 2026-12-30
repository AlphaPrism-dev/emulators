#!/usr/bin/env python3
"""Check one 4.01 simulated 42M RAW+J pair with LibRaw. No preview extraction."""
import argparse
from hashlib import sha256
from pathlib import Path
import subprocess

import numpy as np
from PIL import Image
import rawpy


def check(arw, jpeg, expected=None):
    # The offset changes with the size of the firmware's JPEG preview.
    fields = subprocess.check_output([
        "exiftool", "-n", "-s3", "-StripOffsets", "-StripByteCounts", str(arw.resolve())
    ], text=True).split()
    if len(fields) != 2:
        raise ValueError("expected a single compressed ARW strip")
    start, length = map(int, fields)
    if length != 8000 * 5320 or start < 8 or start + length > arw.stat().st_size:
        raise ValueError("bad 42M strip bounds")
    with arw.open("rb") as stream:
        stream.seek(start)
        digest = sha256(stream.read(length)).hexdigest()
    if expected and digest != expected.lower():
        raise ValueError("ARW strip differs from the supplied FE buffer digest")
    with rawpy.imread(str(arw)) as raw:
        if raw.raw_image.shape != (5320, 8000):
            raise ValueError("unexpected RAW geometry")
        active = raw.raw_image[:5304, :7952]
        if active.min() < 512:
            raise ValueError("values below simulated black in the active area")
        print(f"LibRaw {rawpy.libraw_version}, active range {active.min()}..{active.max()}")
        # The test sensor stores linear RGB samples directly in RGGB order.
        rgb = raw.postprocess(half_size=True, no_auto_bright=True,
                              user_wb=[1, 1, 1, 1], user_sat=15360,
                              output_color=rawpy.ColorSpace.raw,
                              adjust_maximum_thr=0, gamma=(2.4, 12.92))
    preview = Image.fromarray(rgb[:2652, :3976]).resize((960, 640), Image.Resampling.LANCZOS)
    with Image.open(jpeg) as src:
        if src.size != (7952, 5304):
            raise ValueError("unexpected JPEG geometry")
        ref = src.convert("RGB").resize(preview.size, Image.Resampling.LANCZOS)
    error = np.abs(np.asarray(preview, dtype=np.int16) - np.asarray(ref))
    print(f"Strip {start}+{length}, SHA-256 {digest}")
    print(f"960x640 RGB mean absolute difference {error.mean():.3f}/255")
    return preview, error.mean()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("arw", type=Path)
    parser.add_argument("--jpeg", type=Path, help="defaults to the matching .JPG")
    parser.add_argument("--sha256", help="optional digest of the FE frame in guest RAM")
    parser.add_argument("--png", type=Path, help="write a new metadata-free RGB preview")
    parser.add_argument("--max-mae", type=float, default=8.0,
                        help="fixture tolerance for downsampled RGB, default 8")
    args = parser.parse_args()
    image, mae = check(args.arw, args.jpeg or args.arw.with_suffix(".JPG"), args.sha256)
    if args.png:
        with args.png.open("xb") as out:
            image.save(out, format="PNG")
    if not mae <= args.max_mae:
        raise SystemExit("RAW/JPEG difference exceeds tolerance")


if __name__ == "__main__":
    main()
