#!/usr/bin/env python3
"""qtest: opt-in IMOLA stream-structure layer (cxd90045-imola.gop-fidelity=on).

gop-fidelity=on (needs codec-limits=on) writes the stream structure the ENC_START message
asks for, matched against real XAVC S 4K clips from an ILCE-6400 (real-clip-c0003/c0030/c0031,
2026-12-01): I/P/B pictures from M/N/Nd (w2 +0x0C/+0x10/+0x12) in the real decoding order,
an IDR every Nd with a non-IDR I every N between, POC type 0 with the real POC/frame_num
values, SliceNum (w2 +0x15) slices with the real row split, a PPS with flat-12 scaling lists,
deblocking offsets from the start message, and VUI/HRD fields from the start message.

Checks (no firmware boot; the test plays av-cam's side of the mailbox in guest RAM):
  G.order        3840x2160 M/N/Nd 3/15/30, 8 slices: picture types, frame_num and
                 pic_order_cnt_lsb of 62 pictures equal the real clip C0003, slice starts
                 0/3840/7920/.../28320, nal_ref_idc 0 only on B
  G.stamps       AUG blocks: first pair = PTS (display index + M), second = DTS (coding order)
  G.hd_stock     captured stock HD block (M/N/Nd 3/30/60, SliceNum 4): IDR at 0 and 60,
                 non-IDR I at 30, 4 slices per picture
  G.deblock      deblocking source: none -> constant -6 (class C); tuning block found in
                 guest RAM -> its +0x50/+0x51; extra-param block (DbfMode) -> its alpha/beta
  G.report       the codec-limits report prints the quality fields of the start message
  G.needs_cl     gop-fidelity without codec-limits refuses to start
  G.off          codec-limits=on alone keeps the old I/P stream (no B, IDR every N)
  S.run_sh       run.sh passes gop-fidelity=on only for GOP_FIDELITY=1 with CODEC_LIMITS=1

IMOLA_GOP_DUMP=<dir> writes the G.order and G.hd_stock streams as Annex B .h264 files for
an FFmpeg check (trace_headers, decode errors).
"""
import json
import os
import struct
import subprocess
import sys
import tempfile
import unittest
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from test_qemu_imola_codec_limits import (  # noqa: E402
    AUG_VCL, QEMU, STOCK_W1, STOCK_W2, ES_BASE, Bits, Qtest, Vcd, rate_word, w1_block)

TUNE_PA = 0x03E2807C
TUNE_SIZE = 0x118

# Real clip C0003 (XAVC S 4K 29.97p, M/N/Nd 3/15/30): first 62 pictures in decoding order.
REAL_TYPES = "DBBPBBPBBPBBPBBIBBPBBPBBPBBPBB" * 2 + "DB"
REAL_POC = [0, 30, 31, 3, 1, 2, 6, 4, 5, 9, 7, 8, 12, 10, 11, 15, 13, 14, 18, 16, 17,
            21, 19, 20, 24, 22, 23, 27, 25, 26]
REAL_FN = [0, 1, 1, 1, 2, 2, 2, 3, 3, 3, 4, 4, 4, 5, 5, 5, 6, 6, 6, 7, 7, 7, 8, 8, 8,
           9, 9, 9, 10, 10]
REAL_SLICE_MB = [0, 3840, 7920, 12000, 16080, 20160, 24240, 28320]


def w2_full(m, n, nd, slices, level, target, peak, cpb, nuit=2002, ts=240000,
            vui=(1, 5, 1, 1, 2, 2, 2), hrd_len=(23, 15, 5, 24), tune=None, extra=None):
    """A 0x200-byte w2 block: captured stock 0x40 bytes + VUI/HRD/quality fields."""
    b = bytearray(0x200)
    b[:0x40] = STOCK_W2
    b[0x0C] = m
    struct.pack_into("<HH", b, 0x10, n, nd)
    b[0x15] = slices
    b[0x18] = level
    struct.pack_into("<III", b, 0x24, rate_word(target, 6), rate_word(peak, 6), rate_word(cpb, 4))
    struct.pack_into("<H", b, 0x36, nuit)
    struct.pack_into("<I", b, 0x38, ts)
    b[0x3E] = vui[0]
    b[0x42:0x48] = bytes(vui[1:])
    b[0x48:0x4C] = bytes(hrd_len)
    b[0x50] = 1      # RCmode
    b[0x53] = 0      # PictureQualityMode (stock 4K)
    if tune is not None:
        b[0x74:0x74 + TUNE_SIZE] = tune
    if extra is not None:
        dbf_mode, a, bb = extra
        struct.pack_into("<I", b, 0x1C0, 1)
        b[0x1C0 + 0x0C:0x1C0 + 0x12] = bytes([40, 45, 46, 7, 21, 21])
        b[0x1C0 + 0x2C] = dbf_mode
        struct.pack_into("<bb", b, 0x1C0 + 0x2E, a, bb)
    return bytes(b)


def tune_table(alpha, beta, tag):
    t = bytearray(TUNE_SIZE)
    t[0] = tag
    struct.pack_into("<bb", t, 0x50, alpha, beta)
    return bytes(t)


def nals(data):
    out, i = [], 0
    while i + 4 <= len(data):
        n = struct.unpack(">I", data[i:i + 4])[0]
        out.append(data[i + 4:i + 4 + n])
        i += 4 + n
    return out


def slice_header(nal, log2_fn, log2_poc):
    """first_mb, slice_type, frame_num, poc_lsb, disable_dbf, alpha, beta (CAVLC, this model)."""
    r = Bits(nal[1:])
    ref_idc, ntype = (nal[0] >> 5) & 3, nal[0] & 31
    first_mb, st = r.ue(), r.ue()
    r.ue()
    fn = r.u(log2_fn)
    if ntype == 5:
        r.ue()
    poc = r.u(log2_poc)
    st %= 5
    if st == 1:
        r.u(1)               # direct_spatial_mv_pred_flag
    if st in (0, 1):
        r.u(1)               # num_ref_idx_active_override_flag
        r.u(1)
        if st == 1:
            r.u(1)
    if ref_idc:
        r.u(2) if ntype == 5 else r.u(1)
    r.ue()                   # slice_qp_delta (se, 0)
    idc = r.ue()
    se = lambda v: (v + 1) // 2 if v & 1 else -(v // 2)  # noqa: E731
    a = se(r.ue()) if idc != 1 else 0
    b = se(r.ue()) if idc != 1 else 0
    return dict(ref_idc=ref_idc, type=ntype, first_mb=first_mb, st=st, fn=fn, poc=poc,
                idc=idc, alpha=a, beta=b)


@unittest.skipUnless(QEMU.exists(), f"missing {QEMU}")
class ImolaGopFidelity(unittest.TestCase):
    def run_case(self, w1, w2, pictures, fidelity=True, tables=None, dump=None):
        rep = Path(tempfile.mkdtemp(prefix="imola-gop-")) / "report.jsonl"
        extra = ["-global", "cxd90045-imola.codec-limits=on",
                 "-global", f"cxd90045-imola.codec-report={rep}", "-qtest-log", "/dev/null"]
        if fidelity:
            extra += ["-global", "cxd90045-imola.gop-fidelity=on"]
        q = Qtest(extra)
        aus = []
        self.stamps = []
        try:
            vcd = Vcd(q)
            if tables:
                for i, t in enumerate(tables):
                    q.write(TUNE_PA + i * TUNE_SIZE, t)
            vcd.create()
            self.assertEqual(vcd.start(w1, w2) & 0xFFFF, 0)
            for i in range(pictures):
                ack, nv_off, nv_len, v_off, v_len = vcd.picture(i)
                self.assertEqual(ack & 0xFFFF, 0)
                hi_p, lo_p, hi_d, lo_d = struct.unpack("<IIII", q.read(AUG_VCL + 8, 16))
                self.stamps.append(((hi_p << 32) | lo_p, (hi_d << 32) | lo_d))
                au = q.read(ES_BASE + nv_off, nv_len) if nv_len else b""
                # VCL: read NAL by NAL and skip filler data (type 12) bodies
                pos, end = ES_BASE + v_off, ES_BASE + v_off + v_len
                while pos + 5 <= end:
                    hdr = q.read(pos, 5)
                    n = struct.unpack(">I", hdr[:4])[0]
                    if hdr[4] & 31 != 12:
                        au += q.read(pos, 4 + n)
                    pos += 4 + n
                aus.append(nals(au))
            vcd.stop()
        finally:
            q.close()
        if dump:
            with open(dump, "wb") as f:
                for au in aus:
                    for n in au:
                        f.write(b"\x00\x00\x00\x01" + n)
        events = [json.loads(x) for x in rep.read_text().splitlines()]
        return aus, events

    def dump_path(self, name):
        d = os.environ.get("IMOLA_GOP_DUMP")
        return str(Path(d) / name) if d else None

    def pictures(self, aus, log2_fn, log2_poc):
        pics = []
        for au in aus:
            sl = [slice_header(n, log2_fn, log2_poc) for n in au if n[0] & 31 in (1, 5)]
            self.assertTrue(sl)
            self.assertEqual(len({(s["st"], s["fn"], s["poc"], s["type"]) for s in sl}), 1)
            pics.append(sl)
        return pics

    def test_order_matches_real_4k(self):
        w2 = w2_full(3, 15, 30, 8, 51, 60_000_000, 99_999_744, 104_000_000,
                     nuit=1001, ts=60000)
        aus, ev = self.run_case(w1_block(3840, 2160), w2, 62,
                                dump=self.dump_path("gop_4k.h264"))
        pics = self.pictures(aus, 4, 5)
        types = "".join("D" if p[0]["type"] == 5 else "PBI"[p[0]["st"]] for p in pics)
        self.assertEqual(types, REAL_TYPES)
        self.assertEqual([p[0]["poc"] for p in pics[:30]], REAL_POC)
        self.assertEqual([p[0]["fn"] for p in pics[:30]], REAL_FN)
        for p in pics:
            self.assertEqual([s["first_mb"] for s in p], REAL_SLICE_MB)
            self.assertEqual(p[0]["ref_idc"] == 0, p[0]["st"] == 1)
            self.assertEqual([s["idc"] for s in p], [0, 0, 0, 0, 2, 0, 0, 0])
        self.assertEqual(sum(1 for p in pics if p[0]["type"] == 5), 3)

    def test_timestamps_pts_dts(self):
        # first AUG pair = presentation time, second = decoding time (run g3: av-cam's
        # muxer then writes a composition offset per picture)
        w2 = w2_full(3, 15, 30, 8, 51, 60_000_000, 99_999_744, 104_000_000,
                     nuit=1001, ts=60000)
        self.run_case(w1_block(3840, 2160), w2, 7)
        tick = 180000 * 1001 // 60000
        disp = [0, -2, -1, 3, 1, 2, 6]
        for j, (pts, dts) in enumerate(self.stamps):
            self.assertEqual(dts, 90000 + j * 180000 * 1001 // 60000)
            self.assertEqual(pts, 90000 + (disp[j] + 3) * tick)
            self.assertGreaterEqual(pts, dts)

    def test_hd_stock_block(self):
        w2 = w2_full(3, 30, 60, 4, 42, 50_000_000, 59_998_208, 64_000_000)
        aus, ev = self.run_case(STOCK_W1, w2, 62, dump=self.dump_path("gop_hd.h264"))
        pics = self.pictures(aus, 5, 6)
        idr = [i for i, p in enumerate(pics) if p[0]["type"] == 5]
        i_non_idr = [i for i, p in enumerate(pics) if p[0]["type"] == 1 and p[0]["st"] == 2]
        self.assertEqual(idr, [0, 60])
        self.assertEqual(i_non_idr, [30])
        self.assertTrue(all(len(p) == 4 for p in pics))
        self.assertEqual([s["first_mb"] for s in pics[0]], [0, 17 * 120, 34 * 120, 51 * 120])

    def test_deblock_sources(self):
        w1 = w1_block(1920, 1080)
        cases = [
            (dict(), None, (-6, -6), "constant_C"),
            (dict(tune=tune_table(-4, -4, 7)),
             [tune_table(-6, -6, i) for i in range(7)] + [tune_table(-4, -4, 7)],
             (-4, -4), "tuning_block_0x50"),
            (dict(tune=tune_table(-4, -4, 7), extra=(1, -3, -2)),
             [tune_table(-4, -4, 7)], (-3, -2), "extra_param_dbf"),
        ]
        for kw, tables, want, src in cases:
            with self.subTest(src=src):
                w2 = w2_full(3, 30, 60, 4, 42, 50_000_000, 59_998_208, 64_000_000, **kw)
                aus, ev = self.run_case(w1, w2, 2, tables=tables)
                start = next(e for e in ev if e["ev"] == "enc_start")
                self.assertEqual(start["gop_fidelity"]["deblock_source"], src)
                self.assertEqual(tuple(start["gop_fidelity"]["deblock_div2"]), want)
                sl = slice_header(next(n for n in aus[0] if n[0] & 31 == 5), 5, 6)
                self.assertEqual((sl["alpha"], sl["beta"]), want)
                if src == "tuning_block_0x50":
                    self.assertEqual(start["quality"]["tuning_table"], 7)

    def test_report_quality_fields(self):
        w2 = w2_full(3, 30, 60, 4, 42, 50_000_000, 59_998_208, 64_000_000,
                     extra=(1, -3, -3))
        _, ev = self.run_case(w1_block(1920, 1080), w2, 1, fidelity=False)
        qf = next(e for e in ev if e["ev"] == "enc_start")["quality"]
        self.assertEqual(qf["rc_mode"], 1)
        self.assertEqual(qf["picture_quality_mode"], 0)
        self.assertEqual(qf["max_qp_ipb"], [40, 45, 46])
        self.assertEqual(qf["min_qp_ipb"], [7, 21, 21])
        self.assertEqual(qf["dbf_alpha_beta"], [-3, -3])
        self.assertEqual(qf["vui"]["full_range"], 1)
        self.assertEqual(qf["hrd_len"], [23, 15, 5, 24])
        self.assertEqual(qf["tuning_table"], -1)

    def test_needs_codec_limits(self):
        p = subprocess.run([str(QEMU), "-M", "sony-a6400,movie-codec-hle=on",
                            "-global", "cxd90045-imola.gop-fidelity=on", "-accel", "qtest",
                            "-display", "none", "-monitor", "none", "-serial", "none",
                            "-qtest", "null"], capture_output=True, timeout=60)
        self.assertNotEqual(p.returncode, 0)
        self.assertIn(b"gop-fidelity needs codec-limits=on", p.stderr)

    def test_off_keeps_ip_stream(self):
        w2 = w2_full(3, 15, 30, 8, 51, 60_000_000, 99_999_744, 104_000_000)
        aus, _ = self.run_case(w1_block(1920, 1080), w2, 17, fidelity=False)
        types = [[n[0] & 31 for n in au if n[0] & 31 in (1, 5)] for au in aus]
        self.assertTrue(all(len(t) == 1 for t in types))   # one slice
        self.assertEqual([i for i, t in enumerate(types) if t == [5]], [0, 15])


class RunShGopFidelity(unittest.TestCase):
    def test_run_sh_option(self):
        text = Path("emulators/qemu-a6400/run.sh").read_text()
        self.assertIn("SA+=(-global cxd90045-imola.gop-fidelity=on)", text)
        self.assertIn("GOP_FIDELITY=1 needs CODEC_LIMITS=1", text)


if __name__ == "__main__":
    unittest.main()
