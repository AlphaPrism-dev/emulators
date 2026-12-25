/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 DDR controller/PHY latches, DDRC command model, DDR PHY (4 channels) and eFuse block
 * for the AP and CP machines.  See a6700-ddr.c for the contract.  Options: sony-a6700 ddr-phy and
 * ddrc-cmd, sony-a6700-cp cp-ddr-phy and cp-ddrc-cmd (default on; =off leaves the window as before).
 */
#ifndef A6700_DDR_H
#define A6700_DDR_H

#define TYPE_A6700_DDR_PHY "a6700-ddr-phy"
#define TYPE_A6700_EFUSE   "a6700-efuse"

#define A6700_DDRC_BASE      0xF105A000ULL   /* 4 x 0x1000 DDRC channels, plain storage + latches */
#define A6700_DDRC_SIZE      0x4000
#define A6700_DDR_PHY_BASE   0xF105E000ULL   /* 4 x 0x1000 PHY channels */
#define A6700_DDR_PHY_SIZE   0x4000
#define A6700_EFUSE_BASE     0xF13B8000ULL
#define A6700_EFUSE_SIZE     0x14

/*
 * plan W.1: the DDRC command model (WRMODE, INTSTAT/INTACK, LPCMD, LPSTATE). One state per DDRC
 * instance: the AP keeps its own file-scope instance in sony-a6700.c, the CP its own in
 * sony-a6700-cp.c. The model is only called when that instance's ddrc-cmd option is on.
 */
#define A6700_DDRC_CMD_NCH   4

typedef struct A6700DdrcCmdCh {
    bool mrw_pending;           /* WRMODE EXEC issued, completes at mrw_deadline */
    int64_t mrw_deadline;       /* QEMU_CLOCK_VIRTUAL ns */
    bool mrw_done;              /* INTSTAT bit 26 latch: completed and not acked by INTACK */
    uint8_t mr_num[2];          /* last WRMODE MR number per CS (bits 7:0) */
    uint8_t mr_val[2];          /* last MR value per CS (CS0 MRSINGLE0 bits 7:0, CS1 MRSINGLE1 bits 23:16) */
    bool lp_cmd;                /* an LPCMD with a non-zero command field was written (v1) */
    bool sref[2];               /* plan R2: per CS, ENTER+SREF written, LPSTATE reads SREF (v2) */
    bool lp_done;               /* plan R2: INTSTAT bit 5 latch, set by ENTER+SREF, cleared by INTACK (v2) */
    bool lp_logged;             /* not-modelled LP command logged once per channel (not saved) */
} A6700DdrcCmdCh;

typedef struct A6700DdrcCmdState {
    A6700DdrcCmdCh ch[A6700_DDRC_CMD_NCH];
} A6700DdrcCmdState;

/* Map the PHY (0xF105E000..0xF1061FFF) and the eFuse (0xF13B8000..0xF13B8013) for one machine side. */
/* cmd: that side's ddrc-cmd option (plan W.1.2/W.1.3: SREF tail and +0x9F0 status of this PHY). */
void a6700_ddr_phy_map(bool cp, bool cmd);
void a6700_efuse_map(bool cp);

/* DDRC latches after a write to the word at DDRC block offset `off`; `r` is the block storage. */
void a6700_ddrc_latch_write(uint32_t *r, hwaddr off);

/* DDRC command model of one instance; `r` is that instance's DDRC block storage. */
bool a6700_ddrc_cmd_dirty(void *opaque);
void a6700_ddrc_cmd_write(A6700DdrcCmdState *st, uint32_t *r, hwaddr word, uint32_t wr);
uint32_t a6700_ddrc_cmd_intstat(A6700DdrcCmdState *st, uint32_t v, unsigned n);
uint32_t a6700_ddrc_cmd_lpstate(A6700DdrcCmdState *st, uint32_t *r, unsigned n, hwaddr reg,
                                uint32_t v);
uint32_t a6700_ddrc_cmd_read(A6700DdrcCmdState *st, uint32_t *r, hwaddr word, uint32_t v);

#endif
