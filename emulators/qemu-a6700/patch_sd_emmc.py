#!/usr/bin/env python3
"""Small compatibility patches to QEMU 10.0.0's eMMC/SDHCI model (idempotent).

1. "ext-csd-rev" property on the eMMC card: the camera's emmc.ko accepts EXT_CSD revisions
   5..8 only, QEMU hard-codes 3 (default 0 keeps QEMU's value).
2. CMD1 of the camera driver sends the voltage window 0x80 with the sector-addressing bit,
   which QEMU's eMMC model rejects.
3. SDHCI command issue should need only the SD clock enable bit.
Items 2 and 3 were found independently in this repository's a6400 QEMU patch
(emulators/qemu-a6400/patches); they are re-implemented here against 10.0.0, not copied.
QEMU 11.1.x (E9430) uses per-version anchors selected by the tree's VERSION file (qemu_tree.py).

usage: patch_sd_emmc.py <qemu-source-root>
The patched files stay under QEMU's GPL-2.0-or-later; only this patch script is in the repository.
"""
import sys

from qemu_tree import anchor_set

NL = "\n"


def patch(path, edits):
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    changed = False
    for old, new in edits:
        if new in text:
            continue
        if text.count(old) != 1:
            sys.exit("unexpected layout, not patched: " + old.strip())
        text = text.replace(old, new, 1)
        changed = True
    if changed:
        with open(path, "w", encoding="utf-8", newline=NL) as handle:
            handle.write(text)
        print(path + " patched")
    else:
        print(path + " already patched")


def insert_once(path, anchor, line):
    """Insert ``line`` after ``anchor`` unless that exact line is already in the file (idempotent even
    after later patches move the anchor's neighbours)."""
    with open(path, encoding="utf-8") as handle:
        text = handle.read()
    if line in text:
        print(path + " already patched")
        return
    if text.count(anchor) != 1:
        sys.exit("unexpected layout, not patched: " + anchor.strip())
    with open(path, "w", encoding="utf-8", newline=NL) as handle:
        handle.write(text.replace(anchor, anchor + line, 1))
    print(path + " patched")


def real_geometry_edits():
    """Plan C (C.1): the live Samsung KLM4G1FETE geometry behind the sd property a6700-real-geometry.

    With the property false (default) every changed statement behaves as before. With it true, and only
    for eMMC: the user area need not be a power of two (a multiple of 512 is required), CSD is the live
    register, OCR CARD_CAPACITY is set at power-up, and EXT_CSD DEVICE_TYPE and SEC_FEATURE
    take the live values. The rpmb subsection is renamed (it shared a name with the ext-csd modes one).
    CID is synthetic [A]: manufacturer, device type, OEM, product name and revision as the part reports
    them, serial number and date made up; CRC7 computed like QEMU's own.
    """
    live_csd = ("0xd0, 0x27, 0x01, 0x32, 0x0f, 0x59, 0x03, 0xff, "
                "0xf6, 0xdb, 0xff, 0xef, 0x8e, 0x40, 0x40")
    live_cid = ("0x15, 0x01, 0x00, 0x34, 0x46, 0x54, 0x45, 0x34, "
                "0x52, 0x01, 0x12, 0x34, 0x56, 0x78, 0x17")
    return (
        ("    sd->ext_csd[EXT_CSD_PARTITION_SUPPORT] = 0b111;" + NL,
         "    sd->ext_csd[EXT_CSD_PARTITION_SUPPORT] = 0b111;" + NL +
         "    if (sd->a6700_real_geometry) {" + NL +
         "        sd->ext_csd[EXT_CSD_CARD_TYPE] = 0x57;   /* DEVICE_TYPE, live value [O] */" + NL +
         "        sd->ext_csd[231] = 0x55;                 /* SEC_FEATURE_SUPPORT, live value [O] */" + NL +
         "    }" + NL),
        ("    sd->csd[15] = (sd_crc7(sd->csd, 15) << 1) | 1;" + NL +
         "    emmc_set_ext_csd(sd, size);" + NL,
         "    sd->csd[15] = (sd_crc7(sd->csd, 15) << 1) | 1;" + NL +
         "    if (sd->a6700_real_geometry) {" + NL +
         "        /* live CSD registers of the camera's eMMC [O], verbatim; CRC recomputed */" + NL +
         "        static const uint8_t live_csd[15] = { " + live_csd + " };" + NL +
         "        memcpy(sd->csd, live_csd, sizeof(live_csd));" + NL +
         "        sd->csd[15] = (sd_crc7(sd->csd, 15) << 1) | 1;" + NL +
         "    }" + NL +
         "    emmc_set_ext_csd(sd, size);" + NL),
        ("    sd->cid[14] = (MDT_MON << 4) | (MDT_YR - 1997); /* Manufacture date (MDT) */" + NL +
         "    sd->cid[15] = (sd_crc7(sd->cid, 15) << 1) | 1;" + NL,
         "    sd->cid[14] = (MDT_MON << 4) | (MDT_YR - 1997); /* Manufacture date (MDT) */" + NL +
         "    if (sd->a6700_real_geometry) {" + NL +
         "        /* synthetic CID [A]: real part identity, made-up serial number and date */" + NL +
         "        static const uint8_t live_cid[15] = { " + live_cid + " };" + NL +
         "        memcpy(sd->cid, live_cid, sizeof(live_cid));" + NL +
         "    }" + NL +
         "    sd->cid[15] = (sd_crc7(sd->cid, 15) << 1) | 1;" + NL),
        ("    if (sd->size > SDSC_MAX_CAPACITY) {" + NL +
         "        sd->ocr = FIELD_DP32(sd->ocr, OCR, CARD_CAPACITY, 1);" + NL +
         "    }" + NL + "}" + NL,
         "    if (sd->size > SDSC_MAX_CAPACITY || (sd_is_emmc(sd) && sd->a6700_real_geometry)) {" + NL +
         "        sd->ocr = FIELD_DP32(sd->ocr, OCR, CARD_CAPACITY, 1);" + NL +
         "    }" + NL + "}" + NL),
        ("            } else if (blk_size > 0 && !is_power_of_2(blk_size)) {" + NL,
         "            } else if (blk_size > 0 && sd_is_emmc(sd) && sd->a6700_real_geometry &&" + NL +
         "                       !QEMU_IS_ALIGNED(blk_size, 1 << HWBLOCK_SHIFT)) {" + NL +
         '                error_setg(errp, "a6700-real-geometry: eMMC user area of %" PRId64 " bytes is not "' + NL +
         '                           "a multiple of 512", blk_size);' + NL +
         "                return;" + NL +
         "            } else if (blk_size > 0 && !is_power_of_2(blk_size) &&" + NL +
         "                       !(sd_is_emmc(sd) && sd->a6700_real_geometry)) {" + NL),
        ('    .name = "sd-card/ext_csd_modes-state",' + NL +
         "    .version_id = 1," + NL +
         "    .minimum_version_id = 1," + NL +
         "    .needed = vmstate_needed_for_rpmb," + NL,
         '    .name = "sd-card/rpmb-state",' + NL +
         "    .version_id = 1," + NL +
         "    .minimum_version_id = 1," + NL +
         "    .needed = vmstate_needed_for_rpmb," + NL),
    )


def main():
    root = sys.argv[1].rstrip("/")
    version = anchor_set(root)
    if version == "10.0":
        # 10.0.0: EXT_CSD revision 3; CMD1/ACMD41 voltage check at function level.
        rev_default = "3"
        indent = "    "
    else:
        # 11.1.x: upstream raised the EXT_CSD revision to 5 and moved the voltage check into
        # the non-SPI else branch (one level deeper). ext-csd-rev=0 keeps the upstream value.
        rev_default = "5"
        indent = "        "
    patch(root + "/hw/sd/sd.c", (
        ("    uint8_t boot_config;" + NL,
         "    uint8_t boot_config;" + NL + "    uint8_t ext_csd_rev;" + NL),
        ("sd->ext_csd[EXT_CSD_REV] = %s;" % rev_default,
         "sd->ext_csd[EXT_CSD_REV] = sd->ext_csd_rev ? sd->ext_csd_rev : %s;" % rev_default),
        ('    DEFINE_PROP_UINT8("boot-config", SDState, boot_config, 0x0),' + NL,
         '    DEFINE_PROP_UINT8("boot-config", SDState, boot_config, 0x0),' + NL +
         '    DEFINE_PROP_UINT8("ext-csd-rev", SDState, ext_csd_rev, 0),' + NL),
        (indent + "if (FIELD_EX32(sd->ocr & req.arg, OCR, VDD_VOLTAGE_WINDOW)) {" + NL,
         indent + "if (sd_is_emmc(sd) && FIELD_EX32(req.arg, OCR, CARD_CAPACITY)) {" + NL +
         indent + "    sd->ocr = FIELD_DP32(sd->ocr, OCR, CARD_CAPACITY, 1);" + NL +
         indent + "}" + NL + NL +
         indent + "if (FIELD_EX32(sd->ocr & req.arg, OCR, VDD_VOLTAGE_WINDOW) ||" + NL +
         indent + "    (sd_is_emmc(sd) && (req.arg & 0x80))) {" + NL),
    ))
    patch(root + "/hw/sd/sdhci.c", (
        ("    if (!SDHC_CLOCK_IS_ON(s->clkcon) ||" + NL,
         "    if (!(s->clkcon & SDHC_CLOCK_SDCLK_EN) ||" + NL),
        # The Sony driver writes ADMA2-64 entries at a 16-byte stride (12-byte
        # descriptor + 4 bytes padding); QEMU's stock 12-byte stride reads the
        # padding as the next descriptor's attribute byte (E9202 4e).
        ("        dscr->incr = 12;" + NL,
         "        dscr->incr = s->adma64_16byte ? 16 : 12;" + NL),
        ('    DEFINE_PROP_BOOL("wp-inverted", SDHCIState,' + NL +
         "                     wp_inverted, false)," + NL,
         '    DEFINE_PROP_BOOL("wp-inverted", SDHCIState,' + NL +
         "                     wp_inverted, false)," + NL +
         '    DEFINE_PROP_BOOL("adma64-16byte", SDHCIState,' + NL +
         "                     adma64_16byte, false)," + NL),
    ))
    if version != "10.0":
        # Plan C (a6700-real-geometry, 11.1 anchors only; the frozen 10.0 trees keep their text).
        patch(root + "/hw/sd/sd.c", real_geometry_edits())
        insert_once(root + "/hw/sd/sd.c", "    uint8_t ext_csd_rev;" + NL,
                    "    bool a6700_real_geometry;   /* a6700-real-geometry: live Samsung eMMC CID/CSD/EXT_CSD (plan C) */" + NL)
        insert_once(root + "/hw/sd/sd.c", '    DEFINE_PROP_UINT8("ext-csd-rev", SDState, ext_csd_rev, 0),' + NL,
                    '    DEFINE_PROP_BOOL("a6700-real-geometry", SDState, a6700_real_geometry, false),' + NL)
    # 11.1.x removed SDHCIState.vendor; the field goes after uhs_mode there.
    field_anchor = ("    uint8_t vendor;        /* For vendor specific functionality */" + NL
                    if version == "10.0" else "    uint8_t uhs_mode;" + NL)
    patch(root + "/include/hw/sd/sdhci.h", (
        (field_anchor,
         field_anchor +
         "    bool adma64_16byte;    /* Sony CXD90057: 16-byte ADMA2-64 stride */" + NL),
    ))


if __name__ == "__main__":
    main()
