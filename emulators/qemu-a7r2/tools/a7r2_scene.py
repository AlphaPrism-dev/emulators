#!/usr/bin/env python3
"""Run the simulator with a local photo as the fixed test scene."""
import argparse
from pathlib import Path
import subprocess
import tempfile

from PIL import Image, ImageOps


def prepare(photo, folder):
    """Normalize orientation and strip metadata. The board crops to each frame."""
    with Image.open(photo) as image:
        image = ImageOps.exif_transpose(image).convert("RGB")
        image.thumbnail((8192, 8192), Image.Resampling.LANCZOS)
        ppm, pgm = folder / "still.ppm", folder / "live.pgm"
        image.save(ppm)
        ImageOps.fit(image, (1024, 684)).convert("L").save(pgm)
    return ppm, pgm


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("photo", type=Path)
    parser.add_argument("qemu_args", nargs=argparse.REMAINDER,
                        help="options passed to run_a7r2.sh")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="a7r2-scene-") as temp:
        ppm, pgm = prepare(args.photo, Path(temp))
        script = Path(__file__).resolve().with_name("run_a7r2.sh")
        return subprocess.call([
            str(script), "-icount", "shift=1,sleep=off",
            "-M", "still-capture=on,still-source=file:" + str(ppm).replace(",", ",,"),
            "-global", "cxd90014-aif.lv-source=file:" + str(pgm),
            *args.qemu_args,
        ])


if __name__ == "__main__":
    raise SystemExit(main())
