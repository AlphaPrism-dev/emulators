#!/usr/bin/env python3
"""Run one shell command in the emulated camera via the UART console socket.
usage: gsh.py <run-dir> '<command>' [wait-seconds]"""
import socket, sys, time, re
run, cmd = sys.argv[1], sys.argv[2]; wait = float(sys.argv[3]) if len(sys.argv) > 3 else 5
s = socket.socket(socket.AF_UNIX); s.connect(run + "/console.sock"); s.settimeout(0.3)
n = int(time.time() * 1000) % 100000
S, E = "__S%d__" % (n * 2), "__E%d__" % (n * 2)      # markers appear only when the shell evaluates them
s.sendall(("\necho __S$((%d*2))__; %s; echo __E$((%d*2))__\n" % (n, cmd, n)).encode())
buf, end = b"", time.time() + wait
while time.time() < end and E.encode() not in buf:
    try: buf += s.recv(65536)
    except socket.timeout: pass
out = buf.decode("latin-1")
out = out.split(S, 1)[-1].split(E, 1)[0]
print(re.sub(r"\r", "", out).strip("\n"))
