# emulators Agent Instructions

Standards pin: `AlphaPrism-dev/.github/standards v1`

## Purpose
QEMU machine models, overlays, patches, and emulator tooling for Sony BIONZ X / XR cameras.

## Hard Rules
- English-only repository content.
- Never commit proprietary Sony firmware images, NAND dumps, or decompiled output.
- Preserve hardware fidelity invariants: no silent zero/success fakes. A stand-in or fake needs an explicit, labelled option policy (default off, except ILCE-6700: default-on with an `=off` control, owner decision; see `emulators/qemu-a6700/AGENTS.md` section 10).

## Nested files
- `emulators/qemu-a6700/AGENTS.md` adds the ILCE-6700 rules for its subtree.
