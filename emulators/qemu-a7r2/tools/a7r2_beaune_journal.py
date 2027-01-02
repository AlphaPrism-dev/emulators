# SPDX-License-Identifier: GPL-2.0-or-later
"""Record and replay private Beaune link sessions, including ARM acknowledgements."""

from contextlib import contextmanager
import hashlib
import struct


class Journal:
    """Keep input order and exact 64-byte results, digest large outbound transfers.

    A trace contains private media data. Open a new file for each run.
    Replay uses the same controller and descriptor checks as a live link.
    """

    def __init__(self, file, socket=None):
        self.file = file
        self.socket = socket
        self.index = 0
        self.stream = None

    def expect(self, record):
        self.index += 1
        if self.socket is not None:
            self.file.write(record)
        elif self.file.read(len(record)) != record:
            raise ValueError(f"Link replay mismatch at event {self.index} ({record[:5]!r})")

    @contextmanager
    def makefile(self, mode):
        if mode != "rb":
            raise ValueError("Expected a read-only link")
        self.expect(b"BEAUNE01")
        if self.socket is None:
            yield self
            if self.file.read(1):
                raise ValueError("Trailing Beaune journal records")
        else:
            with self.socket.makefile(mode) as self.stream:
                yield self

    def read(self, length):
        self.index += 1
        if length != 264:
            raise ValueError("Expected a complete input frame")
        if self.socket is not None:
            data = self.stream.read(length)
            self.file.write(b"<" + data if data else b".")
            if data[:4] != b"PDAT":
                self.file.flush()
            return data
        marker = self.file.read(1)
        if marker == b".":
            return b""
        if marker != b"<":
            raise ValueError(f"Missing link input at event {self.index}")
        data = self.file.read(length)
        if len(data) != length:
            raise ValueError("Truncated Beaune journal")
        return data

    def sendall(self, data):
        if len(data) < 8:
            raise ValueError("Short link output")
        if self.socket is not None:
            self.socket.sendall(data)
        record = data if data[:4] == b"RSLT" else data[:8] + hashlib.sha256(data).digest()
        self.expect(b">" + struct.pack("<I", len(data)) + record)
