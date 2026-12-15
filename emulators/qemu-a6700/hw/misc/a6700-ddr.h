/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * ILCE-6700 DDR controller/PHY latches, DDR PHY (4 channels) and eFuse block for the AP and CP
 * machines.  See a6700-ddr.c for the contract.  Options: sony-a6700 ddr-phy, sony-a6700-cp
 * cp-ddr-phy (default on; =off leaves every window as before).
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

/* Map the PHY (0xF105E000..0xF1061FFF) and the eFuse (0xF13B8000..0xF13B8013) for one machine side. */
void a6700_ddr_phy_map(bool cp);
void a6700_efuse_map(bool cp);

/* DDRC latches after a write to the word at DDRC block offset `off`; `r` is the block storage. */
void a6700_ddrc_latch_write(uint32_t *r, hwaddr off);

/*
 * plan R2.2: on = the AP machine's ddrc-cmd is on. Then a PHY +0x050 write that only clears bit 4
 * (R_SRE_IO_N, the SREF tail) skips the trigger rule. Called once at AP init; the CP never calls it.
 */
void a6700_ddr_set_sre_io_data(bool on);

#endif
