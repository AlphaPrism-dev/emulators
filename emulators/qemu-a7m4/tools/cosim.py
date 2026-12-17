#!/usr/bin/env python3
"""AP (sony-a7m4) + CP (sony-a7m4-cp) co-simulation over the AlphaPrism cp-link bridge.

usage: tools/cosim.py <seconds> <outdir>
  env AP_OPTS: extra AP machine options (",k=v"); CP_OPTS: extra CP machine options ("k=v,...")
  env COSIM_QUIET=1: suppress per-frame bridge/slots logs (recommended for long sessions)
The AP runs from run.sh (outdir/ap), the CP from tools/cp_run.sh (outdir/cp); both listen
on a unix socket and this script bridges them with prism-research's BridgeSession.

NOTE: Cold boot to OSD takes ~60-90 s. For interactive UI/menu verification (boot once,
then press keys and inspect PNG screenshots repeatedly), use `tools/emu.py` instead.
"""
import os, shutil, signal, socket, subprocess, sys, time, json
from pathlib import Path
HERE = Path(__file__).resolve().parent.parent
for _cand in (
    os.environ.get("PRISM_RESEARCH"),
    HERE / "third_party/prism-research",
    HERE.parent.parent.parent / "prism-research",
):
    if _cand and (Path(_cand) / "tools/research/a6700_link_harness.py").is_file():
        sys.path.insert(0, str(Path(_cand)))
        break
else:
    sys.path.insert(0, str(HERE / "third_party/prism-research"))
import tools.research.a6700_link_harness as H  # noqa: E402
from tools.research.a6700_link_harness import BridgeSession  # noqa: E402


def _forward_all(source, body, pending_reads=(), pending_cp_reads=()):
    """cp-link-generic: the A7 IV ring geometry is not the a6700 allow-list; forward as-is."""
    kind = getattr(getattr(body, "frame_type", None), "name", type(body).__name__)
    if SLOTS is not None and kind == "WRITE":
        for part in body.parts:
            if len(part.data) == 64:
                SLOTS.write(f"{time.monotonic():.3f} {source} {part.pa:#x} {part.data.hex()}\n")
    if SLOTS is not None and kind == "READ_REQ":
        SLOTS.write(f"{time.monotonic():.3f} {source} RREQ {body.request_id} {body.pa:#x} {body.length}\n")
    if SLOTS is not None and kind == "READ_RESP":
        SLOTS.write(f"{time.monotonic():.3f} {source} RRESP {body.request_id} {body.data[:256].hex()}\n")
    return H.RouteDecision("forward", kind, source, "cp" if source == "ap" else "ap",
                           "a7m4 generic link: forwarded unchanged")


H.classify_route = _forward_all

# The stock relay writes with a blocking sendall: when one machine is busy sending (its
# endpoint stops reading while its own tx backlog is full) both sides wedge.  Each socket
# gets a writer thread with an unbounded queue, so reading never waits on writing.
import queue as _queue, threading as _threading


def _async_sendall(self, data):
    w = getattr(self, "_wq", None)
    if w is None:
        if not self.streaming:
            return self.sock.sendall(data)
        w = self._wq = _queue.Queue()

        def _run(sock=self.sock, q=w):
            while True:
                b = q.get()
                if b is None:
                    return
                try:
                    sock.sendall(b)
                except OSError:
                    return
        _threading.Thread(target=_run, daemon=True).start()
    w.put(bytes(data))


H.FrameReader.sendall = _async_sendall
SLOTS = None

if not os.environ.get("EMU_MANAGED"):
    sess_dir = HERE / "runs" / ".sessions"
    active = []
    if sess_dir.is_dir():
        for sf in sorted(sess_dir.glob("*.json")):
            try:
                info = json.loads(sf.read_text())
                pid = int(info.get("pid", 0))
                if pid > 0:
                    os.kill(pid, 0)
                    active.append(info.get("name", sf.stem))
            except Exception:
                pass
    hint = (
        "[cosim.py] Tip: cold boot takes ~60-90s. For interactive key/screenshot verification,\n"
        "           use `python3 tools/emu.py start` (boot once, stay running) + `emu.py key/shot`."
    )
    if active:
        hint += f"\n           Active persistent emu.py session(s) already running: {', '.join(active)} (run `tools/emu.py status`)."
    print(hint, file=sys.stderr, flush=True)

secs, out = float(sys.argv[1]), Path(sys.argv[2]).resolve()
(out / "ap").mkdir(parents=True, exist_ok=True); (out / "cp").mkdir(parents=True, exist_ok=True)
sock_dir = Path("/tmp") / f"a7cosim-{os.getpid()}"; sock_dir.mkdir(exist_ok=True)
log = open(out / "bridge.log", "w")
quiet = bool(os.environ.get("COSIM_QUIET"))
if not quiet or os.environ.get("COSIM_SLOTS"):
    SLOTS = open(out / "slots.log", "w", buffering=1)
def say(m):
    if quiet and (m.startswith("bridge ap->cp:") or m.startswith("bridge cp->ap:")):
        return
    log.write(f"{time.monotonic():.3f} {m}\n"); log.flush()

ap_sock, cp_sock = sock_dir / "ap.sock", sock_dir / "cp.sock"
sd1 = bool(os.environ.get("SD1_IMG"))
sd2 = bool(os.environ.get("SD2_IMG"))
cfx = bool(os.environ.get("CFX_IMG"))
if sd1 and cfx:
    raise SystemExit("cosim.py: SD1_IMG and CFX_IMG both occupy Combo Slot 1; set at most one")
front_media_mask = (1 if cfx else 0) | (2 if sd2 else 0) | (4 if sd1 else 0)
LOCK = os.environ.get("LOCKSTEP")          # quantum in ns: AP and CP advance in lockstep
ap_qmp, cp_qmp = sock_dir / "ap-qmp.sock", sock_dir / "cp-qmp.sock"
ap_env = dict(os.environ, SMP=os.environ.get("SMP", "4"),
              MACHINE_OPTS=",crypt-window-wait=on,pcie-link-gen3=on,pcie-rtsta-w1c=on,gpio-model=on,"
                           "pcie-ep=on,pciedma=on,cp-link=chl,cp-link-generic=on,dw-i2c=on,"
                           "dwc3-gadget=on,dwc3-hwparams=hypothesis-drd,usb-phy-cr=on,sdio-host=on" + os.environ.get("AP_OPTS", "")
                           + (f",timebase-quantum-ns={LOCK}" if LOCK else ""),
              QEMU_EXTRA=f"-chardev socket,id=chl,path={ap_sock},server=on,wait=off,telnet=off " + os.environ.get("AP_QEMU_EXTRA", "")
                         + (f" -qmp unix:{ap_qmp},server=on,wait=off" if LOCK else ""))
cp_env = dict(os.environ, QEMU_EXTRA=f"-chardev socket,id=chl_2,path={cp_sock},server=on,wait=off,telnet=off " + os.environ.get("CP_QEMU_EXTRA", "")
              + (f" -icount {os.environ.get('ICOUNT_SHIFT', 'shift=1')},sleep=off -qmp unix:{cp_qmp},server=on,wait=off" if LOCK else ""))
user_cp_opts = os.environ.get("CP_OPTS", "")
front_opts = []
if "cp-front-media-mask=" not in user_cp_opts:
    front_opts.append(f"cp-front-media-mask={front_media_mask}")
cp_extra = "cp-link=chl_2,cp-link-generic=on,cp-keys=on" + ("," + ",".join(front_opts) if front_opts else "") + (f",timebase-quantum-ns={LOCK}" if LOCK else "") + ("," + user_cp_opts if user_cp_opts else "")
ap = subprocess.Popen([str(HERE / "run.sh"), str(int(secs) + 5), str(out / "ap")], env=ap_env)
cp = subprocess.Popen([str(HERE / "tools/cp_run.sh"), str(int(secs) + 5), str(out / "cp"), cp_extra], env=cp_env)


def _cleanup(signum=None, frame=None):
    for p in (ap, cp):
        if p.poll() is None:
            try:
                p.terminate()
            except OSError:
                pass
    for p in (ap, cp):
        try:
            p.wait(timeout=3)
        except subprocess.TimeoutExpired:
            try:
                p.kill()
                p.wait(timeout=2)
            except Exception:
                pass
    shutil.rmtree(sock_dir, ignore_errors=True)
    if signum is not None:
        raise SystemExit(0)


signal.signal(signal.SIGTERM, _cleanup)
signal.signal(signal.SIGINT, _cleanup)

try:
    def connect(p):
        for _ in range(200):
            try:
                s = socket.socket(socket.AF_UNIX); s.connect(str(p)); return s
            except OSError:
                time.sleep(0.1)
        raise SystemExit(f"no socket {p}")
    a, c = connect(ap_sock), connect(cp_sock)
    say("both sockets connected")
    clock = None
    if LOCK:
        from tools.research import a6700_timebase as tbase
        clock = tbase.LockstepClock(tbase.QmpClient(str(ap_qmp), "ap-qmp"),
                                    tbase.QmpClient(str(cp_qmp), "cp-qmp"), int(LOCK), say)
        clock.connect(time.monotonic() + 60)
        say("lockstep clock connected")
    sess = BridgeSession(a, c, time.monotonic() + secs, say, clock)
    if clock is not None:
        clock.delivery = sess.link_expect
    summary = sess.run()
    json.dump(summary, open(out / "bridge.json", "w"), indent=1, default=str)
    say(f"bridge ended: error={summary.get('error')} closed_by={summary.get('closed_by')}")
    print("bridge:", summary.get("error"), summary.get("closed_by"), flush=True)
finally:
    _cleanup()
