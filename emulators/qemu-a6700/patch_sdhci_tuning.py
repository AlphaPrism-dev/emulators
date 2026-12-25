#!/usr/bin/env python3
"""a6700 eMMC HS200 tuning read: the CMD21 tuning block through the SDHCI model (idempotent, plan D).

The live eMMC (emmc-live-regs, patch_sd_emmc.py) advertises HS200, so the camera's loader tunes the bus
with CMD21 SEND_TUNING_BLOCK: Execute Tuning (Host Control 2, 0x3E bit 6), then BLKSIZE, TRNMOD and the
command. QEMU's sdhci_read_block_from_card already clears Execute Tuning and sets Sampling Clock Select on
that path, but it does not clock the tuning block out of the card (the card stays in sending-data state)
and it raises no Buffer Read Ready, so the guest waits for an interrupt that never comes.

This patch adds the bool property "a6700-tuning-read" (default false). With it true, the tuning branch
first reads the block from the card (blk_size bytes, not exposed through the buffer data port), logs once
with LOG_GUEST_ERROR when blk_size is not the block size of the host bus width (128 bytes for 8-bit, 64 for
4-bit), then clears Execute Tuning, sets Sampling Clock Select and raises Buffer Read Ready when
NORINTSTSEN enables it. Without the property the stock behaviour is unchanged. The SDHCI cannot see the
card's data size, so the expected size is taken from the host bus width (Host Control 1).

11.1 trees only: the 10.0.0 trees are frozen.

usage: patch_sdhci_tuning.py <qemu-source-root>
The patched files stay under QEMU's GPL-2.0-or-later; only this patch script is in the repository.
"""
import sys

from qemu_tree import anchor_set

NL = "\n"

HEADER_MARK = "a6700_tuning_read"
SDHCI_MARK = "a6700-tuning-read"

HEADER_EDITS = [
    (
        "    bool v4_blkcnt32;      /* opt-in: v4 32-bit block count at 0x00 */" + NL,
        "    bool v4_blkcnt32;      /* opt-in: v4 32-bit block count at 0x00 */" + NL +
        "    bool a6700_tuning_read; /* a6700: CMD21 tuning block read from the card */" + NL,
    ),
]

SDHCI_EDITS = [
    (
        "        /* Device is in tuning */" + NL +
        "        s->hostctl2 &= ~R_SDHC_HOSTCTL2_EXECUTE_TUNING_MASK;" + NL +
        "        s->hostctl2 |= R_SDHC_HOSTCTL2_SAMPLING_CLKSEL_MASK;" + NL +
        "        s->prnsts &= ~(SDHC_DAT_LINE_ACTIVE | SDHC_DOING_READ |" + NL +
        "                       SDHC_DATA_INHIBIT);" + NL +
        "        goto read_done;" + NL,
        "        /* Device is in tuning */" + NL +
        "        if (s->a6700_tuning_read) {" + NL +
        "            /* a6700: clock the tuning block in; the data port does not see it */" + NL +
        "            uint16_t tuning_size = (s->hostctl1 & SDHC_CTRL_8BITBUS) ? 128 : 64;" + NL +
        NL +
        "            if (blk_size != tuning_size) {" + NL +
        '                qemu_log_mask(LOG_GUEST_ERROR, "sdhci: tuning block of %u bytes, %u expected\\n",' + NL +
        "                              blk_size, tuning_size);" + NL +
        "            }" + NL +
        "            sdbus_read_data(&s->sdbus, s->fifo_buffer, blk_size);" + NL +
        "        }" + NL +
        "        s->hostctl2 &= ~R_SDHC_HOSTCTL2_EXECUTE_TUNING_MASK;" + NL +
        "        s->hostctl2 |= R_SDHC_HOSTCTL2_SAMPLING_CLKSEL_MASK;" + NL +
        "        s->prnsts &= ~(SDHC_DAT_LINE_ACTIVE | SDHC_DOING_READ |" + NL +
        "                       SDHC_DATA_INHIBIT);" + NL +
        "        if (s->a6700_tuning_read && (s->norintstsen & SDHC_NISEN_RBUFRDY)) {" + NL +
        "            s->norintsts |= SDHC_NIS_RBUFRDY;" + NL +
        "        }" + NL +
        "        goto read_done;" + NL,
    ),
    (
        # after patch_sdhci_v4_blkcnt.py's v4-blkcnt32 property, which this script's anchor needs
        '    DEFINE_PROP_BOOL("v4-blkcnt32", SDHCIState, v4_blkcnt32, false),' + NL,
        '    DEFINE_PROP_BOOL("v4-blkcnt32", SDHCIState, v4_blkcnt32, false),' + NL +
        '    DEFINE_PROP_BOOL("a6700-tuning-read", SDHCIState, a6700_tuning_read, false),' + NL,
    ),
]


def patch(path, edits, mark):
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if mark in text:
        print(path + " already patched")
        return
    for old, new in edits:
        if text.count(old) != 1:
            sys.exit("unexpected layout, not patched: " + old.strip())
        text = text.replace(old, new, 1)
    with open(path, "w", encoding="utf-8", newline=NL) as handle:
        handle.write(text)
    print(path + " patched")


def main():
    root = sys.argv[1].rstrip("/")
    if anchor_set(root) == "10.0":
        # 10.0.0: frozen tree, no change (its CMD21 side is not patched either, see patch_sd_emmc.py).
        print(root + " is QEMU 10.0.x: a6700-tuning-read not applied")
        return
    patch(root + "/include/hw/sd/sdhci.h", HEADER_EDITS, HEADER_MARK)
    patch(root + "/hw/sd/sdhci.c", SDHCI_EDITS, SDHCI_MARK)


if __name__ == "__main__":
    main()
