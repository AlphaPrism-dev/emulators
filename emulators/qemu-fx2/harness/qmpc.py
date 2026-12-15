# qmpc.py <sock> <hmp command>: run one HMP command through QMP
import json,socket,sys
s=socket.socket(socket.AF_UNIX); s.connect(sys.argv[1]); f=s.makefile('rw')
f.readline(); f.write('{"execute":"qmp_capabilities"}\n'); f.flush(); f.readline()
f.write(json.dumps({"execute":"human-monitor-command","arguments":{"command-line":sys.argv[2]}})+"\n"); f.flush()
while True:
    r=json.loads(f.readline())
    if 'return' in r or 'error' in r: print(r.get('return',r)); break
