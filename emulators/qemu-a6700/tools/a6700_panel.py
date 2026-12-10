#!/usr/bin/env python3
"""ILCE-6700 panel: the emulated screen, co-sim run control and log tails, in a browser.

    python3 emulators/qemu-a6700/tools/a6700_panel.py [--port 8643] [--runs DIR] [--pair-root DIR]

INTERACTIVE ONLY. The panel never produces evidence: its runs are ordinary co-sim runs started
through tools/research/a6700_cosim.sh, and the screen is a read-only view of the display-scanout
tap files (E9271). Stop claims, rungs and records stay with the observer-free runners (E9211).

Why tap files and not QMP screendump: QEMU serves one QMP client at a time (a second client is
accepted and then starves, checked in E9608), and the co-sim harness owns the AP QMP socket for
its lockstep clock. The panel therefore never opens QMP. Its screen is the newest complete
surf*-c*-draw*.raw/.json pair written by the tap (the JSON is written after the raw, so a JSON
whose raw is missing or short is skipped). The tap updates per guest GPE draw, not per displayed
frame, and stops at `scanout-max-frames`.

Keys: the ILCE-6700 has no QMP-reachable key device. Hardware keys are the `ap-keys=<file>` launch
schedule (E9448), read once at machine init. The key endpoints answer 409 with that explanation;
a run can be started with a schedule file (`ap_keys`), which is the only key path.

GET  /                  the page (a6700_panel.html, re-read on every load)
GET  /frame.png         newest complete tap frame as RGBA PNG (headers X-A6700-Frame, X-A6700-Draw)
GET  /status            JSON: active run, epoch, frame, key support, panel settings
GET  /rungs             JSON: pair rungs under the pair root, PINNED flag from PINNED
GET  /log?lines=N       JSON: harness.log tail and UART tails of the active or named run
POST /run/start         JSON {name, rung?, budget, stop_at_epoch?, scanout, ap_keys?}
POST /run/stop          SIGTERM to the active run's harness runner (never QEMU by name)
POST /key/<down|up|tap>/NAME, /emu/<pause|resume|restart>   409: no live input or QMP path
POST /emu/screenshot    save the current frame PNG under <runs>/panel-shots/
Every POST needs the header X-A6700-Panel: 1 (blocks other web pages from starting runs).
Binds 127.0.0.1 only; run it in WSL, open http://localhost:8643 from Windows.
"""

import argparse
import json
import os
import re
import signal
import struct
import subprocess
import sys
import threading
import time
import zlib
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path
from urllib.parse import parse_qs, urlsplit

HERE = Path(__file__).resolve().parent
RESEARCH_ENV = "PRISM_RESEARCH_ROOT"
RESEARCH_NAMES = ("prism-research", "bionz-x-research")   # current and former repository name


def research_root(here=HERE, env=None):
    """Checkout of AlphaPrism-dev/prism-research: it owns tools.research.* and artifacts/.

    Order: PRISM_RESEARCH_ROOT, the checkout that contains this directory (pre-split layout),
    then a sibling clone of the emulators repository. No match is an error, not a guess.
    """
    env = os.environ if env is None else env
    marker = Path("tools") / "research" / "a6700_cosim.sh"
    override = env.get(RESEARCH_ENV, "")
    if override:
        candidates = [Path(override).expanduser()]
    else:
        checkout = here.parents[2]              # emulators/qemu-a6700/tools -> repository root
        candidates = [checkout] + [checkout.parent / name for name in RESEARCH_NAMES]
    for candidate in candidates:
        if (candidate / marker).is_file():
            return candidate
    raise FileNotFoundError(
        f"no prism-research checkout with {marker.as_posix()} in "
        f"{', '.join(str(c) for c in candidates)}; set {RESEARCH_ENV}")


try:
    REPO = research_root()
except FileNotFoundError:
    REPO = None         # importable for hermetic tests; running the panel needs the research checkout
COSIM = REPO / "tools" / "research" / "a6700_cosim.sh" if REPO else None


def require_research():
    """The research checkout, or the lookup error when run control is used without one."""
    return REPO or research_root()
PAGE = HERE / "a6700_panel.html"
NAME_RE = re.compile(r"^[A-Za-z0-9_-]{1,40}$")
TAP_RE = re.compile(r"^surf(\d+)-c(\d+)-draw(\d+)-(\d+)x(\d+)-(\w+)\.json$")
KEY_REFUSAL = ("no live key input: the ILCE-6700 has no QMP key device; hardware keys are the "
               "ap-keys=<file> launch schedule (E9448), read once at machine init. Start a run "
               "with an ap_keys file instead.")
QMP_REFUSAL = ("QMP is owned by the co-sim harness (one QMP client per QEMU, E9608); the panel "
               "does not pause or resume the guest.")


def _home(*parts):
    return Path(os.path.expanduser("~")).joinpath(*parts)


def default_runs():
    return Path(os.environ.get("A6700_RUNS") or _home("a6700-runs")).expanduser()


def default_pair_root():
    return Path(os.environ.get("A6700_PAIR_ROOT")
                or require_research() / "artifacts" / "a6700-boot" / "snapshots" / "cosim").expanduser()


# --- screen -------------------------------------------------------------------------------

def rgba4444_to_png(raw, width, height, stride_px):
    """Tap raw (RGBA4444, little-endian 16-bit, nibble x 0x11 per channel) -> RGBA PNG bytes.

    Same nibble rule as tools/research/a6700_fbdump.convert_to_rgba: R bits 12..15, G 8..11,
    B 4..7, A 0..3.  Alpha is kept, so a transparent window stays transparent in the browser."""
    if stride_px < width or len(raw) < stride_px * 2 * height:
        raise ValueError("raw too short for the declared geometry")
    rows = []
    for y in range(height):
        row = raw[y * stride_px * 2: y * stride_px * 2 + width * 2]
        out = bytearray(width * 4 + 1)                  # filter byte 0 first
        o = 1
        for i in range(0, width * 2, 2):
            v = row[i] | (row[i + 1] << 8)
            out[o] = ((v >> 12) & 0xF) * 0x11
            out[o + 1] = ((v >> 8) & 0xF) * 0x11
            out[o + 2] = ((v >> 4) & 0xF) * 0x11
            out[o + 3] = (v & 0xF) * 0x11
            o += 4
        rows.append(bytes(out))

    def chunk(kind, body):
        return (struct.pack(">I", len(body)) + kind + body +
                struct.pack(">I", zlib.crc32(kind + body) & 0xFFFFFFFF))
    return (b"\x89PNG\r\n\x1a\n" +
            chunk(b"IHDR", struct.pack(">IIBBBBB", width, height, 8, 6, 0, 0, 0)) +
            chunk(b"IDAT", zlib.compress(b"".join(rows), 1)) +
            chunk(b"IEND", b""))


def newest_frame(scan_dir):
    """Newest complete tap frame: (meta, raw_path) or None.  The JSON is written after the raw;
    a JSON whose raw is missing or not raw_bytes long is skipped (still being written)."""
    best = None
    try:
        names = os.listdir(scan_dir)
    except OSError:
        return None
    for name in names:
        m = TAP_RE.match(name)
        if not m:
            continue
        draw = int(m.group(3))
        if best is not None and draw <= best[0]:
            continue
        path = Path(scan_dir) / name
        try:
            meta = json.loads(path.read_text())
            raw = Path(scan_dir) / meta["raw_file"]
            if raw.stat().st_size != int(meta["raw_bytes"]):
                continue
        except (OSError, ValueError, KeyError):
            continue
        best = (draw, meta, raw)
    if best is None:
        return None
    return best[1], best[2]


class Frames:
    """Caches the last converted frame so several viewers do not repeat the conversion."""

    def __init__(self):
        self.key = None
        self.png = None
        self.meta = None

    def get(self, scan_dir):
        found = newest_frame(scan_dir) if scan_dir else None
        if found is None:
            return None, None
        meta, raw_path = found
        key = (str(raw_path), meta["draw_count"])
        if key != self.key:
            if meta["format"] != "rgba4444":
                raise ValueError(f"tap format {meta['format']} is not shown (rgba4444 only)")
            self.png = rgba4444_to_png(raw_path.read_bytes(), int(meta["width"]),
                                       int(meta["height"]), int(meta["stride_px"]))
            self.key, self.meta = key, meta
        return self.png, self.meta


# --- processes ----------------------------------------------------------------------------

def harness_pids(run_dir, proc_root="/proc"):
    """PIDs of the link-harness runner whose argv names exactly this run directory."""
    target = str(run_dir)
    pids = []
    try:
        entries = os.listdir(proc_root)
    except OSError:
        return pids
    for entry in entries:
        if not entry.isdigit():
            continue
        try:
            argv = Path(proc_root, entry, "cmdline").read_bytes().split(b"\0")
        except OSError:
            continue
        args = [a.decode(errors="replace") for a in argv if a]
        if any("a6700_link_harness" in a for a in args) and target in args:
            pids.append(int(entry))
    return pids


def epoch_from_log(text):
    """Last epoch number the harness reported, or None (pattern checked in the smoke run)."""
    found = re.findall(r"epoch[ =:]+(\d+)", text)
    return int(found[-1]) if found else None


def tail(path, lines):
    try:
        data = Path(path).read_text(errors="replace").splitlines()
    except OSError:
        return []
    return [l[:200] for l in data[-lines:]]


def uart_logs(run_dir):
    out = {}
    for p in sorted(Path(run_dir).rglob("*uart*.log")):
        side = "cp" if "cp" in p.name.lower() or "cp" in p.parent.name.lower() else "ap"
        out.setdefault(side, []).append(str(p.relative_to(run_dir)))
    return out


def rungs(root, pinned_text):
    pinned = {}
    for line in pinned_text.splitlines():
        line = line.split("#", 1)[0].strip()
        if line:
            pinned[line.split()[0]] = True
    out = []
    for manifest in sorted(Path(root).glob("*/pair.manifest.json")):
        try:
            m = json.loads(manifest.read_text())
        except (OSError, ValueError):
            continue
        tag = m.get("tag") or manifest.parent.name
        out.append({"tag": tag, "epoch": m.get("epoch"), "guest_ns": m.get("guest_ns"),
                    "qemu_sha12": (m.get("identity") or {}).get("qemu_sha256", "")[:12],
                    "pinned": tag in pinned})
    return out


def build_run_env(base, runs, pair_root, qbin, py):
    env = dict(base)
    env["A6700_RUNS"] = str(runs)
    env["A6700_PAIR_ROOT"] = str(pair_root)
    if qbin:
        env["QBIN"] = str(qbin)
    if py:
        env["A6700_PY"] = str(py)
    return env


def start_args(body):
    """Validate a start request; returns (name, cosim argv tail, ap-standins string) or raises."""
    name = str(body.get("name", ""))
    if not NAME_RE.match(name):
        raise ValueError("run name: 1-40 characters from A-Z a-z 0-9 _ -")
    budget = body.get("budget", 45)
    if not isinstance(budget, (int, float)) or not 1 <= budget <= 7200:
        raise ValueError("budget (guest seconds) must be 1..7200")
    args = [name, str(int(budget))]
    rung = str(body.get("rung") or "")
    scanout = bool(body.get("scanout", True))
    standins = []
    if scanout and rung:
        raise ValueError("the tap changes the rung identity (E9608): pick a cold start or "
                         "untick scanout for a rung")
    if rung:
        if not NAME_RE.match(rung):
            raise ValueError("rung tag: 1-40 characters from A-Z a-z 0-9 _ -")
        args += ["--load-pair", rung]
    if body.get("stop_at_epoch") not in (None, ""):
        stop = int(body["stop_at_epoch"])
        if stop < 1:
            raise ValueError("stop_at_epoch must be positive")
        args += ["--stop-at-epoch", str(stop)]
    keys = str(body.get("ap_keys") or "")
    if keys and re.search(r"[,=\s\"\\\x00-\x1f]", keys):
        raise ValueError("ap_keys path contains an option metacharacter")
    return args, keys, scanout


def check_key_path(path, allowed_roots):
    real = Path(path).resolve()
    if not real.is_file() or not any(real.is_relative_to(Path(r).resolve()) for r in allowed_roots):
        raise ValueError("ap_keys must be an existing schedule under the repository keys folder "
                         "or the run root")
    return str(real)


# --- the panel ----------------------------------------------------------------------------

class Panel:
    def __init__(self, runs, pair_root, qbin=None, py=None, fps=3):
        self.runs = Path(runs)
        self.pair_root = Path(pair_root)
        self.qbin = qbin
        self.py = py
        self.fps = fps
        self.lock = threading.Lock()
        self.frames = Frames()
        self.active = None     # {"name", "run_dir", "scan_dir", "started", "budget", "rung"}
        self.last_rc = None

    # run control
    def start(self, body):
        if not self.qbin or not Path(self.qbin).is_file():
            raise RuntimeError("QBIN is not set to a built a6700 QEMU (E9605 or later)")
        args, keys, scanout = start_args(body)
        name = args[0]
        standins = []
        if keys:
            allowed = [require_research() / "artifacts" / "a6700-boot" / "keys", self.runs]
            standins.append("ap-keys=" + check_key_path(keys, allowed))
        with self.lock:
            if self.active and self.alive():
                raise RuntimeError(f"run {self.active['name']} is still active; stop it first")
            run_dir = self.runs / f"cosim-{name}"
            if run_dir.exists():
                raise RuntimeError(f"{run_dir.name} exists; choose another name")
            scan_dir = self.runs / f"cosim-{name}.scan"
            env = build_run_env(os.environ, self.runs, self.pair_root, self.qbin, self.py)
            if scanout:
                if re.search(r"[,=\s\"\\]", str(scan_dir)):
                    raise RuntimeError("run root contains an option metacharacter; the tap cannot use it")
                scan_dir.mkdir(parents=True, exist_ok=True)
                standins.append(f"display-scanout=on,scanout-dir={scan_dir},scanout-max-frames=512")
            if standins:
                env["AP_STANDINS"] = ",".join(standins)
            self.runs.mkdir(parents=True, exist_ok=True)
            self.active = {"name": name, "run_dir": run_dir, "scan_dir": scan_dir if scanout else None,
                           "started": time.time(), "budget": args[1],
                           "rung": body.get("rung") or None, "ap_standins": standins}
            # cosim.sh detaches the harness (setsid) and returns at once; the harness is tracked
            # by its run directory afterwards.
            repo = require_research()
            self.launch = subprocess.Popen(["bash", str(repo / "tools" / "research" / "a6700_cosim.sh"), *args],
                                           cwd=str(repo), env=env,
                                           stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
                                           stderr=subprocess.DEVNULL, start_new_session=True)
            threading.Thread(target=self._reap, daemon=True).start()
            return {"started": name, "run_dir": str(run_dir), "scan_dir": str(scan_dir) if scanout else None}

    def _reap(self):
        rc = self.launch.wait()
        self.last_rc = rc

    def attach(self, name):
        """Watch a run this panel did not start (cosim-NAME under the run root); read-only."""
        if not NAME_RE.match(str(name)):
            raise ValueError("run name: 1-40 characters from A-Z a-z 0-9 _ -")
        run_dir = self.runs / f"cosim-{name}"
        if not run_dir.is_dir():
            raise ValueError(f"{run_dir.name} does not exist under the run root")
        scan_dir = self.runs / f"cosim-{name}.scan"
        with self.lock:
            self.active = {"name": name, "run_dir": run_dir,
                           "scan_dir": scan_dir if scan_dir.is_dir() else None,
                           "started": run_dir.stat().st_mtime, "budget": "?", "rung": None,
                           "ap_standins": []}
        return {"attached": name, "scan_dir": str(scan_dir) if scan_dir.is_dir() else None}

    def alive(self):
        return bool(self.active) and bool(harness_pids(self.active["run_dir"]))

    def stop(self):
        if not self.active:
            return {"stopped": [], "note": "no active run"}
        pids = harness_pids(self.active["run_dir"])
        for pid in pids:
            os.kill(pid, signal.SIGTERM)       # the runner stops its own QEMU (AGENTS: SIGTERM only)
        return {"stopped": pids, "run": self.active["name"]}

    def status(self):
        run = None
        epoch = None
        if self.active:
            run = {"name": self.active["name"], "alive": self.alive(),
                   "budget": self.active["budget"], "rung": self.active["rung"],
                   "ap_standins": self.active["ap_standins"], "run_dir": str(self.active["run_dir"]),
                   "uptime_s": int(time.time() - self.active["started"])}
            epoch = epoch_from_log(
                "\n".join(tail(Path(self.active["run_dir"]) / "harness.log", 400)))
        frame = None
        if self.active and self.active["scan_dir"]:
            found = newest_frame(self.active["scan_dir"])
            if found:
                frame = {"draw": found[0]["draw_count"], "guest_ns": found[0].get("guest_time_ns"),
                         "surface": found[0].get("surface_index"), "all_zero": (found[0].get("analysis") or {}).get("all_zero")}
        return {"panel": "a6700", "interactive": True, "fps": self.fps,
                "run": run, "epoch": epoch, "frame": frame, "last_rc": self.last_rc,
                "keys": {"live": False, "reason": KEY_REFUSAL}, "emu": {"live": False, "reason": QMP_REFUSAL}}

    def log(self, lines):
        if not self.active:
            return {"run": None}
        rd = Path(self.active["run_dir"])
        return {"run": self.active["name"], "harness": tail(rd / "harness.log", lines),
                "uart": {side: [tail(rd / f, lines) for f in files]
                         for side, files in uart_logs(rd).items()}}


def make_handler(panel):
    page = PAGE

    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *a):
            pass

        def _send(self, code, body, ctype, extra=None):
            self.send_response(code)
            self.send_header("Content-Type", ctype)
            self.send_header("Content-Length", str(len(body)))
            self.send_header("Cache-Control", "no-store")
            for k, v in (extra or {}).items():
                self.send_header(k, v)
            self.end_headers()
            self.wfile.write(body)

        def _json(self, obj, code=200):
            self._send(code, json.dumps(obj).encode(), "application/json")

        def do_GET(self):
            url = urlsplit(self.path)
            try:
                if url.path == "/":
                    self._send(200, page.read_bytes(), "text/html; charset=utf-8")
                elif url.path == "/frame.png":
                    png, meta = panel.frames.get(panel.active and panel.active["scan_dir"])
                    if png is None:
                        self._send(404, b"no frame yet", "text/plain",
                                   {"X-A6700-Frame": "none"})
                    else:
                        self._send(200, png, "image/png",
                                   {"X-A6700-Frame": "ok", "X-A6700-Draw": str(meta["draw_count"]),
                                    "X-A6700-Guest-Ns": str(meta.get("guest_time_ns", ""))})
                elif url.path == "/status":
                    self._json(panel.status())
                elif url.path == "/rungs":
                    pinned = (panel.pair_root / "PINNED").read_text() if (panel.pair_root / "PINNED").exists() else ""
                    self._json({"root": str(panel.pair_root), "rungs": rungs(panel.pair_root, pinned)})
                elif url.path == "/log":
                    n = int(parse_qs(url.query).get("lines", ["40"])[0])
                    self._json(panel.log(max(1, min(n, 400))))
                else:
                    self._json({"error": "not found"}, 404)
            except Exception as e:          # noqa: BLE001 - shown on the page
                self._json({"error": str(e)}, 503)

        def do_POST(self):
            if self.headers.get("X-A6700-Panel") != "1":
                return self._json({"error": "missing X-A6700-Panel header"}, 403)
            path = urlsplit(self.path).path
            parts = path.strip("/").split("/")
            try:
                size = int(self.headers.get("Content-Length") or 0)
                if size > 65536:
                    raise ValueError("request body too large")
                body = json.loads(self.rfile.read(size) or b"{}")
                if parts == ["run", "start"]:
                    return self._json(panel.start(body))
                if parts == ["run", "stop"]:
                    return self._json(panel.stop())
                if parts == ["run", "attach"]:
                    return self._json(panel.attach(body.get("name", "")))
                if len(parts) == 3 and parts[0] == "key" and parts[1] in ("down", "up", "tap"):
                    return self._json({"error": KEY_REFUSAL}, 409)
                if parts in (["emu", "pause"], ["emu", "resume"], ["emu", "restart"]):
                    return self._json({"error": QMP_REFUSAL}, 409)
                if parts == ["emu", "screenshot"]:
                    png, meta = panel.frames.get(panel.active and panel.active["scan_dir"])
                    if png is None:
                        raise RuntimeError("no frame to save yet")
                    shots = panel.runs / "panel-shots"
                    shots.mkdir(parents=True, exist_ok=True)
                    name = shots / time.strftime("a6700-%Y%m%d-%H%M%S.png")
                    name.write_bytes(png)
                    return self._json({"saved": str(name), "draw": meta["draw_count"]})
                return self._json({"error": "not found"}, 404)
            except Exception as e:          # noqa: BLE001
                self._json({"error": str(e)}, 400)

    return Handler


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--port", type=int, default=8643)
    ap.add_argument("--runs", default=str(default_runs()), help="run directory root (A6700_RUNS)")
    ap.add_argument("--pair-root", default=str(default_pair_root()), help="pair rung root (A6700_PAIR_ROOT)")
    ap.add_argument("--qbin", default=os.environ.get("QBIN"), help="a6700 QEMU built at E9605 or later")
    ap.add_argument("--py", default=os.environ.get("A6700_PY"), help="python for the harness (default: cosim.sh)")
    ap.add_argument("--fps", type=float, default=3.0, help="browser frame poll rate (default 3)")
    args = ap.parse_args(argv)
    panel = Panel(args.runs, args.pair_root, qbin=args.qbin, py=args.py, fps=args.fps)
    server = ThreadingHTTPServer(("127.0.0.1", args.port), make_handler(panel))
    print(f"ILCE-6700 panel (interactive, not evidence): http://localhost:{args.port}", flush=True)
    try:
        server.serve_forever()
    except KeyboardInterrupt:
        pass
    finally:
        server.server_close()


if __name__ == "__main__":
    sys.exit(main())
