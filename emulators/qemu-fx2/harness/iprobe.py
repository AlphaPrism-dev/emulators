"""iprobe.py <tag> <step>...: boot the FX2 UI (ADC model, QMP, guest serial shell) and run steps in order.
steps: wait:<regex>[:<max-s>]  sleep:<s>  sh:<guest shell command>  file:<host file of guest shell commands>  key:<property>:<value>[:<hold-s>]  snap:<name>
Console goes to <tag>/con.log; snap copies the surface dump to <tag>/<name>.raw."""
import os, re, shutil, subprocess, sys, threading, time
REPO = os.environ.get("FX2_REPO") or os.path.abspath(__file__ + "/../../../..")
SP = os.path.dirname(os.path.abspath(__file__)); tag = sys.argv[1]; D = f"{SP}/{tag}"
os.makedirs(D, exist_ok=True); os.chdir(D)
for f in os.listdir("."):
    if f.startswith("surf.raw") or f == "qmp.sock": os.remove(f)
subprocess.run(["cp", "-c", f"{REPO}/artifacts/qemu-fx2/emmc-fixture.img", f"{SP}/clones/{tag}.img"], check=True)
X = ("-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on,gpe-sprite=on,adc-model=on,gpio17-model=on"
     + os.environ.get("MX", "") + " -accel tcg,thread=single -qmp unix:qmp.sock,server,nowait -d unimp,guest_errors "
     + os.environ.get("QX", "") + f" -D {D}/dbg.log -plugin {SP}/libcp_responder_cur.dylib,log={D}/cp.log,"
     + open(f"{SP}/args.txt").read().strip() + os.environ.get("PA", ""))
env = dict(os.environ, TIMEOUT=os.environ.get("MAX", "900"), EMMC=f"{SP}/clones/{tag}.img", QEMU_EXTRA=X,
           FX2_GPE_DUMP=f"{D}/surf.raw")
log = open("con.log", "w"); seen = []
p = subprocess.Popen([REPO + "/emulators/qemu-fx2/run.sh"], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=subprocess.STDOUT, env=env, start_new_session=True)
def pump():
    for line in iter(p.stdout.readline, b""):
        s = line.decode("latin1"); seen.append(s); log.write(s); log.flush()
threading.Thread(target=pump, daemon=True).start()
try:
    for step in sys.argv[2:]:
        kind, _, arg = step.partition(":")
        mark = len(seen)
        if kind == "wait":
            rx, _, mx = arg.rpartition(":") if re.search(r":\d+$", arg) else (arg, "", "300")
            t0 = time.time()
            while p.poll() is None and time.time() - t0 < int(mx) and not any(re.search(rx, l) for l in seen):
                time.sleep(1)
            print(f"[{time.time() - t0:5.0f}s] wait {rx}: {'ok' if any(re.search(rx, l) for l in seen) else 'TIMEOUT'}", flush=True)
        elif kind == "sleep":
            time.sleep(float(arg))
        elif kind == "file":
            p.stdin.write(open(arg).read().encode()); p.stdin.flush()
        elif kind == "sh":
            p.stdin.write((arg + "\n").encode()); p.stdin.flush()
        elif kind == "key":
            r = subprocess.run([sys.executable, f"{REPO}/emulators/qemu-fx2/tools/fx2_key.py", "qmp.sock"] + arg.split(":"),
                               capture_output=True, text=True)
            print(f"key {arg} {r.stderr.strip()}", flush=True)
        elif kind == "snap":
            if os.path.exists("surf.raw"): shutil.copy("surf.raw", arg + ".raw")
        log.write(f"\n##### step {step} done #####\n"); log.flush()
finally:
    os.killpg(p.pid, 9)
