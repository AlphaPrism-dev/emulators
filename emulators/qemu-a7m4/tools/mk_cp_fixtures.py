#!/usr/bin/env python3
"""Build the CP standalone fixtures under inputs/cp/fixtures from inputs/cp and the camera Backup.

- rec-table.bin / bksb.bin: the loader's boot-ROM record table (0xFE040050) and empty LBK
  table (0xFE048800), same shape as AlphaPrism E9244 (byte-identical: loader_spi is the same file).
- Backup-BB.bin: dual map-B copy (map B at 0x0 and 0x150000), default CP fixture for cp_run.sh.
- Backup-BA.bin: map B at 0x0 and map A at 0x150000 (carries map-A items such as 0x7B0018/19).
- Backup-mapB.bin: BK4 item 0xFA0182 -> {0x09A08E00, 8} (DmmCfg preload), the value the
  Backup's own map-B copy holds.
- Backup-6c7b-mapB.bin: plus 0xFA006C -> 0x5_00000000 and 0xFA007B -> 0x8_09139000
  (the latter also present in the Backup's map-B copies), as in AlphaPrism E9297/E9311.
"""
import hashlib, os, struct, sys
from pathlib import Path
R = Path(__file__).resolve().parent.parent
for _cand in (
    os.environ.get("PRISM_RESEARCH"),
    R / "third_party/prism-research",
    R.parent.parent.parent / "prism-research",
):
    if _cand and (Path(_cand) / "tools/research/a6700_cp_backup_overlay.py").is_file():
        sys.path.insert(0, str(Path(_cand)))
        break
else:
    sys.path.insert(0, str(R / "third_party/prism-research"))
from tools.research.a6700_cp_backup_overlay import locate_item  # noqa: E402
I = R / "inputs"; F = I / "cp/fixtures"; F.mkdir(parents=True, exist_ok=True)
ldr = (I / "cp/loader_spi.bin").read_bytes()
assert ldr[0x3F20:0x3F28] == bytes.fromhex("e0031f2ac0035fd6"), "loader_spi callback mismatch"
rec = bytearray(0x180)
for i, v in enumerate([0, 0xFE04CF20, 0xFE080000, 0xFE048800, 0, 0]):
    struct.pack_into("<I", rec, i * 0x40, v)
(F / "rec-table.bin").write_bytes(rec)
(F / "bksb.bin").write_bytes(struct.pack("<II", 0x42534B42, 0))
orig = (I / "camera/setting/Backup.bin").read_bytes()
# Camera Backup.bin holds map A (BK4 @ +0x0C) followed by map B (second BK4 @ map_b + 0x0C).
bk4_1 = orig.find(b"BK4\x00", 0x10)
assert bk4_1 > 0x10, "second BK4 header (map B) not found in Backup.bin"
map_b_off = bk4_1 - 0x0C
map_a = orig[:map_b_off]
map_b = orig[map_b_off:]
SLOT_STRIDE = 0x150000
assert len(map_b) <= SLOT_STRIDE, f"map B ({len(map_b):#x}) exceeds slot stride {SLOT_STRIDE:#x}"
pad = b"\xff" * (SLOT_STRIDE - len(map_b))
(F / "Backup-BB.bin").write_bytes(map_b + pad + map_b)
(F / "Backup-BA.bin").write_bytes(map_b + pad + map_a)
d = bytearray(orig)
def put(item, val, expect):
    r = locate_item(bytes(d), 0xFA, item)
    assert r["payload"] == expect, (hex(item), r["payload"].hex())
    d[r["payload_offset"]:r["payload_offset"] + 8] = struct.pack("<Q", val)
put(0x182, 0x8_09A08E00, bytes.fromhex("00400c1104000000"))
(F / "Backup-mapB.bin").write_bytes(d)
put(0x6C, 0x5_00000000, b"\xff" * 8); put(0x7B, 0x8_09139000, b"\xff" * 8)
(F / "Backup-6c7b-mapB.bin").write_bytes(d)
for n in ("rec-table.bin", "bksb.bin", "Backup-BB.bin", "Backup-BA.bin", "Backup-mapB.bin", "Backup-6c7b-mapB.bin"):
    print(hashlib.sha256((F / n).read_bytes()).hexdigest(), n)
