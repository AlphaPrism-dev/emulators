#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""Unpack the supported Sony ILCE-7RM2 4.01 Windows package locally."""
import argparse
import hashlib
import os
from pathlib import Path
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[1]
PACKAGE = "Update_ILCE7RM2V401.exe"
SHA256 = "257690fc2a8e3cc81cc0bfb257de89de3c4cd30c846526fba20c8ebfe2210cb8"
# Sony Packaging Tool stores FirmwareData_ILCE7RM2V401.dat uncompressed.
# These offsets are valid only for the exact distribution identified above.
DAT_START = 454002
DAT_SIZE = 0x0FD12CB0


def extract(package: Path, dat: Path):
    with package.open("rb") as src:
        digest = hashlib.sha256()
        for chunk in iter(lambda: src.read(1024 * 1024), b""):
            digest.update(chunk)
        if digest.hexdigest() != SHA256:
            raise ValueError(f"Unsupported updater. Expected {PACKAGE} with SHA-256 {SHA256}")
        src.seek(DAT_START)
        remaining = DAT_SIZE
        with dat.open("xb") as dst:
            while remaining:
                chunk = src.read(min(1024 * 1024, remaining))
                if not chunk:
                    raise ValueError("Truncated DAT member")
                dst.write(chunk)
                remaining -= len(chunk)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("package", nargs="?", type=Path, default=ROOT / "firmware" / PACKAGE)
    args = parser.parse_args()
    os.umask(0o077)
    output = ROOT / "artifacts/fw"
    if output.exists() and (not output.is_dir() or any(output.iterdir())):
        parser.error(f"Refusing to replace {output}. Move existing files aside first.")
    output.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(dir=output.parent) as tmpdir:
        dat = Path(tmpdir) / "firmware.dat"
        tree = Path(tmpdir) / "fw"
        try:
            extract(args.package, dat)
        except (OSError, ValueError) as exc:
            parser.error(str(exc))
        subprocess.run([sys.executable, str(ROOT / "tools/fwtool.py/fwtool.py"),
                        "unpack", "-f", str(dat), "-o", str(tree)], check=True)
        tree.rename(output)
    print(f"Unpacked into {output}")


if __name__ == "__main__":
    main()
