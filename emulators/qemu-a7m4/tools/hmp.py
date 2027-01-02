#!/usr/bin/env python3
"""Send HMP commands to a QEMU monitor unix socket. Usage: hmp.py <sock> 'cmd' ['cmd'...]"""
import socket,sys,time
s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); s.settimeout(1)
def drain():
    out=b''
    try:
        while True:
            c=s.recv(65536)
            if not c: break
            out+=c
    except socket.timeout: pass
    return out
drain()
for c in sys.argv[2:]:
    s.sendall(c.encode()+b'\n'); time.sleep(0.3)
    sys.stdout.write(drain().decode(errors='replace').split('\n',1)[-1])
