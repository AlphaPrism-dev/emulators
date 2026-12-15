#!/bin/bash
FX2_REPO="${FX2_REPO:-$(cd "$(dirname "$0")/../../../.." 2>/dev/null && pwd)}"  # repo root; set FX2_REPO when running a copy from ~/fx2-work
# r4/keyrun4.sh = keyrun_ev.sh with SP fixed to ~/fx2-work and two options for a CFexpress full boot:
# CARDPRES=<gpio17-in value> is set as soon as qmp.sock exists (snap_cfa.sh: 0x244000 = CFexpress present), and
# BOOTPAT / BOOTMAX replace the first wait ("rep_shooting -> scr0132_0001", 200 s), e.g. "scr0008_0003 -> rep_shooting".
# keyrun.sh <tag> <key-spec>...: boot the UI with the ADC model, then for each "<property>:<value>[:<hold-s>[:<wait-s>]]" (adc0-port0, gpio17-in)
# press that ladder value through QMP (tools/fx2_key.py), release, wait, and keep a copy of the surface and the screen log.
SP=$HOME/fx2-work; R="$FX2_REPO"
tag=$1; shift; D="$SP/$tag"; mkdir -p "$D"; cd "$D"; rm -f qmp.sock surf.raw*
cp -c "${FIX:-$R/artifacts/qemu-fx2/emmc-fixture.img}" "$SP/clones/$tag.img"
X="-machine gpe-execute=on,sfifo-complete=on,gpe-draw=on,hwtimer-irq=on,gpe-sprite=on,adc-model=on,gpio17-model=on${MX:-} -accel tcg,thread=single"
FX2_GPE_DUMP="$D/surf.raw" EMMC="$SP/clones/$tag.img" TIMEOUT=${MAX:-600} QEMU_EXTRA="$X -qmp unix:qmp.sock,server,nowait -d unimp,guest_errors ${QX:-} -D $D/dbg.log -plugin $SP/libcp_responder_cur.dylib,log=$D/cp.log,$(cat "${ARGS:-$SP/args.txt}")${PA:-}" "$R/emulators/qemu-fx2/run.sh" < /dev/null > "$D/con.log" 2>&1 &
qp=$!; if [ -n "${CARDPRES:-}" ]; then until [ -S qmp.sock ] || ! kill -0 $qp 2>/dev/null; do sleep 0.2; done; python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" qmp.sock gpio17-in $CARDPRES && echo "gpio17-in $CARDPRES"; fi
t=0; until grep -aq "${BOOTPAT:-rep_shooting -> scr0132_0001}" con.log || ! kill -0 $qp 2>/dev/null || [ $t -gt ${BOOTMAX:-200} ]; do sleep 2; t=$((t+2)); done
sleep ${SETTLE:-20}; cp surf.raw step0.raw 2>/dev/null; echo "boot ${t}s: $(grep -ac 'open screen' con.log) screens"
n=0
for k in "$@"; do n=$((n+1)); IFS=: read prop val hold wait <<< "$k"
  if [ $n = 2 ]; then w=0; until { [ $(grep -c "+35a40a8 .* x0=30 " cp.log) -ge 2 ] && grep -aq "scr0008_0003" con.log; } || [ $w -gt ${EVMAX:-300} ]; do sleep 2; w=$((w+2)); done; echo "  ev-wait ${w}s"; sleep ${EVSETTLE:-8}; fi
  before=$(grep -ac "open screen" con.log)
  python3 "$R/emulators/qemu-fx2/tools/fx2_key.py" qmp.sock $prop $val $( [ "$hold" = "-" ] || echo ${hold:-1.5} ) || echo "qmp failed"; echo "  t=$(grep -a -o "^\[ *[0-9.]*\]" con.log | tail -1)"
  sleep ${wait:-12}; cp surf.raw step$n.raw 2>/dev/null; python3 "$SP/qmpc.py" qmp.sock "pmemsave 0x400040000 0x40000 klog$n.bin" >/dev/null 2>&1; python3 "$SP/qmpc.py" qmp.sock "pmemsave 0x402000000 0x400000 tmon$n.bin" >/dev/null 2>&1; python3 "$SP/qmpc.py" qmp.sock "pmemsave 0x405000000 0x778000 ulog$n.bin" >/dev/null 2>&1
  echo "key $k -> $(grep -a 'open screen' con.log | tail -n +$((before+1)) | tr '\n' ';')"
done
pkill -f "clones/$tag.img"; grep -a "SEGV\|oom\|ssert" con.log | head -3
