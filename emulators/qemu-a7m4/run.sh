#!/bin/sh
# Boot the A7 IV kernel on the sony-a7m4 machine.
# usage: run.sh [seconds] [outdir]
#   env: SMP (default 1), QEMU_EXTRA, MACHINE_OPTS (",k=v,..."),
#        SD1_IMG (Slot 1 SD, mmc1), SD2_IMG (Slot 2 SD, mmc0), CFX_IMG (Slot 1 CFexpress NVMe),
#        PERSIST (persist eMMC writes), PERSIST_CARDS (persist SD/CFexpress writes)
set -e
HERE="$(cd "$(dirname "$0")" && pwd)"
T="${1:-90}"; OUT="${2:-$HERE/runs/$(date +%Y%m%d-%H%M%S)}"
Q="${QBIN:-$HERE/third_party/qemu-11.1.4/build/qemu-system-aarch64}"
I="${INPUTS:-$HERE/inputs}"
mkdir -p "$OUT"; cd "$OUT"
# The camera logs to ttynull0; send the console to UART0.
sed 's/console=ttynull0/console=ttyAMA0,460800 earlycon=pl011,0xf1000000/' "$I/kemco.txt" | sed "${KEMCO_SED:-s/^//}" > kemco.emu.txt
SMP="${SMP:-1}"
ICOUNT=""
TCG_OPTS=""
if [ "$SMP" -gt 1 ]; then
  if [ -z "$NOICOUNT" ]; then
    ICOUNT="-icount ${ICOUNT_SHIFT:-shift=1},sleep=off"
  else
    case " $QEMU_EXTRA " in *" -accel "*) ;; *) TCG_OPTS="$TCG_OPTS -accel tcg,thread=multi" ;; esac
    case " $QEMU_EXTRA " in *x-cnt-no-bql*) ;; *) TCG_OPTS="$TCG_OPTS -global cortex-a35-arm-cpu.x-cnt-no-bql=on" ;; esac
  fi
fi
CARD_SNAP="$([ -n "$PERSIST_CARDS" ] || echo ,snapshot=on)"
MOPTS="${MACHINE_OPTS}"
set --
[ -f "$I/av-cam.bin" ] && set -- "$@" -device loader,file="$I/av-cam.bin",addr=0x401000000,force-raw=on
[ -f "$I/Backup.bin" ] && set -- "$@" -device loader,file="$I/Backup.bin",addr=0x404000000,force-raw=on
[ -f "$I/emmc.img" ] && set -- "$@" -drive if=sd,index=0,format=raw,file="$I/emmc.img"$([ -n "$PERSIST" ] || echo ,snapshot=on)
if [ -n "$SD1_IMG" ] && [ -n "$CFX_IMG" ]; then
  echo "run.sh: SD1_IMG and CFX_IMG both occupy Combo Slot 1; set at most one" >&2
  exit 1
fi
if [ -n "$SD2_IMG" ]; then
  set -- "$@" -drive if=sd,index=1,format=raw,file="$SD2_IMG""$CARD_SNAP"
  case "$MOPTS" in *sd-slots=*) ;; *) MOPTS="${MOPTS},sd-slots=on" ;; esac
fi
if [ -n "$SD1_IMG" ]; then
  set -- "$@" -drive if=sd,index=2,format=raw,file="$SD1_IMG""$CARD_SNAP"
  case "$MOPTS" in *sd-slots=*) ;; *) MOPTS="${MOPTS},sd-slots=on" ;; esac
fi
if [ -n "$CFX_IMG" ]; then
  set -- "$@" -drive if=none,id=cfx,format=raw,file="$CFX_IMG""$CARD_SNAP" \
    -device nvme,bus=pcie-m0,addr=0,drive=cfx,serial=A7M4CFX0,x-msi-only=on
  case "$MOPTS" in *pcie-m0=*) ;; *) MOPTS="${MOPTS},pcie-m0=on" ;; esac
fi
python3 -c "import os,signal,subprocess,sys,time
p=subprocess.Popen(sys.argv[2:]); end=time.time()+float(sys.argv[1]); hit=None
def _stop(sig,frm):
    if p.poll() is None: p.terminate()
    try: p.wait(timeout=3)
    except subprocess.TimeoutExpired: p.kill(); p.wait()
    sys.exit(0)
signal.signal(signal.SIGTERM,_stop); signal.signal(signal.SIGINT,_stop)
while p.poll() is None and time.time()<end:
    time.sleep(1)
    try: tail=open('uart0.log','rb').read()[-4096:]
    except OSError: continue
    if b'end of page' in tail or b'Exception Syndrome' in tail or b'Kernel panic' in tail: hit=time.time()
    if hit and time.time()-hit>2 and not os.environ.get('KEEP_ON_CRASH'): break
if p.poll() is None: p.kill()
p.wait()" "$T" "$Q" -M "sony-a7m4${MOPTS}" -smp "$SMP" -m 4G -display none -no-reboot \
  -chardev socket,id=s0,path=$OUT/console.sock,server=on,wait=off,logfile=uart0.log -serial chardev:s0 \
  -monitor unix:$OUT/monitor.sock,server=on,wait=off \
  -kernel "$I/vmlinux.bin" -dtb "$I/cxd90057.dtb" \
  -device loader,file=kemco.emu.txt,addr=0x400001000,force-raw=on \
  -device loader,file="$I/initrd.img",addr=0x408000000,force-raw=on \
  "$@" $ICOUNT $TCG_OPTS $QEMU_EXTRA -d "${QLOG:-guest_errors}" -D qemu.log > qemu.out 2>&1 || true
echo "out=$OUT uart_bytes=$(wc -c < uart0.log)"
