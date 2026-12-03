#!/usr/bin/env python3
"""QEMU source-tree version for the a6700 patch scripts (shared by patch_*.py).

The scripts support QEMU 10.0.0 (the current build) and QEMU 11.1.x (port, E9430). They pick
per-version anchors by the tree's VERSION file. A tree without VERSION (the synthetic trees of
the focused tests) is treated as 10.0.0, the original layout.

usage: qemu_tree.py <qemu-source-root>     prints the version and the anchor set it selects
"""
import os
import sys

SUPPORTED = ("10.0", "11.1")


def qemu_version(root):
    """Return (major, minor, micro) from <root>/VERSION, or (10, 0, 0) when there is none."""
    path = os.path.join(root, "VERSION")
    if not os.path.isfile(path):
        return (10, 0, 0)
    with open(path, encoding="utf-8") as handle:
        text = handle.read().strip()
    parts = []
    for item in text.split(".")[:3]:
        digits = "".join(ch for ch in item if ch.isdigit())
        parts.append(int(digits or 0))
    while len(parts) < 3:
        parts.append(0)
    return tuple(parts)


def anchor_set(root):
    """Return "10.0" or "11.1" for the anchors to use; exit for any other version (fail closed)."""
    major, minor, _ = qemu_version(root)
    key = "%d.%d" % (major, minor)
    if key not in SUPPORTED:
        sys.exit("unsupported QEMU version %s in %s (supported: %s)"
                 % (".".join(map(str, qemu_version(root))), root, ", ".join(SUPPORTED)))
    return key


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit("usage: qemu_tree.py <qemu-source-root>")
    print(".".join(map(str, qemu_version(sys.argv[1]))), anchor_set(sys.argv[1]))
