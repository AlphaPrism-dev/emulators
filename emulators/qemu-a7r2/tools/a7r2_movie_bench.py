#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Compare synthetic video modes and storage demand without launching a guest."""
import argparse
import csv
from pathlib import Path
import sys
import tempfile

from a7r2_codec import MODES, Recorder
from a7r2_scene import prepare


def measure(root, scene, preset, window, seconds):
    mode = MODES[preset]
    take = Recorder(root, scene, preset, window, True)
    try:
        for _ in range(round(seconds * mode.fps)):
            take.push()
        result = take.finish()
    finally:
        take.cancel()
    rate = result["video_Mbps"]
    return dict(preset=preset, window=window, frames=result["frames"],
                seconds=result["seconds"], target_Mbps=mode.mbps,
                video_Mbps=round(rate, 5),
                error_pct=round(100 * (rate / mode.mbps - 1), 5),
                required_MB_s=round(result["mux_Mbps"] / 8, 5),
                host_MB_s=round(result["card"]["host_MB_s"], 3),
                audio_delta_ms=round(1000 * (result["audio_seconds"] - result["seconds"]), 4),
                sha256=result["card"]["sha256"])


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("photo", type=Path)
    parser.add_argument("--seconds", type=int, choices=range(1, 11), default=2)
    parser.add_argument("--preset", action="append", choices=MODES)
    parser.add_argument("--keep", type=Path, help="retain every clip and sparse test card here")
    args = parser.parse_args()
    writer = None
    failed = False
    with tempfile.TemporaryDirectory() as tmp:
        scene, _ = prepare(args.photo, Path(tmp))
        for preset in args.preset or MODES:
            for window in ("full", "s35"):
                with tempfile.TemporaryDirectory(dir=tmp) as temp:
                    row = measure(args.keep or Path(temp), scene, preset, window, args.seconds)
                if writer is None:
                    writer = csv.DictWriter(sys.stdout, list(row), lineterminator="\n")
                    writer.writeheader()
                writer.writerow(row)
                sys.stdout.flush()
                failed |= abs(row["error_pct"]) > 5
    if failed:
        raise SystemExit("At least one measured video rate missed the target by over 5%")


if __name__ == "__main__":
    main()
