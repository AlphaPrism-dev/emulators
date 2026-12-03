#!/usr/bin/env python3
"""Opt-in SD Host Controller v4 32-bit block count register for the a6700 SD slot (idempotent).

mmc_drv.ko (the removable-SD driver, E9453) programs an ADMA2 data transfer on its non-UHS-II path
as: block size at 0x04, the block count as a 32-bit write to 0x00, the descriptor table at
0x58/0x5C and the transfer mode at 0x0C (mmc_hw_set_adma, mmc_drv.ko .text 0x281d0..0x28214).
In SD Host Controller v4 mode (Host Control 2, 0x3E bit 12, "Host Version 4 Enable") offset 0x00
is the "32-bit Block Count" register; the driver tests that bit (0x11794, 0x1185c).  QEMU 10.0.0
implements v3 only: 0x00 is the SDMA address, the 16-bit count at 0x06 stays 0, and
sdhci_do_adma ends a block-count-enabled transfer with blkcnt 0 before moving any data.

This patch adds the bool property "v4-blkcnt32" (default false).  When it is set and Host
Version 4 Enable is set, a write to 0x00 loads the block count and a read returns it; a count
above 0xFFFF (QEMU's blkcnt is 16 bits) is logged as a guest error and clamped to 0xFFFF.
QEMU keeps Host Control 2 writes only for UHS-I capable slots; under the property the driver's
Host Version 4 Enable bit (0x3E bit 12, set at mmc_drv.ko 0x141a8) and its 64-bit Addressing
bit (bit 13, set at 0x14164) are latched on their own, and ADMA2 with both bits set walks the
table as ADMA2-64 (the driver's 16-byte entries) instead of ADMA2-32.
Without the property, or with v4 disabled, the stock behaviour is unchanged.

usage: patch_sdhci_v4_blkcnt.py <qemu-source-root>
The patched files stay under QEMU's GPL-2.0-or-later; only this patch script is in the repository.
"""
import sys

NL = "\n"

ADMA64_PROP = ("    DEFINE_PROP_BOOL(\"adma64-16byte\", SDHCIState," + NL +
               "                     adma64_16byte, false)," + NL)
V4_PROP = "    DEFINE_PROP_BOOL(\"v4-blkcnt32\", SDHCIState, v4_blkcnt32, false)," + NL

HEADER_MARK = "v4_blkcnt32"
SDHCI_MARK = "v4-blkcnt32"

HEADER_EDITS = [
    (
        "    bool adma64_16byte;    /* Sony CXD90057: 16-byte ADMA2-64 stride */" + NL,
        "    bool adma64_16byte;    /* Sony CXD90057: 16-byte ADMA2-64 stride */" + NL +
        "    bool v4_blkcnt32;      /* opt-in: v4 32-bit block count at 0x00 */" + NL,
    ),
]

SDHCI_EDITS = [
    (
        "    case SDHC_SYSAD:" + NL +
        "        ret = s->sdmasysad;" + NL +
        "        break;" + NL,
        "    case SDHC_SYSAD:" + NL +
        "        if (s->v4_blkcnt32 && (s->hostctl2 & (1 << 12))) {" + NL +
        "            ret = s->blkcnt;" + NL +
        "            break;" + NL +
        "        }" + NL +
        "        ret = s->sdmasysad;" + NL +
        "        break;" + NL,
    ),
    (
        "    case SDHC_SYSAD:" + NL +
        "        if (!TRANSFERRING_DATA(s->prnsts)) {" + NL +
        "            s->sdmasysad = (s->sdmasysad & mask) | value;" + NL,
        "    case SDHC_SYSAD:" + NL +
        "        if (s->v4_blkcnt32 && (s->hostctl2 & (1 << 12))) {" + NL +
        "            /* SD Host Controller v4: 32-bit Block Count register */" + NL +
        "            if (!TRANSFERRING_DATA(s->prnsts)) {" + NL +
        "                uint32_t cnt = s->blkcnt;" + NL +
        NL +
        "                MASKED_WRITE(cnt, mask, value);" + NL +
        "                if (cnt > 0xFFFF) {" + NL +
        "                    qemu_log_mask(LOG_GUEST_ERROR, \"sdhci: v4 block count \"" + NL +
        "                                  \"0x%x above 0xffff clamped\\n\", cnt);" + NL +
        "                    cnt = 0xFFFF;" + NL +
        "                }" + NL +
        "                s->blkcnt = cnt;" + NL +
        "            }" + NL +
        "            break;" + NL +
        "        }" + NL +
        "        if (!TRANSFERRING_DATA(s->prnsts)) {" + NL +
        "            s->sdmasysad = (s->sdmasysad & mask) | value;" + NL,
    ),
    (
        # after patch_sd_emmc.py's wp-inverted + adma64-16byte block, which that script's
        # idempotence check needs contiguous
        ADMA64_PROP,
        ADMA64_PROP + V4_PROP,
    ),
]

# Second step: QEMU stores Host Control 2 writes only when the slot is UHS-I capable, so the
# driver's "Host Version 4 Enable" (read-modify-write of 0x3E | 0x1000, mmc_drv.ko 0x141a8)
# was dropped.  Under the property, bit 12 alone is latched.
LATCH_MARK = "v4 enable latch"

LATCH_EDITS = [
    (
        "        MASKED_WRITE(s->acmd12errsts, mask, value & UINT16_MAX);" + NL,
        "        MASKED_WRITE(s->acmd12errsts, mask, value & UINT16_MAX);" + NL +
        "        if (s->v4_blkcnt32 && s->uhs_mode < UHS_I) {" + NL +
        "            /* v4 enable latch: only Host Control 2 bit 12 */" + NL +
        "            uint16_t h = s->hostctl2;" + NL +
        NL +
        "            MASKED_WRITE(h, mask >> 16, value >> 16);" + NL +
        "            s->hostctl2 = (s->hostctl2 & ~(1 << 12)) | (h & (1 << 12));" + NL +
        "        }" + NL,
    ),
]


# Third step: in v4 mode the driver selects ADMA2 in Host Control 1 and 64-bit addressing with
# Host Control 2 bit 13 (read-modify-write 0x3E | 0x2000, mmc_drv.ko 0x14164); its descriptor
# table then has 16-byte entries.  QEMU decodes the DMA type from Host Control 1 alone and so
# walked the table with the ADMA2-32 stride (8).  Under the property, bit 13 is latched with
# bit 12 and ADMA2-32 with v4 + 64-bit addressing is treated as ADMA2-64.
ADMA64_MARK = "sdhci_v4_dma_type"

ADMA64_EDITS = [
    (
        "            s->hostctl2 = (s->hostctl2 & ~(1 << 12)) | (h & (1 << 12));" + NL,
        "            s->hostctl2 = (s->hostctl2 & ~0x3000) | (h & 0x3000);" + NL,
        1,
    ),
    (
        "static void get_adma_description(SDHCIState *s, ADMADescr *dscr)" + NL,
        "/* DMA type; v4 mode with 64-bit addressing (Host Control 2 bits 12, 13) turns ADMA2 into" + NL +
        " * ADMA2-64 (opt-in v4-blkcnt32, sony-a6700 SD slot). */" + NL +
        "static unsigned sdhci_v4_dma_type(SDHCIState *s)" + NL +
        "{" + NL +
        "    unsigned type = SDHC_DMA_TYPE(s->hostctl1);" + NL +
        NL +
        "    if (s->v4_blkcnt32 && type == SDHC_CTRL_ADMA2_32 &&" + NL +
        "        (s->hostctl2 & 0x3000) == 0x3000) {" + NL +
        "        type = SDHC_CTRL_ADMA2_64;" + NL +
        "    }" + NL +
        "    return type;" + NL +
        "}" + NL +
        NL +
        "static void get_adma_description(SDHCIState *s, ADMADescr *dscr)" + NL,
        1,
    ),
    (
        "switch (SDHC_DMA_TYPE(s->hostctl1)) {" + NL,
        "switch (sdhci_v4_dma_type(s)) {" + NL,
        2,
    ),
]


def patch(path, edits, mark):
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if mark in text:
        print(path + " already patched")
        return
    for edit in edits:
        old, new = edit[0], edit[1]
        count = edit[2] if len(edit) > 2 else 1
        if text.count(old) != count:
            sys.exit("unexpected layout, not patched: " + old.strip())
        text = text.replace(old, new)
    with open(path, "w", encoding="utf-8", newline=NL) as handle:
        handle.write(text)
    print(path + " patched")


def fix_prop_order(path):
    """Trees patched by the first version put V4_PROP before ADMA64_PROP, which made
    patch_sd_emmc.py add ADMA64_PROP a second time; restore the order ADMA64_PROP, V4_PROP."""
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    fixed = text.replace(ADMA64_PROP + V4_PROP + ADMA64_PROP, ADMA64_PROP + V4_PROP)
    fixed = fixed.replace(V4_PROP + ADMA64_PROP, ADMA64_PROP + V4_PROP)
    if fixed != text:
        with open(path, "w", encoding="utf-8", newline=NL) as handle:
            handle.write(fixed)
        print(path + " property order fixed")


def main():
    root = sys.argv[1].rstrip("/")
    fix_prop_order(root + "/hw/sd/sdhci.c")
    patch(root + "/include/hw/sd/sdhci.h", HEADER_EDITS, HEADER_MARK)
    patch(root + "/hw/sd/sdhci.c", SDHCI_EDITS, SDHCI_MARK)
    patch(root + "/hw/sd/sdhci.c", LATCH_EDITS, LATCH_MARK)
    patch(root + "/hw/sd/sdhci.c", ADMA64_EDITS, ADMA64_MARK)


if __name__ == "__main__":
    main()
