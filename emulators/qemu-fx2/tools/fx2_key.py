#!/usr/bin/env python3
"""Press a key on the sony-fx2 machine through QMP by changing an input property.
Standard library only.

Needs `-qmp unix:<socket>,server,nowait` and the matching opt-in model:
  adcU-portP  (-machine adc-model=on): an ADC ladder reading; 0x3ff is released.
  gpio17-in   (-machine gpio17-model=on): GPIO port 0x11 input word; keys are active low,
              released = 0x00344000 (bits 14, 18, 21 high; bit 20 high = no CFexpress card).
The values are the guest's own key table: `echo table > /proc/udm/input; cat /proc/udm/input`.

usage: fx2_key.py <socket> <property> <value> [hold-seconds]
       (with hold-seconds the property gets its previous value back afterwards)
"""
import json
import socket
import sys
import time


def qmp(sock, f, cmd, **args):
    sock.sendall(json.dumps({"execute": cmd, "arguments": args}).encode() + b"\n")
    while True:
        reply = json.loads(f.readline())
        if "error" in reply:
            sys.exit(str(reply["error"]))
        if "return" in reply:
            return reply["return"]


path, prop, value = sys.argv[1], sys.argv[2], int(sys.argv[3], 0)
s = socket.socket(socket.AF_UNIX)
s.connect(path)
f = s.makefile()
f.readline()                       # greeting
qmp(s, f, "qmp_capabilities")
before = qmp(s, f, "qom-get", path="/machine", property=prop)
qmp(s, f, "qom-set", path="/machine", property=prop, value=value)
if len(sys.argv) > 4:
    time.sleep(float(sys.argv[4]))
    qmp(s, f, "qom-set", path="/machine", property=prop, value=before)
