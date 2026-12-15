#!/usr/bin/env python3
"""Opt-in eMMC boot operation and Sleep-state fixes for QEMU 11.1's SD/eMMC card and SDHCI (idempotent).

Two items, each behind its own property (default off, so a build with this patch behaves exactly like
one without it until the sony-a6700 machine sets a property):

1. eMMC boot operation (card property "a6700-boot-op", SDHCI property "a6700-boot-op"; set only by
   sony-a6700 emmc-boot-op=on, E6700010). [O A7IV Mira ROM static decode, 0xFFFF1DEC..0xFFFF2238]
   the ROM's cold path sets SDHCI +0x2A bits 6:5 (bit 7 too when it wants a boot ACK), programs SDMA
   address, BLKSIZE 0x7200, BLKCNT, TRNMOD 0x33, then sends CMD0 with argument 0xFFFFFFFA and no
   data-present flag, and waits for NORMAL_INT_STATUS bit 14 per chunk; the next chunk is started by
   setting CLKCON bit 2 (SD clock enable) again; the operation ends with +0x2A bits 6:5 cleared and
   CMD0 argument 0. [W JESD84-B51 6.3.3 alternative boot operation] the card sends the boot area
   that PARTITION_CONFIG[5:3] enables, from its first byte, until CMD0 ends the operation.
   Card: CMD0 0xFFFFFFFA in idle state starts streaming that area (1 = boot partition 1, 2 = boot
   partition 2, 7 = user area). Host: such a CMD0 with +0x2A bit 6 set starts the programmed DMA read
   without a data-present command; at block count 0 it sets NORMAL_INT_STATUS bit 14 (when its status
   enable bit is set) and pauses the stream; a CLKCON write with bit 2 (SD clock enable) set continues
   it into the newly programmed SDMA address and block count [I: the ROM's resume write
   0xFFFF2114..0xFFFF211C; whether the controller clears bit 2 at the pause is [U], not modelled].
2. Sleep state (card property "a6700-sleep-fix"; set only by sony-a6700 emmc-rom-sleep=on or
   emmc-boot-op=on). Stock 11.1.4 refuses every command but CMD0 in Sleep ("Card is sleeping"), so
   CMD5 awake cannot leave it, and sd_mode() asserts for the Sleep and Bus-Test states (run b4-rom3,
   E6700004). With the property CMD5 is accepted in Sleep and both states are data transfer mode
   [W JESD84-B51 card state diagram: slp and btst are data transfer mode states].

usage: patch_sd_boot_op.py <qemu-source-root>   (11.1 trees, after patch_sd_emmc.py)
Every anchor must occur exactly once, otherwise the script exits non-zero and writes nothing.
The patched files stay under QEMU's GPL-2.0-or-later; only this script is in the repository.
"""
import os
import sys

MARK = "patch_sd_boot_op.py"

SD_EDITS = [
    (
        "    uint8_t boot_config;\n"
        "    uint8_t ext_csd_rev;\n",
        "    uint8_t boot_config;\n"
        "    uint8_t ext_csd_rev;\n"
        "    /* a6700 (patch_sd_boot_op.py, E6700010): opt-in boot operation and Sleep fixes */\n"
        "    bool a6700_boot_op;\n"
        "    bool a6700_sleep_fix;\n"
        "    bool a6700_boot_active;\n"
        "    uint64_t a6700_boot_pos;\n"
        "    uint64_t a6700_boot_end;\n",
    ),
    (
        "    case sd_programming_state:\n"
        "    case sd_disconnect_state:\n"
        "        return sd_data_transfer_mode;\n"
        "    default:\n"
        "        g_assert_not_reached();\n",
        "    case sd_programming_state:\n"
        "    case sd_disconnect_state:\n"
        "        return sd_data_transfer_mode;\n"
        "    case sd_bus_test_state:\n"
        "    case sd_sleep_state:\n"
        "        /* a6700 (patch_sd_boot_op.py): eMMC data transfer mode states, opt-in */\n"
        "        if (sd->a6700_sleep_fix) {\n"
        "            return sd_data_transfer_mode;\n"
        "        }\n"
        "        g_assert_not_reached();\n"
        "    default:\n"
        "        g_assert_not_reached();\n",
    ),
    (
        "    sd->state = sd_idle_state;\n"
        "\n"
        "    /* card registers */\n",
        "    sd->state = sd_idle_state;\n"
        "    sd->a6700_boot_active = false;   /* a6700 (patch_sd_boot_op.py) */\n"
        "\n"
        "    /* card registers */\n",
    ),
    (
        "/* CMD0 */\n"
        "static sd_rsp_type_t sd_cmd_GO_IDLE_STATE(SDState *sd, SDRequest req)\n"
        "{\n",
        "/*\n"
        " * a6700 (patch_sd_boot_op.py, E6700010): eMMC boot operation. CMD0 0xFFFFFFFA streams the\n"
        " * boot area enabled by PARTITION_CONFIG[5:3] from its first byte until the next CMD0.\n"
        " */\n"
        "static void a6700_emmc_boot_start(SDState *sd)\n"
        "{\n"
        "    unsigned part = (sd->ext_csd[EXT_CSD_PART_CONFIG] >> 3) & 7;\n"
        "    uint64_t base;\n"
        "\n"
        "    switch (part) {\n"
        "    case 1:\n"
        "        base = 0;\n"
        "        sd->a6700_boot_end = sd->boot_part_size;\n"
        "        break;\n"
        "    case 2:\n"
        "        base = sd->boot_part_size;\n"
        "        sd->a6700_boot_end = sd->boot_part_size * 2;\n"
        "        break;\n"
        "    case 7:\n"
        "        base = sd->boot_part_size * 2 + sd->rpmb_part_size;\n"
        "        sd->a6700_boot_end = base + sd->size;\n"
        "        break;\n"
        "    default:\n"
        "        qemu_log_mask(LOG_GUEST_ERROR, \"SD: boot operation with BOOT_PARTITION_ENABLE %u:\"\n"
        "                      \" no boot data\\n\", part);\n"
        "        return;\n"
        "    }\n"
        "    if (sd->a6700_boot_end <= base) {\n"
        "        qemu_log_mask(LOG_GUEST_ERROR, \"SD: boot operation: boot area %u is empty\\n\", part);\n"
        "        return;\n"
        "    }\n"
        "    sd->a6700_boot_pos = base;\n"
        "    sd->a6700_boot_active = true;\n"
        "    sd->data_offset = 0;\n"
        "    sd->state = sd_sendingdata_state;\n"
        "    qemu_log_mask(LOG_UNIMP, \"SD: boot operation: streaming boot area %u, drive bytes \"\n"
        "                  \"0x%\" PRIx64 \"..0x%\" PRIx64 \"\\n\", part, base, sd->a6700_boot_end);\n"
        "}\n"
        "\n"
        "/* CMD0 */\n"
        "static sd_rsp_type_t sd_cmd_GO_IDLE_STATE(SDState *sd, SDRequest req)\n"
        "{\n",
    ),
    (
        "    if (sd->state != sd_inactive_state) {\n"
        "        sd->state = sd_idle_state;\n"
        "        sd_reset(DEVICE(sd));\n"
        "    }\n"
        "\n"
        "    return sd_is_spi(sd) ? sd_r1 : sd_r0;\n",
        "    if (sd->state != sd_inactive_state) {\n"
        "        sd->state = sd_idle_state;\n"
        "        sd_reset(DEVICE(sd));\n"
        "    }\n"
        "    if (sd->a6700_boot_op && sd_is_emmc(sd) && req.arg == 0xFFFFFFFAu &&\n"
        "        sd->state == sd_idle_state) {\n"
        "        a6700_emmc_boot_start(sd);   /* a6700 (patch_sd_boot_op.py) */\n"
        "    }\n"
        "\n"
        "    return sd_is_spi(sd) ? sd_r1 : sd_r0;\n",
    ),
    (
        "    if (sd->state == sd_sleep_state && req->cmd) {\n",
        "    if (sd->state == sd_sleep_state && req->cmd &&\n"
        "        !(sd->a6700_sleep_fix && req->cmd == 5)) {   /* a6700: CMD5 awake */\n",
    ),
    (
        "    blk_len = sd_blk_len(sd);\n"
        "\n"
        "    trace_sdcard_read_data(",
        "    if (sd->a6700_boot_active) {\n"
        "        /* a6700 (patch_sd_boot_op.py): boot operation stream, one byte per call */\n"
        "        if (sd->a6700_boot_pos >= sd->a6700_boot_end) {\n"
        "            qemu_log_mask(LOG_GUEST_ERROR, \"SD: boot operation read past the boot area\\n\");\n"
        "            *value = dummy_byte;\n"
        "            return 1;\n"
        "        }\n"
        "        if (sd->data_offset == 0) {\n"
        "            trace_sdcard_read_block(sd->a6700_boot_pos, 512);\n"
        "            if (blk_pread(sd->blk, sd->a6700_boot_pos, 512, sd->data, 0) < 0) {\n"
        "                fprintf(stderr, \"sd_read_data: boot operation read error on host side\\n\");\n"
        "            }\n"
        "        }\n"
        "        *value = sd->data[sd->data_offset++];\n"
        "        if (sd->data_offset >= 512) {\n"
        "            sd->a6700_boot_pos += 512;\n"
        "            sd->data_offset = 0;\n"
        "        }\n"
        "        return 1;\n"
        "    }\n"
        "\n"
        "    blk_len = sd_blk_len(sd);\n"
        "\n"
        "    trace_sdcard_read_data(",
    ),
    (
        '    DEFINE_PROP_UINT8("ext-csd-rev", SDState, ext_csd_rev, 0),\n',
        '    DEFINE_PROP_UINT8("ext-csd-rev", SDState, ext_csd_rev, 0),\n'
        '    DEFINE_PROP_BOOL("a6700-boot-op", SDState, a6700_boot_op, false),\n'
        '    DEFINE_PROP_BOOL("a6700-sleep-fix", SDState, a6700_sleep_fix, false),\n',
    ),
]

SDHCI_H_EDITS = [
    (
        "    bool adma64_16byte;    /* Sony CXD90057: 16-byte ADMA2-64 stride */\n",
        "    bool adma64_16byte;    /* Sony CXD90057: 16-byte ADMA2-64 stride */\n"
        "    /* a6700 (patch_sd_boot_op.py, E6700010): opt-in eMMC boot operation */\n"
        "    bool a6700_boot_op;\n"
        "    bool a6700_boot_active;\n"
        "    bool a6700_boot_paused;\n"
        "    uint8_t a6700_bootctl;     /* +0x2A bits 7:5 as written */\n",
    ),
]

SDHCI_EDITS = [
    (
        "    s->stopped_state = sdhc_not_stopped;\n"
        "    s->dma_ready_deadline_ns = 0;\n"
        "    s->pending_insert_state = false;\n",
        "    s->stopped_state = sdhc_not_stopped;\n"
        "    s->dma_ready_deadline_ns = 0;\n"
        "    s->pending_insert_state = false;\n"
        "    s->a6700_boot_active = false;   /* a6700 (patch_sd_boot_op.py) */\n"
        "    s->a6700_boot_paused = false;\n"
        "    s->a6700_bootctl = 0;\n",
    ),
    (
        "        s->data_count = 0;\n"
        "        sdhci_data_transfer(s);\n"
        "    }\n"
        "}\n"
        "\n"
        "static void sdhci_end_transfer(SDHCIState *s)\n",
        "        s->data_count = 0;\n"
        "        sdhci_data_transfer(s);\n"
        "    }\n"
        "    /* a6700 (patch_sd_boot_op.py, E6700010): boot data follows CMD0 0xFFFFFFFA */\n"
        "    if (s->a6700_boot_op && request.cmd == 0 && request.arg == 0xFFFFFFFAu &&\n"
        "        (s->a6700_bootctl & 0x40) && (s->blksize & BLOCK_SIZE_MASK) &&\n"
        "        (s->trnmod & SDHC_TRNS_DMA) && (s->trnmod & SDHC_TRNS_READ)) {\n"
        "        s->a6700_boot_active = true;\n"
        "        s->a6700_boot_paused = false;\n"
        "        s->data_count = 0;\n"
        "        sdhci_data_transfer(s);\n"
        "    }\n"
        "}\n"
        "\n"
        "static void sdhci_end_transfer(SDHCIState *s)\n",
    ),
    (
        "    if (s->norintstsen & SDHC_NISEN_TRSCMP) {\n"
        "        s->norintsts |= SDHC_NIS_TRSCMP;\n"
        "    }\n"
        "\n"
        "    sdhci_update_irq(s);\n"
        "}\n"
        "\n"
        "/*\n"
        " * Programmed i/o data transfer\n",
        "    if (s->norintstsen & SDHC_NISEN_TRSCMP) {\n"
        "        s->norintsts |= SDHC_NIS_TRSCMP;\n"
        "    }\n"
        "    if (s->a6700_boot_active) {\n"
        "        /* a6700 (patch_sd_boot_op.py): boot chunk done, status bit 14, stream paused */\n"
        "        if (s->norintstsen & 0x4000) {\n"
        "            s->norintsts |= 0x4000;\n"
        "        }\n"
        "        s->a6700_boot_paused = true;\n"
        "    }\n"
        "\n"
        "    sdhci_update_irq(s);\n"
        "}\n"
        "\n"
        "/*\n"
        " * Programmed i/o data transfer\n",
    ),
    (
        "        ret = s->hostctl1 | (s->pwrcon << 8) | (s->blkgap << 16) |\n"
        "              (s->wakcon << 24);\n",
        "        ret = s->hostctl1 | (s->pwrcon << 8) | (s->blkgap << 16) |\n"
        "              ((uint32_t)s->a6700_bootctl << 16) | (s->wakcon << 24);\n",
    ),
    (
        "        if (!(mask & 0xFF0000)) {\n"
        "            sdhci_blkgap_write(s, value >> 16);\n"
        "        }\n",
        "        if (!(mask & 0xFF0000)) {\n"
        "            sdhci_blkgap_write(s, value >> 16);\n"
        "            if (s->a6700_boot_op) {\n"
        "                /* a6700 (patch_sd_boot_op.py): +0x2A bits 7:5, boot control */\n"
        "                s->a6700_bootctl = (value >> 16) & 0xE0;\n"
        "                if (!(s->a6700_bootctl & 0x40)) {\n"
        "                    s->a6700_boot_active = false;\n"
        "                    s->a6700_boot_paused = false;\n"
        "                }\n"
        "            }\n"
        "        }\n",
    ),
    (
        "        if (s->clkcon & SDHC_CLOCK_INT_EN) {\n"
        "            s->clkcon |= SDHC_CLOCK_INT_STABLE;\n"
        "        } else {\n"
        "            s->clkcon &= ~SDHC_CLOCK_INT_STABLE;\n"
        "        }\n"
        "        break;\n",
        "        if (s->clkcon & SDHC_CLOCK_INT_EN) {\n"
        "            s->clkcon |= SDHC_CLOCK_INT_STABLE;\n"
        "        } else {\n"
        "            s->clkcon &= ~SDHC_CLOCK_INT_STABLE;\n"
        "        }\n"
        "        if (s->a6700_boot_active && s->a6700_boot_paused && !(mask & 0xFF) &&\n"
        "            (s->clkcon & SDHC_CLOCK_SDCLK_EN)) {\n"
        "            /* a6700 (patch_sd_boot_op.py): CLKCON write with SD clock enable resumes */\n"
        "            s->a6700_boot_paused = false;\n"
        "            s->data_count = 0;\n"
        "            sdhci_data_transfer(s);\n"
        "        }\n"
        "        break;\n",
    ),
    (
        "                     adma64_16byte, false),\n",
        "                     adma64_16byte, false),\n"
        '    DEFINE_PROP_BOOL("a6700-boot-op", SDHCIState, a6700_boot_op, false),\n',
    ),
]

FILES = (
    ("hw/sd/sd.c", SD_EDITS),
    ("include/hw/sd/sdhci.h", SDHCI_H_EDITS),
    ("hw/sd/sdhci.c", SDHCI_EDITS),
)


def patch_text(text, edits):
    """Return the patched text; raise ValueError naming the first anchor that is not unique."""
    for old, new in edits:
        count = text.count(old)
        if count != 1:
            raise ValueError("anchor found %d times: %r" % (count, old[:70]))
        text = text.replace(old, new)
    return text


def main():
    if len(sys.argv) != 2:
        sys.exit("usage: patch_sd_boot_op.py <qemu-source-root>")
    root = sys.argv[1]
    texts = {}
    for rel, _ in FILES:
        path = os.path.join(root, rel)
        if not os.path.isfile(path):
            sys.exit("not a QEMU tree (no %s): %s" % (rel, root))
        with open(path, encoding="utf-8") as handle:
            texts[rel] = handle.read()
    if "ext_csd_rev" not in texts["hw/sd/sd.c"]:
        sys.exit("patch_sd_boot_op: run patch_sd_emmc.py first (no ext_csd_rev in hw/sd/sd.c)")
    marked = [rel for rel, _ in FILES if MARK in texts[rel]]
    if len(marked) == len(FILES):
        print("patch_sd_boot_op: already applied")
        return
    if marked:
        sys.exit("patch_sd_boot_op: partly applied (%s), nothing patched" % ", ".join(marked))
    out = {}
    try:
        for rel, edits in FILES:
            out[rel] = patch_text(texts[rel], edits)
    except ValueError as exc:
        sys.exit("unexpected layout, nothing patched: %s" % exc)
    for rel, _ in FILES:
        with open(os.path.join(root, rel), "w", encoding="utf-8", newline="\n") as handle:
            handle.write(out[rel])
    print("patch_sd_boot_op: applied to " + root)


if __name__ == "__main__":
    main()
