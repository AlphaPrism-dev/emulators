"""Hermetic tests for the ILCE-6700 panel (tools/a6700_panel.py).

No QEMU, no WSL, no real run directory: temporary directories stand in for the run root, the
pair root and /proc, and the HTTP server binds 127.0.0.1 on an ephemeral port.
"""

import importlib.util
import json
import os
import re
import struct
import tempfile
import threading
import time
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

    def test_turned_screen_rotates_picture_and_touch_back(self):
        raw = struct.pack("<4H", 0x100F, 0x200F, 0x300F, 0x400F)
        rows = _read_png(panel.rgba4444_to_png(raw, 2, 2, 2, half_turn=True))[3]
        flat = bytes().join(bytes(r) for r in rows)
        self.assertEqual(list(flat[0::4]), [0x44, 0x33, 0x22, 0x11])
        with tempfile.TemporaryDirectory() as d:
            log = Path(d) / "keys.live.jsonl"
            self.assertFalse(panel.screen_half_turned(log))
            for key, turned in (("hinge-out", False), ("hinge-selfie", True), ("enter", True),
                                ("hinge-turned", True), ("hinge-stowed", False)):
                with log.open("a") as f:
                    f.write(json.dumps({"key": key}) + "\n")
                self.assertEqual(panel.screen_half_turned(log), turned, key)
        self.assertEqual(panel.half_turn_touch("touch tap 0 10 100"), "touch tap 639 469 100")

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

    def test_camera_model_files_are_served_same_origin_only(self):
        page = self._call("GET", "/")[2].decode()
        refs = re.findall(r'(?:src|href)\s*=\s*"([^"]*)"', page)
        self.assertIn("a6700_panel_camera.js", refs)
        self.assertIn("a6700_panel_camera.css", refs)
        for ref in refs:                     # relative, same origin: no scheme, no //host
            self.assertNotRegex(ref, r"^(?:[a-z][a-z0-9+.-]*:|//)", ref)
        for name, ctype in (("a6700_panel_camera.js", "javascript"), ("a6700_panel_camera.css", "text/css")):
            status, headers, body = self._call("GET", "/" + name)
            self.assertEqual(status, 200)
            self.assertIn(ctype, headers["Content-Type"])
            text = body.decode()
            # the only URL-shaped string is the SVG namespace id (an identifier, never fetched)
            self.assertEqual(set(re.findall(r"https?://[^\s\"')]+", text)) - {"http://www.w3.org/2000/svg"}, set())
            self.assertNotIn("@import", text)
            self.assertNotRegex(text, r"url\(\s*['\"]?(?!data:)[a-z]+:")
        self.assertEqual(self._call("GET", "/a6700_panel.py")[0], 404)   # only the listed files

    def test_posts_need_the_header_and_keys_and_qmp_are_refused(self):
        self.assertEqual(self._call("POST", "/run/stop", {}, header=False)[0], 403)
        self.assertEqual(self._call("POST", "/key/tap/MENU", {})[0], 409)
        self.assertEqual(self._call("POST", "/touch/tap", {"x": 1, "y": 2})[0], 409)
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


# --- per-run web UI (E6700008) ------------------------------------------------------------

def _fired(seq, ms, key="enter", action="press", late=0):
    return {"ap_keys_live": "fired", "seq": seq, "key": key, "action": action, "guest_ms": ms,
            "schedule": f"{ms} {key} {action}", "guest_ns": ms * 1000000 + late,
            "icount": ms * 500000, "late_ns": late, "effect": "ADC unit 0 port 0 level 0x02d"}


class LiveKeyFormatTests(unittest.TestCase):
    def test_record_is_an_ap_keys_line_with_time_and_icount(self):
        rec = panel.live_record(_fired(1, 40000), wall=5.0)
        self.assertEqual(rec["schedule"], "40000 enter press")
        self.assertEqual((rec["guest_ns"], rec["icount"]), (40000000000, 20000000000))
        self.assertTrue(rec["replay_exact"])
        self.assertFalse(panel.live_record(_fired(2, 40001, late=5))["replay_exact"])

    def test_schedule_export_and_refusals(self):
        text = "".join(json.dumps(panel.live_record(r)) + "\n"
                       for r in (_fired(1, 100), _fired(2, 200, action="release")))
        self.assertEqual(panel.live_schedule(text), ["100 enter press", "200 enter release"])
        with self.assertRaises(ValueError):
            panel.live_schedule(json.dumps({"schedule": "100 enter hold"}))
        with self.assertRaises(ValueError):
            panel.live_record({"ap_keys_live": "scheduled", "schedule": "1 enter press"})

    def test_key_catalogue_reads_the_machine_tables(self):
        names = {k["name"] for k in panel.key_catalogue()}
        self.assertLessEqual({"enter", "custom", "menu"}, names)


class CameraControlTests(unittest.TestCase):
    CANONICAL = {
        "shutter-half", "shutter-full", "movie", "fn", "af-on", "c1", "c2", "c3", "trash",
        "dial-front-cw", "dial-front-ccw", "dial-rear-cw", "dial-rear-ccw", "wheel-cw", "wheel-ccw",
        "power-on", "power-off", "touch",
        "enter", "up", "down", "left", "right", "custom", "power", "play", "menu",
    } | {f"mode-dial-{p}" for p in ("auto", "p", "a", "s", "m", "mr1", "mr2", "mr3", "movie", "sq")}

    def test_canonical_name_table(self):
        names = [c[0] for c in panel.CAMERA_CONTROLS]
        self.assertEqual(len(names), len(set(names)), "duplicate canonical name")
        self.assertEqual(set(names), self.CANONICAL)
        for name, label, kind in panel.CAMERA_CONTROLS:
            self.assertRegex(name, panel.CONTROL_NAME_RE)
            self.assertTrue(label)
            self.assertIn(kind, ("button", "detent", "position", "touch"))

    def test_controls_light_up_from_the_key_catalogue(self):
        with tempfile.TemporaryDirectory() as d:
            src = Path(d) / "sony-a6700.c"
            src.write_text('} a6700_ap_key_names[] = {\n    { "enter",  true,  0, 0, 45 },\n'
                           '    { "shutter-half", false, 3, 4, 0 },\n};\n'
                           '} a6700_ap_front_names[] = {\n    { "menu",  2, 1 },\n};\n')
            cat = panel.key_catalogue(src)
            self.assertEqual([k["name"] for k in cat], ["enter", "shutter-half", "menu"])
            by = {c["name"]: c for c in panel.camera_controls(cat)}
        for name in ("enter", "shutter-half", "menu"):
            self.assertTrue(by[name]["modelled"], name)
            self.assertIsNone(by[name]["reason"])
        for name in ("shutter-full", "touch", "mode-dial-p", "play"):
            self.assertFalse(by[name]["modelled"], name)
            self.assertEqual(by[name]["reason"], "no hardware model yet")
        # the machine as it is today: the five ADC keys, custom and the front keys only
        real = {c["name"]: c["modelled"] for c in panel.camera_controls()}
        self.assertEqual({n for n, m in real.items() if m} & self.CANONICAL,
                         {k["name"] for k in panel.key_catalogue()} & self.CANONICAL)

    def test_touch_request_lines(self):
        self.assertEqual(panel.touch_request("press", 0, 0), "touch press 0 0")
        self.assertEqual(panel.touch_request("move", 639.7, 479), "touch move 639 479")
        self.assertEqual(panel.touch_request("release", 320, 240), "touch release 320 240")
        self.assertEqual(panel.touch_request("tap", 12, 34, 150), "touch tap 12 34 150")
        self.assertEqual(panel.touch_request("tap", 12, 34), "touch tap 12 34 100")
        self.assertEqual(panel.touch_request("press", 5, 6, 999), "touch press 5 6")   # hold only for tap
        for bad in (("hold", 1, 1), ("press", 640, 0), ("press", 0, 480), ("press", -1, 0),
                    ("press", "1", 0), ("press", None, 0), ("press", True, 0), ("move", float("nan"), 0),
                    ("tap", 1, 1, 0), ("tap", 1, 1, 10001), ("tap", 1, 1, "x")):
            with self.assertRaises(ValueError, msg=str(bad)):
                panel.touch_request(*bad)


class FileTailTests(unittest.TestCase):
    def test_partial_lines_wait_and_truncation_restarts(self):
        with tempfile.TemporaryDirectory() as d:
            p = Path(d) / "uart0.log"
            t = panel.FileTail(p)
            self.assertEqual(t.poll(), [])
            p.write_bytes(b"a\nb")
            self.assertEqual(t.poll(), ["a"])
            with open(p, "ab") as fh:
                fh.write(b"c\n")
            self.assertEqual(t.poll(), ["bc"])
            p.write_bytes(b"new\n")              # truncated and rewritten
            self.assertEqual(t.poll(), ["new"])

    def test_newest_frame_per_surface(self):
        with tempfile.TemporaryDirectory() as d:
            scan = Path(d)
            _frame(scan, 2)
            _frame(scan, 5)
            name = "surf1-c0007-draw0000000000000007-2x2-rgba4444"
            (scan / (name + ".raw")).write_bytes(b"\x01" * 8)
            (scan / (name + ".json")).write_text(json.dumps(
                {"raw_file": name + ".raw", "raw_bytes": 8, "draw_count": 7, "width": 2, "height": 2,
                 "stride_px": 2, "format": "rgba4444"}))
            found = panel.newest_frames(scan)
            self.assertEqual({s: m["draw_count"] for s, (m, _r) in found.items()}, {0: 5, 1: 7})


class RunWatcherTests(unittest.TestCase):
    def test_layout_detection(self):
        with tempfile.TemporaryDirectory() as d:
            self.assertEqual(panel.run_layout(d)["mode"], "ap")
            (Path(d) / "cp-uart.log").write_text("")
            self.assertEqual(panel.run_layout(d)["mode"], "cp")
            (Path(d) / "ap").mkdir()
            self.assertEqual(set(panel.run_layout(d)["sides"]), {"ap", "cp"})

    def test_files_appended_over_time_become_events_and_state(self):
        with tempfile.TemporaryDirectory() as d:
            rd = Path(d)
            hub = panel.EventHub()
            w = panel.RunWatcher(rd, hub, side="ap")
            (rd / "uart0.log").write_text("[    1.500000] Booting\n")
            (rd / "runctl.jsonl").write_text(json.dumps({"runctl": "run", "guest_ns": 0, "icount": 0}) + "\n")
            w.poll_once()
            with open(rd / "uart0.log", "a") as fh:
                fh.write("[    2.250000] more\n")
            (rd / "gates.json").write_text(json.dumps({"guest_time": 2.2, "reached": [
                {"gate": "kernel-boot", "source": "uart", "guest_time": 1.5}]}))
            (rd / "scanout").mkdir()
            _frame(rd / "scanout", 3)
            w.poll_once()
            (rd / "summary.json").write_text(json.dumps({"verdict": "budget", "verdict_reason": "x"}))
            w.poll_once()
            events, _ = hub.after(0, 0)
            kinds = [k for _s, k, _d in events]
            lines = [x for _s, k, d in events if k == "lines" and d["ch"] == "ap.uart" for x in d["lines"]]
            self.assertEqual(lines, ["[    1.500000] Booting", "[    2.250000] more"])
            self.assertIn("frame", kinds)
            texts = [t["text"] for t in w.timeline]
            self.assertTrue(any("kernel-boot" in t for t in texts))
            self.assertTrue(any("verdict budget" in t for t in texts))
            self.assertEqual(w.state["sides"]["ap"]["uart_guest_s"], 2.25)
            self.assertTrue(w.state["ended"])

    def test_power_on_layout_reads_the_launchers_file_names(self):
        with tempfile.TemporaryDirectory() as d:
            rd = Path(d)
            (rd / "summary.json").write_text(json.dumps({"schema": panel.POWER_ON_SCHEMA, "stop": {"reason": "budget"}}))
            layout = panel.run_layout(rd)
            self.assertEqual(layout["mode"], "power-on")
            self.assertEqual(set(layout["sides"]), {"ap", "cp", "dw"})
            (rd / "summary.json").unlink()
            w = panel.RunWatcher(rd, panel.EventHub(), side="power-on")
            (rd / "ap-uart0.log").write_text("[    0.500000] ap\n")
            (rd / "cp-uart0.log").write_text("cp line\n")
            (rd / "dw.log").write_text("dw line\n")
            (rd / "start.txt").write_text("a6700 power-on: boot=rom\n")
            w.poll_once()
            self.assertEqual(list(w.history["ap.uart"]), ["[    0.500000] ap"])
            self.assertEqual(list(w.history["cp.uart"]), ["cp line"])
            self.assertEqual(list(w.history["dw.out"]), ["dw line"])
            self.assertEqual(list(w.history["harness"]), ["a6700 power-on: boot=rom"])
            self.assertFalse(w.state["ended"])
            (rd / "summary.json").write_text(json.dumps({"schema": panel.POWER_ON_SCHEMA, "stop": {"reason": "budget"}}))
            w.poll_once()
            self.assertTrue(w.state["ended"])
            self.assertEqual(w.state["sides"]["ap"]["verdict"], "budget")

    def test_live_record_keeps_the_epochs_of_a_launcher_answer(self):
        rec = panel.live_record({**_fired(1, 5), "request_epoch": 7, "epoch": 8})
        self.assertEqual((rec["request_epoch"], rec["epoch"]), (7, 8))
        self.assertNotIn("epoch", panel.live_record(_fired(2, 6)))


def _sse_events(resp, want, limit=200):
    """Read SSE messages until an event named `want` arrives; returns (name, data) pairs."""
    out, name, data = [], None, []
    for _ in range(limit * 4):
        line = resp.readline().decode().rstrip("\n")
        if line.startswith("event: "):
            name = line[7:]
        elif line.startswith("data: "):
            data.append(line[6:])
        elif line == "" and name:
            out.append((name, json.loads("".join(data))))
            if name == want:
                return out
            name, data = None, []
    raise AssertionError(f"no {want} event in {out}")


class FakeKeysQemu:
    """A stand-in for QEMU's ap-keys-live chardev: hello on connect, scheduled + fired answers."""

    def __init__(self, path, keys=("enter",)):
        import socket
        self.keys = keys
        self.srv = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.srv.bind(str(path))
        self.srv.listen(1)
        self.got = []
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self):
        conn, _ = self.srv.accept()
        self.conn = conn
        f = conn.makefile("rwb")
        f.write(json.dumps({"ap_keys_live": "hello", "lead_ms": 10, "keys": [
            {"name": k, "input": "adc0.0", "available": True} for k in self.keys]}).encode() + b"\n")
        f.flush()
        ms = 40000
        for raw in f:
            req = raw.decode().strip()
            self.got.append(req)
            key, act = req.split()[:2]
            if key not in self.keys:
                f.write(json.dumps({"ap_keys_live": "refused", "request": req,
                                    "error": f"unknown key '{key}'"}).encode() + b"\n")
            else:
                ms += 10
                sched = {"ap_keys_live": "scheduled", "seq": len(self.got), "key": key, "action": act,
                         "guest_ms": ms, "schedule": f"{ms} {req}"}
                f.write(json.dumps(sched).encode() + b"\n")
                if act == "tap":                  # a tap is two events: press and release
                    f.write(json.dumps(dict(sched, action="release")).encode() + b"\n")
                else:
                    f.write(json.dumps(dict(_fired(len(self.got), ms, key, act),
                                            schedule=f"{ms} {req}")).encode() + b"\n")
            f.flush()

    def close(self):
        if getattr(self, "conn", None) is not None:
            self.conn.close()
        self.srv.close()


@unittest.skipUnless(hasattr(__import__("socket"), "AF_UNIX"), "AF_UNIX sockets (the QEMU key chardev)")
class RunHttpTests(unittest.TestCase):
    def _serve(self, rp):
        server = ThreadingHTTPServer(("127.0.0.1", 0), panel.make_run_handler(rp))
        server.daemon_threads = True
        threading.Thread(target=server.serve_forever, daemon=True).start()
        self.addCleanup(server.server_close)
        self.addCleanup(server.shutdown)
        return server.server_address[1]

    def _post(self, port, path, body=None):
        req = urllib.request.Request(f"http://127.0.0.1:{port}{path}", method="POST",
                                     data=json.dumps(body or {}).encode())
        req.add_header("X-A6700-Panel", "1")
        try:
            with urllib.request.urlopen(req, timeout=10) as r:
                return r.status, json.loads(r.read())
        except urllib.error.HTTPError as e:
            try:
                return e.code, json.loads(e.read())
            finally:
                e.close()

    def test_sse_stream_read_only_control_and_observer_refusal(self):
        with tempfile.TemporaryDirectory() as d:
            rd = Path(d)
            (rd / "uart0.log").write_text("first\n")
            rp = panel.RunPanel(rd, side="ap", qmp=str(rd / "qmp.sock"), qmp_owner="runner")
            rp.watcher.poll_once()
            port = self._serve(rp)
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/events", timeout=10) as resp:
                hello = _sse_events(resp, "hello")[-1][1]
                self.assertEqual(hello["channels"]["ap.uart"], ["first"])
                self.assertFalse(hello["status"]["control"]["live"])
                with open(rd / "uart0.log", "a") as fh:
                    fh.write("second\n")
                rp.watcher.poll_once()
                ev = _sse_events(resp, "lines")[-1][1]
                self.assertEqual((ev["ch"], ev["lines"]), ("ap.uart", ["second"]))
            status, body = self._post(port, "/key/tap/enter")
            self.assertEqual(status, 409)
            self.assertIn("--webui-control", body["error"])
            self.assertEqual(self._post(port, "/observer", {"on": True})[0], 409)

    def test_live_keys_reach_qemu_and_fired_events_are_logged(self):
        with tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR")) as d:
            rd = Path(d)
            sock = rd / "k.sock"
            fake = FakeKeysQemu(sock)
            self.addCleanup(fake.close)
            rp = panel.RunPanel(rd, side="ap", keys_socket=str(sock))
            self.addCleanup(rp.keys.close)
            port = self._serve(rp)
            for _ in range(100):
                if rp.keys.connected and rp.keys.hello:
                    break
                time.sleep(0.05)
            status, body = self._post(port, "/key/down/enter")
            self.assertEqual(status, 200, body)
            self.assertEqual(body["scheduled"][0]["schedule"], "40010 enter press")
            self.assertEqual(self._post(port, "/key/up/bogus")[0], 422)
            self.assertEqual(fake.got, ["enter press", "bogus release"])
            log = rd / panel.KEYS_LIVE
            for _ in range(100):
                if log.exists() and log.read_text():
                    break
                time.sleep(0.05)
            self.assertEqual(panel.live_schedule(log.read_text()), ["40010 enter press"])
            with urllib.request.urlopen(f"http://127.0.0.1:{port}/keys.live.txt", timeout=10) as r:
                self.assertIn("40010 enter press", r.read().decode())

    def _keys_panel(self, keys):
        d = tempfile.TemporaryDirectory(dir=os.environ.get("TMPDIR"))
        self.addCleanup(d.cleanup)
        rd = self.rd = Path(d.name)
        fake = FakeKeysQemu(rd / "k.sock", keys=keys)
        self.addCleanup(fake.close)
        rp = panel.RunPanel(rd, side="ap", keys_socket=str(rd / "k.sock"))
        self.addCleanup(rp.keys.close)
        port = self._serve(rp)
        for _ in range(100):
            if rp.keys.connected and rp.keys.hello:
                break
            time.sleep(0.05)
        return fake, port

    def test_touch_requests_reach_qemu_as_touch_lines(self):
        fake, port = self._keys_panel(("enter", "touch"))
        for action, body in (("press", {"x": 10, "y": 20}), ("move", {"x": 11.6, "y": 21}),
                             ("release", {"x": 12, "y": 22}), ("tap", {"x": 639, "y": 479, "hold_ms": 80})):
            status, out = self._post(port, "/touch/" + action, body)
            self.assertEqual(status, 200, out)
        self.assertEqual(fake.got, ["touch press 10 20", "touch move 11 21", "touch release 12 22",
                                    "touch tap 639 479 80"])
        self.assertEqual(self._post(port, "/touch/press", {"x": 640, "y": 0})[0], 400)
        self.assertEqual(self._post(port, "/touch/hover", {"x": 1, "y": 1})[0], 404)
        self.assertEqual(len(fake.got), 4)
        log = self.rd / panel.KEYS_LIVE
        want = ["40010 touch press 10 20", "40020 touch move 11 21", "40030 touch release 12 22"]
        for _ in range(100):
            if log.exists() and len(log.read_text().splitlines()) >= 3:
                break
            time.sleep(0.05)
        self.assertEqual(panel.live_schedule(log.read_text()), want)   # the replay keeps the coordinates

    def test_touch_without_a_touch_model_is_refused_before_qemu(self):
        fake, port = self._keys_panel(("enter",))
        status, out = self._post(port, "/touch/tap", {"x": 1, "y": 2})
        self.assertEqual(status, 409)
        self.assertEqual(out["error"], "touch: no hardware model yet")
        self.assertEqual(fake.got, [])


if __name__ == "__main__":
    unittest.main()
