# emulators Agent Instructions

Standards pin: `AlphaPrism-dev/.github/standards v1`

## Purpose
QEMU machine models, overlays, patches, and emulator tooling for Sony BIONZ X / XR cameras.

## Hard Rules
- English-only repository content.
- Never commit proprietary Sony firmware images, NAND dumps, or decompiled output.
- Preserve hardware fidelity invariants: no silent zero/success fakes. A stand-in or fake needs an explicit, labelled option policy (default off, except ILCE-6700: default-on with an `=off` control, owner decision; see `emulators/qemu-a6700/AGENTS.md` section 10).

## Nested Instruction Files
Each adds to this file for its subtree; this file wins on conflict.
- [emulators/qemu-a6700/AGENTS.md](emulators/qemu-a6700/AGENTS.md) — ILCE-6700 (`sony-a6700`) machine: scope and safety, build and run, run discipline, testing, hardware models.
- [emulators/qemu-a6700/hw/AGENTS.md](emulators/qemu-a6700/hw/AGENTS.md) — emulator contract rules for the machine and device sources.
