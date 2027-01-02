#!/usr/bin/env python3
"""Build identity of an ILCE-6700 QEMU tree (F-054 follow-up, F-060, P-004).

Subcommands (all read-only on the trees except ``gen``, which writes one generated header):

``gen TREE``
    Write ``TREE/hw/arm/a6700-build-info.h`` (only when its content changes, so an unchanged tree
    does not recompile).  It defines ``A6700_BUILD_INFO_JSON``, which the layout descriptor
    (``hw/arm/a6700-layout.h``, ``A6700_LAYOUT_DUMP``) embeds:

    * ``structs``: a hash of every struct/union definition in the machine sources of TREE (comments
      and whitespace normalised), keyed by its name, minus the machine-state structs that only hold
      options (:data:`OPTION_ONLY_STRUCTS`).  The research tools require every recorded struct hash
      to be unchanged; new structs are allowed (they cannot be part of a recorded layout unless a
      recorded struct names them, which changes that struct's text).
    * ``core_tree_sha256``: one hash over every QEMU core file of TREE (everything except the machine
      sources, build directories and the files install_machine.sh rewrites), so a binary built from
      another base tree (F-060) has another core identity.
    * ``emulators_commit``: informational.

``bin-manifest TREE BUILD_ROOT [HERE]``
    Print the ``tree.json`` manifest that ``build_qemu.sh`` (``A6700_BIN_ID``) writes beside a binary
    frozen under ``BUILD_ROOT/bins/`` (F-113): ``tree`` (TREE relative to BUILD_ROOT, POSIX form),
    ``emulators_commit``, ``plugin_api_version`` (``QEMU_PLUGIN_VERSION`` of the tree's
    ``include/plugins/qemu-plugin.h``) and that header's SHA-256. The research tools
    (``a6700_probe_poke.find_tree``, ``a6700_trace.plugin_include``) find the plugin tree through it.

``core-diff TREE CANONICAL``
    Print the core files whose content differs between TREE and CANONICAL (F-060 guard); exit 0
    when they are identical, 1 when they differ.

The layout descriptor itself (``A6700_LAYOUT_DUMP``) is compared with the layout recorded for a
pinned rung by ``python -m tools.research.a6700_layout check-build`` in prism-research, which
build_qemu.sh runs after the build.
"""
from __future__ import annotations

import hashlib
import json
import os
import re
import subprocess
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
HEADER = "hw/arm/a6700-build-info.h"
#: Machine source globs, relative to a QEMU tree (the files install_machine.sh copies).
MACHINE_GLOBS = ("hw/arm/sony-a6700*.c", "hw/arm/a6700-*.h", "hw/misc/a6700-*.c",
                 "hw/misc/a6700-*.h", "hw/usb/cxd90045_dwc3.c")
#: Files install_machine.sh rewrites in place (registration only, no device code).
INSTALL_REWRITES = frozenset({"hw/arm/Kconfig", "hw/arm/meson.build"})
#: Machine-state structs: option holders, never snapshotted as a blob (their vmstate members, such as
#: the timebase, are described field by field in the descriptor's ``vmsd`` list).
OPTION_ONLY_STRUCTS = frozenset({"SonyA6700MachineState", "SonyA6700CpState"})
SKIP_DIRS = frozenset({".git", "__pycache__"})
#: Top-level directories that do not reach qemu-system-aarch64 (tests, docs, firmware blobs, other
#: front ends, bundled subprojects); left out of the core identity to keep the hash fast.
SKIP_TOP = frozenset({"tests", "docs", "roms", "pc-bios", "subprojects", "python", "scripts",
                      "contrib", "linux-user", "bsd-user", "tools", "storage-daemon", "qga",
                      ".gitlab-ci.d", ".github", ".gitlab"})


def _machine_files(tree: Path) -> list[Path]:
    out: set[Path] = set()
    for pattern in MACHINE_GLOBS:
        out.update(p for p in tree.glob(pattern) if p.is_file() and p.name != Path(HEADER).name)
    return sorted(out)


def _strip_c(text: str) -> str:
    text = re.sub(r"/\*.*?\*/", " ", text, flags=re.S)
    text = re.sub(r"//[^\n]*", " ", text)
    return text


def struct_hashes(files) -> dict[str, str]:
    """{struct name: sha256[:16]} of every ``struct``/``union`` definition with a body.

    The name is the typedef alias when there is one, else the tag.  Two definitions with one name
    (one per machine) are kept apart by a ``@file`` suffix on the second.
    """
    out: dict[str, str] = {}
    head = re.compile(r"\b(?:typedef\s+)?(struct|union)\s+([A-Za-z_]\w*)?\s*\{")
    for path in files:
        text = _strip_c(Path(path).read_text(encoding="utf-8", errors="replace"))
        pos = 0
        while True:
            m = head.search(text, pos)
            if not m:
                break
            depth, i = 0, m.end() - 1
            while i < len(text):
                if text[i] == "{":
                    depth += 1
                elif text[i] == "}":
                    depth -= 1
                    if depth == 0:
                        break
                i += 1
            body = text[m.end() - 1:i + 1]
            tail = re.match(r"\s*([A-Za-z_]\w*)?\s*;", text[i + 1:])
            typedef = text[m.start():m.start() + 7] == "typedef"
            name = (tail.group(1) if typedef and tail and tail.group(1) else None) or m.group(2)
            pos = i + 1
            if not name or name in OPTION_ONLY_STRUCTS:
                continue
            # nested anonymous structs are part of the outer body; only top-level definitions count
            norm = re.sub(r"\s*([{}()\[\];,*=:])\s*", r"\1", " ".join(body.split()))
            key = name if name not in out else f"{name}@{Path(path).name}"
            out[key] = hashlib.sha256(f"{m.group(1)} {norm}".encode()).hexdigest()[:16]
    return dict(sorted(out.items()))


def _core_files(tree: Path) -> dict[str, Path]:
    machine = {p.relative_to(tree).as_posix() for p in _machine_files(tree)}
    out: dict[str, Path] = {}
    for root, dirs, files in os.walk(tree):
        rel_root = Path(root).relative_to(tree)
        dirs[:] = sorted(d for d in dirs if d not in SKIP_DIRS
                         and not (rel_root == Path(".") and (d.startswith("build") or d in SKIP_TOP)))
        for name in files:
            rel = (rel_root / name).as_posix()
            if rel in machine or rel in INSTALL_REWRITES or rel == HEADER:
                continue
            p = Path(root) / name
            if p.is_symlink() or not p.is_file():
                continue
            out[rel] = p
    return dict(sorted(out.items()))


def _sha_file(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as fh:
        for chunk in iter(lambda: fh.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def core_hashes(tree: Path) -> dict[str, str]:
    return {rel: _sha_file(p) for rel, p in _core_files(tree).items()}


def core_tree_sha(hashes: dict[str, str]) -> str:
    return hashlib.sha256("".join(f"{k}\0{v}\n" for k, v in hashes.items()).encode()).hexdigest()


def _commit() -> str | None:
    """The last commit that changed more than text or tests here: a commit of those gives the same binary, so the boot
    checkpoints made with it stay valid."""
    try:
        rev = subprocess.run(["git", "-C", str(HERE), "log", "-1", "--format=%H", "HEAD", "--", ".",
                              ":(exclude)*.md", ":(exclude)tests"], capture_output=True, text=True, check=True).stdout.strip()
        dirty = subprocess.run(["git", "-C", str(HERE), "status", "--porcelain", "--", "."],
                               capture_output=True, text=True).stdout.strip()
        return rev + ("-dirty" if dirty else "")
    except (OSError, subprocess.CalledProcessError):
        return None


def build_info(tree: Path) -> dict:
    hashes = core_hashes(tree)
    return {"schema": "a6700-build-info", "schema_version": 1,
            "core_tree_sha256": core_tree_sha(hashes), "core_files": len(hashes),
            "structs": struct_hashes(_machine_files(tree)), "emulators_commit": _commit()}


def gen(tree: Path) -> int:
    info = build_info(tree)
    text = json.dumps(info, sort_keys=True, separators=(",", ":"))
    lit = text.replace("\\", "\\\\").replace('"', '\\"')
    body = ("/* Generated by build_info.py gen; do not edit (a6700-layout.h embeds it). */\n"
            "#ifndef A6700_BUILD_INFO_H\n#define A6700_BUILD_INFO_H\n"
            f'#define A6700_BUILD_INFO_JSON "{lit}"\n#endif\n')
    out = tree / HEADER
    if not out.is_file() or out.read_text(encoding="utf-8") != body:
        out.write_text(body, encoding="utf-8")
        state = "written"
    else:
        state = "unchanged"
    print(f"build-info {state}: core {info['core_tree_sha256'][:16]} ({info['core_files']} files), "
          f"{len(info['structs'])} machine structs, emulators {info['emulators_commit']}")
    return 0


def core_diff(tree: Path, canonical: Path) -> int:
    a, b = core_hashes(tree), core_hashes(canonical)
    diff = sorted(k for k in set(a) | set(b) if a.get(k) != b.get(k))
    if not diff:
        print(f"core files identical to {canonical} ({len(a)} files)")
        return 0
    print(f"WARNING (F-060): {len(diff)} core file(s) of {tree} differ from the canonical base tree "
          f"{canonical} (another base tree, or install patches at another level than the canonical "
          "tree's last install); its core identity differs from binaries built there:")
    for k in diff[:25]:
        state = "only here" if k not in b else ("only canonical" if k not in a else "content")
        print(f"  {k}  ({state})")
    if len(diff) > 25:
        print(f"  ... {len(diff) - 25} more")
    return 1


def bin_manifest(tree: Path, build_root: Path) -> dict:
    tree, build_root = tree.resolve(), build_root.resolve()
    header = tree / "include" / "plugins" / "qemu-plugin.h"
    if not header.is_file():
        raise SystemExit(f"bin-manifest: {tree} has no include/plugins/qemu-plugin.h")
    m = re.search(rb"#define\s+QEMU_PLUGIN_VERSION\s+(\d+)", header.read_bytes())
    return {"schema": "a6700-bin-tree", "schema_version": 1,
            "tree": Path(os.path.relpath(tree, build_root)).as_posix(),
            "emulators_commit": _commit(),
            "plugin_api_version": int(m.group(1)) if m else None,
            "qemu_plugin_h_sha256": _sha_file(header)}


def main(argv=None) -> int:
    argv = list(sys.argv[1:] if argv is None else argv)
    if len(argv) == 2 and argv[0] == "gen":
        return gen(Path(argv[1]))
    if len(argv) == 3 and argv[0] == "core-diff":
        return core_diff(Path(argv[1]), Path(argv[2]))
    if len(argv) in (3, 4) and argv[0] == "bin-manifest":
        print(json.dumps(bin_manifest(Path(argv[1]), Path(argv[2])), indent=1, sort_keys=True))
        return 0
    print(__doc__, file=sys.stderr)
    return 2


if __name__ == "__main__":
    sys.exit(main())
