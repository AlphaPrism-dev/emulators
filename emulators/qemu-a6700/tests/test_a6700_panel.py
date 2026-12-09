"""Hermetic tests for the ILCE-6700 panel (tools/a6700_panel.py).

No QEMU, no WSL, no real run directory: temporary directories stand in for the run root, the
pair root and /proc, and the HTTP server binds 127.0.0.1 on an ephemeral port.
"""

import importlib.util
import json
import struct
import tempfile
import threading
import unittest
import urllib.error
import urllib.request
import zlib
from http.server import ThreadingHTTPServer
from pathlib import Path


QEMU_A6700 = Path(__file__).resolve().parents[1]      # emulators/qemu-a6700
PANEL_DIR = QEMU_A6700 / "tools"


def _load_panel():
    spec = importlib.util.spec_from_file_location("a6700_panel", PANEL_DIR / "a6700_panel.py")
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


panel = _load_panel()


def _read_png(data):
    """Return (width, height, colour type, RGBA-or-RGB rows) of a PNG made by the panel."""
    assert data[:8] == b"\x89PNG\r\n\x1a\n"
    pos, chunks = 8, {}
    while pos < len(data):
        n, = struct.unpack(">I", data[pos:pos + 4])
        kind = data[pos + 4:pos + 8]
        body = data[pos + 8:pos + 8 + n]
        crc, = struct.unpack(">I", data[pos + 8 + n:pos + 12 + n])
        assert crc == zlib.crc32(kind + body) & 0xFFFFFFFF, "bad CRC"
        chunks.setdefault(kind, b"")
        chunks[kind] += body
        pos += 12 + n
    w, h, depth, ctype = struct.unpack(">IIBB", chunks[b"IHDR"][:10])
    assert depth == 8
    raw = zlib.decompress(chunks[b"IDAT"])
    stride = w * 4 + 1
    assert len(raw) == stride * h
    rows = [raw[y * stride + 1: (y + 1) * stride] for y in range(h)]
    assert all(raw[y * stride] == 0 for y in range(h)), "filter must be 0"
    return w, h, ctype, rows


class Rgba4444Tests(unittest.TestCase):
    def test_nibbles_map_to_rgba_and_stride_is_respected(self):
        # 2x2 window, stride 3 pixels: the third column of each row is padding and must be ignored.
        px = {(0, 0): 0xF000, (1, 0): 0x0F0F, (0, 1): 0x1234, (1, 1): 0x0000}
        raw = bytearray(3 * 2 * 2)
        for (x, y), v in px.items():
            raw[(y * 3 + x) * 2:(y * 3 + x) * 2 + 2] = struct.pack("<H", v)
        raw[(0 * 3 + 2) * 2:(0 * 3 + 2) * 2 + 2] = struct.pack("<H", 0xFFFF)   # padding
        w, h, ctype, rows = _read_png(panel.rgba4444_to_png(bytes(raw), 2, 2, 3))
        self.assertEqual((w, h, ctype), (2, 2, 6))
        self.assertEqual(bytes(rows[0][0:4]), bytes([0xFF, 0, 0, 0]))        # R=F, A=0
        self.assertEqual(bytes(rows[0][4:8]), bytes([0, 0xFF, 0, 0xFF]))     # G=F, A=F
        self.assertEqual(bytes(rows[1][0:4]), bytes([0x11, 0x22, 0x33, 0x44]))
        self.assertEqual(bytes(rows[1][4:8]), bytes([0, 0, 0, 0]))

    def test_short_raw_is_refused(self):
        with self.assertRaises(ValueError):
            panel.rgba4444_to_png(b"\0" * 4, 2, 2, 2)


def _frame(scan, draw, raw_bytes=8, raw_len=None, fmt="rgba4444"):
    name = f"surf0-c{draw:04d}-draw{draw:016d}-2x2-{fmt}"
    (scan / (name + ".raw")).write_bytes(b"\x01" * (raw_bytes if raw_len is None else raw_len))
    meta = {"raw_file": name + ".raw", "raw_bytes": raw_bytes, "draw_count": draw,
            "width": 2, "height": 2, "stride_px": 2, "format": fmt,
            "guest_time_ns": draw * 1000, "surface_index": 0,
            "analysis": {"all_zero": False}}
    (scan / (name + ".json")).write_text(json.dumps(meta))


class FrameTests(unittest.TestCase):
    def test_newest_complete_frame_wins_and_partial_is_skipped(self):
        with tempfile.TemporaryDirectory() as d:
            scan = Path(d)
            _frame(scan, 2)
            _frame(scan, 10)
            _frame(scan, 11, raw_len=3)          # raw still being written: short
            found = panel.newest_frame(str(scan))
            self.assertEqual(found[0]["draw_count"], 10)

    def test_json_without_raw_is_skipped_and_empty_dir_is_none(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertIsNone(panel.newest_frame(d))
            _frame(Path(d), 3)
            (Path(d) / "surf0-c0004-draw0000000000000004-2x2-rgba4444.json").write_text("{}")
            self.assertEqual(panel.newest_frame(d)[0]["draw_count"], 3)

    def test_frames_cache_converts_once_per_frame(self):
        with tempfile.TemporaryDirectory() as d:
            _frame(Path(d), 5)
            cache = panel.Frames()
            png1, meta1 = cache.get(d)
            png2, _ = cache.get(d)
            self.assertIs(png1, png2)
            self.assertEqual(meta1["draw_count"], 5)


class ProcessAndLogTests(unittest.TestCase):
    def test_harness_pids_match_exact_run_dir_only(self):
        with tempfile.TemporaryDirectory() as d:
            proc = Path(d)
            for pid, argv in ((101, ["python", "-m", "tools.research.a6700_link_harness", "/r/cosim-a"]),
                              (102, ["python", "-m", "tools.research.a6700_link_harness", "/r/cosim-ab"]),
                              (103, ["python", "-m", "tools.research.a6700_run", "/r/cosim-a"])):
                (proc / str(pid)).mkdir()
                (proc / str(pid) / "cmdline").write_bytes(b"\0".join(a.encode() for a in argv) + b"\0")
            self.assertEqual(panel.harness_pids("/r/cosim-a", proc_root=str(proc)), [101])

    def test_epoch_is_the_last_reported_boundary(self):
        self.assertEqual(panel.epoch_from_log("a epoch 13000 boundary\nb epoch 16000 boundary"), 16000)
        self.assertIsNone(panel.epoch_from_log("no boundary yet"))

    def test_rungs_read_pinned_flag(self):
        with tempfile.TemporaryDirectory() as d:
            root = Path(d)
            (root / "e9605").mkdir()
            (root / "e9605" / "pair.manifest.json").write_text(json.dumps(
                {"tag": "e9605", "epoch": 34000, "guest_ns": 34000000000,
                 "identity": {"qemu_sha256": "b33b399a180fea63" + "0" * 48}}))
            (root / "scratch").mkdir()
            (root / "scratch" / "pair.manifest.json").write_text(json.dumps({"tag": "scratch", "epoch": 1}))
            out = panel.rungs(root, "# pinned\ne9605  # epoch 34000\n")
            by = {r["tag"]: r for r in out}
            self.assertTrue(by["e9605"]["pinned"])
            self.assertFalse(by["scratch"]["pinned"])
            self.assertEqual(by["e9605"]["qemu_sha12"], "b33b399a180f")


class StartValidationTests(unittest.TestCase):
    def test_default_start_is_cold_with_tap(self):
        args, keys, scanout = panel.start_args({"name": "p1", "budget": 30})
        self.assertEqual(args, ["p1", "30"])
        self.assertEqual(keys, "")
        self.assertTrue(scanout)

    def test_rung_start_and_stop_epoch(self):
        args, _, _ = panel.start_args({"name": "p2", "budget": 5, "rung": "e9605", "scanout": False,
                                       "stop_at_epoch": 35000})
        self.assertEqual(args, ["p2", "5", "--load-pair", "e9605", "--stop-at-epoch", "35000"])

    def test_tap_cannot_be_combined_with_a_rung(self):
        with self.assertRaises(ValueError):
            panel.start_args({"name": "p3", "rung": "e9605", "scanout": True})

    def test_bad_names_budgets_and_key_metacharacters_are_refused(self):
        for bad in ({"name": "../x"}, {"name": ""}, {"name": "a" * 41},
                    {"name": "ok", "budget": 0}, {"name": "ok", "budget": "many"},
                    {"name": "ok", "ap_keys": "/x/a,b=c"}):
            with self.assertRaises(ValueError, msg=str(bad)):
                panel.start_args(bad)

    def test_key_path_must_be_a_file_under_an_allowed_root(self):
        with tempfile.TemporaryDirectory() as allowed, tempfile.TemporaryDirectory() as other:
            f = Path(allowed) / "keys.txt"
            f.write_text("0 enter press\n")
            self.assertEqual(panel.check_key_path(str(f), [Path(allowed)]), str(f.resolve()))
            outside = Path(other) / "keys.txt"
            outside.write_text("0 enter press\n")
            with self.assertRaises(ValueError):
                panel.check_key_path(str(outside), [Path(allowed)])


class HttpTests(unittest.TestCase):
    def setUp(self):
        self._tmp = tempfile.TemporaryDirectory()
        base = Path(self._tmp.name)
        self.runs = base / "runs"
        self.pairs = base / "pairs"
        self.runs.mkdir()
        self.pairs.mkdir()
        self.panel = panel.Panel(self.runs, self.pairs, qbin=None, py=None)
        self.server = ThreadingHTTPServer(("127.0.0.1", 0), panel.make_handler(self.panel))
        self.port = self.server.server_address[1]
        threading.Thread(target=self.server.serve_forever, daemon=True).start()

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()
        self._tmp.cleanup()

    def _call(self, method, path, body=None, header=True):
        req = urllib.request.Request(f"http://127.0.0.1:{self.port}{path}", method=method,
                                     data=None if body is None else json.dumps(body).encode())
        if header:
            req.add_header("X-A6700-Panel", "1")
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                return r.status, r.headers, r.read()
        except urllib.error.HTTPError as e:
            try:
                return e.code, e.headers, e.read()
            finally:
                e.close()

    def test_page_is_static_and_loads_nothing_external(self):
        status, _, body = self._call("GET", "/")
        self.assertEqual(status, 200)
        self.assertNotIn(b"http://", body)
        self.assertNotIn(b"https://", body)
        self.assertIn(b"INTERACTIVE PANEL", body)

    def test_posts_need_the_header_and_keys_and_qmp_are_refused(self):
        self.assertEqual(self._call("POST", "/run/stop", {}, header=False)[0], 403)
        self.assertEqual(self._call("POST", "/key/tap/MENU", {})[0], 409)
        self.assertEqual(self._call("POST", "/emu/pause", {})[0], 409)
        self.assertEqual(self._call("POST", "/emu/resume", {})[0], 409)

    def test_status_reports_no_live_keys_and_no_frame_without_a_run(self):
        status, _, body = self._call("GET", "/status")
        self.assertEqual(status, 200)
        data = json.loads(body)
        self.assertFalse(data["keys"]["live"])
        self.assertIsNone(data["run"])
        status, headers, _ = self._call("GET", "/frame.png")
        self.assertEqual(status, 404)
        self.assertEqual(headers["X-A6700-Frame"], "none")

    def test_start_without_qbin_is_refused(self):
        status, _, _ = self._call("POST", "/run/start", {"name": "p9", "budget": 5})
        self.assertEqual(status, 400)

    def test_attach_to_an_existing_run_directory(self):
        (self.runs / "cosim-old").mkdir()
        status, _, body = self._call("POST", "/run/attach", {"name": "old"})
        self.assertEqual(status, 200)
        self.assertEqual(json.loads(body)["attached"], "old")
        self.assertEqual(self._call("POST", "/run/attach", {"name": "missing"})[0], 400)


if __name__ == "__main__":
    unittest.main()
