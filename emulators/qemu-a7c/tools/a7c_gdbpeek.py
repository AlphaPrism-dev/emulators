#!/usr/bin/env python3
"""Minimal GDB remote (RSP) peek for the sony-a7c QEMU gdbstub (no gdb needed).

Usage: a7c_gdbpeek.py [--port 1234] [--stack 96] [--resume]

Interrupts the running guest, dumps r0-r15/cpsr of every CPU (thread) and the
words on each stack that look like av-cam return addresses, then resumes.
"""
import argparse
import socket
import struct
import sys

AVCAM_LO, AVCAM_HI = 0x635C6000, 0x64800000


class Rsp:
    def __init__(self, port):
        self.s = socket.create_connection(("127.0.0.1", port), timeout=20)
        self.buf = b""

    def _recv(self):
        d = self.s.recv(65536)
        if not d:
            raise RuntimeError("gdbstub closed")
        self.buf += d

    def send(self, data: str):
        cs = sum(data.encode()) & 0xFF
        self.s.sendall(f"${data}#{cs:02x}".encode())

    def packet(self):
        while True:
            i = self.buf.find(b"$")
            j = self.buf.find(b"#", i + 1) if i >= 0 else -1
            if i >= 0 and j >= 0 and len(self.buf) >= j + 3:
                body = self.buf[i + 1:j].decode(errors="replace")
                self.buf = self.buf[j + 3:]
                self.s.sendall(b"+")
                return body
            self._recv()

    def cmd(self, data):
        self.send(data)
        return self.packet()

    def interrupt(self):
        self.s.sendall(b"\x03")
        return self.packet()


def regs(r, tid):
    r.cmd(f"Hg{tid}")
    raw = r.cmd("g")
    words = [struct.unpack_from("<I", bytes.fromhex(raw[i:i + 8]))[0]
             for i in range(0, min(len(raw), 17 * 8), 8)]
    return words


def mem(r, addr, n):
    h = r.cmd(f"m{addr:x},{n:x}")
    if h.startswith("E") or not h:
        return b""
    return bytes.fromhex(h)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--port", type=int, default=1234)
    ap.add_argument("--stack", type=int, default=96)
    ap.add_argument("--resume", action="store_true", default=True)
    a = ap.parse_args()
    r = Rsp(a.port)
    r.cmd("QStartNoAckMode") if False else None
    print("supported:", r.cmd("qSupported:multiprocess+")[:80])
    # QEMU stops the VM when a gdb client attaches; ask for the stop reason
    # first and only send Ctrl-C if the VM is still running.
    r.s.settimeout(5)
    try:
        stop = r.cmd("?")
    except (TimeoutError, socket.timeout):
        stop = r.interrupt()
    r.s.settimeout(20)
    print("stop:", stop[:60])
    tids = []
    t = r.cmd("qfThreadInfo")
    while t.startswith("m"):
        tids += [x for x in t[1:].split(",") if x]
        t = r.cmd("qsThreadInfo")
    print("threads:", tids)
    for tid in tids:
        w = regs(r, tid)
        if len(w) < 17:
            print(f"thread {tid}: short reg read")
            continue
        names = [f"r{i}" for i in range(13)] + ["sp", "lr", "pc", "cpsr"]
        line = " ".join(f"{n}={v:08x}" for n, v in zip(names, w))
        print(f"\n== CPU thread {tid} ==\n{line}")
        sp = w[13]
        data = mem(r, sp, a.stack * 4)
        hits = []
        for i in range(0, len(data) - 3, 4):
            v = struct.unpack_from("<I", data, i)[0]
            if AVCAM_LO <= (v & ~1) < AVCAM_HI and (v & 1):
                hits.append(f"sp+{i:#x}:{v:08x}")
        print("stack return-address candidates:", " ".join(hits[:24]) or "none")
    r.cmd("D")


if __name__ == "__main__":
    sys.exit(main())
