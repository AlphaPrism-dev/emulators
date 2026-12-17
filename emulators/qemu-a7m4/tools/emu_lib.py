#!/usr/bin/env python3
"""Shared HMP, input dispatch, OSD screenshot (PPM/PNG), and guest console helpers.

Stdlib-only (no Pillow or third-party packages required). Shared by tools/emu.py
and tools/osd_web.py so key mappings, dial channels, and HMP protocols stay in one place.
"""
from __future__ import annotations

import hashlib
import os
import re
import socket
import struct
import threading
import time
import zlib
from pathlib import Path

# Canonical button name -> (target_machine, HMP key name)
AP_KEYS: dict[str, str] = {
    "OK": "enter",
    "UP": "up",
    "LEFT": "left",
    "DOWN": "down",
    "RIGHT": "right",
    "C1": "custom",
    "MS_UP": "js-up",
    "MS_DOWN": "js-down",
    "MS_LEFT": "js-left",
    "MS_RIGHT": "js-right",
    "MS_PUSH": "js-push",
}

# CP-side buttons (Backup map B GPIO rows with cp-keys=on, plus MENU/PLAY via Front SIO5)
CP_KEYS: dict[str, str] = {
    "AF_ON": "af-on",
    "AEL": "ael",
    "REC": "rec",
    "C2": "c2",
    "C3": "c3",
    "FN": "fn",
    "SHUTTER1": "shutter1",
    "SHUTTER2": "shutter2",
    "C4": "c4",
    "MENU": "menu",
    "PLAY": "play",
}

# Friendly aliases -> canonical key names
KEY_ALIASES: dict[str, str] = {
    "ENTER": "OK",
    "CENTER": "OK",
    "CUSTOM": "C1",
    "TRASH": "C4",
    "DELETE": "C4",
    "AF-ON": "AF_ON",
    "AFON": "AF_ON",
    "S1": "SHUTTER1",
    "S2": "SHUTTER2",
    "SHUTTER_HALF": "SHUTTER1",
    "SHUTTER_FULL": "SHUTTER2",
    "JS_UP": "MS_UP",
    "JS_DOWN": "MS_DOWN",
    "JS_LEFT": "MS_LEFT",
    "JS_RIGHT": "MS_RIGHT",
    "JS_PUSH": "MS_PUSH",
    "JS-UP": "MS_UP",
    "JS-DOWN": "MS_DOWN",
    "JS-LEFT": "MS_LEFT",
    "JS-RIGHT": "MS_RIGHT",
    "JS-PUSH": "MS_PUSH",
}

# Rotary dials: canonical name -> (target_machine, TPU channel, sign)
# CP pbl_tpu: ch 4 = front dial (0x1C), ch 5 = control wheel (0x1D)
# AP pbl_tpu: ch 4 = rear dial (0x13)
DIALS: dict[str, tuple[str, int, int]] = {
    "FRONT_DIAL+": ("cp", 4, +1),
    "FRONT_DIAL-": ("cp", 4, -1),
    "WHEEL+": ("cp", 5, +1),
    "WHEEL-": ("cp", 5, -1),
    "REAR_DIAL+": ("ap", 4, +1),
    "REAR_DIAL-": ("ap", 4, -1),
}

DIAL_ALIASES: dict[str, str] = {
    "FRONT+": "FRONT_DIAL+",
    "FRONT-": "FRONT_DIAL-",
    "REAR+": "REAR_DIAL+",
    "REAR-": "REAR_DIAL-",
    "CTRL+": "WHEEL+",
    "CTRL-": "WHEEL-",
}

DEFAULT_JOG_STEP = int(os.environ.get("JOG_STEP", "4"))
DEFAULT_KEY_HOLD_S = float(os.environ.get("KEY_HOLD_S", "0.4"))

_HMP_LOCK = threading.Lock()


def normalize_key(name: str) -> str:
    k = name.strip().upper()
    return KEY_ALIASES.get(k, k)


def normalize_dial(name: str) -> str:
    d = name.strip().upper()
    return DIAL_ALIASES.get(d, d)


def hmp_raw(cmd: str, sock: Path, timeout: float = 10.0) -> str:
    """Send a single HMP command to a QEMU unix monitor socket and return its response."""
    s = socket.socket(socket.AF_UNIX)
    s.settimeout(timeout)
    try:
        s.connect(str(sock))
        buf = b""
        while b"(qemu)" not in buf:
            chunk = s.recv(4096)
            if not chunk:
                break
            buf += chunk
        s.sendall(cmd.encode("utf-8") + b"\n")
        buf = b""
        while b"(qemu)" not in buf:
            chunk = s.recv(4096)
            if not chunk:
                break
            buf += chunk
        return buf.decode("utf-8", errors="replace")
    finally:
        s.close()


def hmp(cmd: str, sock: Path, timeout: float = 10.0, lock: threading.Lock | None = _HMP_LOCK) -> str:
    if lock is not None:
        with lock:
            return hmp_raw(cmd, sock, timeout=timeout)
    return hmp_raw(cmd, sock, timeout=timeout)


def hmp_clean_lines(resp: str) -> list[str]:
    """Extract meaningful output lines from an HMP response (dropping echoed command & prompt)."""
    lines = [ln.strip() for ln in resp.replace("\r", "").splitlines()]
    # First line is usually the echoed command, last line contains "(qemu)"
    out = []
    for i, ln in enumerate(lines):
        if i == 0:
            continue
        if ln == "(qemu)" or ln.startswith("(qemu) "):
            continue
        if ln:
            out.append(ln)
    return out


def init_cp_front_idle(cp_mon: Path) -> str:
    """Release front-word idle bits on CP before sending the first MENU/PLAY key."""
    return hmp("qom-set /machine key power release", cp_mon)


def read_ppm(path: Path) -> tuple[int, int, bytes]:
    """Parse a binary P6 PPM image into (width, height, rgb_bytes)."""
    d = path.read_bytes()
    parts: list[bytes] = []
    i = 0
    n = len(d)
    while len(parts) < 4:  # P6, width, height, maxval
        while i < n and d[i:i + 1].isspace():
            i += 1
        if i < n and d[i:i + 1] == b"#":
            while i < n and d[i:i + 1] != b"\n":
                i += 1
            continue
        j = i
        while j < n and not d[j:j + 1].isspace():
            j += 1
        if j == i:
            raise ValueError(f"truncated PPM header in {path}")
        parts.append(d[i:j])
        i = j
    if parts[0] != b"P6":
        raise ValueError(f"unsupported PPM format {parts[0]!r} in {path}")
    i += 1  # single whitespace byte after maxval
    w, h = int(parts[1]), int(parts[2])
    expected = w * h * 3
    rgb = d[i:i + expected]
    if len(rgb) < expected:
        raise ValueError(f"truncated PPM pixel payload in {path}: got {len(rgb)}, expected {expected}")
    return w, h, rgb


def rgb_to_png(w: int, h: int, rgb: bytes) -> bytes:
    """Encode raw 24-bit RGB bytes as a valid PNG image using only Python stdlib."""
    def chunk(tag: bytes, data: bytes) -> bytes:
        crc = zlib.crc32(tag + data) & 0xFFFFFFFF
        return struct.pack(">I", len(data)) + tag + data + struct.pack(">I", crc)

    stride = w * 3
    raw = bytearray((stride + 1) * h)
    for y in range(h):
        dst = y * (stride + 1)
        src = y * stride
        raw[dst] = 0  # filter type 0 (None)
        raw[dst + 1:dst + 1 + stride] = rgb[src:src + stride]

    ihdr = struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)  # 8-bit truecolor RGB
    idat = zlib.compress(bytes(raw), level=6)
    return (
        b"\x89PNG\r\n\x1a\n"
        + chunk(b"IHDR", ihdr)
        + chunk(b"IDAT", idat)
        + chunk(b"IEND", b"")
    )


def count_non_black_pixels(rgb: bytes) -> int:
    """Count pixels where any R/G/B channel is non-zero."""
    # Fast check: if all zero, short-circuit immediately
    if not any(rgb):
        return 0
    mv = memoryview(rgb)
    # Count non-black pixels by stepping 3 bytes (640x480 = 307200 pixels -> ~20ms in Python)
    # Using a stride-slice trick: any(rgb[i:i+3]) via zip is much faster in CPython
    return sum(1 for r, g, b in zip(mv[0::3], mv[1::3], mv[2::3]) if r or g or b)


def grab_frame(ap_mon: Path, tmp_ppm: Path) -> tuple[int, int, bytes, str]:
    """Grab current AP OSD frame via HMP screendump -> (w, h, rgb, sha256_short)."""
    resp = hmp(f"screendump {tmp_ppm}", ap_mon)
    if "Error" in resp or "error:" in resp.lower():
        raise RuntimeError(f"screendump failed: {' | '.join(hmp_clean_lines(resp)) or resp.strip()}")
    if not tmp_ppm.exists():
        raise RuntimeError(f"screendump did not create {tmp_ppm}")
    w, h, rgb = read_ppm(tmp_ppm)
    digest = hashlib.sha256(rgb).hexdigest()[:16]
    return w, h, rgb, digest


def save_png(out_png: Path, w: int, h: int, rgb: bytes) -> Path:
    out_png.parent.mkdir(parents=True, exist_ok=True)
    tmp = out_png.with_suffix(out_png.suffix + ".tmp")
    tmp.write_bytes(rgb_to_png(w, h, rgb))
    tmp.replace(out_png)
    return out_png


def dispatch_key(
    key: str,
    ap_mon: Path,
    cp_mon: Path,
    action: str = "click",
    hold: float = DEFAULT_KEY_HOLD_S,
) -> list[str]:
    """Send a button click/down/up to the appropriate AP or CP monitor socket."""
    canon = normalize_key(key)
    if canon in AP_KEYS:
        hmp_name, sock, target = AP_KEYS[canon], ap_mon, "ap"
    elif canon in CP_KEYS:
        hmp_name, sock, target = CP_KEYS[canon], cp_mon, "cp"
    else:
        valid = sorted(list(AP_KEYS) + list(CP_KEYS))
        raise ValueError(f"unknown key {key!r}; valid keys: {', '.join(valid)}")

    if action == "down":
        acts = ["press"]
    elif action == "up":
        acts = ["release"]
    elif action == "click":
        acts = ["press", "release"]
    else:
        raise ValueError(f"invalid action {action!r}; expected click, down, or up")

    logs: list[str] = []
    for act in acts:
        resp = hmp(f"qom-set /machine key {hmp_name} {act}", sock)
        extra = hmp_clean_lines(resp)
        logs.append(f"{target}: key {hmp_name} {act}" + (f" ({'; '.join(extra)})" if extra else ""))
        if act == "press" and len(acts) > 1 and hold > 0:
            time.sleep(hold)
    return logs


def dispatch_dial(
    dial: str,
    ap_mon: Path,
    cp_mon: Path,
    steps: int = 1,
    step_size: int = DEFAULT_JOG_STEP,
    gap: float = 0.15,
) -> list[str]:
    """Rotate a dial/wheel by `steps` clicks (each click = `step_size` TPU ticks)."""
    canon = normalize_dial(dial)
    if canon not in DIALS:
        valid = sorted(list(DIALS) + list(DIAL_ALIASES))
        raise ValueError(f"unknown dial {dial!r}; valid dials: {', '.join(valid)}")
    target, ch, sign = DIALS[canon]
    sock = cp_mon if target == "cp" else ap_mon
    delta = sign * step_size
    logs: list[str] = []
    for i in range(max(1, steps)):
        resp = hmp(f"qom-set /machine jog {ch} {delta}", sock)
        extra = hmp_clean_lines(resp)
        logs.append(f"{target}: jog ch{ch} {delta:+d}" + (f" ({'; '.join(extra)})" if extra else ""))
        if i + 1 < steps and gap > 0:
            time.sleep(gap)
    return logs


def dispatch_touch(
    x: int,
    y: int,
    cp_mon: Path,
    action: str = "click",
    hold: float = 0.2,
) -> list[str]:
    """Send touch input in controller coordinates (0..719 x 0..479)."""
    if not (0 <= x <= 719 and 0 <= y <= 479):
        raise ValueError(f"touch coordinates ({x}, {y}) out of range 0..719 x 0..479")
    if action == "down":
        acts = ["press"]
    elif action == "up":
        acts = ["release"]
    elif action == "click":
        acts = ["press", "release"]
    else:
        raise ValueError(f"invalid action {action!r}; expected click, down, or up")

    logs: list[str] = []
    for act in acts:
        resp = hmp(f"qom-set /machine touch {x} {y} {act}", cp_mon)
        extra = hmp_clean_lines(resp)
        logs.append(f"cp: touch {x},{y} {act}" + (f" ({'; '.join(extra)})" if extra else ""))
        if act == "press" and len(acts) > 1 and hold > 0:
            time.sleep(hold)
    return logs


def dispatch_adc(unit: int, port: int, value: int, cp_mon: Path) -> str:
    """Set CP pbl_adc result (used for Still/Movie/S&Q collar and mode dial)."""
    resp = hmp(f"qom-set /machine adc {unit} {port} {value}", cp_mon)
    extra = hmp_clean_lines(resp)
    return f"cp: adc {unit}.{port}={value:#x}" + (f" ({'; '.join(extra)})" if extra else "")


def parse_screens(uart_log: Path) -> list[str]:
    """Return all 'open screen: ...' transitions observed in AP uart0.log."""
    if not uart_log.exists():
        return []
    text = uart_log.read_text(encoding="latin-1", errors="replace")
    return [m.group(1).strip() for m in re.finditer(r"open screen:\s*([^\r\n]+)", text)]


def latest_screen(uart_log: Path) -> str | None:
    screens = parse_screens(uart_log)
    return screens[-1] if screens else None


def run_gsh(ap_dir: Path, cmd: str, wait: float = 5.0) -> str:
    """Execute one shell command over the AP UART console.sock."""
    sock_path = ap_dir / "console.sock"
    s = socket.socket(socket.AF_UNIX)
    s.connect(str(sock_path))
    s.settimeout(0.3)
    try:
        n = int(time.time() * 1000) % 100000
        start_m, end_m = f"__S{n * 2}__", f"__E{n * 2}__"
        payload = f"\necho __S$(({n}*2))__; {cmd}; echo __E$(({n}*2))__\n".encode("utf-8")
        s.sendall(payload)
        buf = b""
        deadline = time.time() + wait
        while time.time() < deadline and end_m.encode("ascii") not in buf:
            try:
                chunk = s.recv(65536)
                if not chunk:
                    break
                buf += chunk
            except socket.timeout:
                pass
        out = buf.decode("latin-1", errors="replace")
        out = out.split(start_m, 1)[-1].split(end_m, 1)[0]
        return re.sub(r"\r", "", out).strip("\n")
    finally:
        s.close()
