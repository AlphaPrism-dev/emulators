#!/usr/bin/env python3
"""Research aid: log every register access of QEMU 10.0.0's pl330 model (idempotent).

The camera's dma330.ko programs the DMA controller; to model it we need the exact register
sequence (E9202 section 4d). The log goes to the -d unimp log as "pl330-reg: ...".

usage: patch_pl330_log.py <qemu-source-root>
The patched file stays under QEMU's GPL-2.0-or-later; only this patch script is in the repository.
"""
import sys

MARK = "pl330-reg:"
EDITS = [
    (
        "    trace_pl330_iomem_write((unsigned)offset, (unsigned)value);",
        "    trace_pl330_iomem_write((unsigned)offset, (unsigned)value);\n"
        '    qemu_log_mask(LOG_UNIMP, "pl330-reg: write +0x%x <- 0x%x\\n", (unsigned)offset,\n'
        "                  (unsigned)value);",
    ),
    (
        "    trace_pl330_iomem_read((uint32_t)offset, ret);",
        "    trace_pl330_iomem_read((uint32_t)offset, ret);\n"
        "    if (offset < 0xFE0 && !(offset == 0x28 && ret == 0)) {\n"
        '        qemu_log_mask(LOG_UNIMP, "pl330-reg: read  +0x%x -> 0x%x\\n", (unsigned)offset,\n'
        "                      (unsigned)ret);\n"
        "    }",
    ),
    (
        "    trace_pl330_fault(ch, flags);",
        "    trace_pl330_fault(ch, flags);\n"
        '    qemu_log_mask(LOG_UNIMP, "pl330-reg: FAULT flags 0x%x pc 0x%x\\n", (unsigned)flags,\n'
        "                  (unsigned)ch->pc);",
    ),
    (
        "    insn->exec(ch, buf[0], &buf[1], insn->size - 1);",
        '    qemu_log_mask(LOG_UNIMP, "pl330-reg: exec pc 0x%x op 0x%02x\\n", (unsigned)ch->pc,\n'
        "                  (unsigned)buf[0]);\n"
        "    insn->exec(ch, buf[0], &buf[1], insn->size - 1);",
    ),
]


# Second step (E9441, own marker so already patched trees get it too): the argument bytes of
# every DMAMOV (0xbc: register id + 32-bit value, i.e. SAR/DAR/CCR) and DMALP (0x20/0x22:
# loop count) as a separate line, so a DMA330 program's CCR words are visible in the log.
MARK2 = "pl330-args:"
EDITS2 = [
    (
        "    insn->exec(ch, buf[0], &buf[1], insn->size - 1);",
        "    if ((buf[0] & 0xfd) == 0x20 || buf[0] == 0xbc) {\n"
        '        qemu_log_mask(LOG_UNIMP, "pl330-args: pc 0x%x op 0x%02x size %d args'
        ' %02x %02x %02x %02x %02x\\n",\n'
        "                      (unsigned)ch->pc, (unsigned)buf[0], insn->size, buf[1], buf[2],\n"
        "                      buf[3], buf[4], buf[5]);\n"
        "    }\n"
        "    insn->exec(ch, buf[0], &buf[1], insn->size - 1);",
    ),
]


def main():
    path = sys.argv[1] + "/hw/dma/pl330.c"
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if MARK in text and MARK2 in text:
        print(path + " already patched")
        return
    edits = ([] if MARK in text else EDITS) + ([] if MARK2 in text else EDITS2)
    for old, new in edits:
        if text.count(old) != 1:
            sys.exit("unexpected layout, not patched: " + old.strip())
        text = text.replace(old, new, 1)
    with open(path, "w", encoding="utf-8", newline="\n") as handle:
        handle.write(text)
    print(path + " patched")


if __name__ == "__main__":
    main()
