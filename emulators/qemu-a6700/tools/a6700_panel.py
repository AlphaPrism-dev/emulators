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

Per-run web UI (E6700008):

    python3 emulators/qemu-a6700/tools/a6700_panel.py --run RUNDIR [--port 0] [--side ap|cp|cosim]
        [--owner-pid PID] [--linger S] [--keys-socket PATH] [--qmp PATH --qmp-owner none]

The runners start it for every run (tools/research/a6700_webui_hook.py; opt out with --no-webui
or A6700_WEBUI=0). It binds 127.0.0.1 on a free port, writes RUNDIR/webui.json {url, pid, port}
and prints the URL. Everything it shows is tailed from the files the runners write (UARTs,
run.out/stderr.log, unimp.log, runctl.jsonl, gates, harness.log, the scanout tap, summary.json):
observer-free. Live push is Server-Sent Events on /events; the page needs no network.

GET  /events            SSE: hello (snapshot), lines, frame, json, state, timeline, keys, ended
GET  /status, /snapshot JSON run state / the hello snapshot
GET  /frame.png?side=ap&surface=N   newest complete tap frame of that surface
GET  /keys.live.txt     the applied live key events as an ap-keys schedule (replay input)
GET  /a6700_panel_camera.js, /a6700_panel_camera.css   the camera model (same origin, no CDN)
POST /key/<down|up|tap>/NAME {hold_ms}  live keys, only with the runner's --webui-control
                        (ap-keys-live, E6700008); else 409 with the reason
POST /touch/<press|move|release|tap> {x, y, hold_ms}   rear LCD touch (touch_request() lines);
                        409 while no key model is named "touch"
POST /observer {on}     OBSERVER mode (QMP timebase-boundary each second), refused (409) while
                        a runner or the link harness owns the run's QMP socket
POST /run/stop          SIGTERM to the owning runner (it stops its own QEMU)
"""

import argparse
import collections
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

def rgba4444_to_png(raw, width, height, stride_px, half_turn=False):
    """Tap raw (RGBA4444, little-endian 16-bit, nibble x 0x11 per channel) -> RGBA PNG bytes.

    Same nibble rule as tools/research/a6700_fbdump.convert_to_rgba: R bits 12..15, G 8..11,
    B 4..7, A 0..3.  Alpha is kept, so a transparent window stays transparent in the browser.
    half_turn: rotate the picture by 180 degrees (screen_half_turned())."""
    if stride_px < width or len(raw) < stride_px * 2 * height:
        raise ValueError("raw too short for the declared geometry")
    rows = []
    for y in range(height):
        sy = height - 1 - y if half_turn else y
        row = raw[sy * stride_px * 2: sy * stride_px * 2 + width * 2]
        if half_turn:
            row = b"".join(row[i:i + 2] for i in range(width * 2 - 2, -1, -2))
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


#: Hinge positions in which the side-hinged screen itself is physically turned upside down as seen by
#: its viewer [I] (derived from the hinge geometry; the firmware's panel address mode matches it).
HALF_TURN_HINGES = ("hinge-selfie", "hinge-turned")


def screen_half_turned(keys_log):
    """True when the last hinge position applied in this run's keys.live.jsonl is a turned one: the
    scanout picture is the glass in its own frame, the viewer sees it rotated by 180 degrees."""
    turned = False
    try:
        lines = Path(keys_log).read_text().splitlines()
    except OSError:
        return False
    for line in lines:
        try:
            key = json.loads(line).get("key")
        except (ValueError, AttributeError):
            continue
        if isinstance(key, str) and key.startswith("hinge-"):
            turned = key in HALF_TURN_HINGES
    return turned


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
                frame = {"draw": found[0]["draw_count"], "guest_ns": found[0].get("guest_time_ns"), "wall_ns": found[0].get("wall_ns"),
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


# --- per-run web UI (E6700008) ------------------------------------------------------------
#
# `--run DIR` serves one run directory (an a6700_run AP run, an a6700_cp_run CP run or a link
# harness co-sim directory with ap/ and cp/).  The runners start it through
# tools/research/a6700_webui_hook.py.  Every data channel is a file the runners already write,
# tailed from disk (observer-free); the browser gets them as Server-Sent Events on /events.

WEBUI_JSON = "webui.json"           # written by the panel: url, pid, port
RUN_INFO_JSON = "webui.run.json"    # written by the hook: side, QEMU command, runner argv
KEYS_INFO_JSON = "webui.keys.json"  # written by the hook with --webui-control: the key socket
KEYS_LIVE = "keys.live.jsonl"       # applied live key events, one ap-keys line each
TAIL_CHUNK = 256 * 1024             # bytes read per file and poll
HISTORY_LINES = 400                 # lines per channel kept for a new browser
PUSH_LINES = 500                    # lines per channel and poll pushed to the browser
LINE_CAP = 2000                     # characters per line shown
POLL_S = 0.25
PRINTK_RE = re.compile(r"^\[\s*(\d+\.\d+)\]")
# an ap-keys line: '<ms> <key> press|release', or a touch line '<ms> touch press|move|release <x> <y>'
SCHEDULE_RE = re.compile(r"^\d+ (?:\S+ (?:press|release)|touch (?:press|move|release) \d{1,3} \d{1,3})$")
SIDE_FILES = {
    "ap": (("uart", "uart0.log"), ("out", "run.out"), ("unimp", "unimp.log"),
           ("runctl", "runctl.jsonl"), ("pcgates", "pc_gates.log"),
           ("loopwatch", "loop_watch.log"), ("draws", "scanout/draws.jsonl"), ("keys", KEYS_LIVE)),
    "cp": (("uart", "cp-uart.log"), ("out", "stderr.log"), ("stdout", "stdout.log"),
           ("unimp", "unimp.log"), ("runctl", "runctl.jsonl"), ("pcgates", "pc_gates.log"),
           ("loopwatch", "loop_watch.log")),
}
#: Power-on launcher layout (plan AT; tools.research.a6700): one flat run directory for all three machines,
#: recognised by summary.json with this schema (or the explicit side "power-on").  Frames: scanout/ (ap only).
POWER_ON_SCHEMA = "a6700-power-on/1"
POWER_ON_FILES = {
    "ap": (("uart", "ap-uart0.log"), ("out", "ap.log"), ("unimp", "ap-unimp.log"), ("klog", "ap-klog.txt"),
           ("draws", "scanout/draws.jsonl"), ("keys", KEYS_LIVE)),
    "cp": (("uart", "cp-uart0.log"), ("out", "cp.log")),
    "dw": (("out", "dw.log"),),
}
POWER_ON_TOP = (("loader", "loader-log.txt"), ("harness", "start.txt"))
TOP_FILES = (("harness", "harness.log"), ("runner", "runner.out"), ("cprunner", "cp-runner.out"))
SIDE_JSON = ("gates.json", "summary.json")
TOP_JSON = ("harness.json",)
NO_MODEL_REASON = "no hardware model yet"
CONTROL_OFF = ("camera control is off for this run: start the runner with --webui-control "
               "(adds ap-keys-live, E6700008); without it the run has no live key input")
MACHINE_SRC = HERE.parent / "hw" / "arm" / "sony-a6700.c"
#: Static files the page loads (same origin only; served from this directory).
STATIC_FILES = {"a6700_panel_camera.js": "text/javascript; charset=utf-8",
                "a6700_panel_camera.css": "text/css; charset=utf-8"}

#: Every control of the interactive camera model, by canonical live-key name.
#:
#: The canonical name is the `<key>` of an ap-keys / ap-keys-live request line.  The panel lights a
#: control up as soon as that name appears in key_catalogue() (the key tables of sony-a6700.c) or in
#: the QEMU hello; until then it is drawn disabled with NO_MODEL_REASON.  So a new C key model only
#: has to use the name below; the panel needs no change.
#:
#: Request lines the panel sends for each kind (QEMU's ap-keys-live parser decides; anything it does
#: not know is refused there):
#:   button    short click: `<name> tap <hold_ms>`; press and hold: `<name> press`, `<name> release`
#:   detent    one dial or wheel detent: `<name> tap <hold_ms>` (cw and ccw are separate names)
#:   position  a switch position (mode dial, still/movie/S&Q switch, ON/OFF ring): the previous
#:             position's `<old> release` (when the panel selected one), then `<new> press`; the
#:             level stays until the next selection.  The still position of the still/movie/S&Q
#:             switch has no name of its own: selecting it releases the movie or S&Q position.
#:             The mode dial and that switch are separate groups (the dial keeps its position).
#:   touch     rear LCD touch, x 0..639 and y 0..479 in screen pixels (the 640x480 tap surface):
#:             `touch press <x> <y>`, `touch move <x> <y>` (at most one per 20 ms),
#:             `touch release <x> <y>`, and `touch tap <x> <y> <hold_ms>` for a short click
#:             (see touch_request()).
#:
#: Already modelled (2026-12): enter, up, down, left, right (ADC 0.0 bands), custom (GPIO 17.18),
#: and the E9451 front keys power, play, menu (only with the cp-front-key stand-in, AP-only runs).
#: The canonical names of the inputs without a model are: shutter-half, shutter-full, movie, fn,
#: af-on, c1, c2, c3, trash, mode-dial-<auto|p|a|s|m|mr1|mr2|mr3|movie|sq>, dial-front-cw,
#: dial-front-ccw, dial-rear-cw, dial-rear-ccw, wheel-cw, wheel-ccw, power-on, power-off, touch.
CAMERA_CONTROLS = (
    # name, label, kind
    ("shutter-half", "Shutter half press (S1)", "button"),
    ("shutter-full", "Shutter full press (S2)", "button"),
    ("movie", "MOVIE (REC)", "button"),
    ("fn", "Fn", "button"),
    ("af-on", "AF-ON", "button"),
    ("c1", "C1", "button"),
    ("c2", "C2", "button"),
    ("c3", "C3", "button"),
    ("trash", "Trash / C4", "button"),
    ("menu", "MENU", "button"),
    ("play", "Playback", "button"),
    ("enter", "Control wheel centre", "button"),
    ("up", "Control wheel up (DISP)", "button"),
    ("down", "Control wheel down", "button"),
    ("left", "Control wheel left", "button"),
    ("right", "Control wheel right", "button"),
    ("custom", "CUSTOM (GPIO 17.18, body position not decoded)", "button"),
    ("power", "POWER (cp-front-key bit 0)", "button"),
    ("wheel-cw", "Control wheel turn cw", "detent"),
    ("wheel-ccw", "Control wheel turn ccw", "detent"),
    ("dial-front-cw", "Front dial cw", "detent"),
    ("dial-front-ccw", "Front dial ccw", "detent"),
    ("dial-rear-cw", "Rear dial cw", "detent"),
    ("dial-rear-ccw", "Rear dial ccw", "detent"),
    ("mode-dial-auto", "Mode dial AUTO", "position"),
    ("mode-dial-p", "Mode dial P", "position"),
    ("mode-dial-a", "Mode dial A", "position"),
    ("mode-dial-s", "Mode dial S", "position"),
    ("mode-dial-m", "Mode dial M", "position"),
    ("mode-dial-mr1", "Mode dial MR 1", "position"),
    ("mode-dial-mr2", "Mode dial MR 2", "position"),
    ("mode-dial-mr3", "Mode dial MR 3", "position"),
    ("mode-dial-movie", "Still/Movie/S&Q switch: Movie", "position"),
    ("mode-dial-sq", "Still/Movie/S&Q switch: S&Q", "position"),
    ("power-on", "ON/OFF switch: ON", "position"),
    ("power-off", "ON/OFF switch: OFF", "position"),
    ("touch", "Rear LCD touch", "touch"),
)
CONTROL_NAME_RE = re.compile(r"^[a-z0-9_-]{1,39}$")
TOUCH_W, TOUCH_H = 640, 480                 # the scanout tap surface (x 0..639, y 0..479)
TOUCH_ACTIONS = ("press", "move", "release", "tap")
TOUCH_NO_MODEL = "touch: " + NO_MODEL_REASON


def key_catalogue(src=MACHINE_SRC):
    """Key names of the ap-keys tables in the machine source (display before QEMU answers)."""
    try:
        text = Path(src).read_text(encoding="utf-8", errors="replace")
    except OSError:
        return []
    out = []
    for table, kind in (("a6700_ap_key_names", "adc/gpio"), ("a6700_ap_front_names", "front")):
        m = re.search(table + r"\[\]\s*=\s*\{(.*?)\n\};", text, re.S)
        if m:
            out += [{"name": n, "input": kind} for n in re.findall(r'\{\s*"([a-z0-9_-]+)"', m.group(1))]
    return out


def camera_controls(catalogue=None):
    """CAMERA_CONTROLS with each control's model state: `modelled` is true when its canonical
    name is in the key catalogue (key_catalogue() by default)."""
    catalogue = key_catalogue() if catalogue is None else catalogue
    inputs = {k["name"]: k.get("input") for k in catalogue}
    return [{"name": name, "label": label, "kind": kind, "modelled": name in inputs,
             "input": inputs.get(name), "reason": None if name in inputs else NO_MODEL_REASON}
            for name, label, kind in CAMERA_CONTROLS]


def half_turn_touch(text):
    """A touch request line with its position rotated by 180 degrees on the 640x480 surface."""
    tok = text.split()
    tok[2], tok[3] = str(TOUCH_W - 1 - int(tok[2])), str(TOUCH_H - 1 - int(tok[3]))
    return " ".join(tok)


def touch_request(action, x, y, hold_ms=None):
    """One ap-keys-live touch request line: `touch press|move|release <x> <y>` or
    `touch tap <x> <y> <hold_ms>`; x 0..639, y 0..479 (screen pixels of the 640x480 surface)."""
    if action not in TOUCH_ACTIONS:
        raise ValueError("touch action: press, move, release or tap")
    pos = []
    for v, top, axis in ((x, TOUCH_W, "x"), (y, TOUCH_H, "y")):
        if isinstance(v, bool) or not isinstance(v, (int, float)) or v != v:
            raise ValueError(f"touch {axis}: a number")
        v = int(v)
        if not 0 <= v < top:
            raise ValueError(f"touch {axis}: 0..{top - 1}")
        pos.append(v)
    text = f"touch {action} {pos[0]} {pos[1]}"
    if action == "tap":
        hold = 100 if hold_ms is None else hold_ms
        if isinstance(hold, bool) or not isinstance(hold, (int, float)) or not 1 <= hold <= 10000:
            raise ValueError("touch hold_ms: 1..10000")
        text += f" {int(hold)}"
    return text


def live_schedule(text):
    """keys.live.jsonl text -> ap-keys schedule lines (the replay input), in file order."""
    out = []
    for n, line in enumerate(text.splitlines(), 1):
        line = line.strip()
        if not line:
            continue
        rec = json.loads(line)
        sched = str(rec.get("schedule", ""))
        if not SCHEDULE_RE.match(sched):
            raise ValueError(f"line {n}: no ap-keys schedule line in {line[:120]}")
        out.append(sched)
    return out


def live_record(answer, wall=None):
    """One keys.live.jsonl record from a QEMU 'fired' answer (E6700008)."""
    if answer.get("ap_keys_live") != "fired" or not SCHEDULE_RE.match(str(answer.get("schedule", ""))):
        raise ValueError(f"not a fired ap-keys-live answer: {answer}")
    late = int(answer.get("late_ns", 0))
    return {"schedule": answer["schedule"], "guest_ms": answer["guest_ms"], "key": answer["key"],
            "action": answer["action"], "seq": answer["seq"], "guest_ns": answer["guest_ns"],
            "icount": answer["icount"], "late_ns": late, "replay_exact": late <= 0,
            "effect": answer.get("effect"), "source": "webui",
            **{k: answer[k] for k in ("request_epoch", "epoch", "relay_epoch") if k in answer},
            "wall": round(time.time() if wall is None else wall, 3)}


def newest_frames(scan_dir):
    """Newest complete tap frame per surface: {surface: (meta, raw_path)} (same rules as
    newest_frame: a JSON whose raw is missing or short is skipped)."""
    best = {}
    try:
        names = os.listdir(scan_dir)
    except OSError:
        return {}
    for name in names:
        m = TAP_RE.match(name)
        if not m:
            continue
        surface, draw = int(m.group(1)), int(m.group(3))
        if surface in best and draw <= best[surface][0]:
            continue
        try:
            meta = json.loads((Path(scan_dir) / name).read_text())
            raw = Path(scan_dir) / meta["raw_file"]
            if raw.stat().st_size != int(meta["raw_bytes"]):
                continue
        except (OSError, ValueError, KeyError):
            continue
        best[surface] = (draw, meta, raw)
    return {s: (v[1], v[2]) for s, v in best.items()}


class FileTail:
    """Appended lines of one file; restarts on truncation or replacement (new inode)."""

    def __init__(self, path):
        self.path = Path(path)
        self.pos = 0
        self.ident = None
        self.part = b""

    def poll(self, limit=TAIL_CHUNK):
        try:
            st = self.path.stat()
        except OSError:
            return []
        ident = (st.st_dev, st.st_ino)
        if ident != self.ident or st.st_size < self.pos:
            self.ident, self.pos, self.part = ident, 0, b""
        if st.st_size == self.pos:
            return []
        try:
            with open(self.path, "rb") as fh:
                fh.seek(self.pos)
                data = fh.read(limit)
        except OSError:
            return []
        self.pos += len(data)
        lines = (self.part + data).split(b"\n")
        self.part = lines.pop()
        if len(self.part) > 65536:          # an unterminated runaway line
            lines.append(self.part)
            self.part = b""
        return [l.decode("utf-8", "replace").rstrip("\r")[:LINE_CAP] for l in lines]


class EventHub:
    """Numbered events for the SSE clients (bounded; a new client starts from a snapshot)."""

    def __init__(self, keep=4000):
        self.cond = threading.Condition()
        self.seq = 0
        self.events = collections.deque(maxlen=keep)
        self.closed = False

    def publish(self, kind, data):
        with self.cond:
            self.seq += 1
            self.events.append((self.seq, kind, data))
            self.cond.notify_all()
            return self.seq

    def after(self, seq, timeout):
        with self.cond:
            if not self.closed and (not self.events or self.events[-1][0] <= seq):
                self.cond.wait(timeout)
            return [e for e in self.events if e[0] > seq], self.closed

    def close(self):
        with self.cond:
            self.closed = True
            self.cond.notify_all()


def sse_message(seq, kind, data):
    return f"id: {seq}\nevent: {kind}\ndata: {json.dumps(data, separators=(',', ':'))}\n\n".encode()


def run_layout(run_dir, side=None):
    """{'mode': 'cosim'|'ap'|'cp', 'sides': {side: dir}}.  A link-harness directory has ap/ and
    cp/ (they appear after the harness starts, so the hook names the side)."""
    run_dir = Path(run_dir)
    if side is None:
        try:
            if json.loads((run_dir / "summary.json").read_text()).get("schema") == POWER_ON_SCHEMA:
                return run_layout(run_dir, "power-on")
        except (OSError, ValueError, AttributeError):
            pass
        if (run_dir / "ap").is_dir() or (run_dir / "cp").is_dir() or (run_dir / "harness.log").exists():
            side = "cosim"
        elif (run_dir / "cp-uart.log").exists() or (run_dir / "stderr.log").exists():
            side = "cp"
        else:
            side = "ap"
    if side == "cosim":
        return {"mode": "cosim", "sides": {"ap": run_dir / "ap", "cp": run_dir / "cp"}}
    if side == "power-on":
        return {"mode": "power-on", "sides": {s: run_dir for s in POWER_ON_FILES}}
    if side not in ("ap", "cp"):
        raise ValueError(f"side {side!r}: ap, cp, cosim or power-on")
    return {"mode": side, "sides": {side: run_dir}}


def pid_alive(pid):
    if not pid:
        return False
    try:
        os.kill(int(pid), 0)
    except ProcessLookupError:
        return False
    except PermissionError:
        return True
    except OSError:
        return False
    return True


class RunWatcher:
    """Tails the run directory's files and turns them into hub events and a run state."""

    def __init__(self, run_dir, hub, side=None, owner_pid=None):
        self.run_dir = Path(run_dir)
        self.hub = hub
        self.layout = run_layout(self.run_dir, side)
        self.owner_pid = owner_pid
        self.lock = threading.Lock()
        self.tails = {}
        for s, d in self.layout["sides"].items():
            for ch, rel in (POWER_ON_FILES if self.layout["mode"] == "power-on" else SIDE_FILES)[s]:
                self.tails[f"{s}.{ch}"] = FileTail(d / rel)
        if self.layout["mode"] == "power-on":
            for ch, rel in POWER_ON_TOP:
                self.tails[ch] = FileTail(self.run_dir / rel)
            self.timebase = None
        elif self.layout["mode"] == "cosim":
            for ch, rel in TOP_FILES:
                self.tails[ch] = FileTail(self.run_dir / rel)
            self.timebase = FileTail(self.run_dir / "timebase-samples.jsonl")
        else:
            self.timebase = None
        self.history = {ch: collections.deque(maxlen=HISTORY_LINES) for ch in self.tails}
        self.json_stamp = {}
        self.json_value = {}
        self.frames = {}                     # (side, surface) -> frame info
        self.timeline = collections.deque(maxlen=600)
        self.state = {"owner_pid": owner_pid, "owner_alive": pid_alive(owner_pid), "ended": False,
                      "sides": {s: {"uart_guest_s": None, "guest_ns": None, "icount": None,
                                    "verdict": None} for s in self.layout["sides"]},
                      "epoch": None, "skew_ns": None}
        self._last_state = None

    def json_files(self):
        if self.layout["mode"] == "power-on":        # one summary.json for the whole run, shown as the ap side's
            return [("ap/summary.json", self.run_dir / "summary.json")]
        out = []
        for s, d in self.layout["sides"].items():
            out += [(f"{s}/{name}", d / name) for name in SIDE_JSON]
        if self.layout["mode"] == "cosim":
            out += [(name, self.run_dir / name) for name in TOP_JSON]
        return out

    def _event(self, side, kind, text, guest_ns=None, icount=None):
        item = {"wall": round(time.time(), 3), "side": side, "kind": kind, "text": text[:300],
                "guest_ns": guest_ns, "icount": icount}
        self.timeline.append(item)
        self.hub.publish("timeline", item)

    def _lines(self, ch, lines):
        side = ch.split(".", 1)[0] if "." in ch else None
        st = self.state["sides"].get(side) if side else None
        kind = ch.split(".", 1)[-1]
        for line in lines:
            if kind == "uart" and st is not None:
                m = PRINTK_RE.match(line)
                if m:
                    st["uart_guest_s"] = float(m.group(1))
            elif kind in ("runctl", "keys"):
                try:
                    rec = json.loads(line)
                except ValueError:
                    continue
                if kind == "keys":
                    self._event(side, "key", f"{rec.get('schedule')} -> {rec.get('effect')}"
                                + ("" if rec.get("replay_exact", True) else " (late)"),
                                rec.get("guest_ns"), rec.get("icount"))
                    continue
                g, ic = rec.get("guest_ns"), rec.get("icount")
                if st is not None and isinstance(g, int) and g >= (st["guest_ns"] or 0):
                    st["guest_ns"], st["icount"] = g, ic
                name = rec.get("name") or rec.get("runctl") or rec.get("verdict") or "event"
                self._event(side, "runctl", f"{name} {rec.get('kind') or ''}".strip(), g, ic)
            elif kind == "pcgates" and line.startswith("HIT "):
                self._event(side, "gate-hit", line[4:200])
            elif ch == "harness" and ("verdict" in line or "exit" in line):
                self._event(None, "harness", line)

    def _json(self, name, path):
        try:
            st = path.stat()
        except OSError:
            return
        stamp = (st.st_mtime_ns, st.st_size)
        if self.json_stamp.get(name) == stamp:
            return
        try:
            value = json.loads(path.read_text())
        except (OSError, ValueError):
            return                            # being written; next poll
        self.json_stamp[name] = stamp
        old = self.json_value.get(name)
        self.json_value[name] = value
        self.hub.publish("json", {"name": name, "data": value})
        side = name.split("/", 1)[0] if "/" in name else None
        if name.endswith("gates.json") and isinstance(value, dict):
            seen = {r.get("gate") for r in (old or {}).get("reached", [])} if isinstance(old, dict) else set()
            for r in value.get("reached", []):
                if r.get("gate") not in seen:
                    t = r.get("guest_time")
                    self._event(side, "gate", f"{r.get('gate')} ({r.get('source')})",
                                int(t * 1e9) if isinstance(t, (int, float)) else None)
        elif name.endswith("summary.json") and isinstance(value, dict):
            self.state["sides"][side]["verdict"] = value.get("verdict") or (value.get("stop") or {}).get("reason")
            self._event(side, "summary", f"summary.json: verdict {value.get('verdict')} "
                        f"({str(value.get('verdict_reason') or value.get('exit_status') or '')[:160]})")
        elif name == "harness.json" and isinstance(value, dict):
            rv = value.get("run_verdict") or {}
            self._event(None, "summary", f"harness.json: {value.get('verdict')} "
                        f"run verdict {rv.get('name')}")

    def _frames(self):
        for s, d in self.layout["sides"].items():
            if self.layout["mode"] == "power-on" and s != "ap":
                continue
            for surface, (meta, _raw) in newest_frames(d / "scanout").items():
                key = (s, surface)
                prev = self.frames.get(key)
                if prev and prev["draw"] == meta.get("draw_count"):
                    continue
                info = {"side": s, "surface": surface, "draw": meta.get("draw_count"),
                        "guest_ns": meta.get("guest_time_ns"), "wall_ns": meta.get("wall_ns"), "width": meta.get("width"),
                        "height": meta.get("height"), "format": meta.get("format"),
                        "all_zero": (meta.get("analysis") or {}).get("all_zero")}
                self.frames[key] = info
                self.hub.publish("frame", info)
                if prev is None:
                    self._event(s, "frame", f"first complete tap frame of surface {surface} "
                                f"(draw {info['draw']})", info["guest_ns"])

    def _run_ended(self):
        if self.layout["mode"] == "cosim":
            return "harness.json" in self.json_value
        if self.layout["mode"] == "power-on":
            return "ap/summary.json" in self.json_value
        return all(f"{s}/summary.json" in self.json_value for s in self.layout["sides"])

    def poll_once(self):
        with self.lock:
            for ch, tail in self.tails.items():
                lines = tail.poll()
                if not lines:
                    continue
                self.history[ch].extend(lines)
                self._lines(ch, lines)
                self.hub.publish("lines", {"ch": ch, "lines": lines[-PUSH_LINES:],
                                           "skipped": max(0, len(lines) - PUSH_LINES)})
            if self.timebase is not None:
                last = None
                for line in self.timebase.poll():
                    last = line
                if last:
                    try:
                        tb = json.loads(last)
                        self.state["epoch"], self.state["skew_ns"] = tb.get("epoch"), tb.get("skew_ns")
                        for s in ("ap", "cp"):
                            if tb.get(f"{s}_vclock_ns") is not None:
                                self.state["sides"][s]["guest_ns"] = tb[f"{s}_vclock_ns"]
                                self.state["sides"][s]["icount"] = tb.get(f"{s}_icount")
                    except ValueError:
                        pass
            for name, path in self.json_files():
                self._json(name, path)
            self._frames()
            self.state["owner_alive"] = pid_alive(self.owner_pid)
            self.state["ended"] = self._run_ended()
            snap = json.dumps(self.state, sort_keys=True)
            if snap != self._last_state:
                self._last_state = snap
                self.hub.publish("state", json.loads(snap))

    def snapshot(self):
        with self.lock:
            return {"state": json.loads(json.dumps(self.state)), "layout": {
                        "mode": self.layout["mode"],
                        "sides": {s: str(d) for s, d in self.layout["sides"].items()}},
                    "channels": {ch: list(h) for ch, h in self.history.items()},
                    "timeline": list(self.timeline), "frames": list(self.frames.values()),
                    "json": dict(self.json_value)}


class KeysLink:
    """Client of the machine's ap-keys-live chardev (a unix socket QEMU listens on).

    Requests go one at a time; QEMU answers each with 'scheduled' (one per event; a tap is two)
    or 'refused'.  'fired' answers arrive when the guest clock reaches the event and are
    appended to keys.live.jsonl (the replay record).  A dropped connection is retried."""

    def __init__(self, sock_path, log_path, hub, retry_s=0.5):
        self.sock_path = str(sock_path)
        self.log_path = Path(log_path)
        self.hub = hub
        self.retry_s = retry_s
        self.sock = None
        self.hello = None
        self.error = None
        self.stopping = False
        self.req_lock = threading.Lock()
        self.replies = collections.deque()
        self.reply_cond = threading.Condition()
        self.thread = threading.Thread(target=self._loop, daemon=True)
        self.thread.start()

    @property
    def connected(self):
        return self.sock is not None

    def _loop(self):
        import socket
        while not self.stopping:
            try:
                s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
                s.connect(self.sock_path)
            except OSError as e:
                self.error = f"waiting for {self.sock_path}: {e.strerror or e}"
                time.sleep(self.retry_s)
                continue
            self.sock, self.error = s, None
            buf = b""
            try:
                while not self.stopping:
                    data = s.recv(65536)
                    if not data:
                        break
                    buf += data
                    while b"\n" in buf:
                        line, buf = buf.split(b"\n", 1)
                        self._answer(line.decode("utf-8", "replace"))
            except OSError as e:
                self.error = f"connection lost: {e}"
            finally:
                self.sock = None
                s.close()
            if not self.stopping:
                self.error = self.error or "QEMU closed the key socket (run ended?)"
                self.hub.publish("keys", {"connected": False, "error": self.error})
                time.sleep(self.retry_s)

    def _answer(self, line):
        try:
            obj = json.loads(line)
        except ValueError:
            return
        kind = obj.get("ap_keys_live")
        if kind == "hello":
            self.hello = obj
            self.hub.publish("keys", {"connected": True, "hello": obj})
            return
        if kind == "fired":
            try:
                rec = live_record(obj)
            except ValueError as e:            # keep the reader alive; show it on the page
                self.hub.publish("keys", {"unrecorded": str(e)[:300]})
                return
            with open(self.log_path, "a", encoding="utf-8") as fh:
                fh.write(json.dumps(rec, separators=(",", ":")) + "\n")
            self.hub.publish("keys", {"fired": rec})
            return
        if kind in ("scheduled", "refused"):
            self.hub.publish("keys", {kind: obj})
            with self.reply_cond:
                self.replies.append(obj)
                self.reply_cond.notify_all()

    def request(self, text, timeout=5.0):
        """Send one request line; returns QEMU's answers to it (scheduled or refused)."""
        if "\n" in text or len(text) > 120:
            raise ValueError("one request line of at most 120 characters")
        want = 2 if " tap " in f" {text} " else 1
        with self.req_lock:
            sock = self.sock
            if sock is None:
                raise RuntimeError(self.error or "not connected to the key socket")
            with self.reply_cond:
                self.replies.clear()
            sock.sendall(text.encode() + b"\n")
            out = []
            deadline = time.monotonic() + timeout
            with self.reply_cond:
                while len(out) < want:
                    while not self.replies:
                        left = deadline - time.monotonic()
                        if left <= 0:
                            raise RuntimeError(f"no answer from QEMU to {text!r} within {timeout:g} s")
                        self.reply_cond.wait(left)
                    obj = self.replies.popleft()
                    out.append(obj)
                    if obj.get("ap_keys_live") == "refused":
                        break
            return out

    def close(self):
        self.stopping = True
        s = self.sock
        if s is not None:
            try:
                s.shutdown(2)
            except OSError:
                pass


def qmp_boundary(sock_path, timeout=2.0):
    """OBSERVER: one qom-get of /machine timebase-boundary over QMP (a QMP round trip perturbs
    host timing; only used when no runner or harness owns the socket)."""
    import socket
    s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    s.settimeout(timeout)
    s.connect(str(sock_path))
    f = s.makefile("rwb")
    try:
        def call(cmd, **arguments):
            f.write(json.dumps({"execute": cmd, **({"arguments": arguments} if arguments else {})})
                    .encode() + b"\n")
            f.flush()
            while True:
                msg = json.loads(f.readline() or b"{}")
                if "return" in msg or "error" in msg or not msg:
                    if "error" in msg or not msg:
                        raise RuntimeError(f"QMP {cmd}: {msg.get('error') or 'closed'}")
                    return msg["return"]
        json.loads(f.readline() or b"{}")         # greeting
        call("qmp_capabilities")
        value = call("qom-get", path="/machine", property="timebase-boundary")
        return json.loads(value) if isinstance(value, str) else value
    finally:
        f.close()
        s.close()


class RunPanel:
    """The per-run web UI: one run directory, file tails, optional live keys and observer."""

    def __init__(self, run_dir, side=None, owner_pid=None, keys_socket=None, qmp=None,
                 qmp_owner=None, poll_s=POLL_S):
        self.run_dir = Path(run_dir).resolve()
        self.hub = EventHub()
        self.watcher = RunWatcher(self.run_dir, self.hub, side=side, owner_pid=owner_pid)
        self.owner_pid = owner_pid
        self.poll_s = poll_s
        self.keys_socket = keys_socket
        self.keys = None
        self.qmp = qmp
        self.qmp_owner = qmp_owner
        self.observer_on = False
        self.observer_last = None
        self.frames = {}                       # (side, surface) -> Frames-like cache
        self.stop_event = threading.Event()
        try:
            self.info = json.loads((self.run_dir / RUN_INFO_JSON).read_text())
        except (OSError, ValueError):
            self.info = {}
        self._maybe_keys()

    # keys
    def _keys_info(self):
        if self.keys_socket:
            return str(self.keys_socket)
        for d in [self.run_dir] + list(self.watcher.layout["sides"].values()):
            try:
                return json.loads((Path(d) / KEYS_INFO_JSON).read_text())["socket"]
            except (OSError, ValueError, KeyError):
                continue
        return None

    def _maybe_keys(self):
        if self.keys is not None or "ap" not in self.watcher.layout["sides"]:
            return
        sock = self._keys_info()
        if sock:
            self.keys_socket = sock
            ap_dir = self.watcher.layout["sides"]["ap"]
            ap_dir.mkdir(parents=True, exist_ok=True)
            self.keys = KeysLink(sock, ap_dir / KEYS_LIVE, self.hub)

    def control(self):
        if self.keys is None:
            return {"live": False, "connected": False, "reason": CONTROL_OFF}
        return {"live": True, "connected": self.keys.connected, "socket": self.keys_socket,
                "error": self.keys.error, "hello": self.keys.hello,
                "log": str(self.keys.log_path)}

    def key(self, action, name, hold_ms=None):
        if self.keys is None:
            raise PermissionError(CONTROL_OFF)
        if not re.match(r"^[A-Za-z0-9_.=-]{1,39}$", name):
            raise ValueError("key: 1-39 characters from A-Z a-z 0-9 _ . = -")
        if action == "down":
            text = f"{name} press"
        elif action == "up":
            text = f"{name} release"
        elif action == "tap":
            hold = int(hold_ms if hold_ms is not None else 100)
            text = f"{name} tap {hold}"
        else:
            raise ValueError("action: down, up or tap")
        return self._request(text)

    def _request(self, text):
        answers = self.keys.request(text)
        refused = [a for a in answers if a.get("ap_keys_live") == "refused"]
        if refused:
            raise LookupError(refused[0].get("error", "refused"))
        return {"request": text, "scheduled": answers}

    def modelled_names(self):
        """Key names with an input model: the QEMU hello when connected, else key_catalogue()."""
        hello = self.keys.hello if self.keys is not None else None
        if hello and isinstance(hello.get("keys"), list):
            return {k.get("name") for k in hello["keys"] if isinstance(k, dict)}
        return {k["name"] for k in key_catalogue()}

    def touch(self, action, body):
        """Rear LCD touch (touch_request() line); refused while no key model is named 'touch'."""
        if self.keys is None:
            raise PermissionError(CONTROL_OFF)
        text = touch_request(action, body.get("x"), body.get("y"), body.get("hold_ms"))
        if self.half_turned():          # the click is on the turned picture: back to glass coordinates
            text = half_turn_touch(text)
        if "touch" not in self.modelled_names():
            raise PermissionError(TOUCH_NO_MODEL)
        return self._request(text)

    def half_turned(self):
        """The viewer's picture of the rear screen is rotated (power-on runs: the AP side is the panel)."""
        if self.watcher.layout["mode"] != "power-on":
            return False
        return screen_half_turned(self.watcher.layout["sides"]["ap"] / KEYS_LIVE)

    # observer
    def observer_allowed(self):
        if self.watcher.layout["mode"] == "cosim" or self.qmp_owner == "harness":
            return False, "QMP of a co-sim belongs to the link harness (one QMP client per QEMU, E9608)"
        if self.qmp_owner == "runner":
            return False, "QMP of a runctl run belongs to the runner (one QMP client per QEMU, E9608)"
        if not self.qmp:
            return False, "this run has no QMP socket"
        return True, ("OBSERVER: reads QMP timebase-boundary once per second; a QMP round trip "
                      "perturbs host timing (E9211): no stop claim from such a run")

    def set_observer(self, on):
        ok, why = self.observer_allowed()
        if on and not ok:
            raise PermissionError(why)
        self.observer_on = bool(on)
        self.hub.publish("observer", {"on": self.observer_on, "reason": why})
        return {"on": self.observer_on, "reason": why}

    def _observe(self):
        try:
            self.observer_last = {"wall": round(time.time(), 3), "boundary": qmp_boundary(self.qmp)}
        except (OSError, ValueError, RuntimeError) as e:
            self.observer_last = {"wall": round(time.time(), 3), "error": str(e)}
        self.hub.publish("observer", {"on": True, "sample": self.observer_last})

    # frames
    def frame(self, side, surface):
        sides = self.watcher.layout["sides"]
        if side not in sides:
            raise ValueError(f"side {side!r} is not part of this run")
        found = newest_frames(sides[side] / "scanout").get(int(surface))
        if found is None:
            return None, None
        meta, raw = found
        key = (side, int(surface))
        turn = side == "ap" and self.half_turned()
        cached = self.frames.get(key)
        if cached and cached[0] == (str(raw), meta["draw_count"], turn):
            return cached[1], meta
        if meta["format"] != "rgba4444":
            raise ValueError(f"tap format {meta['format']} is not shown (rgba4444 only)")
        png = rgba4444_to_png(raw.read_bytes(), int(meta["width"]), int(meta["height"]),
                              int(meta["stride_px"]), half_turn=turn)
        self.frames[key] = ((str(raw), meta["draw_count"], turn), png)
        return png, meta

    def status(self):
        snap_layout = {"mode": self.watcher.layout["mode"],
                       "sides": {s: str(d) for s, d in self.watcher.layout["sides"].items()}}
        ok, why = self.observer_allowed()
        return {"panel": "a6700", "mode": "run", "interactive": True, "run_dir": str(self.run_dir),
                "layout": snap_layout, "state": self.watcher.state, "info": self.info,
                "control": self.control(), "keys_catalogue": key_catalogue(),
                "camera": {"controls": camera_controls(), "no_model_reason": NO_MODEL_REASON,
                           "touch": {"width": TOUCH_W, "height": TOUCH_H, "move_min_ms": 20}},
                "observer": {"allowed": ok, "on": self.observer_on, "reason": why,
                             "last": self.observer_last}}

    def hello(self):
        out = self.watcher.snapshot()
        out["status"] = self.status()
        return out

    def stop_run(self):
        if not self.owner_pid or not pid_alive(self.owner_pid):
            raise RuntimeError("the runner of this run is not running")
        os.kill(int(self.owner_pid), signal.SIGTERM)   # the runner stops its own QEMU
        return {"sigterm": int(self.owner_pid)}

    # loop
    def loop(self, linger_s=0.0):
        """Poll until stopped; ends by itself linger_s after the owner process is gone."""
        gone_at = None
        last_obs = 0.0
        while not self.stop_event.is_set():
            self._maybe_keys()
            self.watcher.poll_once()
            if self.observer_on and time.monotonic() - last_obs >= 1.0:
                last_obs = time.monotonic()
                self._observe()
            if self.owner_pid and not pid_alive(self.owner_pid):
                gone_at = gone_at or time.monotonic()
                if time.monotonic() - gone_at >= linger_s:
                    break
            self.stop_event.wait(self.poll_s)
        self.finish()

    def finish(self):
        self.watcher.poll_once()                # the last lines and summary.json
        self.hub.publish("ended", {"wall": round(time.time(), 3),
                                   "reason": "the run's web UI server stops"})
        if self.keys is not None:
            self.keys.close()
        self.hub.close()


def make_run_handler(rp):
    page = PAGE

    class Handler(BaseHTTPRequestHandler):
        protocol_version = "HTTP/1.1"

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

        def _events(self):
            self.send_response(200)
            self.send_header("Content-Type", "text/event-stream")
            self.send_header("Cache-Control", "no-store")
            self.send_header("Connection", "close")
            self.end_headers()
            self.close_connection = True
            seq = rp.hub.seq
            try:
                self.wfile.write(b"retry: 2000\n\n" + sse_message(seq, "hello", rp.hello()))
                self.wfile.flush()
                quiet = time.monotonic()
                while True:
                    events, closed = rp.hub.after(seq, 1.0)
                    for s, kind, data in events:
                        self.wfile.write(sse_message(s, kind, data))
                        seq = s
                    if events:
                        quiet = time.monotonic()
                    elif time.monotonic() - quiet > 15:
                        self.wfile.write(b": keepalive\n\n")
                        quiet = time.monotonic()
                    self.wfile.flush()
                    if closed:
                        return
            except (BrokenPipeError, ConnectionResetError, OSError):
                return

        def do_GET(self):
            url = urlsplit(self.path)
            q = parse_qs(url.query)
            try:
                if url.path == "/":
                    self._send(200, page.read_bytes(), "text/html; charset=utf-8")
                elif url.path.lstrip("/") in STATIC_FILES:
                    name = url.path.lstrip("/")
                    self._send(200, (HERE / name).read_bytes(), STATIC_FILES[name])
                elif url.path == "/events":
                    self._events()
                elif url.path == "/status":
                    self._json(rp.status())
                elif url.path == "/snapshot":
                    self._json(rp.hello())
                elif url.path == "/frame.png":
                    side = q.get("side", ["ap"])[0]
                    png, meta = rp.frame(side, int(q.get("surface", ["0"])[0]))
                    if png is None:
                        self._send(404, b"no frame yet", "text/plain", {"X-A6700-Frame": "none"})
                    else:
                        self._send(200, png, "image/png",
                                   {"X-A6700-Frame": "ok", "X-A6700-Draw": str(meta["draw_count"]),
                                    "X-A6700-Guest-Ns": str(meta.get("guest_time_ns", ""))})
                elif url.path == "/keys.live.txt":
                    path = rp.watcher.layout["sides"].get("ap", rp.run_dir) / KEYS_LIVE
                    text = path.read_text() if path.exists() else ""
                    body = ("# ap-keys schedule replaying the live input of " + str(rp.run_dir) +
                            "\n" + "".join(l + "\n" for l in live_schedule(text)))
                    self._send(200, body.encode(), "text/plain; charset=utf-8")
                else:
                    self._json({"error": "not found"}, 404)
            except Exception as e:          # noqa: BLE001 - shown on the page
                self._json({"error": str(e)}, 503)

        def do_POST(self):
            if self.headers.get("X-A6700-Panel") != "1":
                return self._json({"error": "missing X-A6700-Panel header"}, 403)
            parts = urlsplit(self.path).path.strip("/").split("/")
            try:
                size = int(self.headers.get("Content-Length") or 0)
                if size > 65536:
                    raise ValueError("request body too large")
                body = json.loads(self.rfile.read(size) or b"{}")
                if len(parts) == 3 and parts[0] == "key" and parts[1] in ("down", "up", "tap"):
                    return self._json(rp.key(parts[1], parts[2], body.get("hold_ms")))
                if len(parts) == 2 and parts[0] == "touch" and parts[1] in TOUCH_ACTIONS:
                    return self._json(rp.touch(parts[1], body))
                if parts == ["observer"]:
                    return self._json(rp.set_observer(bool(body.get("on"))))
                if parts == ["run", "stop"]:
                    return self._json(rp.stop_run())
                if parts in (["emu", "pause"], ["emu", "resume"], ["emu", "restart"]):
                    return self._json({"error": QMP_REFUSAL}, 409)
                return self._json({"error": "not found"}, 404)
            except PermissionError as e:
                self._json({"error": str(e)}, 409)
            except LookupError as e:
                self._json({"error": str(e), "refused_by": "qemu"}, 422)
            except Exception as e:          # noqa: BLE001
                self._json({"error": str(e)}, 400)

    return Handler


def write_webui_json(run_dir, port, started=None, **extra):
    data = {"url": f"http://127.0.0.1:{port}/", "pid": os.getpid(), "port": port,
            "run_dir": str(run_dir), "started": round(time.time() if started is None else started, 3),
            **extra}
    tmp = Path(run_dir) / (WEBUI_JSON + ".tmp")
    tmp.write_text(json.dumps(data, indent=1) + "\n")
    os.replace(tmp, Path(run_dir) / WEBUI_JSON)
    return data


def serve_run(args):
    run_dir = Path(args.run).resolve()
    run_dir.mkdir(parents=True, exist_ok=True)
    rp = RunPanel(run_dir, side=args.side, owner_pid=args.owner_pid, keys_socket=args.keys_socket,
                  qmp=args.qmp, qmp_owner=args.qmp_owner)
    server = ThreadingHTTPServer(("127.0.0.1", args.port), make_run_handler(rp))
    server.daemon_threads = True
    port = server.server_address[1]
    info = write_webui_json(run_dir, port, control=rp.keys is not None, side=rp.watcher.layout["mode"])
    print(f"a6700-webui: {info['url']} (run {run_dir}; interactive, not evidence)", flush=True)
    threading.Thread(target=server.serve_forever, daemon=True).start()

    def _term(signum, _frame):
        rp.stop_event.set()
    for name in ("SIGTERM", "SIGHUP", "SIGINT"):
        if hasattr(signal, name):
            signal.signal(getattr(signal, name), _term)
    try:
        rp.loop(linger_s=args.linger)
    finally:
        time.sleep(0.3)                     # let the SSE threads send "ended"
        server.shutdown()
        server.server_close()
        try:
            write_webui_json(run_dir, port, started=info["started"], stopped=round(time.time(), 3),
                             control=rp.keys is not None, side=rp.watcher.layout["mode"])
        except OSError:
            pass
    return 0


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
                elif url.path.lstrip("/") in STATIC_FILES:
                    name = url.path.lstrip("/")
                    self._send(200, (HERE / name).read_bytes(), STATIC_FILES[name])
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
                if (len(parts) == 3 and parts[0] == "key" and parts[1] in ("down", "up", "tap")) or \
                        (len(parts) == 2 and parts[0] == "touch"):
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
    ap.add_argument("--port", type=int, default=None,
                    help="multi-run panel: default 8643; --run: default 0 (any free port)")
    ap.add_argument("--runs", default=str(default_runs()), help="run directory root (A6700_RUNS)")
    ap.add_argument("--pair-root", default=str(default_pair_root()), help="pair rung root (A6700_PAIR_ROOT)")
    ap.add_argument("--qbin", default=os.environ.get("QBIN"), help="a6700 QEMU built at E9605 or later")
    ap.add_argument("--py", default=os.environ.get("A6700_PY"), help="python for the harness (default: cosim.sh)")
    ap.add_argument("--fps", type=float, default=3.0, help="browser frame poll rate (default 3)")
    run = ap.add_argument_group("per-run web UI (E6700008; started by the runners)")
    run.add_argument("--run", metavar="DIR", help="serve this one run directory (port 0 = any free port)")
    run.add_argument("--side", choices=("ap", "cp", "cosim", "power-on"), default=None,
                     help="run kind (default: detected from the directory)")
    run.add_argument("--owner-pid", type=int, default=None,
                     help="runner pid: the UI ends --linger seconds after it is gone")
    run.add_argument("--linger", type=float, default=0.0, metavar="S")
    run.add_argument("--keys-socket", default=None, help="ap-keys-live chardev socket (--webui-control)")
    run.add_argument("--qmp", default=None, help="QMP socket of the run (observer mode only)")
    run.add_argument("--qmp-owner", choices=("runner", "harness", "none"), default="none")
    run.add_argument("--export-keys", metavar="JSONL",
                     help="print keys.live.jsonl as an ap-keys schedule (the replay input) and exit")
    args = ap.parse_args(argv)
    if args.export_keys:
        print("# ap-keys schedule from " + args.export_keys)
        for line in live_schedule(Path(args.export_keys).read_text()):
            print(line)
        return 0
    if args.run:
        args.port = 0 if args.port is None else args.port
        return serve_run(args)
    args.port = 8643 if args.port is None else args.port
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
