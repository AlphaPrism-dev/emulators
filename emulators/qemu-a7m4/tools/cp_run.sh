#!/bin/bash
# Standalone CP (sony-a7m4-cp) run. Usage: tools/cp_run.sh <seconds> <outdir> [extra -M opts]
set -e
cd "$(dirname "$0")/.."
SECS=${1:-20}; OUT=${2:-runs/cp}; EXTRA=${3:-}
I="${INPUTS:-$PWD/inputs}"; QBIN="${QBIN:-third_party/qemu-11.1.4/build/qemu-system-aarch64}"
mkdir -p "$OUT"
BONOBO_PRELOAD=""
[ -f "$I/cp/bonobo.bin" ] && BONOBO_PRELOAD=";0x9108000=$I/cp/bonobo.bin"
DEFAULT_TIMING="cp-camv-sync=on,cp-sio-window=on,cp-sio-xfer=on,cp-sio-peer-bonobo=on"
M="sony-a7m4-cp,cp-image=$I/cp/cpapp-b.bin,tomco=$I/cp/${TOMCO:-tomco.console.txt},backup=$I/cp/fixtures/${CP_BACKUP:-Backup-BB.bin},mmio-stop=off,cp-cores=4,cp-timer-irq=on,cp-loader=on,cp-loader-exec=on,cp-pcie-ep=respond,cp-dma-window=on,cp-aif-window=on,cp-aif-window2=on,cp-aif-family=9,cp-f348-window=on,cp-zpd-window=on,cp-camtdl-window=on,cp-camtdl-ports=5,cp-tdlaif-ports=3,cp-dmac-model=on,cp-dram-window=on,${TIMING:-$DEFAULT_TIMING},cp-preload=0x9a08e00=$I/cp/DmmCfg.bin;0xfe040050=$I/cp/fixtures/rec-table.bin;0xfe048800=$I/cp/fixtures/bksb.bin;0xFE049000=$I/cp/loader_spi.bin;0xfe080000=$I/cp/MIS.bin${BONOBO_PRELOAD}${EXTRA:+,$EXTRA}"
echo "$M" > "$OUT/cmd.txt"
python3 - "$SECS" "$QBIN" "$M" "$OUT" ${QLOG:+-d $QLOG -D $OUT/qemu.log} <<'PY'
import signal,subprocess,sys,time,os
secs=float(sys.argv[1]); q,m,out=sys.argv[2:5]; rest=sys.argv[5:]
cmd=[q,"-M",m,"-smp","4","-display","none","-chardev",f"socket,id=cs0,path={out}/console.sock,server=on,wait=off,logfile={out}/cp-uart.log","-serial","chardev:cs0","-no-reboot",
     "-monitor",f"unix:{out}/monitor.sock,server,nowait",*rest,*os.environ.get("QEMU_EXTRA","").split()]
p=subprocess.Popen(cmd,stdout=open(f"{out}/qemu.out","w"),stderr=subprocess.STDOUT)
def _stop(sig,frm):
    if p.poll() is None: p.terminate()
    try: p.wait(timeout=3)
    except subprocess.TimeoutExpired: p.kill(); p.wait()
    sys.exit(0)
signal.signal(signal.SIGTERM,_stop); signal.signal(signal.SIGINT,_stop)
t=time.time()
while p.poll() is None and time.time()-t<secs: time.sleep(0.5)
if p.poll() is None: p.kill()
print("exit",p.wait())
PY
