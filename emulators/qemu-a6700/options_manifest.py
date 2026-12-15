#!/usr/bin/env python3
"""Machine-readable option manifest of the ILCE-6700 machines (P-004 option grouping).

Every machine property carries its group as the first token of its description (the tag the
layout descriptor also reports at run time):

  [model]       verified hardware model: behaviour derived from the firmware's own register
                accesses (default on, ``=off`` is the flag-off control)
  [stand-in]    anything else that changes guest behaviour: host-made replies, probes, boot-mode
                alternatives, input-bound devices (default off)
  [diagnostic]  observes or logs only, or is declared a diagnostic stand-in (``cp-evr-diag-*``);
                not part of rung identity when a loading run adds it
  [param]       a non-boolean value of a model or stand-in (strict in identity)
  [harness]     set by the runners (link chardev, snapshot transport); runctl/timebase/uart-tap
                properties registered by the shared headers are harness options too

``python3 options_manifest.py``           write ``a6700_options.json`` next to this file
``python3 options_manifest.py --check``   exit 1 when the committed manifest is stale

The research tools read ``a6700_options.json`` (``tools.research.a6700_layout.option_groups``).
"""
from __future__ import annotations

import json
import re
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
MANIFEST = HERE / "a6700_options.json"
MACHINES = {"sony-a6700": "hw/arm/sony-a6700.c", "sony-a6700-cp": "hw/arm/sony-a6700-cp.c",
            "sony-a6700-darwin": "hw/arm/sony-a6700-darwin.c"}
#: Machines without the shared layout header (no snapshot descriptor, no ``models=``).
NO_LAYOUT = frozenset({"sony-a6700-darwin"})
GROUPS = ("model", "stand-in", "diagnostic", "param", "harness")
#: Properties registered by shared headers (runner-managed).
HARNESS_PREFIXES = ("runctl", "timebase-", "vclock-ns")
_DESC = re.compile(r'object_class_property_set_description\(\s*oc,\s*"([^"]+)",\s*"\[([a-z-]+)\] ')
_BOOL = re.compile(r'object_class_property_add_bool\(\s*oc,\s*"([^"]+)"')
_STR = re.compile(r'object_class_property_add_str\(\s*oc,\s*"([^"]+)"')
_TYPED = re.compile(r'object_class_property_add\(\s*oc,\s*"([^"]+)",\s*"([a-z0-9]+)"')


def manifest() -> dict:
    out: dict = {"schema": "a6700-options", "schema_version": 1, "groups": list(GROUPS),
                 "machines": {}}
    for machine, rel in MACHINES.items():
        src = (HERE / rel).read_text(encoding="utf-8")
        # properties the AP/CP machines get from the shared layout header (``models=``, E1)
        if machine not in NO_LAYOUT:
            src += "\n" + (HERE / "hw/arm/a6700-layout.h").read_text(encoding="utf-8")
        types = {n: "bool" for n in _BOOL.findall(src)}
        types.update({n: "str" for n in _STR.findall(src)})
        types.update({n: t for n, t in _TYPED.findall(src)})
        types.update({n: "bool" for n in re.findall(r'CP_GAP_PROP\(\w+,\s*"([^"]+)"\)', src)})
        groups = dict(_DESC.findall(src))
        bad = sorted(g for g in set(groups.values()) if g not in GROUPS)
        if bad:
            raise SystemExit(f"{rel}: unknown group tag(s) {bad}")
        opts = {}
        for name in sorted(set(types) | set(groups)):
            group = groups.get(name)
            if group is None and name.startswith(HARNESS_PREFIXES):
                group = "harness"
            if group is None:
                raise SystemExit(f"{rel}: property {name!r} has no group tag in its description")
            opts[name] = {"group": group, "type": types.get(name, "?")}
        out["machines"][machine] = opts
    return out


def main(argv=None) -> int:
    argv = sys.argv[1:] if argv is None else argv
    text = json.dumps(manifest(), indent=1, sort_keys=True) + "\n"
    if "--check" in argv:
        if not MANIFEST.is_file() or MANIFEST.read_text(encoding="utf-8") != text:
            print(f"{MANIFEST.name} is stale: run python3 {Path(__file__).name}", file=sys.stderr)
            return 1
        return 0
    MANIFEST.write_text(text, encoding="utf-8")
    m = json.loads(text)["machines"]
    for machine, opts in m.items():
        counts = {g: sum(1 for o in opts.values() if o["group"] == g) for g in GROUPS}
        print(f"{machine}: {len(opts)} options {counts}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
