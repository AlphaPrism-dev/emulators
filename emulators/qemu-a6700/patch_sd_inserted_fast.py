#!/usr/bin/env python3
"""Host-side speed patch for QEMU's SD/eMMC card model: one media check per block, not per byte (idempotent).

Why (E9490): `sd_read_data()` serves CMD18 READ_MULTIPLE_BLOCK one byte per call (it sets `length = 1`
and the bus calls it again), and every call starts with `blk_is_inserted(sd->blk)`.  In QEMU 11.1 that
is a generated coroutine wrapper: called from the vCPU thread it creates a coroutine, enters it, takes
the block-graph read lock and walks the driver chain.  A cold ILCE-6700 AP boot reads about 136 MiB
from the eMMC this way, so the wrapper runs about 1.4e8 times; the perf profile of that boot shows
about 13 % of the TCG thread's user time in the coroutine and block-graph functions of this check.

What: inside a block (`sd->data_offset != 0`) the result of the check made at the start of that block
is reused.  At `data_offset == 0` (every block start and every non-data state) the check runs as
before.  `sd_write_data()` gets the same change.

Guest-visible behaviour: none while the backing drive stays inserted for the length of one block
transfer.  The a6700 machines create the card from `-drive if=sd` at start and never eject it, and one
block transfer is a single synchronous call chain of the vCPU thread, so a monitor command cannot run
in between.  A hot-eject in the middle of a block would be noticed at the next block start instead of
at the next byte.

usage: patch_sd_inserted_fast.py <qemu-source-root>     (11.1 trees; the anchors are checked)
Every anchor must occur exactly once, otherwise the script exits non-zero and changes nothing.  The
patched file stays under QEMU's GPL-2.0-or-later; only this script is in the repository.
"""
import os
import sys

MARK = "patch_sd_inserted_fast.py"
SD_FILE = "hw/sd/sd.c"

EDITS = [
    (
        "    const uint8_t *value = buf;\n"
        "\n"
        "    if (!sd->blk || !blk_is_inserted(sd->blk)) {\n"
        "        return length;\n"
        "    }\n",
        "    const uint8_t *value = buf;\n"
        "\n"
        "    /* a6700 (patch_sd_inserted_fast.py, E9490): media check at block starts only */\n"
        "    if (!sd->blk || (sd->data_offset == 0 && !blk_is_inserted(sd->blk))) {\n"
        "        return length;\n"
        "    }\n",
    ),
    (
        "    uint8_t *value = buf;\n"
        "\n"
        "    if (!sd->blk || !blk_is_inserted(sd->blk)) {\n"
        "        memset(buf, dummy_byte, length);\n"
        "        return length;\n"
        "    }\n",
        "    uint8_t *value = buf;\n"
        "\n"
        "    /* a6700 (patch_sd_inserted_fast.py, E9490): media check at block starts only */\n"
        "    if (!sd->blk || (sd->data_offset == 0 && !blk_is_inserted(sd->blk))) {\n"
        "        memset(buf, dummy_byte, length);\n"
        "        return length;\n"
        "    }\n",
    ),
]


def patch_text(text):
    """Return the patched text; raise ValueError naming the first anchor that is not unique."""
    for old, new in EDITS:
        count = text.count(old)
        if count != 1:
            raise ValueError("anchor found %d times: %r" % (count, old[:70]))
        text = text.replace(old, new)
    return text


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_sd_inserted_fast.py <qemu-source-root>")
    path = os.path.join(sys.argv[1], SD_FILE)
    if not os.path.isfile(path):
        sys.exit("not a QEMU tree (no %s): %s" % (SD_FILE, sys.argv[1]))
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if MARK in text:
        print("patch_sd_inserted_fast: already applied")
        return
    try:
        out = patch_text(text)
    except ValueError as exc:
        sys.exit("unexpected layout, nothing patched: %s" % exc)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(out)
    print("patch_sd_inserted_fast: applied to " + sys.argv[1])


if __name__ == "__main__":
    main()
