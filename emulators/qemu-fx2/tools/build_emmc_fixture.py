#!/usr/bin/env python3
"""Build a FIXTURE eMMC image for the sony-fx2 QEMU machine.

This is not a camera dump. It lays out an eMMC from the FX2 firmware update
package only, so the stock init can find a partition table and its filesystems:

  * Layout: firmware/.../0300_partconf/partinf.conf (30 entries, 512-byte
    sectors: start, size, type, flag).
  * Sony partition table ("ptbl") at user-area sector 0, format taken from
    emmc.ko's own defaults (.init.text 0x5e8..0x738): magic "8246"
    (0x36343238), version "2.00" (0x30302e32), entry count at +0x08,
    16-byte {start, size, type, flag} entries at +0x20, 512 bytes total
    (ptbl_part_max = 30, ptbl_sz_bytes = 0x200, ptbl_in_sector = 0).
  * Real partition images from the update: nflasha3, 5, 7, 8, 15.
  * FAT ("type 5") partitions without an image are formatted like the official
    ones (mkfs.fat style: 32 sectors/cluster, 32 reserved, 512 root entries);
    /setting, /lens and /tmp (also /etc, /var) are seeded from 0800_appli/.
  * If the camera dump firmware/Backup.bin exists (git-ignored), it is added
    to /setting (backup.ko's selct_path checks /setting/Backup.bin; run.sh also
    places it in RAM as the bootloader does).
  * Everything else is zero. Other camera-specific truth (calibration, /cert,
    logs) is absent.
  * partinf.conf types/flags are kept verbatim. (Tested and refuted: writing
    the type-4 rootfs as type 5 does not remove its crypt view; init's
    setup_nflash re-links /dev/nflashaN to cnflashaN, so rootfs reads always
    take emmc.ko's decrypt path: va_emmc_do_decrypt -> dma330 -> crypt engine.)

Image layout matches QEMU's eMMC model with two 4 MiB boot partitions:
[boot0 4 MiB][boot1 4 MiB][user area]. The user area is 4 GiB (sparse): QEMU
requires a power-of-two size up to 2 GiB and only 512-byte alignment above it,
and a high-capacity (sector-addressed) part matches real eMMC.

Opt-in policy --no-bluetooth (emulator only, recorded in the manifest): with
no Bluetooth controller on ttyAMA3 the BLE module's constructor fails and
nulls its BTBlog logger, and the next error log dereferences it (STATUS.md,
Milestone 6). The policy makes the logger NULL-safe in the fixture's copy of
/usr/lib/libBTUtils.so: the only two reads of `this` (the module-id byte) in
BTBlogRecord / BTBlogErrorRecord become `mov w0,#3`, so Bluetooth init fails
cleanly and the modules stay loaded (appFw's infra_wrapper_bluetooth::load_im
asserts if they are skipped instead). Cost: every Bluetooth BLOG record carries
module id 3.

Opt-in policy --no-companion-ufp (emulator only, recorded in the manifest):
udtr_ufp_exit in /usr/lib/libupdaterufp.so sends an 8-byte command to the
companion-chip queue 0x912503D0 and then waits in osal_rcv_msg_tmo(.., -1) for a
{same command, status 0} acknowledgement (helpers at 0x1cb0 and 0x2300). With no
companion chip the reply never comes (the a6700 stops here too, E9213). The
policy replaces the two helper calls in udtr_ufp_exit (0x5e3c, 0x5e84) with
`mov w0,#0`, i.e. "acknowledged". Other companion requests are untouched.

Usage: python3 build_emmc_fixture.py [--out PATH] [--no-bluetooth] [--no-companion-ufp]   (needs mtools)
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import struct
import subprocess
import tempfile
from pathlib import Path

HERE = Path(__file__).resolve().parent
REPO = HERE.parents[2]
FW = REPO / "firmware/extracted_FX2_BODYDATA/firmware.tar_unpacked"
PARTINF = FW / "0300_partconf/partinf.conf"
IMAGES = FW / "0700_part_image/dev"
SEEDS = {2: FW / "0800_appli/setting", 18: FW / "0800_appli/lens", 10: FW / "0800_appli/tmp"}
REAL = (3, 5, 7, 8, 15)
BACKUP = REPO / "firmware/Backup.bin"
EXTRA = {2: [BACKUP]}

# (library in /usr/lib, file offset, stock instruction, replacement); r-x offsets == VAs
LDRB_W0_X0, MOV_W0_3 = 0x39400000, 0x52800060
NO_BT_PATCHES = [("libBTUtils.so", 0x3728, LDRB_W0_X0, MOV_W0_3),   # BTBlog::BTBlogRecord
                 ("libBTUtils.so", 0x3784, LDRB_W0_X0, MOV_W0_3)]   # BTBlog::BTBlogErrorRecord
MOV_W0_0 = 0x52800000
NO_CP_UFP_PATCHES = [("libupdaterufp.so", 0x5E3C, 0x97FFEF9D, MOV_W0_0),   # udtr_ufp_exit: bl 0x1cb0
                     ("libupdaterufp.so", 0x5E84, 0x97FFF11F, MOV_W0_0)]   # udtr_ufp_exit: bl 0x2300
USR_LIB = IMAGES / "nflasha15_unpacked/lib"

SECTOR = 512
BOOT_PART = 4 * 1024 * 1024
USER_OFF = 2 * BOOT_PART
PTBL_MAGIC, PTBL_VERSION, PTBL_MAX, PTBL_BYTES = 0x36343238, 0x30302E32, 30, 512
TYPE_FAT = 5


def parse_partinf(path: Path) -> list[tuple[int, int, int, int]]:
    rows = []
    for line in path.read_text(errors="replace").splitlines():
        line = line.strip()
        if not line or line.startswith("#"):
            continue
        start, size, kind, flag = (int(x, 16) for x in line.split(","))
        rows.append((start, size, kind, flag))
    if len(rows) != PTBL_MAX:
        raise ValueError(f"expected {PTBL_MAX} partinf entries, got {len(rows)}")
    return rows


def build_ptbl(rows) -> bytes:
    hdr = struct.pack("<III", PTBL_MAGIC, PTBL_VERSION, len(rows)).ljust(0x20, b"\0")
    body = b"".join(struct.pack("<4I", *r) for r in rows)
    tbl = hdr + body
    assert len(tbl) == PTBL_BYTES, len(tbl)
    return tbl


def sha256(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def make_fat(size_bytes: int, seed: Path | None, work: Path, label: str,
             extra: list[Path] = ()) -> Path:
    img = work / f"{label}.fat"
    with img.open("wb") as f:
        f.truncate(size_bytes)
    subprocess.run(["mformat", "-i", str(img), "-T", str(size_bytes // SECTOR),
                    "-c", "32", "-R", "32", "-r", "32", "-h", "64", "-s", "32", "::"],
                   check=True)
    if seed and seed.is_dir():
        entries = [str(p) for p in sorted(seed.iterdir())]
        if entries:
            subprocess.run(["mcopy", "-s", "-p", "-Q", "-i", str(img), *entries, "::/"],
                           check=True)
    if extra:
        subprocess.run(["mcopy", "-p", "-Q", "-i", str(img), *map(str, extra), "::/"],
                       check=True)
    return img


def copy_into(disk, src: Path, offset: int, limit: int) -> None:
    size = src.stat().st_size
    if size > limit:
        raise ValueError(f"{src.name} ({size} B) exceeds its slot ({limit} B)")
    disk.seek(offset)
    with src.open("rb") as f:
        shutil.copyfileobj(f, disk, 16 << 20)


def patch_libs(disk, part_off: int, src: Path, patches, policy: str) -> list[dict]:
    """Apply (library, offset, stock, new) patches to the ext2 image's copies.

    Each site is found through the file's 1 KiB block (the image's ext2 block
    size), which must occur exactly once in the partition and still hold the
    stock word; otherwise nothing is written.
    """
    image = src.read_bytes()
    sites = []
    for name, off, stock, new in patches:
        lib = (USR_LIB / name).read_bytes()
        block = lib[off & ~0x3FF:(off & ~0x3FF) + 0x400]
        first = image.find(block)
        if first < 0 or image.find(block, first + 1) >= 0:
            raise RuntimeError(f"{policy}: block of {name}+{off:#x} not unique in nflasha15")
        at = first + (off & 0x3FF)
        if struct.unpack_from("<I", image, at)[0] != stock:
            raise RuntimeError(f"{policy}: unexpected word at {name}+{off:#x}")
        sites.append(dict(library=name, lib_offset=off, partition_offset=at,
                          old=f"{stock:#010x}", new=f"{new:#010x}"))
    for s in sites:
        disk.seek(part_off + s["partition_offset"])
        disk.write(struct.pack("<I", int(s["new"], 16)))
    return sites


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--out", type=Path, default=REPO / "artifacts/qemu-fx2/emmc-fixture.img")
    ap.add_argument("--no-bluetooth", action="store_true",
                    help="opt-in: NULL-safe Bluetooth logger so BT init fails cleanly (see module docstring)")
    ap.add_argument("--no-companion-ufp", action="store_true",
                    help="opt-in: acknowledge udtr_ufp_exit's two companion-chip requests (see docstring)")
    args = ap.parse_args()

    rows = parse_partinf(PARTINF)
    user_end = max(s + n for s, n, _, _ in rows) * SECTOR
    user_size = max(1 << (user_end - 1).bit_length(), 4 << 30)
    total = USER_OFF + user_size
    args.out.parent.mkdir(parents=True, exist_ok=True)
    tmp_out = args.out.with_suffix(".partial")
    manifest = dict(kind="FIXTURE (not a camera dump)", partinf=str(PARTINF),
                    partinf_sha256=sha256(PARTINF), total_bytes=total,
                    user_area_offset=USER_OFF, ptbl=dict(magic="8246", version="2.00",
                    count=len(rows), sector=0), partitions=[])

    with tempfile.TemporaryDirectory() as td, tmp_out.open("wb") as disk:
        disk.truncate(total)
        disk.seek(USER_OFF)
        disk.write(build_ptbl(rows))
        for idx, (start, size, kind, flag) in enumerate(rows, 1):
            off, slot = USER_OFF + start * SECTOR, size * SECTOR
            entry = dict(device=f"nflasha{idx}", start=start, size=size, type=kind, flag=flag)
            if not size:
                entry["content"] = "empty slot"
            elif idx in REAL:
                src = IMAGES / f"nflasha{idx}"
                copy_into(disk, src, off, slot)
                entry.update(content="update image", source=str(src), sha256=sha256(src),
                             bytes=src.stat().st_size)
                if idx == 15 and args.no_bluetooth:
                    entry["policy_no_bluetooth"] = patch_libs(disk, off, src, NO_BT_PATCHES,
                                                              "--no-bluetooth")
                if idx == 15 and args.no_companion_ufp:
                    entry["policy_no_companion_ufp"] = patch_libs(disk, off, src, NO_CP_UFP_PATCHES,
                                                                  "--no-companion-ufp")
                policies = [k[len("policy_"):] for k in entry if k.startswith("policy_")]
                if policies:
                    entry["content"] = "update image + opt-in policies: " + ", ".join(policies)
            elif kind == TYPE_FAT:
                seed = SEEDS.get(idx)
                extra = [f for f in EXTRA.get(idx, []) if f.is_file()]
                fat = make_fat(slot, seed, Path(td), f"nflasha{idx}", extra)
                copy_into(disk, fat, off, slot)
                entry["content"] = f"FAT, seeded from {seed}" if seed else "FAT, empty"
                if extra:
                    entry["extra"] = [dict(source=str(f), sha256=sha256(f)) for f in extra]
            else:
                entry["content"] = "zero"
            manifest["partitions"].append(entry)
            print(f"nflasha{idx:<2} @{start:#09x} {slot / 2**20:8.2f} MiB  {entry['content']}")
    tmp_out.replace(args.out)
    (args.out.with_suffix(".json")).write_text(json.dumps(manifest, indent=2) + "\n")
    print(f"wrote {args.out} ({total / 2**30:.2f} GiB, sparse) + manifest")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
