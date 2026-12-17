#!/usr/bin/env python3
"""Persistent session CLI for Sony A7 IV (a7iv-qemu) AP+CP co-simulation.

Cold boot takes ~60-90s under lockstep. Boot ONCE with `start`, then iterate
interactively with `key`, `dial`, `touch`, `shot`, `gsh`, `screens`, and `stop`:

    python3 tools/emu.py start
    python3 tools/emu.py key MENU
    python3 tools/emu.py key DOWN DOWN OK
    python3 tools/emu.py shot /tmp/check.png
    python3 tools/emu.py stop
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import re
import shutil
import signal
import subprocess
import sys
import time
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent.parent
TOOLS_DIR = Path(__file__).resolve().parent
SESSIONS_DIR = HERE / "runs" / ".sessions"

sys.path.insert(0, str(TOOLS_DIR))
from emu_lib import (  # noqa: E402
    AP_KEYS,
    CP_KEYS,
    DEFAULT_JOG_STEP,
    DEFAULT_KEY_HOLD_S,
    DIALS,
    count_non_black_pixels,
    dispatch_adc,
    dispatch_dial,
    dispatch_key,
    dispatch_touch,
    grab_frame,
    init_cp_front_idle,
    latest_screen,
    parse_screens,
    run_gsh,
    save_png,
)

VALID_NAME_RE = re.compile(r"^[A-Za-z0-9_-]{1,24}$")


def _now() -> float:
    return time.time()


def _pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except ProcessLookupError:
        return False
    except PermissionError:
        return True


def _session_file(name: str) -> Path:
    return SESSIONS_DIR / f"{name}.json"


def _write_json_atomic(path: Path, data: dict[str, Any]) -> None:
    path.parent.mkdir(parents=True, exist_ok=True)
    tmp = path.with_suffix(".json.tmp")
    tmp.write_text(json.dumps(data, indent=2, sort_keys=True) + "\n", encoding="utf-8")
    tmp.replace(path)


def _read_session(name: str) -> dict[str, Any] | None:
    sf = _session_file(name)
    if not sf.exists():
        return None
    try:
        return json.loads(sf.read_text(encoding="utf-8"))
    except Exception:
        return None


def _list_sessions(prune_dead: bool = True) -> list[dict[str, Any]]:
    if not SESSIONS_DIR.is_dir():
        return []
    out: list[dict[str, Any]] = []
    for sf in sorted(SESSIONS_DIR.glob("*.json")):
        try:
            data = json.loads(sf.read_text(encoding="utf-8"))
        except Exception:
            if prune_dead:
                sf.unlink(missing_ok=True)
            continue
        alive = _pid_alive(int(data.get("pid", 0)))
        if alive:
            out.append(data)
        elif prune_dead:
            sf.unlink(missing_ok=True)
    return out


def _resolve_session(name: str | None) -> dict[str, Any]:
    live = _list_sessions(prune_dead=True)
    if name:
        for s in live:
            if s.get("name") == name:
                return s
        names = [s["name"] for s in live]
        extra = f" Active sessions: {', '.join(names)}" if names else " No active sessions."
        raise SystemExit(f"error: session {name!r} is not running.{extra}\nRun `python3 tools/emu.py start --name {name}` first.")

    if len(live) == 1:
        return live[0]
    if len(live) > 1:
        for s in live:
            if s.get("name") == "default":
                return s
        names = ", ".join(s["name"] for s in live)
        raise SystemExit(f"error: multiple active sessions ({names}); specify --name <name>.")
    raise SystemExit("error: no active emulator session. Run `python3 tools/emu.py start` first.")


def _touch_session(sess: dict[str, Any], **updates: Any) -> dict[str, Any]:
    fresh = _read_session(sess["name"]) or sess
    fresh["last_used_at"] = _now()
    fresh.update(updates)
    _write_json_atomic(_session_file(fresh["name"]), fresh)
    return fresh


def _inputs_fingerprint(inputs_dir: Path, sd1: str, sd2: str, cfx: str, ap_opts: str, cp_opts: str, fast: bool = False, lockstep: int = 2000000) -> str:
    h = hashlib.sha256()
    h.update(f"inputs={inputs_dir}\n".encode())
    for rel in ("emmc.img", "vmlinux.bin", "initrd.img", "av-cam.bin", "cp/cpapp-b.bin"):
        p = inputs_dir / rel
        if p.exists():
            st = p.stat()
            h.update(f"{rel}:{st.st_size}:{int(st.st_mtime_ns)}\n".encode())
    for label, path_str in (("sd1", sd1), ("sd2", sd2), ("cfx", cfx)):
        if path_str:
            p = Path(path_str).resolve()
            st = p.stat() if p.exists() else None
            h.update(f"{label}={p}:{st.st_size if st else -1}:{int(st.st_mtime_ns) if st else -1}\n".encode())
    h.update(f"ap_opts={ap_opts}\ncp_opts={cp_opts}\nfast={int(fast)}\nlockstep={lockstep}\n".encode())
    return h.hexdigest()[:16]


def _merge_ap_opts(user_opts: str, scanout_dir: Path) -> str:
    """Build AP_OPTS ensuring sdio-host=on, display-scanout=on, scanout-dir=<dir> are present."""
    parts: list[str] = []
    seen_keys: set[str] = set()

    def add_kv(raw: str) -> None:
        raw = raw.strip().lstrip(",")
        if not raw:
            return
        for item in raw.split(","):
            item = item.strip()
            if not item:
                continue
            key = item.split("=", 1)[0].strip()
            if key in seen_keys:
                continue
            seen_keys.add(key)
            parts.append(item)

    add_kv(user_opts)
    if "sdio-host" not in seen_keys:
        add_kv("sdio-host=on")
    if "display-scanout" not in seen_keys:
        add_kv("display-scanout=on")
    if "scanout-dir" not in seen_keys:
        add_kv(f"scanout-dir={scanout_dir}")
    return "," + ",".join(parts) if parts else ""


def _kill_session(sess: dict[str, Any], timeout: float = 6.0) -> None:
    pid = int(sess.get("pid", 0))
    pgid = int(sess.get("pgid", pid))
    web_pid = int(sess.get("web_pid", 0) or 0)

    if web_pid > 0 and _pid_alive(web_pid):
        try:
            os.kill(web_pid, signal.SIGTERM)
        except OSError:
            pass

    if pid > 0 and _pid_alive(pid):
        try:
            os.kill(pid, signal.SIGTERM)
        except OSError:
            pass
        deadline = _now() + timeout
        while _now() < deadline and _pid_alive(pid):
            time.sleep(0.15)
        if pgid > 0:
            try:
                os.killpg(pgid, signal.SIGKILL)
            except OSError:
                pass
    elif pgid > 0:
        try:
            os.killpg(pgid, signal.SIGTERM)
            time.sleep(0.5)
            os.killpg(pgid, signal.SIGKILL)
        except OSError:
            pass

    _session_file(sess["name"]).unlink(missing_ok=True)


def _paths_for(sess: dict[str, Any]) -> tuple[Path, Path, Path, Path, Path]:
    run_dir = Path(sess["run_dir"])
    ap_dir = run_dir / "ap"
    cp_dir = run_dir / "cp"
    return run_dir, ap_dir, ap_dir / "monitor.sock", cp_dir / "monitor.sock", ap_dir / "uart0.log"


def _ensure_cp_front_idle(sess: dict[str, Any], cp_mon: Path) -> None:
    if sess.get("cp_front_inited"):
        return
    try:
        init_cp_front_idle(cp_mon)
        _touch_session(sess, cp_front_inited=True)
        sess["cp_front_inited"] = True
    except OSError:
        pass


def _next_shot_path(sess: dict[str, Any], explicit: str | None) -> Path:
    if explicit:
        return Path(explicit).expanduser().resolve()
    run_dir = Path(sess["run_dir"])
    shots_dir = run_dir / "shots"
    shots_dir.mkdir(parents=True, exist_ok=True)
    seq = int(sess.get("shot_seq", 0)) + 1
    _touch_session(sess, shot_seq=seq)
    sess["shot_seq"] = seq
    return shots_dir / f"shot_{seq:03d}.png"


def _wait_for_ready(sess: dict[str, Any], timeout: float) -> dict[str, Any]:
    run_dir, ap_dir, ap_mon, cp_mon, uart_log = _paths_for(sess)
    tmp_ppm = ap_dir / ".emu_probe.ppm"
    deadline = _now() + timeout
    start_t = float(sess.get("started_at", _now()))
    last_report = 0.0

    while _now() < deadline:
        if not _pid_alive(int(sess.get("pid", 0))):
            sup_log = run_dir / "supervisor.log"
            tail = sup_log.read_text(errors="replace")[-1000:] if sup_log.exists() else ""
            raise SystemExit(f"error: session {sess['name']!r} exited before becoming ready.\n{tail}")

        screens = parse_screens(uart_log)
        post_boot = any(("scr0132" in s or "rep_shooting" in s or "rep_playback" in s) for s in screens)
        if ap_mon.exists() and cp_mon.exists() and post_boot:
            try:
                w, h, rgb, digest = grab_frame(ap_mon, tmp_ppm)
                non_black = count_non_black_pixels(rgb)
                if non_black > 0:
                    _ensure_cp_front_idle(sess, cp_mon)
                    time.sleep(0.4)
                    w, h, rgb, digest = grab_frame(ap_mon, tmp_ppm)
                    non_black = count_non_black_pixels(rgb)
                    boot_png = run_dir / "shots" / "boot_ready.png"
                    save_png(boot_png, w, h, rgb)
                    elapsed = round(_now() - start_t, 1)
                    sess = _touch_session(
                        sess,
                        ready=True,
                        ready_at=_now(),
                        boot_seconds=elapsed,
                        last_shot_hash=digest,
                        boot_shot=str(boot_png),
                    )
                    return {
                        "ready": True,
                        "boot_seconds": elapsed,
                        "screen": screens[-1] if screens else None,
                        "shot": str(boot_png),
                        "width": w,
                        "height": h,
                        "non_black": non_black,
                        "hash": digest,
                    }
            except Exception:
                pass

        now = _now()
        if now - last_report >= 15.0:
            elapsed = int(now - start_t)
            cur = screens[-1] if screens else "booting kernel/init..."
            print(f"[{sess['name']}] booting ({elapsed}s elapsed, stage: {cur})...", file=sys.stderr, flush=True)
            last_report = now
        time.sleep(1.0)

    cur = latest_screen(uart_log) or "unknown"
    raise SystemExit(
        f"error: timed out after {timeout:.0f}s waiting for session {sess['name']!r} OSD ready "
        f"(last screen: {cur}). Check {run_dir / 'ap' / 'uart0.log'} and {run_dir / 'ap' / 'qemu.out'}."
    )


def _capture_and_record(
    sess: dict[str, Any],
    out_png: Path,
    before_hash: str | None = None,
    before_screen_count: int | None = None,
    wait_change: float = 0.0,
    settle: float = 0.25,
) -> dict[str, Any]:
    _, ap_dir, ap_mon, _, uart_log = _paths_for(sess)
    tmp_ppm = ap_dir / ".emu_shot.ppm"

    changed = False
    last_seen_hash = before_hash
    if wait_change > 0 and before_hash is not None:
        deadline = _now() + wait_change
        while _now() < deadline:
            try:
                _, _, _, h_now = grab_frame(ap_mon, tmp_ppm)
                if h_now != before_hash:
                    changed = True
                    last_seen_hash = h_now
                    break
            except Exception:
                pass
            time.sleep(0.2)
        if changed and settle > 0:
            # Wait until consecutive frames match so multi-blit redraws finish cleanly
            settle_deadline = _now() + min(1.5, max(settle * 4, 0.8))
            while _now() < settle_deadline:
                time.sleep(settle)
                try:
                    _, _, _, h_next = grab_frame(ap_mon, tmp_ppm)
                    if h_next == last_seen_hash:
                        break
                    last_seen_hash = h_next
                except Exception:
                    break

    w, h, rgb, digest = grab_frame(ap_mon, tmp_ppm)
    non_black = count_non_black_pixels(rgb)
    save_png(out_png, w, h, rgb)
    prev_hash = before_hash if before_hash is not None else sess.get("last_shot_hash")
    changed_vs_prev = (prev_hash is not None and digest != prev_hash)
    screens = parse_screens(uart_log)
    _touch_session(sess, last_shot_hash=digest)
    return {
        "shot": str(out_png),
        "width": w,
        "height": h,
        "hash": digest,
        "changed": changed_vs_prev,
        "non_black": non_black,
        "screen": screens[-1] if screens else None,
        "new_screens": screens[before_screen_count:] if before_screen_count is not None else [],
    }


def _print_shot_result(name: str, action_desc: str, res: dict[str, Any], as_json: bool) -> None:
    payload = {"session": name, "action": action_desc, **res}
    if as_json:
        print(json.dumps(payload, indent=2))
        return
    print(f"[{name}] {action_desc}")
    if res.get("new_screens"):
        print(f"  screens: {' -> '.join(res['new_screens'])}")
    elif res.get("screen"):
        print(f"  screen:  {res['screen']}")
    print(
        f"  shot:    {res['shot']} "
        f"({res['width']}x{res['height']}, changed={res['changed']}, non_black={res['non_black']}, hash={res['hash']})"
    )


# ---- Background supervisor (_serve) ----

def cmd_serve(args: argparse.Namespace) -> int:
    name = args.name
    run_dir = Path(args.run_dir).resolve()
    scanout_dir = run_dir / "scanout"
    scanout_dir.mkdir(parents=True, exist_ok=True)
    (run_dir / "shots").mkdir(parents=True, exist_ok=True)

    env = dict(os.environ)
    env["EMU_MANAGED"] = "1"
    env["INPUTS"] = str(Path(args.inputs).resolve())
    env["KEEP_ON_CRASH"] = "1"
    env["AP_OPTS"] = _merge_ap_opts(args.ap_opts or "", scanout_dir)
    cp_opts = args.cp_opts or ""
    if args.fast:
        env.pop("LOCKSTEP", None)
        env["NOICOUNT"] = "1"
        cp_qextra = env.get("CP_QEMU_EXTRA", "")
        if "-icount" not in cp_qextra:
            cp_qextra = (cp_qextra + " -icount shift=1,sleep=off").strip()
        env["CP_QEMU_EXTRA"] = cp_qextra
        if "cp-rr-slice-ns=" not in cp_opts:
            cp_opts = ",".join(p for p in (cp_opts, "cp-rr-slice-ns=2000000") if p)
    elif args.lockstep > 0:
        env["LOCKSTEP"] = str(args.lockstep)
    else:
        env.pop("LOCKSTEP", None)
    if cp_opts:
        env["CP_OPTS"] = cp_opts
    else:
        env.pop("CP_OPTS", None)
    if args.sd1:
        env["SD1_IMG"] = str(Path(args.sd1).resolve())
    if args.sd2:
        env["SD2_IMG"] = str(Path(args.sd2).resolve())
    if args.cfx:
        env["CFX_IMG"] = str(Path(args.cfx).resolve())
    if not args.full_logs:
        env["COSIM_QUIET"] = "1"
    else:
        env.pop("COSIM_QUIET", None)

    cosim_cmd = [sys.executable, str(TOOLS_DIR / "cosim.py"), str(args.max_wall), str(run_dir)]
    print(f"[emu-serve] starting cosim: {' '.join(cosim_cmd)}", flush=True)
    mode_desc = "fast (AP MTTCG + CP icount/rr)" if args.fast else f"LOCKSTEP={env.get('LOCKSTEP', 'off')}"
    print(f"[emu-serve] INPUTS={env['INPUTS']} {mode_desc} AP_OPTS={env['AP_OPTS']}", flush=True)
    proc = subprocess.Popen(cosim_cmd, env=env, cwd=str(HERE))

    web_proc: subprocess.Popen[Any] | None = None
    if args.web_port:
        web_cmd = [sys.executable, str(TOOLS_DIR / "osd_web.py"), str(run_dir / "ap"), "--port", str(args.web_port)]
        web_log = open(run_dir / "osd_web.log", "w")
        web_proc = subprocess.Popen(web_cmd, stdout=web_log, stderr=subprocess.STDOUT, cwd=str(HERE))

    sess_data = _read_session(name) or {}
    sess_data.update({
        "name": name,
        "pid": os.getpid(),
        "pgid": os.getpgrp(),
        "cosim_pid": proc.pid,
        "web_pid": web_proc.pid if web_proc else None,
        "web_port": args.web_port or None,
        "run_dir": str(run_dir),
        "scanout_dir": str(scanout_dir),
        "inputs_dir": env["INPUTS"],
        "ap_opts": env["AP_OPTS"],
        "cp_opts": cp_opts,
        "fast": bool(args.fast),
        "fingerprint": args.fingerprint,
        "started_at": sess_data.get("started_at", _now()),
        "last_used_at": _now(),
        "idle_timeout": args.idle_timeout,
        "max_wall": args.max_wall,
        "ready": False,
        "cp_front_inited": False,
        "shot_seq": 0,
    })
    _write_json_atomic(_session_file(name), sess_data)

    stopping = False

    def _shutdown(reason: str) -> None:
        nonlocal stopping
        if stopping:
            return
        stopping = True
        print(f"[emu-serve] shutting down ({reason})", flush=True)
        for child in (web_proc, proc):
            if child is not None and child.poll() is None:
                try:
                    child.terminate()
                except OSError:
                    pass
        for child in (web_proc, proc):
            if child is not None:
                try:
                    child.wait(timeout=4)
                except subprocess.TimeoutExpired:
                    try:
                        child.kill()
                        child.wait(timeout=2)
                    except Exception:
                        pass
        _session_file(name).unlink(missing_ok=True)

    def _on_sig(signum: int, _frame: Any) -> None:
        _shutdown(f"signal {signum}")
        raise SystemExit(0)

    signal.signal(signal.SIGTERM, _on_sig)
    signal.signal(signal.SIGINT, _on_sig)

    try:
        while proc.poll() is None:
            time.sleep(2.0)
            if args.idle_timeout > 0:
                cur = _read_session(name)
                if cur is not None:
                    last_used = float(cur.get("last_used_at", cur.get("started_at", _now())))
                    if _now() - last_used > args.idle_timeout:
                        _shutdown(f"idle timeout ({args.idle_timeout}s)")
                        return 0
        rc = proc.returncode
        _shutdown(f"cosim exited rc={rc}")
        return rc if rc is not None else 0
    finally:
        _shutdown("exit")


# ---- User-facing subcommands ----

def cmd_start(args: argparse.Namespace) -> int:
    name = args.name
    if not VALID_NAME_RE.match(name):
        raise SystemExit(f"error: invalid session name {name!r} (use 1-24 chars: letters, digits, _, -).")

    inputs_dir = Path(args.inputs).expanduser().resolve() if args.inputs else (HERE / "inputs").resolve()
    if not inputs_dir.is_dir():
        raise SystemExit(f"error: inputs directory not found: {inputs_dir}")

    fp = _inputs_fingerprint(inputs_dir, args.sd1 or "", args.sd2 or "", args.cfx or "", args.ap_opts or "", args.cp_opts or "", fast=args.fast, lockstep=0 if args.fast else args.lockstep)

    existing = _read_session(name)
    if existing and _pid_alive(int(existing.get("pid", 0))):
        same_fp = existing.get("fingerprint") == fp
        if args.restart:
            print(f"[{name}] stopping existing session before restart...", file=sys.stderr, flush=True)
            _kill_session(existing)
        elif same_fp:
            print(f"[{name}] reusing already-running session (pid={existing['pid']}, dir={existing['run_dir']})")
            _touch_session(existing)
            if not args.no_wait and not existing.get("ready"):
                info = _wait_for_ready(existing, args.boot_timeout)
                _print_shot_result(name, f"ready in {info['boot_seconds']}s", info, args.json)
            else:
                _, _, _, _, uart_log = _paths_for(existing)
                scr = latest_screen(uart_log)
                if args.json:
                    print(json.dumps({"session": name, "reused": True, "ready": bool(existing.get("ready")), "screen": scr, "run_dir": existing["run_dir"]}, indent=2))
                else:
                    print(f"  ready={existing.get('ready')} screen={scr} run_dir={existing['run_dir']}")
            return 0
        else:
            raise SystemExit(
                f"error: session {name!r} is already running with different inputs/options (or modified image).\n"
                f"  running inputs:   {existing.get('inputs_dir')}\n"
                f"  requested inputs: {inputs_dir}\n"
                f"Pass --restart to reboot with the new inputs, or --name <other> to run a separate session."
            )

    run_dir = Path(args.run_dir).expanduser().resolve() if args.run_dir else (HERE / "runs" / f"emu-{name}")
    if run_dir.exists():
        # Archive/clean stale sockets and old run files so a restart starts cleanly
        shutil.rmtree(run_dir)
    run_dir.mkdir(parents=True, exist_ok=True)

    # Pre-create minimal session stub so _serve populates it immediately
    _write_json_atomic(_session_file(name), {
        "name": name,
        "pid": 0,
        "run_dir": str(run_dir),
        "inputs_dir": str(inputs_dir),
        "fingerprint": fp,
        "started_at": _now(),
        "last_used_at": _now(),
        "ready": False,
    })

    serve_cmd = [
        sys.executable,
        str(Path(__file__).resolve()),
        "_serve",
        "--name", name,
        "--run-dir", str(run_dir),
        "--inputs", str(inputs_dir),
        "--lockstep", str(args.lockstep),
        "--idle-timeout", str(args.idle_timeout),
        "--max-wall", str(args.max_wall),
        "--fingerprint", fp,
    ]
    if args.ap_opts:
        serve_cmd += ["--ap-opts", args.ap_opts]
    if args.cp_opts:
        serve_cmd += ["--cp-opts", args.cp_opts]
    if args.sd1:
        serve_cmd += ["--sd1", str(Path(args.sd1).expanduser().resolve())]
    if args.sd2:
        serve_cmd += ["--sd2", str(Path(args.sd2).expanduser().resolve())]
    if args.cfx:
        serve_cmd += ["--cfx", str(Path(args.cfx).expanduser().resolve())]
    if args.web_port:
        serve_cmd += ["--web-port", str(args.web_port)]
    if args.fast:
        serve_cmd.append("--fast")
    if args.full_logs:
        serve_cmd.append("--full-logs")

    sup_log = open(run_dir / "supervisor.log", "w")
    proc = subprocess.Popen(
        serve_cmd,
        stdin=subprocess.DEVNULL,
        stdout=sup_log,
        stderr=subprocess.STDOUT,
        start_new_session=True,
        cwd=str(HERE),
    )

    # Wait briefly for _serve to write its PID into session JSON
    sess: dict[str, Any] | None = None
    for _ in range(50):
        cur = _read_session(name)
        if cur and int(cur.get("pid", 0)) == proc.pid:
            sess = cur
            break
        if proc.poll() is not None:
            break
        time.sleep(0.1)

    if sess is None:
        tail = (run_dir / "supervisor.log").read_text(errors="replace")[-1000:]
        raise SystemExit(f"error: failed to start supervisor for session {name!r}.\n{tail}")

    print(
        f"[{name}] started persistent AP+CP session (pid={proc.pid}, idle_timeout={args.idle_timeout}s, dir={run_dir})",
        file=sys.stderr,
        flush=True,
    )
    if args.web_port:
        print(f"[{name}] OSD web viewer: http://127.0.0.1:{args.web_port}", file=sys.stderr, flush=True)

    if args.no_wait:
        if args.json:
            print(json.dumps(sess, indent=2))
        else:
            print(f"[{name}] booting in background; run `python3 tools/emu.py wait-ready --name {name}` when ready.")
        return 0

    info = _wait_for_ready(sess, args.boot_timeout)
    if args.json:
        print(json.dumps({"session": name, "reused": False, "run_dir": str(run_dir), **info}, indent=2))
    else:
        print(f"[{name}] ready in {info['boot_seconds']}s! (keep this session alive for all key/shot checks)")
        print(f"  screen: {info['screen']}")
        print(f"  shot:   {info['shot']} ({info['width']}x{info['height']}, non_black={info['non_black']})")
    return 0


def cmd_wait_ready(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    info = _wait_for_ready(sess, args.timeout)
    _print_shot_result(sess["name"], f"ready in {info['boot_seconds']}s", info, args.json)
    return 0


def cmd_status(args: argparse.Namespace) -> int:
    live = _list_sessions(prune_dead=True)
    if args.name:
        live = [s for s in live if s.get("name") == args.name]

    rows = []
    now = _now()
    for s in live:
        _, _, _, _, uart_log = _paths_for(s)
        uptime = int(now - float(s.get("started_at", now)))
        idle = int(now - float(s.get("last_used_at", now)))
        idle_limit = int(s.get("idle_timeout", 0))
        rows.append({
            "name": s["name"],
            "pid": s["pid"],
            "ready": bool(s.get("ready")),
            "uptime_s": uptime,
            "idle_s": idle,
            "idle_remaining_s": max(0, idle_limit - idle) if idle_limit > 0 else None,
            "screen": latest_screen(uart_log),
            "inputs_dir": s.get("inputs_dir"),
            "run_dir": s.get("run_dir"),
            "web_url": f"http://127.0.0.1:{s['web_port']}" if s.get("web_port") else None,
        })

    if args.json:
        print(json.dumps(rows, indent=2))
        return 0

    if not rows:
        print("No active a7iv-qemu sessions. Start one with: python3 tools/emu.py start")
        return 0

    for r in rows:
        rem = f"{r['idle_remaining_s']}s left" if r["idle_remaining_s"] is not None else "no idle limit"
        web = f" web={r['web_url']}" if r["web_url"] else ""
        print(
            f"- {r['name']} (pid={r['pid']}, ready={r['ready']}, up={r['uptime_s']}s, idle={r['idle_s']}s/{rem}){web}\n"
            f"  screen: {r['screen']}\n"
            f"  inputs: {r['inputs_dir']}\n"
            f"  dir:    {r['run_dir']}"
        )
    return 0


def cmd_shot(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    out_png = _next_shot_path(sess, args.out)
    res = _capture_and_record(sess, out_png)
    _print_shot_result(sess["name"], "shot", res, args.json)
    return 0


def _before_state(sess: dict[str, Any], need_shot: bool) -> tuple[str | None, int]:
    _, ap_dir, ap_mon, cp_mon, uart_log = _paths_for(sess)
    _ensure_cp_front_idle(sess, cp_mon)
    screens = parse_screens(uart_log)
    before_hash = None
    if need_shot:
        try:
            _, _, _, before_hash = grab_frame(ap_mon, ap_dir / ".emu_before.ppm")
        except Exception:
            before_hash = sess.get("last_shot_hash")
    return before_hash, len(screens)


def cmd_key(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    _, _, ap_mon, cp_mon, _ = _paths_for(sess)
    take_shot = not args.no_shot
    before_hash, before_screens = _before_state(sess, take_shot)

    logs: list[str] = []
    for idx, k in enumerate(args.keys):
        logs.extend(dispatch_key(k, ap_mon, cp_mon, action=args.action, hold=args.hold))
        if idx + 1 < len(args.keys) and args.gap > 0:
            time.sleep(args.gap)

    desc = f"key {' '.join(args.keys)} ({args.action})"
    if not take_shot:
        if args.json:
            print(json.dumps({"session": sess["name"], "action": desc, "logs": logs}, indent=2))
        else:
            print(f"[{sess['name']}] {desc}: {'; '.join(logs)}")
        return 0

    out_png = _next_shot_path(sess, args.shot)
    res = _capture_and_record(
        sess,
        out_png,
        before_hash=before_hash,
        before_screen_count=before_screens,
        wait_change=args.wait_change,
        settle=args.settle,
    )
    res["logs"] = logs
    _print_shot_result(sess["name"], desc, res, args.json)
    return 0


def cmd_dial(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    _, _, ap_mon, cp_mon, _ = _paths_for(sess)
    take_shot = not args.no_shot
    before_hash, before_screens = _before_state(sess, take_shot)

    logs = dispatch_dial(args.dial, ap_mon, cp_mon, steps=args.steps, step_size=args.step_size, gap=args.gap)
    desc = f"dial {args.dial} x{args.steps}"
    if not take_shot:
        if args.json:
            print(json.dumps({"session": sess["name"], "action": desc, "logs": logs}, indent=2))
        else:
            print(f"[{sess['name']}] {desc}: {'; '.join(logs)}")
        return 0

    out_png = _next_shot_path(sess, args.shot)
    res = _capture_and_record(
        sess,
        out_png,
        before_hash=before_hash,
        before_screen_count=before_screens,
        wait_change=args.wait_change,
        settle=args.settle,
    )
    res["logs"] = logs
    _print_shot_result(sess["name"], desc, res, args.json)
    return 0


def cmd_touch(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    _, _, _, cp_mon, _ = _paths_for(sess)
    take_shot = not args.no_shot
    before_hash, before_screens = _before_state(sess, take_shot)

    logs = dispatch_touch(args.x, args.y, cp_mon, action=args.action, hold=args.hold)
    desc = f"touch ({args.x}, {args.y}) ({args.action})"
    if not take_shot:
        if args.json:
            print(json.dumps({"session": sess["name"], "action": desc, "logs": logs}, indent=2))
        else:
            print(f"[{sess['name']}] {desc}: {'; '.join(logs)}")
        return 0

    out_png = _next_shot_path(sess, args.shot)
    res = _capture_and_record(
        sess,
        out_png,
        before_hash=before_hash,
        before_screen_count=before_screens,
        wait_change=args.wait_change,
        settle=args.settle,
    )
    res["logs"] = logs
    _print_shot_result(sess["name"], desc, res, args.json)
    return 0


def cmd_adc(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    _, _, _, cp_mon, _ = _paths_for(sess)
    take_shot = not args.no_shot
    before_hash, before_screens = _before_state(sess, take_shot)

    val = int(args.value, 0)
    log = dispatch_adc(args.unit, args.port, val, cp_mon)
    desc = f"adc {args.unit}.{args.port}={val:#x}"
    if not take_shot:
        if args.json:
            print(json.dumps({"session": sess["name"], "action": desc, "log": log}, indent=2))
        else:
            print(f"[{sess['name']}] {log}")
        return 0

    out_png = _next_shot_path(sess, args.shot)
    res = _capture_and_record(
        sess,
        out_png,
        before_hash=before_hash,
        before_screen_count=before_screens,
        wait_change=args.wait_change,
        settle=args.settle,
    )
    res["log"] = log
    _print_shot_result(sess["name"], desc, res, args.json)
    return 0


def cmd_gsh(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    _, ap_dir, _, _, _ = _paths_for(sess)
    out = run_gsh(ap_dir, args.command, wait=args.wait)
    print(out)
    return 0


def cmd_screens(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    _, _, _, _, uart_log = _paths_for(sess)
    screens = parse_screens(uart_log)
    tail = screens[-args.tail:] if args.tail > 0 else screens
    if args.json:
        print(json.dumps(tail, indent=2))
    else:
        for i, s in enumerate(tail, start=len(screens) - len(tail) + 1):
            print(f"{i:3d}: {s}")
    return 0


def cmd_log(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    run_dir = Path(sess["run_dir"])
    mapping = {
        "ap": run_dir / "ap" / "uart0.log",
        "ap-qemu": run_dir / "ap" / "qemu.out",
        "cp": run_dir / "cp" / "cp-uart.log",
        "cp-qemu": run_dir / "cp" / "qemu.out",
        "bridge": run_dir / "bridge.log",
        "supervisor": run_dir / "supervisor.log",
    }
    p = mapping[args.target]
    if not p.exists():
        raise SystemExit(f"error: log file not found: {p}")
    lines = p.read_text(encoding="latin-1", errors="replace").splitlines()
    for ln in lines[-args.tail:]:
        print(ln)
    return 0


def cmd_web(args: argparse.Namespace) -> int:
    sess = _resolve_session(args.name)
    _touch_session(sess)
    if sess.get("web_pid") and _pid_alive(int(sess["web_pid"])):
        print(f"[{sess['name']}] OSD web viewer already running at http://127.0.0.1:{sess['web_port']}")
        return 0
    run_dir = Path(sess["run_dir"])
    web_log = open(run_dir / "osd_web.log", "w")
    proc = subprocess.Popen(
        [sys.executable, str(TOOLS_DIR / "osd_web.py"), str(run_dir / "ap"), "--port", str(args.port)],
        stdin=subprocess.DEVNULL,
        stdout=web_log,
        stderr=subprocess.STDOUT,
        start_new_session=True,
        cwd=str(HERE),
    )
    _touch_session(sess, web_pid=proc.pid, web_port=args.port)
    print(f"[{sess['name']}] OSD web viewer started at http://127.0.0.1:{args.port} (pid={proc.pid})")
    return 0


def cmd_stop(args: argparse.Namespace) -> int:
    if args.all:
        live = _list_sessions(prune_dead=True)
        if not live:
            print("No active sessions to stop.")
            return 0
        for s in live:
            _kill_session(s)
            print(f"Stopped session {s['name']!r} (pid={s['pid']}).")
        return 0

    sess = _resolve_session(args.name)
    _kill_session(sess)
    print(f"Stopped session {sess['name']!r} (pid={sess['pid']}).")
    return 0


def build_parser() -> argparse.ArgumentParser:
    p = argparse.ArgumentParser(
        prog="emu.py",
        description="Persistent session CLI for Sony A7 IV (a7iv-qemu) AP+CP co-simulation.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog=(
            "Available keys:\n"
            f"  AP: {', '.join(sorted(AP_KEYS))}\n"
            f"  CP: {', '.join(sorted(CP_KEYS))}\n"
            f"Available dials:\n"
            f"  {', '.join(sorted(DIALS))} (aliases: FRONT+/-, REAR+/-, CTRL+/-)\n"
        ),
    )
    sub = p.add_subparsers(dest="cmd", required=True)

    # start
    sp = sub.add_parser("start", help="Start (or reuse) a persistent AP+CP co-sim session")
    sp.add_argument("--name", "-n", default="default", help="Session name (default: default)")
    sp.add_argument("--inputs", help="Path to firmware inputs/ directory (default: ./inputs)")
    sp.add_argument("--run-dir", help="Custom run directory (default: runs/emu-<name>)")
    sp.add_argument("--sd1", help="Slot 1 SD image (SD1_IMG)")
    sp.add_argument("--sd2", help="Slot 2 SD image (SD2_IMG)")
    sp.add_argument("--cfx", help="Slot 1 CFexpress Type A image (CFX_IMG)")
    sp.add_argument("--ap-opts", default="", help="Extra AP machine options (e.g. ',log-level=all')")
    sp.add_argument("--cp-opts", default="", help="Extra CP machine options")
    sp.add_argument("--lockstep", type=int, default=2000000, help="Lockstep quantum ns (default: 2000000)")
    sp.add_argument("--fast", action="store_true", help="Hybrid fast mode: AP 4-thread MTTCG + x-cnt-no-bql, CP icount shift=1 + cp-rr-slice-ns=2000000 (no lockstep)")
    sp.add_argument("--idle-timeout", type=int, default=1800, help="Auto-stop after N idle seconds (0=never, default: 1800)")
    sp.add_argument("--max-wall", type=int, default=86400, help="Hard max wall seconds for cosim (default: 86400)")
    sp.add_argument("--boot-timeout", type=float, default=240.0, help="Max seconds to wait for OSD ready (default: 240)")
    sp.add_argument("--web-port", type=int, default=0, help="Also start osd_web.py on this port")
    sp.add_argument("--full-logs", action="store_true", help="Keep verbose bridge.log and slots.log (large on long runs)")
    sp.add_argument("--restart", action="store_true", help="Stop existing session of the same name and boot fresh")
    sp.add_argument("--no-wait", action="store_true", help="Return immediately without waiting for OSD ready")
    sp.add_argument("--json", action="store_true", help="Emit JSON output")
    sp.set_defaults(func=cmd_start)

    # wait-ready
    sp = sub.add_parser("wait-ready", help="Wait for an existing session to reach first OSD frame")
    sp.add_argument("--name", "-n", help="Session name (default: sole running session)")
    sp.add_argument("--timeout", type=float, default=240.0, help="Max wait seconds (default: 240)")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_wait_ready)

    # status
    sp = sub.add_parser("status", help="Show active emulator sessions")
    sp.add_argument("--name", "-n", help="Filter by session name")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_status)

    # shot
    sp = sub.add_parser("shot", help="Capture current AP OSD framebuffer as PNG")
    sp.add_argument("out", nargs="?", help="Output PNG path (default: <run_dir>/shots/shot_NNN.png)")
    sp.add_argument("--name", "-n", help="Session name")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_shot)

    def add_input_common(parser: argparse.ArgumentParser) -> None:
        parser.add_argument("--name", "-n", help="Session name")
        parser.add_argument("--shot", nargs="?", const="", default=None, help="Output PNG path (captured by default unless --no-shot)")
        parser.add_argument("--no-shot", action="store_true", help="Skip capturing a screenshot after input")
        parser.add_argument("--wait-change", type=float, default=4.0, help="Seconds to wait for OSD pixels to change before shot (default: 4.0)")
        parser.add_argument("--settle", type=float, default=0.25, help="Settle interval to confirm frame finished redrawing (default: 0.25)")
        parser.add_argument("--json", action="store_true")

    # key
    sp = sub.add_parser("key", help="Press one or more camera buttons and capture PNG")
    sp.add_argument("keys", nargs="+", help="One or more button names (e.g. PLAY, MENU, UP, DOWN, OK, FN, C1..C4, REC)")
    sp.add_argument("--action", choices=("click", "down", "up"), default="click")
    sp.add_argument("--hold", type=float, default=DEFAULT_KEY_HOLD_S, help=f"Press hold duration in seconds (default: {DEFAULT_KEY_HOLD_S})")
    sp.add_argument("--gap", type=float, default=0.35, help="Delay between multiple keys in seconds (default: 0.35)")
    add_input_common(sp)
    sp.set_defaults(func=cmd_key)

    # dial
    sp = sub.add_parser("dial", help="Rotate front dial, rear dial, or control wheel and capture PNG")
    sp.add_argument("dial", help="Dial direction: FRONT+, FRONT-, REAR+, REAR-, WHEEL+, WHEEL-")
    sp.add_argument("steps", nargs="?", type=int, default=1, help="Number of detents/clicks (default: 1)")
    sp.add_argument("--step-size", type=int, default=DEFAULT_JOG_STEP, help=f"TPU ticks per click (default: {DEFAULT_JOG_STEP})")
    sp.add_argument("--gap", type=float, default=0.15, help="Delay between clicks in seconds")
    add_input_common(sp)
    sp.set_defaults(func=cmd_dial)

    # touch
    sp = sub.add_parser("touch", help="Tap/press touch panel (0..719 x 0..479) and capture PNG")
    sp.add_argument("x", type=int, help="X coordinate (0..719)")
    sp.add_argument("y", type=int, help="Y coordinate (0..479)")
    sp.add_argument("--action", choices=("click", "down", "up"), default="click")
    sp.add_argument("--hold", type=float, default=0.2, help="Touch hold duration in seconds (default: 0.2)")
    add_input_common(sp)
    sp.set_defaults(func=cmd_touch)

    # adc
    sp = sub.add_parser("adc", help="Set CP pbl_adc value (mode dial / Still-Movie-S&Q collar)")
    sp.add_argument("unit", type=int, help="ADC unit (0..1)")
    sp.add_argument("port", type=int, help="ADC port (0..11)")
    sp.add_argument("value", help="Value 0..0x3ff (decimal or 0x hex)")
    add_input_common(sp)
    sp.set_defaults(func=cmd_adc)

    # gsh
    sp = sub.add_parser("gsh", help="Run a shell command in the guest AP over console.sock")
    sp.add_argument("command", help="Guest shell command")
    sp.add_argument("--name", "-n", help="Session name")
    sp.add_argument("--wait", type=float, default=5.0, help="Max wait seconds (default: 5)")
    sp.set_defaults(func=cmd_gsh)

    # screens
    sp = sub.add_parser("screens", help="List 'open screen:' transitions from AP uart0.log")
    sp.add_argument("--name", "-n", help="Session name")
    sp.add_argument("--tail", type=int, default=20, help="Show last N transitions (0=all, default: 20)")
    sp.add_argument("--json", action="store_true")
    sp.set_defaults(func=cmd_screens)

    # log
    sp = sub.add_parser("log", help="Tail session logs (ap, cp, ap-qemu, cp-qemu, bridge, supervisor)")
    sp.add_argument("--target", "-t", choices=("ap", "cp", "ap-qemu", "cp-qemu", "bridge", "supervisor"), default="ap")
    sp.add_argument("--name", "-n", help="Session name")
    sp.add_argument("--tail", type=int, default=50)
    sp.set_defaults(func=cmd_log)

    # web
    sp = sub.add_parser("web", help="Attach live osd_web.py browser viewer to a running session")
    sp.add_argument("--name", "-n", help="Session name")
    sp.add_argument("--port", "-p", type=int, default=8765)
    sp.set_defaults(func=cmd_web)

    # stop
    sp = sub.add_parser("stop", help="Cleanly terminate a running session (or --all)")
    sp.add_argument("--name", "-n", help="Session name")
    sp.add_argument("--all", action="store_true", help="Stop all active sessions")
    sp.set_defaults(func=cmd_stop)

    # internal supervisor
    sp = sub.add_parser("_serve", help=argparse.SUPPRESS)
    sp.add_argument("--name", required=True)
    sp.add_argument("--run-dir", required=True)
    sp.add_argument("--inputs", required=True)
    sp.add_argument("--lockstep", type=int, default=2000000)
    sp.add_argument("--fast", action="store_true")
    sp.add_argument("--idle-timeout", type=int, default=1800)
    sp.add_argument("--max-wall", type=int, default=86400)
    sp.add_argument("--fingerprint", required=True)
    sp.add_argument("--ap-opts", default="")
    sp.add_argument("--cp-opts", default="")
    sp.add_argument("--sd1", default="")
    sp.add_argument("--sd2", default="")
    sp.add_argument("--cfx", default="")
    sp.add_argument("--web-port", type=int, default=0)
    sp.add_argument("--full-logs", action="store_true")
    sp.set_defaults(func=cmd_serve)

    return p


def main() -> int:
    parser = build_parser()
    args = parser.parse_args()
    return int(args.func(args) or 0)


if __name__ == "__main__":
    raise SystemExit(main())
