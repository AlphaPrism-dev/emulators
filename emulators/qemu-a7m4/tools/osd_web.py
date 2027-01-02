#!/usr/bin/env python3
"""Live OSD viewer and interactive camera control panel for a running AP+CP co-sim.

Usage:
    tools/osd_web.py <run>/ap [port]

Polls the AP's HMP monitor socket with `screendump` (requires `display-scanout=on`
and a scanout-dir), serves the live OSD over HTTP at http://127.0.0.1:<port>
(default 8765), and translates browser button, dial, joystick, and touch events into
AP/CP QEMU HMP `qom-set` commands so the guest firmware reads them from modelled
ADC/GPIO/TPU/I2C hardware.
"""
from __future__ import annotations

import argparse
import collections
import json
import os
import struct
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parent))
from emu_lib import (  # noqa: E402
    AP_KEYS,
    CP_KEYS,
    DEFAULT_JOG_STEP as JOG_STEP,
    DEFAULT_KEY_HOLD_S as HOLD,
    DIALS,
    hmp,
    init_cp_front_idle,
    read_ppm,
)

HTML_PAGE = """<!doctype html>
<html lang="en">
<head>
<meta charset="utf-8" />
<title>Sony ILCE-7M4 (A7 IV) QEMU Emulator</title>
<style>
  :root { color-scheme: dark; }
  body { margin: 0; font-family: -apple-system, BlinkMacSystemFont, "SF Pro Text", sans-serif;
         background: #111318; color: #e6e8ee; display: flex; flex-direction: column; height: 100vh; }
  header { padding: 10px 18px; background: #181b22; border-bottom: 1px solid #2a2f3a;
           display: flex; align-items: center; justify-content: space-between; }
  .badges { display: flex; gap: 8px; font-size: 12px; }
  .badge { padding: 3px 9px; border-radius: 999px; background: #262c38; border: 1px solid #394152; }
  .badge.ok { background: #143624; border-color: #24784a; color: #7ef0b0; }
  main { flex: 1; display: grid; grid-template-columns: 1fr 380px; gap: 14px; padding: 14px; min-height: 0; }
  .body-shell { background: #191c22; border: 1px solid #2b313d; border-radius: 14px; padding: 16px;
                display: flex; flex-direction: column; align-items: center; justify-content: center; gap: 14px; }
  canvas { width: 100%; max-width: 820px; aspect-ratio: 3 / 2; background: #000; cursor: crosshair;
           border-radius: 6px; border: 3px solid #2e3440; box-shadow: 0 10px 30px rgba(0,0,0,0.6); }
  .controls { display: flex; flex-direction: column; gap: 6px; align-items: center; max-width: 820px; width: 100%; }
  .group { display: flex; flex-wrap: wrap; gap: 6px; justify-content: center; align-items: center; }
  .group > span { color: #7d879b; font-size: 11px; width: 64px; text-align: right; margin-right: 4px; }
  .hint { color: #6f788b; font-size: 11px; text-align: center; }
  button { background: #262b36; color: #f0f2f7; border: 1px solid #3c4456; border-radius: 8px;
           padding: 8px 14px; font-size: 13px; cursor: pointer; font-weight: 600; user-select: none; }
  button:hover { background: #333a49; }
  button:active { background: #434c60; }
  button.rec-btn { background: #7f1d1d; border-color: #dc2626; }
  button.rec-btn:hover { background: #991b1b; }
  .sidebar { background: #181b22; border: 1px solid #2a2f3a; border-radius: 12px;
             display: flex; flex-direction: column; min-height: 0; overflow: hidden; }
  .sidebar h3 { margin: 0; padding: 10px 14px; font-size: 13px; border-bottom: 1px solid #2a2f3a; color: #9aa4b8; }
  pre { flex: 1; margin: 0; padding: 10px 12px; font-family: ui-monospace, SFMono-Regular, Menlo, monospace;
        font-size: 11px; line-height: 1.45; overflow: auto; color: #b7f0c8; background: #0f1116; }
</style>
</head>
<body>
<header>
  <div><strong>Sony ILCE-7M4 (A7 IV) — QEMU Live OSD</strong></div>
  <div class="badges">
    <span id="b-osd" class="badge">OSD: waiting</span>
    <span id="b-res" class="badge">--</span>
  </div>
</header>
<main>
  <div class="body-shell">
    <canvas id="lcd" width="640" height="480"></canvas>
    <div class="controls">
      <div class="group"><span>Keys</span>
        <button data-k="MENU">MENU</button><button data-k="FN">Fn</button>
        <button data-k="PLAY">&#9654; PLAY</button>
        <button data-k="C4">C4 &#128465;</button>
      </div>
      <div class="group"><span>Custom</span>
        <button data-k="C1">C1</button><button data-k="C2">C2</button><button data-k="C3">C3</button>
      </div>
      <div class="group"><span>Wheel</span>
        <button data-k="UP">&#9650;</button><button data-k="DOWN">&#9660;</button>
        <button data-k="LEFT">&#9664;</button><button data-k="RIGHT">&#9654;</button>
        <button data-k="OK">OK</button>
        <button data-k="WHEEL-">&#10226;</button><button data-k="WHEEL+">&#10227;</button>
      </div>
      <div class="group"><span>Dials</span>
        <button data-k="FRONT_DIAL-">Front &#10226;</button><button data-k="FRONT_DIAL+">Front &#10227;</button>
        <button data-k="REAR_DIAL-">Rear &#10226;</button><button data-k="REAR_DIAL+">Rear &#10227;</button>
      </div>
      <div class="group"><span>Joystick</span>
        <button data-k="MS_UP">&#8593;</button><button data-k="MS_DOWN">&#8595;</button>
        <button data-k="MS_LEFT">&#8592;</button><button data-k="MS_RIGHT">&#8594;</button>
        <button data-k="MS_PUSH">&#9679;</button>
      </div>
      <div class="group"><span>Shoot</span>
        <button class="rec-btn" data-k="REC">&#9679; REC</button>
      </div>
      <div class="hint">Click/tap LCD for touch input. Keyboard: arrows, Enter=OK, M=MENU, F=Fn,
        P=PLAY, Backspace=C4, 1/2/3=C1/C2/C3, Q/E=front dial, Z/C=rear dial, [/]=wheel,
        W/A/S/X=joystick, R=REC. Hold a key for long-press.</div>
    </div>
  </div>
  <div class="sidebar">
    <h3>HMP &amp; Input Event Log</h3>
    <pre id="log">Connecting...</pre>
  </div>
</main>
<script>
const canvas = document.getElementById('lcd');
const ctx = canvas.getContext('2d');
const osdCanvas = document.createElement('canvas');
const osdCtx = osdCanvas.getContext('2d');
let lastOsdSeq = 0;

async function sendBtn(name, action) {
  await fetch('/api/button', {
    method: 'POST',
    headers: {'Content-Type': 'application/json'},
    body: JSON.stringify({button: name, action: action || 'click'})
  });
  setTimeout(() => fetchOsd(lastOsdSeq + 1), 150);
}

const isRotary = k => /DIAL[+-]$|WHEEL[+-]$/.test(k);
document.querySelectorAll('button[data-k]').forEach(b => {
  const k = b.dataset.k;
  if (isRotary(k)) { b.addEventListener('click', () => sendBtn(k)); return; }
  let down = false;
  b.addEventListener('pointerdown', e => { down = true; b.setPointerCapture(e.pointerId); sendBtn(k, 'down'); });
  const up = () => { if (down) { down = false; sendBtn(k, 'up'); } };
  b.addEventListener('pointerup', up);
  b.addEventListener('pointercancel', up);
});

const KEYMAP = {ArrowUp:'UP', ArrowDown:'DOWN', ArrowLeft:'LEFT', ArrowRight:'RIGHT', Enter:'OK',
  m:'MENU', f:'FN', p:'PLAY', Backspace:'C4', Delete:'C4', '1':'C1', '2':'C2', '3':'C3',
  q:'FRONT_DIAL-', e:'FRONT_DIAL+', z:'REAR_DIAL-', c:'REAR_DIAL+', '[':'WHEEL-', ']':'WHEEL+',
  w:'MS_UP', x:'MS_DOWN', a:'MS_LEFT', s:'MS_RIGHT', r:'REC'};
const held = new Set();
document.addEventListener('keydown', e => {
  const k = KEYMAP[e.key] || KEYMAP[e.key.toLowerCase()];
  if (!k) return;
  e.preventDefault();
  if (isRotary(k)) { sendBtn(k); return; }
  if (held.has(k)) return;
  held.add(k); sendBtn(k, 'down');
});
document.addEventListener('keyup', e => {
  const k = KEYMAP[e.key] || KEYMAP[e.key.toLowerCase()];
  if (k && held.delete(k)) sendBtn(k, 'up');
});

// Touch input on LCD canvas -> controller coordinates 0..719 x 0..479
const sendTouch = (e, act) => {
  const r = canvas.getBoundingClientRect();
  const x = Math.max(0, Math.min(719, Math.round((e.clientX - r.left) / r.width * 719)));
  const y = Math.max(0, Math.min(479, Math.round((e.clientY - r.top) / r.height * 479)));
  sendBtn(`TOUCH:${x}:${y}`, act);
};
canvas.addEventListener('pointerdown', e => { canvas.setPointerCapture(e.pointerId); sendTouch(e, 'down'); });
canvas.addEventListener('pointerup', e => sendTouch(e, 'up'));

async function fetchOsd(seq) {
  try {
    const r = await fetch('/api/osd?seq=' + seq);
    if (!r.ok) return;
    const buf = await r.arrayBuffer();
    if (buf.byteLength < 16) return;
    const dv = new DataView(buf);
    const magic = dv.getUint32(0, true);
    const w = dv.getUint32(4, true);
    const h = dv.getUint32(8, true);
    const fseq = dv.getUint32(12, true);
    if (magic !== 0x4F534431 || buf.byteLength < 16 + w * h * 4) return;
    osdCanvas.width = w; osdCanvas.height = h;
    osdCtx.putImageData(new ImageData(new Uint8ClampedArray(buf, 16, w * h * 4), w, h), 0, 0);
    ctx.drawImage(osdCanvas, 0, 0, canvas.width, canvas.height);
    lastOsdSeq = fseq;
  } catch (e) {}
}

async function poll() {
  try {
    const r = await fetch('/api/state');
    const data = await r.json();
    if (data.osd_frames && data.osd_frames !== lastOsdSeq) {
      fetchOsd(data.osd_frames);
    }
    const bOsd = document.getElementById('b-osd');
    bOsd.textContent = data.osd_frames ? ('OSD: frame ' + data.osd_frames) : 'OSD: waiting';
    bOsd.className = 'badge ' + (data.osd_frames ? 'ok' : '');
    if (data.w && data.h) {
      document.getElementById('b-res').textContent = data.w + 'x' + data.h;
    }
    const logEl = document.getElementById('log');
    logEl.textContent = data.logs.join('\\n');
    logEl.scrollTop = logEl.scrollHeight;
  } catch (e) {}
  setTimeout(poll, 200);
}
poll();
</script>
</body>
</html>
"""

class ViewerState:
    def __init__(self) -> None:
        self.osd_frames = 0
        self.w = 0
        self.h = 0
        self.logs: collections.deque[str] = collections.deque(maxlen=200)

    def log(self, msg: str) -> None:
        print(msg, flush=True)
        self.logs.append(msg)


def dispatch_input(btn: str, action: str, ap_mon: Path, cp_mon: Path, state: ViewerState) -> None:
    if btn.startswith("TOUCH:"):
        _, xs, ys = btn.split(":")
        act = "press" if action == "down" else "release"
        r = hmp(f"qom-set /machine touch {int(xs)} {int(ys)} {act}", cp_mon)
        state.log(f"touch {xs},{ys} {act} {r.strip().splitlines()[1:2]}")
        return

    if btn in DIALS:
        if action == "up":
            return
        target, ch, sign = DIALS[btn]
        d = sign * JOG_STEP
        sock = cp_mon if target == "cp" else ap_mon
        r = hmp(f"qom-set /machine jog {ch} {d}", sock)
        state.log(f"{target} jog ch{ch} {d:+d} {r.strip().splitlines()[1:2]}")
        return

    if btn in AP_KEYS:
        name, sock = AP_KEYS[btn], ap_mon
    elif btn in CP_KEYS:
        name, sock = CP_KEYS[btn], cp_mon
    else:
        state.log(f"key {btn}: not mapped")
        return

    acts = ["press"] if action == "down" else (["release"] if action == "up" else ["press", "release"])
    for act in acts:
        r = hmp(f"qom-set /machine key {name} {act}", sock)
        state.log(f"key {name} {act} {r.strip().splitlines()[1:2]}")
        if act == "press" and len(acts) > 1:
            time.sleep(HOLD)


def start_http(state: ViewerState, screen_file: Path, ap_mon: Path, cp_mon: Path, port: int) -> None:
    class Handler(BaseHTTPRequestHandler):
        def log_message(self, fmt, *args):
            pass

        def do_GET(self):
            if self.path == "/" or self.path.startswith("/?"):
                body = HTML_PAGE.encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "text/html; charset=utf-8")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path == "/api/state":
                body = json.dumps({
                    "osd_frames": state.osd_frames,
                    "w": state.w,
                    "h": state.h,
                    "logs": list(state.logs),
                }).encode("utf-8")
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            elif self.path.startswith("/api/osd"):
                if screen_file.exists():
                    raw = screen_file.read_bytes()
                    self.send_response(200)
                    self.send_header("Content-Type", "application/octet-stream")
                    self.send_header("Content-Length", str(len(raw)))
                    self.end_headers()
                    self.wfile.write(raw)
                else:
                    self.send_response(204)
                    self.end_headers()
            else:
                self.send_response(404)
                self.end_headers()

        def do_POST(self):
            if self.path == "/api/button":
                length = int(self.headers.get("Content-Length", "0"))
                raw = self.rfile.read(length) if length else b"{}"
                try:
                    payload = json.loads(raw.decode("utf-8"))
                except Exception:
                    payload = {}
                btn = str(payload.get("button", ""))
                action = str(payload.get("action", "click"))
                threading.Thread(
                    target=dispatch_input,
                    args=(btn, action, ap_mon, cp_mon, state),
                    daemon=True,
                ).start()
                body = b'{"ok":true}'
                self.send_response(200)
                self.send_header("Content-Type", "application/json")
                self.send_header("Content-Length", str(len(body)))
                self.end_headers()
                self.wfile.write(body)
            else:
                self.send_response(404)
                self.end_headers()

    server = ThreadingHTTPServer(("127.0.0.1", port), Handler)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    state.log(f"OSD web viewer listening on http://127.0.0.1:{port}")


def main() -> int:
    parser = argparse.ArgumentParser(
        description="Live OSD viewer and interactive camera control panel for a running AP+CP co-sim."
    )
    parser.add_argument("ap_dir", help="Path to the AP run directory (e.g. runs/demo/ap)")
    parser.add_argument("pos_port", nargs="?", type=int, help="Optional positional HTTP port (default: 8765)")
    parser.add_argument("--port", "-p", type=int, default=None, help="HTTP port to listen on (default: 8765)")
    args = parser.parse_args()

    ap = Path(args.ap_dir).resolve()
    port = args.port if args.port is not None else (args.pos_port if args.pos_port is not None else 8765)
    ap_mon, ppm, out = ap / "monitor.sock", ap / "osd.ppm", ap / "screen.rgba"
    cp_mon = ap.parent / "cp" / "monitor.sock"

    state = ViewerState()
    start_http(state, out, ap_mon, cp_mon, port)
    try:  # release front-word idle bits before first key
        r = init_cp_front_idle(cp_mon)
        state.log(f"cp front idle: {r.strip().splitlines()[1:2]}")
    except OSError as e:
        state.log(f"cp front idle: {e}")

    seq, last = 0, None
    while True:
        try:
            r = hmp(f"screendump {ppm}", ap_mon)
            if "rror" in r:
                print(r.strip().splitlines()[-2:], file=sys.stderr)
            elif ppm.exists():
                w, h, rgb = read_ppm(ppm)
                if rgb != last:
                    last, seq = rgb, seq + 1
                    rgba = bytearray(w * h * 4)
                    rgba[0::4], rgba[1::4], rgba[2::4] = rgb[0::3], rgb[1::3], rgb[2::3]
                    rgba[3::4] = b"\xff" * (w * h)
                    tmp = out.with_suffix(".tmp")
                    tmp.write_bytes(struct.pack("<IIII", 0x4F534431, w, h, seq) + rgba)
                    tmp.replace(out)
                    state.osd_frames, state.w, state.h = seq, w, h
                    state.log(f"osd frame {seq} {w}x{h}")
        except (OSError, ValueError, IndexError) as e:
            print("osd_web:", e, file=sys.stderr)
            time.sleep(1)
        time.sleep(0.2)


if __name__ == "__main__":
    raise SystemExit(main())
