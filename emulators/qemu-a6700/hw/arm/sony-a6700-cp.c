/*
 * SPDX-License-Identifier: GPL-2.0-or-later
 *
 * Sony ILCE-6700 co-processor (CP) firmware machine - standalone research scaffold.
 *
 * Runs cpapp-b.bin (flat ARM32 image, load PA = entry = 0x00108000) on the configured
 * AArch32 cores (default 4); the opt-in cp-loader-exec mode starts the same cores in
 * AArch64 EL3 at 0xFE049000 first. RAM layout: [O] the memcfg lines of tomco.txt as attribute windows; [I] DRAM
 * is one contiguous block [0, 0x10000000) (see cp_ram).
 * The 0xD4000000 range is memcfg "du" (device-uncached) and is mapped as plain
 * RAM here [A]. Everything else in the 32-bit space is a catch-all MMIO window that
 * is FAIL-CLOSED: the first access prints an UNMAPPED line and exits with status 2.
 * mmio-stop=off is a diagnostic mode that logs the first 64 distinct addresses once
 * and answers 0; it is never the default. This is not a verified SoC model.
 *
 * Opt-in cp-loader-exec=on instead resets cortex-a53 cores with EL3/EL2 at the
 * AArch64 loader_spi.bin link base (0xFE049000) and aliases the first 256 MiB of
 * cp_ram[0] at 0x8_00000000. The loader releases cp-cores 2..4 itself through the
 * 0xFE005000 mailbox and every core erets to the real cpapp entry (0x00108000,
 * AArch32 SVC). The default Cortex-A15 AArch32 path is unchanged.
 *
 * Opt-in cp-timer-irq=on adds the one hardware contract the CP's own OSAL sleep
 * needs: the PBL timer's compare-match interrupt (see CP_TIMER_INTID0 below).
 * With it off (default) the timer is plain storage with no compare event, exactly
 * as every receipt before E9224 recorded it ("compare <- ... (no reload/irq)").
 */

#include "qemu/osdep.h"
#include <errno.h>
#include "qapi/error.h"
#include "qapi/visitor.h"
#include "chardev/char-fe.h"
#include "qemu/units.h"
#include "qemu/error-report.h"
#include "qemu/timer.h"
#include "hw/boards.h"
#include "hw/irq.h"
#include "hw/loader.h"
#include "system/reset.h"
#include "hw/qdev-properties.h"
#include "system/system.h"
#include "migration/blocker.h"
#include "exec/address-spaces.h"
#include "hw/char/pl011.h"
#include "hw/intc/arm_gic.h"
#include "hw/sysbus.h"
#include "target/arm/cpu.h"
#include "target/arm/gtimer.h"
#include "target/arm/cpregs.h"

#define CP_ENTRY        0x00108000ULL
/*
 * [O] loader_spi.bin link base (docs/A6700_CP_LOADER_STAGE.md §2): the raw
 * AArch64 EL3 image resets at 0xFE049000 and erets to AArch32 SVC 0x00108000.
 * [I] The loader's own EL3 stage-1 tables identity-map the 64-bit segment
 * 0x8_00000000, and its sequence writes the mailbox word at 0x8_00107F00 and
 * the TRNG copy destination 0x8_03E210FC. cp-loader-exec aliases the first
 * 256 MiB of cp_ram[0] there; a 64-bit PA above 4 GiB is not the 32-bit
 * catch-all, so without the alias those accesses are unassigned memory.
 */
#define CP_LOADER_ENTRY     0xFE049000ULL
#define CP_DRAM_ALIAS       0x800000000ULL
#define CP_DRAM_ALIAS_SIZE  0x10000000ULL
/*
 * [A] Declared AP-handshake stand-in for the loader's "CM:wait com fin" step
 * (cp-pcie-ep=respond, default off). The loader writes STBY (0x59425453) to
 * 0x8_00107F00 - PA 0x00107F00 - at loader file 0x3FF0..0x4008 and then reads
 * it expecting JUMP (0x504D554A: `mov w9,#0x554a` / `movk w9,#0x504d,lsl16`
 * at loader file 0x4048/0x404c). Nothing in loader_spi.bin writes JUMP: on
 * hardware an external producer (AP or a companion core) must. This cell stores
 * the last written word, answers JUMP while it holds STBY, and a write of 0
 * clears it. It is reachable through both the 32-bit PA and the loader alias,
 * has no other behaviour, and never stands in for guest code.
 */
#define CP_PCIE_EP_ADDR     0x00107F00ULL
#define CP_PCIE_EP_ALIAS    0x800107F00ULL
#define CP_PCIE_EP_SIZE     4
#define CP_PCIE_EP_STBY     0x59425453U   /* "STBY" little-endian bytes */
#define CP_PCIE_EP_JUMP     0x504D554AU   /* "JUMP" little-endian bytes */
/*
 * [I] GICv2 (GIC-400) at dist 0xF13A1000 / cpu if 0xF13A2000: the image's
 * literals and its GICD_IIDR (0x43b) / PIDR2 probe. It derives the dist address
 * as (CBAR & ~0x7fff) | 0x1000, so reset-cbar = 0xF13A0000 [A].
 * [A] 448 SPIs (num-irq 480, a multiple of 32): the image's static INTNO table at
 * 0xE8B664 reaches INTID 453 and ena_int rejects INTNOs above the GIC's max_int,
 * so 352 was too small (cp-link-static.md).
 */
#define CP_GIC_CBAR     0xF13A0000ULL
#define CP_GIC_DIST     (CP_GIC_CBAR + 0x1000)
#define CP_GIC_CPU      (CP_GIC_CBAR + 0x2000)
#define CP_NUM_SPI      448
/*
 * [O] PBL-timer channel INTIDs, from the image's own static INTNO table at
 * 0x00E8C1F0 (0x1C-byte entries: +0x0C INTID, +0x14 Thumb handler, terminated by
 * the 0xFFFFFFFF sentinel at entry 0 or a null handler):
 *
 *   entry 83  0x00E8CB04  INTID 0x19D (413)  handler 0x005F29D8  channel 0
 *   entry 84  0x00E8CB20  INTID 0x19E (414)  handler 0x005F2C10  channel 1
 *   entry 85  0x00E8CB3C  INTID 0x19F (415)  handler 0x005F2C18  channel 2
 *   entry 86  0x00E8CB58  INTID 0x1A0 (416)  handler 0x005F2C20  channel 3
 *
 * The handlers are `mov r0,#ch; b 0x5F29E0`, which reads 0xF1042000+ch*0x1000's
 * flag word (+0x4, W1C bit 0) and dispatches the channel callback. The image
 * programs those four channels through its own HAL (`0xBDE670`: ctrl +0x0,
 * flags +0x4, compare +0x8, counter +0xC) with ctrl 0x1122 =
 * START|compare-arm|IRQ-enable|1 MHz and a +0x8 compare of now+delta [O in
 * cp-trace-005's `a6700-timer*` log]. The generic a6700-timer model produces the
 * compare match and level IRQ only with `compare-irq` on; this machine wires that
 * opt-in (cp-timer-irq=on), default off.
 *
 * The GIC's external input line is the SPI number (INTID - 32), exactly as the
 * AP machine's A6700_TIMER_SPI0 200 -> INTID 232 shows: INTID 413 is line 381.
 */
#define CP_TIMER_INTID0 413
#define CP_TIMER_SPI0   (CP_TIMER_INTID0 - 32)   /* GIC input line, INTID 413 */
#define CP_TIMER_NIRQ   4
/*
 * [O] PL330/DMA330 pair at 0xF1056000 (controller 0) and 0xF1057000
 * (controller 1), 4 KiB each: the image's DMA initialiser `0x00BD9C38` (called
 * as `0x00572E18(5)` from `tsk_init` entry 0x96, timeout 5*1000 units) builds
 * `0xF1056000 + ctrl<<12`, reads the controller word at `+0x0`, and treats
 * `(word & 0xF) == 0` as idle after its SCU reset (module ids 8 and 9 through
 * `0xBD307E`/`0xBD30B6`). It then enables eight channel INTIDs plus one manager
 * INTID per controller, both from the image's static INTNO table:
 *
 *   ctrl 0: channels 0x138..0x13F (312..319), manager 0x158 (344)
 *   ctrl 1: channels 0x159..0x160 (345..352), manager 0x179 (377)
 *
 * `0xBD9C4E mov.w r2,#0x138` + `0xBD9CEA adds r5,#0x21` step the base by 0x21 per
 * controller, and 0x00CCE340/0x00CCE380 map logical channels 0..7 to controller 0
 * and 8..15 to controller 1 (local channel 0..7) [O]. The per-channel config word
 * the image later writes is `0xF1058000 + ctrl*0x1000 + ch*0x20 + 0x110`
 * (`0xBDA084`); that page is NOT part of this model and stays unmapped.
 *
 * [A] cp-dma-window=on maps exactly the two controller pages as plain 4 KiB
 * storage: reads return the last written word, reset value 0 (which the
 * initialiser reads as idle), no command/descriptor execution and no completion
 * interrupt. The engine's command registers, descriptor format and status bits
 * beyond `+0x0 & 0xF` are not measured, so nothing else is answered.
 */
#define CP_DMA0_BASE    0xF1056000ULL
#define CP_DMA1_BASE    0xF1057000ULL
#define CP_DMA_PAGE     0x1000
/*
 * [O] AIF/AIC image-data port register page 0xF3411000 (4 KiB). The image's
 * own port table at 0x010E391C (12-byte entries: +0x0 register base, +0x4
 * secondary register base, +0x8 cfg byte {present, shift nibble, 0xFF}) and
 * its name table at 0x010E50D4 ("PBL_AIC_PORT_...") put the CAM0/CAM1
 * group-0/1 port registers in this page:
 *
 *   row 16 PBL_AIC_PORT_G1_CAM0_L0_R2 base 0xF3411000 field shift 2
 *   row  6 PBL_AIC_PORT_G0_CAM0_L0_W2 base 0xF3411000 field shift 5
 *   row 30 PBL_AIC_PORT_G1_CAM0_L0_W0 shift 3, row 32 .._W1 shift 4
 *
 * and the secondary register group at base+0x300 row 16 / base+0x480 row 6.
 * The first MMIO of the post-tsk_init task is the read-modify-write of +0x8
 * for row 16 at 0x00B44894 (FUN_00B4486E = "RMW a 4-bit field of word
 * base+8", called from the port-table walk FUN_0076F654 at 0x0076F690 with
 * port 16 and value 1). FUN_0076F654 is entered from FUN_00760B70 on cpu 2.
 *
 * [A] cp-aif-window=on maps exactly this one page as plain storage: reads
 * return the last written word, reset 0. In the image, +0x8 is written only
 * by that field setter (FUN_00B4486E / FUN_00B44904 for +0x18); the setter's
 * own read only preserves the bits outside the field and no code branches on
 * the value, so plain storage reproduces the guest's own writes exactly.
 * NOT modelled: any hardware-set port status/run bit, the module clock gate
 * the same function enables afterwards (INTIDs 0x30..0x34/0xBC), transfers,
 * interrupts. 0xF3511000, the CAM1 copy of this page, has its own independent
 * opt-in cp-aif-window2 below; the later port pages of the measured order are
 * available one measured page at a time through cp-aif-family (also below).
 */
#define CP_AIF_PORT0_BASE 0xF3411000ULL
/*
 * [O] AIF/AIC port register page 0xF3511000 (4 KiB), the CAM1 copy of the
 * port-16 row set: the image's own table at 0x010E391C and name table at
 * 0x010E50D4 put rows 7/17/31/33 in this page (PBL_AIC_PORT_G0_CAM1_L0_W2
 * field 5, G1_CAM1_L0_R2 field 2, G1_CAM1_L0_W0 field 3, G1_CAM1_L0_W1
 * field 4, secondary groups base+0x480/+0x300/+0x380/+0x400). The
 * port-table walk FUN_0076F654 calls the same +0x8 field setter
 * (FUN_00B4486E, read at 0x00B44894) for port 17 immediately after port 16
 * (group table {16,17,40,...} at 0x00D345D8), so once the port-16 page is
 * mapped the fail-closed stop is the read of 0xF3511008 at the same PC
 * (E9228 cp-run-116); +0x8 has no reader in the image other than that RMW
 * (E9228 §2.5).
 *
 * [A] cp-aif-window2=on maps exactly this one page as plain storage, an
 * opt-in independent from cp-aif-window: reads return the last written
 * word, reset 0, no status bit, no clock gate, no transfer, no interrupt.
 * With it off the page stays unmapped and fails closed at 0xF3511008.
 */
#define CP_AIF_PORT17_BASE 0xF3511000ULL
#define CP_AIF_PAGE       0x1000
/*
 * [O] The remaining AIF/AIC port register pages, in the measured first-touch
 * order of E9228 cp-run-119 and E9245 cp-run-133 (the page table of E9237 §2
 * and the first-unmapped receipt of E9245 §4), after the two pages of
 * cp-aif-window (0xF3411000) and cp-aif-window2 (0xF3511000):
 *
 *   1 0xF3C11000   port 40 G2_CLV_L0_R2, the E9245 stop 0xF3C11008
 *   2 0xF3822000   the E9237 §2 CAM L1 port page
 *   3 0xF3922000   its CAM1 copy
 *   4 0xF3C22000   the E9237 §2 CLV L1 port page
 *   5 0xF3832000   the E9237 §2 CAM L2 port page
 *   6 0xF3932000   its CAM1 copy
 *   7 0xF3C32000   the E9237 §2 CLV L2 port page
 *   8 0xF3580000   the E9237 §2 G9_FOPD read page
 *   9 0xF3582000   the E9237 §2 G9_FOPD write page
 *
 * [A] cp-aif-family=N (0..9) maps exactly the first N pages of this list as
 * plain 4 KiB storage: word-addressable, reset 0, writes read back, no side
 * effects, no status/run bit, no clock gate, no transfer, no interrupt. It is
 * independent of cp-aif-window and cp-aif-window2 (the two pages above are
 * not part of this count). E9237 §8.2 requires mapping these pages one
 * measured page at a time and recording each stop move, so each page is
 * created only up to the measured count: no page outside this list and no
 * wide AIF window is created, and page N+1 stays unmapped and fail-closed.
 */
#define CP_AIF_FAMILY_PAGES 9

static const hwaddr cp_aif_family_bases[CP_AIF_FAMILY_PAGES] = {
    0xF3C11000ULL,
    0xF3822000ULL,
    0xF3922000ULL,
    0xF3C22000ULL,
    0xF3832000ULL,
    0xF3932000ULL,
    0xF3C32000ULL,
    0xF3580000ULL,
    0xF3582000ULL,
};
/*
 * [O] The CamCore IIF/SGC register group at 0xF3480000 (E9247). The image's
 * own accessors carry the `Camera::CamCore` prefix and the `IIF CTRL_%d` /
 * `SGC1_%d` debug strings, and the base is built as 0xF3400000 + 0x80000
 * (0x773132/0x773138). The complete boot-path census of the recorded window
 * (E9247 §4, from E9228 cp-run-119) is 50 distinct 4-byte words over exactly
 * four 4 KiB sub-pages, with no remainder:
 *
 *   0xF3480000   7 words  +0x00,+0x10,+0x38,+0x70,+0x80,+0x84,+0x8C
 *   0xF3481000  13 words  +0x1004..+0x1548 (SGC1 ch0/ch1, run/status pairs)
 *   0xF3483000  15 words  +0x3228..+0x3E38 (ch0's three five-word groups)
 *   0xF3485000  15 words  +0x5228..+0x5E38 (ch1's copy, +0x2000 stride)
 *
 * Every boot-path read is the read half of a read-modify-write whose value
 * only feeds the compose, and nothing branches on it (E9247 §6), so plain
 * storage answers the guest's own writes exactly.
 *
 * [A] cp-f348-window=on maps exactly these four measured sub-pages as plain
 * 4 KiB storage, one page at a time (not a 0x10000-wide window): word-
 * addressable, reset 0, writes read back, no side effects, no hardware-set
 * status, no interrupt, no clock, no transfer.
 *
 * NOT modelled, so still unmapped and fail-closed: 0xF3482000 and
 * 0xF3484000 (the k=1/k=3 IIF sub-bases, including the +0x2014
 * interrupt-enable word), 0xF3486000..0xF348FFFF and every address above
 * 0xF3485FFF, and the group's later-path registers - the +0x3C status
 * branch of 0x7745D6, the +0x48/+0x4C interrupt status/ack of the 0x7726A4
 * ISR, the +0x1208 error bits, the mover slots +0x1200+ch*0x80, the
 * SGC2/SGC3 blocks, and the cfg+0x18 clock request to 0xB57EAC (E9247
 * §7.1). Those words read this storage's reset zero and are not evidence of
 * anything.
 */
#define CP_F348_WINDOW_PAGES 4
#define CP_F348_PAGE         0x1000

static const hwaddr cp_f348_window_bases[CP_F348_WINDOW_PAGES] = {
    0xF3480000ULL,
    0xF3481000ULL,
    0xF3483000ULL,
    0xF3485000ULL,
};
/*
 * [O] The ZPD CamCore register group at 0xF5800000 (E9260 §2-§5). The image
 * builds the base as 0xF3820000 + 0x1FE0000 at 0x7731E4/0x7731E8 inside
 * FUN_0077311A, immediately after the 0xF3480000 IIF/SGC group the same
 * function creates. Its driver classes are Camera::CamCore::{Sgc1, Str,
 * TestPg, TestGif, ZpdAif, ZpdPre} (RTTI names 0x00CBAFD0..0x00CBB070) and
 * its driver strings are "CamCore: ZpdPre::setEye", "CamCore: ZpdAif::
 * CalcParam", "CamCore: ZpdAif Extent count[%d] must be 1" and "CamCore:
 * [WARNING][IifZpd] writeIifZpdZafTable SGC Running", so the block is the ZPD
 * (defocus / phase-difference AF sensor) CamCore instance, not a VPH/SYSV
 * frame clock and not an AIF port row (E9260 §2).
 *
 * The measured census is exactly one 4-byte word in exactly one 4 KiB page
 * (E9258 §3/§4, E9260 §4.1):
 *
 *   0xF5800000   +0x818  write 1  PC 0x00774F96  FUN_00774F78 (unit-0 enable)
 *
 * [A] cp-zpd-window=on maps exactly this one 4 KiB page as plain storage:
 * word-addressable, reset 0, writes read back. One explicit exception:
 * +0x904 is a status/ack word that READS 0 and DISCARDS writes (logged once,
 * no storage). Its only accessor 0x772690 does v = *(base+0x904); if (v) {
 * *(base+0x904) = v; dispatch(v); }, so a persisted guest write would let the
 * ack read it back and re-dispatch on every poll - a level-triggered
 * interrupt storm synthesised from a word the hardware clears on write
 * (E9260 §4.2/§7). 0 is also the honest value: no reached producer exists for
 * that status bit.
 *
 * NOT modelled, so still unmapped and fail-closed (E9260 §5/§7): 0xF5801000
 * (SGC1 +0x1050/+0x1054/+0x10D8..+0x10F4), 0xF5807000 (Str +0x7000/+0x7010),
 * 0xF5808000..0xF580FFFF (the [U] 32 KiB 0xFF memset of 0x786B14), and the
 * whole 0xF5802000..0xF5806FFF and 0xF5809000..0xF580FFFF range. Also not
 * modelled: hardware status bits (+0x904, +0x200 bit 0, +0x204 bits 0/31,
 * +0x74, +0xC10 bits 0/16, +0x7000 bit 0), interrupts, the 0x5223A0(0xA2)
 * clock request (a guest call into the cp-clk window), and any ZpdAif
 * parameter/control transfer (+0x218..+0x244, +0x200+0x80i,
 * +0xC00/+0xC10) - those words are programming only and no mover is started
 * in the window. No 0x10000-wide window and no second page.
 */
#define CP_ZPD_BASE    0xF5800000ULL
#define CP_ZPD_PAGE    0x1000
#define CP_ZPD_ACK_OFF 0x904
/*
 * [O] The CamTdl control page at 0xF3400000 (E9262 §2-§5). The image binds it
 * to Camera::CamCore::CamTdl: the three objects FUN_0077311A constructs on this
 * base (ctx+0x2CB4/+0x2CDC/+0x2D04) receive the vptr 0x00D34284, whose vtable
 * 0x00D3427C points at typeinfo 0x00D342A0 with type name 0x00CBAA60 =
 * N6Camera7CamCore6CamTdlE; the base itself is built twice in FUN_0077311A
 * (0x773124/0x773132 as fp and 0x7734E2/0x7734EE as sb). Only two functions
 * write the block in the whole image, both constructors called from that
 * function: FUN_0076DBFA (three per-index calls, six words +0xA0..+0xB4) and
 * FUN_0076DE6E (its idx == 0 branch, two words +0x00/+0x08).
 *
 * The measured census is exactly eight 4-byte writes in exactly one 4 KiB page
 * (E9261 cp-run-192, E9262 §4.1):
 *
 *   0xF34000A0 = 2  PC 0x0076DC24   0xF34000AC = 2  PC 0x0076DC28
 *   0xF34000A4 = 3  PC 0x0076DC3C   0xF34000B0 = 3  PC 0x0076DC40
 *   0xF34000A8 = 2  PC 0x0076DC30   0xF34000B4 = 2  PC 0x0076DC34
 *   0xF3400008 = 8  PC 0x0076DE7E   0xF3400000 = 8  PC 0x0076DE80
 *
 * There is no read of the page anywhere in the image, and no status, poll, ack
 * or ISR path for it (E9262 §4.6), so plain storage is exactly the guest's own
 * view and no exception word is needed.
 *
 * [A] cp-camtdl-window=on maps exactly this one 4 KiB page as plain storage:
 * word-addressable, reset 0, writes read back, no exceptions, no side effects,
 * no status bit, no interrupt, no clock and no transfer.
 *
 * NOT modelled, so still unmapped and fail-closed (E9262 §5.1/§7): 0xF3401000
 * (the +0x1000 word of the class-adjacent helper 0x76DE84, instance [U]),
 * 0xF3402000 (the SYSV sub-block of the AP machine, A6700_SYSV_BASE), and
 * 0xF3403000..0xF340FFFF. No 0x10000-wide window and no second page; the AP
 * side's SUGI_CLK/GPE traffic at +0x80/+0x140/+0x280/+0x340 (E9205 §4) is not
 * part of this contract, and the AIF port starts at 0xF3A2xxxx are the
 * different block of FUN_00540130, not invented here.
 */
#define CP_CAMTDL_BASE 0xF3400000ULL
#define CP_CAMTDL_PAGE 0x1000
/*
 * [O] The TDL::TdlAif group page at 0xF3A2E000 (E9264 §1-§5). The image binds
 * it to the AIF register block of the CAMTDL0 group: FUN_00540130 (the group
 * open) is called five times from the CamTdl constructor chain
 * (0x76DBFA -> 0xB92696 -> 0xB92880) with the five group bases 0xF3A2E000,
 * 0xF3A2F000, 0xF3A58000, 0xF40A0000 and 0xF3C80000 (0xB92884..0xB928D2,
 * 0xB9288C builds 0xF3A2E000 itself), and the five group objects at
 * 0x019C9558 + idx*0x1FC carry the TDL::TdlAif RTTI (N3TDL6TdlAifE at
 * 0x00FBAA7B, typeinfo 0x00E79964, vtable 0x00E7992C). The driver's own
 * strings are "TDL: AIF[%d] pbl_aif_start error[%d]" (0x540556) and
 * "TDL: TDL[%d] SetParamAif error[%x] m_mode[%d]" (0x00FBA954), and the
 * debug dump names the page's descriptor blocks "CAMTDL0 AifR0/R1/W0/W1"
 * (0x00F36B34..). So the page is the AIF group-control register page of the
 * CAMTDL0 group, not the 0xF3400000 CamTdl control page above and not an AIC
 * port page.
 *
 * The measured census is exactly four 4-byte accesses in exactly one 4 KiB
 * page (E9261 cp-run-192 distinct-address list, E9264 §4.1):
 *
 *   0xF3A2E804  +0x804  write 0x440  PC 0x0054017C
 *   0xF3A2E808  +0x808  read  0      PC 0x0054019E
 *   0xF3A2E818  +0x818  write 1      PC 0x005401C0
 *   0xF3A2E828  +0x828  write 1      PC 0x005401C4
 *
 * The static census adds only the same page (E9264 §4.2-§4.5): 25 distinct
 * 4-byte words, maximum offset +0x874, plus the read-only descriptor block
 * +0x200 + 0x80p (p = 0..3) that only the debug dump 0x0025E58E reads; no
 * 1/2-byte access and nothing in +0x000..+0x1FF or above +0x900. Every read
 * of the page is a read-modify-write of +0x808 whose result is stored back
 * (0x54019E/0x5401A6, 0x5401AE/0x5401B6, 0xB92AC0/C8, 0xB92AD0/D8), and no
 * cmp/bne ever consumes a value read from the page (E9264 §4.6), so plain
 * storage is exactly the guest's own view.
 *
 * The two pure sibling AIF pages are the same block by construction (E9277
 * §2/§3): group 1 is 0xF3A2F000 (0xB9289A "add.w r2, r5, #0x1000", not a
 * literal) with the same four open words and the same mode word 0x440, and
 * group 2 is 0xF3A58000 from the same FUN_00540130 call [O]. Their static
 * census, extent and read-only status are group 0's with the group's own
 * dump section (E9277 §3.3/§4).
 *
 * [A] cp-tdlaif-ports=N (0..3) maps exactly the first N pages of the measured
 * group order 0xF3A2E000, 0xF3A2F000, 0xF3A58000 (E9264, E9277 §6) as one
 * 4 KiB plain-storage region each: word-addressable, reset 0, writes read
 * back, no exceptions, no side effects, no status bit, no interrupt, no
 * clock and no transfer.
 *
 * [I] (E9272 §2.3, E9277 §5) The AIF page and the AIC port page of one group
 * are one register file: the AIF dump reads the same "+0x200 + 0x80p"
 * descriptor words that the port table names as the "sec" field of the group's
 * AIC ports, and the two bases differ by exactly 0x200000 for groups 0..2.
 * When both counts cover a pair, this machine creates ONE storage at the AIF
 * base and maps the AIC base as a cp_alias_regs alias of it; a pair covered by
 * only one count keeps one plain page. Pairs are matched by group index, not
 * by page arithmetic: group 2's AIF base 0xF3A58000 is 0x29000 above group 1
 * (0x2A000 above group 0), not 0x1000, but its AIC page 0xF3858000 is still
 * cp_camtdl_ports_bases[2].
 *
 * NOT modelled: no AIC port register file beyond cp-camtdl-ports (its own
 * family, E9268/E9269), no 0xF40A0000 / 0xF3C80000 here (those are mapped by
 * cp-camtdl-ports as dual-role pages, E9268 §5.2); no hardware status (the
 * +0x200 descriptor blocks stay 0 and the dump prints zeros), no descriptor
 * producer, no transfer (the +0x800/+0x804/+0x830..+0x874 words are
 * programming only), no interrupt and no clock. No 0x10000-wide window.
 */
#define CP_TDLAIF_PORTS_PAGES 3
#define CP_TDLAIF_PORTS_PAGE  0x1000

/* [O] The measured first-touch order of the TDL group AIF pages (E9264 §2,
 * E9277 §2): index i is group i, and the i-th AIC page of
 * cp_camtdl_ports_bases below is the same group's port page. */
static const hwaddr cp_tdlaif_ports_bases[CP_TDLAIF_PORTS_PAGES] = {
    0xF3A2E000ULL,
    0xF3A2F000ULL,
    0xF3A58000ULL,
};
/*
 * [O] The RdcL0 group bases (E9291 §2-§4). The image binds the class
 * N6Camera7CamCore5RdcL0E (vtable 0xD34104, typeinfo 0xD34128, E9291 §2.1) to
 * three units per CamCore container, built on base 0xF3410000 for CAM0
 * (FUN_0077311A -> FUN_0076D154, idx 0..2) and on 0xF3510000 for CAM1 (the
 * second container, ctx+0xB70). This CORRECTS the "AIF control block" label of
 * E9237 §6 and E9262 §2: the block is the CAM0 layer-0 RdcL0 group, and the
 * port page 0xF3411000 sits inside it as page 1 (owned by cp-aif-window, E9228).
 *
 * [A] cp-rdcl0-groups=N (0..2) maps, for each of the first N groups, exactly
 * two 4 KiB plain-storage pages: B and B+0x2000 (E9291 §5.1, §8.1). Measured
 * accesses are on pages 0 and 2 of each group only (cp-run-251, E9291 §4.1:
 * 11 distinct addresses per group, the CAM1 sequence equal to CAM0). B+0x1000
 * is never created by this family; with cp-aif-window / cp-aif-window2 off it
 * stays unmapped and fails closed. Plain storage: reset 0, writes read back,
 * no exception word, no status, no clock, no interrupt, no transfer
 * (E9291 §6). The kick word B+0x2004 and the RMW reads of B+0xA0/B+0xAC are
 * stored as the guest wrote them; their hardware meaning is [U].
 */
#define CP_RDCL0_GROUPS 2
#define CP_RDCL0_PAGE   0x1000
#define CP_RDCL0_SUB_OFFSET 0x2000
static const hwaddr cp_rdcl0_group_bases[CP_RDCL0_GROUPS] = {
    0xF3410000ULL,
    0xF3510000ULL,
};
/*
 * [O] The AIC port page family of the TDL groups, in the measured first-touch
 * order of E9265 cp-run-212 (E9268 §2-§3 and §6, E9266 for the first page):
 *
 *   1 0xF382E000  CAMTDL0 ports 24/25/10/11  G1_CAMTDL0_R0/R1, G0_CAMTDL0_W0/W1
 *   2 0xF382F000  CAMTDL1 ports 26/27/12/13  G1_CAMTDL1_R0/R1, G0_CAMTDL1_W0/W1
 *   3 0xF3858000  CAMTDL2 ports 28/29/14/15  G1_CAMTDL2_R0/R1, G0_CAMTDL2_W0/W1
 *   4 0xF40A0000  G3_TDL   ports 67..72       G3_TDL_R0/R1/W0..W3
 *   5 0xF3C80000  G4_TDLLV ports 81/82/83     G4_TDLLV_R0/W0/W1
 *
 * Every row comes from the port table 0x010E391C / name table 0x010E50D4, and
 * each registration runs 0x00B930A4 -> 0x00B45542 -> 0x00B4486E, whose
 * 4-bit-field read-modify-write of base+0x08 at PC 0x00B44894 (read 0),
 * PC 0x00B4489C (write) and PC 0x00B448A2 (read-back) is the measured access
 * on the three pure pages (E9266 §4.1/§4.2). The firmware's own AIF dump
 * 0x50B760 names the primary words AIF_INT_STAT (+0x00), AIF_INT_RAW (+0x04),
 * AIF_INT_ENABLE (+0x08), AIF_INT_STAT2 (+0x10), AIF_INT_RAW2 (+0x14) and
 * AIF_INT_ENABLE2 (+0x18), and each secondary block (sec = base + 0x200 +
 * 0x80*field) AIF_DMA<field> with the words _CTRL (+0x00), _STAT (+0x04),
 * _FIFO (+0x08), _PADDING (+0x0C), _CUADRS (+0x10), _CONFIG (+0x14),
 * _EXADRS (+0x18), _REVISION (+0x1C), _BASE (+0x20), _SIZE (+0x24),
 * _OFS0..3/_LOOP0..3 (+0x28..+0x44), _RPTLOOP/_RPTADR1..3 (+0x50..+0x5C),
 * _LIMIT (+0x60) and _EXRPTADR1..3 (+0x64..+0x6C) (E9266 §4.3/§4.4, E9268
 * §3.2). The static census per pure port page is 104 words up to +0x3EC,
 * +0x4EC on the G3 page, and the two dual-role pages add the AIF control
 * words +0x800..+0x874 (E9268 §3.2/§6); no 1/2-byte access and nothing
 * crosses the 4 KiB page.
 *
 * The measured set of the two dual-role pages is the AIF open of the same
 * FUN_00540130 call (E9268 §3.1): +0x804 write (0x660 for 0xF40A0000, 0x19E
 * for 0xF3C80000, PC 0x0054017C), +0x808 read (PC 0x0054019E), +0x818 = 1 and
 * +0x828 = 1 (PCs 0x005401C0/0x005401C4), plus the same +0x08 registration.
 * The predicted composed +0x08 words are 0x1111 (CAMTDL0/1/2), 0x111111 (G3,
 * six fields) and 0x1101 (G4, three fields) (E9268 §2).
 *
 * No read is polled and no measured read is branched on (E9268 §3.4, E9266
 * §6): the reached word +0x08 is a read-modify-write, and every branch on a
 * status/descriptor word is a single test inside the TdlAif start/stop/
 * set-func family, which the boot window does not reach.
 *
 * [A] cp-camtdl-ports=N (0..5) maps exactly the first N pages of the list
 * above, one 4 KiB cp_create_regs(..., false) plain-storage region each:
 * word-addressable, reset 0, writes read back, no exceptions, no side
 * effects, no status bit, no interrupt, no clock and no transfer. Each page
 * is one region; the one exception is E9272 [I] / E9277 §5: when
 * cp-tdlaif-ports also covers the same group, page 0 (0xF382E000) is a QEMU
 * alias of the one storage at 0xF3A2E000 and page 1 (0xF382F000) of the one
 * at 0xF3A2F000 (one storage, two views per pair).
 *
 * NOT modelled (E9268 §7): no hardware status (base+0x00 field bits,
 * sec+0x00 bits 0/5/11/12, sec+0x04 bits 30/31, sec+0x08 bit 31 and sec+0x1C
 * bits 18..19 stay 0 until the guest writes them, and the AIF_INT_STAT/
 * AIF_INT_RAW/AIF_INT_STAT2/AIF_INT_RAW2 and DMA _STAT/_FIFO hardware-set
 * bits are never raised), no busy/run/error flag, no transfer (the _EXADRS,
 * _BASE, _SIZE, _OFS*, _LOOP*, _RPTLOOP, _RPTADR* and _EXRPTADR* words and
 * the AIF +0x830..+0x874 window words are programming only), no clock and no
 * interrupt; the AIF group pages 0xF3A2E000/0xF3A2F000/0xF3A58000 are the
 * separate cp-tdlaif-ports family (E9264, E9277), no 0x10000-wide or 32 KiB
 * window; and the only aliasing is E9272 [I] / E9277 §5 between the AIF page
 * and the AIC page of a group (both counts on: one storage behind two views;
 * otherwise no alias), which E9268 §5 bounds as observationally equivalent for
 * every recorded/static CP decision.
 */
#define CP_CAMTDL_PORTS_PAGES 5
#define CP_CAMTDL_PORTS_PAGE  0x1000

static const hwaddr cp_camtdl_ports_bases[CP_CAMTDL_PORTS_PAGES] = {
    0xF382E000ULL,
    0xF382F000ULL,
    0xF3858000ULL,
    0xF40A0000ULL,
    0xF3C80000ULL,
};
/*
 * [O] CP-side PCIe DMAC, 0xF6780000, from the cpapp-b.bin census (E9239):
 * the register file the image touches is the issue words +0x010 (bank A) and
 * +0x030 (bank B) written with the queue number q, the read-only status words
 * +0x04C/+0xA0 (bit q = done, bit 16+q = abort), the W1C words +0x058/+0xAC
 * written with (1<<q)|(1<<(16+q)), the per-queue kicks +0x128+4q/+0x168+4q
 * written with 1, and the 0x100-byte slot blocks +0x200+0x200q (bank A) /
 * +0x300+0x200q (bank B) whose +0x00 control word (list mode 0x300) the guest
 * writes LAST and whose +0x1C/+0x20 pair is the 64-bit list address in CP
 * DRAM. The q = 7 blocks end at +0x11FF, so the measured file is 0x1200
 * bytes. The completion line is INTID 403, level, core 0 (GIC input line
 * 371). The engine enable/mask/ll-error words (+0x00C/+0x02C/+0x054/
 * +0x0A8/+0x090/+0x0C4) have no access in the E9239 census, and no enable
 * gate is modelled (E9239 C14) - inventing one the guest never opens would
 * deadlock it. E9246 then measured PCIDMA_INIT's own tail (guest PCs
 * 0x56140C..0x56142E) writing exactly those words once at init; the model
 * refuses them visibly without state change, which stays correct because
 * "engine enabled" is the reset state and no reached path reads them back.
 *
 * [A] cp-dmac-model=on replaces the plain-storage window with exactly this
 * contract (E9239 C1-C16 and the section 7.4 list executor), fail-closed:
 * reset all-zero; a W1C write clears exactly the written bits and is never
 * stored; a kick latches armed only; the issue write executes the bank's list
 * synchronously (kind 1/9 copy in order, 9 breaks after its copy, 6 stops
 * with no copy, any other kind aborts; len 0 or > 0x100000 aborts; the walk
 * is bounded at 64 entries); bank A requires src = CP DRAM and dst = peer,
 * bank B the reverse; a refusal sets bit 16+q and copies nothing - the list
 * is validated whole before any byte moves (C11). Peer operands (high word
 * 8, 0x8_03F8xxxx, idx = 0..3) resolve into a separate model-internal
 * 512 KiB shadow that is NOT mapped into guest address space (the loopback
 * guard of E9215 section 8), and a bank-B destination that overlaps
 * guest-owned structures (the four ring pages with their indices/flags, the
 * command-list buffer, the DMAC config/status tables, the link flags) is
 * refused (C10/C16). Unmodelled words are logged once and answered 0, every
 * refusal is visible on stderr, and nothing else is invented. The chardev
 * transport to a live peer (cp-link) is NOT modelled yet: the shadow only
 * ever holds what a guest list wrote, so without a peer it stays reset-zero.
 */
#define CP_DMAC_BASE       0xF6780000ULL
#define CP_DMAC_INTID      403
#define CP_DMAC_SPI        (CP_DMAC_INTID - 32)   /* GIC input line, INTID 403 */
#define CP_DMAC_WINDOW     0x1200   /* measured register set, ends at +0x11FF */
#define CP_DMAC_NQUEUE     8
#define CP_DMAC_SLOT_WORDS (0x100 / 4)
#define CP_DMAC_MAX_LEN    0x100000ULL
#define CP_DMAC_LIST_CAP   64     /* [A] defensive; the firmware writes <= 4 entries */
#define CP_DMAC_PEER_SIZE  0x80000ULL             /* four 128 KiB ring pages */
#define CP_DMAC_LOCAL_SIZE 0x10000000ULL          /* cp.dram [0, 0x10000000) */
#define CP_TOMCO_ADDR   0x00100000ULL
#define CP_BACKUP_ADDR  0x04000000ULL
#define CP_BACKUP_LIMIT 0x04C00000ULL   /* memcfg0 start */
#define CP_MAX_LOGGED   64
#define CP_MAX_CORES    4   /* [O] tomco.txt tmon_cpu=0x0F is a 4-bit CPU mask */

/* The cp-link transport device (implemented after the DMAC model below). */
typedef struct CpLinkChardev CpLinkChardev;

typedef struct SonyA6700CpState {
    MachineState parent_obj;
    char *cp_image;
    char *tomco;
    char *backup;
    char *preload;
    bool loader;
    bool loader_exec;
    bool pcie_ep;
    bool timer_irq;
    bool dma_window;
    bool aif_window;
    bool aif_window2;
    uint32_t aif_family;
    bool f348_window;
    bool zpd_window;
    bool camtdl_window;
    uint32_t tdlaif_ports;
    uint32_t camtdl_ports;
    uint32_t rdcl0_groups;
    bool dmac_model;
    bool mmio_stop;
    char *cp_link;
    CpLinkChardev *cp_link_dev;
    uint32_t cp_cores;
} SonyA6700CpState;

#define TYPE_SONY_A6700_CP_MACHINE MACHINE_TYPE_NAME("sony-a6700-cp")
OBJECT_DECLARE_SIMPLE_TYPE(SonyA6700CpState, SONY_A6700_CP_MACHINE)

static const struct { hwaddr base; uint64_t size; const char *name; } cp_ram[] = {
    /*
     * [I] One contiguous DRAM block [0, 0x10000000). tomco memcfg0 (0x04C00000
     * +4 MB, uc) and memcfg1 (0x09000000 +0x7000000, uc) are attribute windows
     * inside it, not the list of all RAM: memcfg1 ends exactly at 0x10000000 and
     * the image places a ULOG record right after memcfg0, at 0x05000000.
     * 0x10000000..0x1B800000 stays unmapped (fail-closed).
     */
    { 0x00000000, 0x10000000, "cp.dram" },
    { 0x1B800000, 0x24800000, "cp.memcfg2" },  /* [O] memcfg uc */
    { 0x80000000, 0x40000000, "cp.memcfg3" },  /* [O] memcfg uc */
    { 0xD4000000, 0x0C000000, "cp.memcfg4" },  /* [A] memcfg "du", mapped as RAM */
};

/*
 * [O] The window resolver at 0xCD0960 maps the 64-bit segments 0xFE000000 and
 * 0xFE800000 identity, each with length 0x500000 (E9217). The loader stage
 * places DGU at 0xFE040800, LdrBkup at 0xFE048800, MIS at 0xFE080000 and the
 * PCIe PHY at 0xFE0A0000, so these two windows must be RAM before preloads are
 * applied. They are opt-in (cp-loader=on) to keep the default fail-closed.
 */
static const struct { hwaddr base; uint64_t size; const char *name; } cp_loader_ram[] = {
    { 0xFE000000, 0x00500000, "cp.loader0" },
    { 0xFE800000, 0x00500000, "cp.loader1" },
};

static struct {
    bool stop;
    unsigned logged;
    hwaddr seen[CP_MAX_LOGGED];
} cp_mmio;

static void cp_unmapped(hwaddr addr, unsigned size, const char *what, uint64_t val)
{
    ARMCPU *cpu = ARM_CPU(current_cpu);
    CPUARMState *env = cpu ? &cpu->env : NULL;

    fprintf(stderr, "a6700-cp: UNMAPPED %s addr=0x%08" HWADDR_PRIx
            " size=%u val=0x%" PRIx64,
            what, addr, size, val);
    if (env && is_a64(env)) {
        /*
         * AArch64 state (cp-loader-exec): regs[15] is a general register, not
         * the PC, so print the 64-bit PC with 16 digits plus the exception
         * level. QEMU keeps PSTATE.M in env->pstate and arm_current_el() reads
         * extract32(pstate, 2, 2). The AArch32 line keeps its eight-digit shape.
         */
        fprintf(stderr, " pc=0x%016" PRIx64 " el=%d\n", env->pc,
                extract32(env->pstate, 2, 2));
    } else {
        fprintf(stderr, " pc=0x%08x\n", env ? env->regs[15] : 0);
    }
    fflush(stderr);
    if (cp_mmio.stop) {
        _exit(2);
    }
}

static bool cp_first_seen(hwaddr addr)
{
    for (unsigned i = 0; i < cp_mmio.logged; i++) {
        if (cp_mmio.seen[i] == addr) {
            return false;
        }
    }
    if (cp_mmio.logged == CP_MAX_LOGGED) {
        return false;
    }
    cp_mmio.seen[cp_mmio.logged++] = addr;
    return true;
}

static uint64_t cp_unmapped_read(void *opaque, hwaddr addr, unsigned size)
{
    if (cp_mmio.stop || cp_first_seen(addr)) {
        cp_unmapped(addr, size, "read", 0);
    }
    return 0;
}

static void cp_unmapped_write(void *opaque, hwaddr addr, uint64_t val, unsigned size)
{
    if (cp_mmio.stop || cp_first_seen(addr)) {
        cp_unmapped(addr, size, "write", val);
    }
}

static const MemoryRegionOps cp_unmapped_ops = {
    .read = cp_unmapped_read,
    .write = cp_unmapped_write,
    .endianness = DEVICE_NATIVE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
};

/*
 * [A] Minimal plain register file, duplicated from the main machine's
 * a6700_create_regs (same address/size/layout; same IP block on the CP LSI is
 * assumed, not proven). Reads return what was written; the only readiness side
 * effect is the SCU PLL lock bit (see cp_regs_read), so any other poll on a
 * hardware-set status bit would spin. setclr: 16-byte groups of
 * {DATA +0x0, SET +0x4, CLR +0x8}.
 */
typedef struct CpRegs {
    MemoryRegion mr;
    uint32_t *r;
    hwaddr base;
    bool setclr;
} CpRegs;

/*
 * [O] SCU PLL0..PLL7 range. The CP code (0xb589b2..0xb58a9c) reads a word here,
 * ORs bit 27 and writes it back, then polls bit 24; the main machine's av-cam
 * 0x12a2330 does the same at +0x0. Because the guest read-modify-writes these
 * words, they are plain storage, not the SET/CLR aliases of the surrounding
 * clock groups. No PLL/VCO is modelled: a requested PLL reports lock (bit 24)
 * on the next read. This is a readiness contract only, not a clock rate.
 */
static bool cp_is_scu_pll(hwaddr abs)
{
    return abs >= 0xF1388100 && abs < 0xF1388120;
}

static uint64_t cp_regs_read(void *opaque, hwaddr off, unsigned size)
{
    CpRegs *s = opaque;
    uint32_t v = s->r[off >> 2];

    if (cp_is_scu_pll(s->base + off) && (v & BIT(27))) {
        v |= BIT(24);
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void cp_regs_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CpRegs *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = (uint32_t)val;

    if (size != 4) {
        unsigned shift = (off & 3) * 8;
        uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;

        v = (s->r[word >> 2] & ~mask) | (((uint32_t)val << shift) & mask);
    }
    if (!s->setclr || cp_is_scu_pll(s->base + word)) {
        s->r[word >> 2] = v;
        return;
    }
    switch (word & 0xC) {
    case 0x0:
        s->r[word >> 2] = v;
        break;
    case 0x4:
        s->r[(word & ~0xFULL) >> 2] |= v;
        break;
    case 0x8:
        s->r[(word & ~0xFULL) >> 2] &= ~v;
        break;
    default:
        break;
    }
}

static const MemoryRegionOps cp_regs_ops = {
    .read = cp_regs_read,
    .write = cp_regs_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static MemoryRegion *cp_create_regs(MemoryRegion *sysmem, const char *name,
                                    hwaddr base, hwaddr size, bool setclr)
{
    CpRegs *s = g_new0(CpRegs, 1);

    s->setclr = setclr;
    s->base = base;
    s->r = g_new0(uint32_t, size / 4);
    memory_region_init_io(&s->mr, NULL, &cp_regs_ops, s, name, size);
    memory_region_add_subregion_overlap(sysmem, base, &s->mr, 1);
    return &s->mr;
}

/*
 * [A] A second view of an existing CpRegs storage (E9272 [I], E9277 §5). A
 * MemoryRegion has exactly one container, so one storage at two addresses is
 * expressed as a QEMU alias region with offset 0 that forwards every access
 * to the one storage's ops and array: no second register file is created, and
 * a write through either view reads back through the other. Used only for the
 * AIF/AIC pairs that both cp-tdlaif-ports and cp-camtdl-ports cover, and only
 * then (one pair = one storage at the AIF base, one alias at the AIC base).
 */
static void cp_alias_regs(MemoryRegion *sysmem, const char *name, hwaddr base,
                          MemoryRegion *orig, hwaddr size)
{
    MemoryRegion *alias = g_new0(MemoryRegion, 1);

    memory_region_init_alias(alias, NULL, name, orig, 0, size);
    memory_region_add_subregion_overlap(sysmem, base, alias, 1);
}

/*
 * [A] cp-zpd-window's one page (CP_ZPD_BASE above): plain stored words like
 * CpRegs, except the +0x904 status/ack word, which reads 0 and discards
 * writes (logged once, no storage). E9260 §4.2/§7: the only accessor
 * 0x772690 reads the word, writes it back and dispatches it, so a stored
 * write would be read back and re-dispatched on every poll. A discarded write
 * leaves the storage untouched, so a read-back can never re-arm that ack.
 */
typedef struct CpZpdPage {
    MemoryRegion mr;
    uint32_t *r;
    bool ack_write_logged;
} CpZpdPage;

static uint64_t cp_zpd_read(void *opaque, hwaddr off, unsigned size)
{
    CpZpdPage *s = opaque;
    uint32_t v = (off & ~3ULL) == CP_ZPD_ACK_OFF ? 0 : s->r[off >> 2];

    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void cp_zpd_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CpZpdPage *s = opaque;
    hwaddr word = off & ~3ULL;
    uint32_t v = (uint32_t)val;

    if (word == CP_ZPD_ACK_OFF) {
        if (!s->ack_write_logged) {
            s->ack_write_logged = true;
            fprintf(stderr, "a6700-cp: zpd +0x904 write val=0x%08x discarded "
                    "(status/ack word reads 0, no storage)\n", v);
            fflush(stderr);
        }
        return;
    }
    if (size != 4) {
        unsigned shift = (off & 3) * 8;
        uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;

        v = (s->r[word >> 2] & ~mask) | (((uint32_t)val << shift) & mask);
    }
    s->r[word >> 2] = v;
}

static const MemoryRegionOps cp_zpd_ops = {
    .read = cp_zpd_read,
    .write = cp_zpd_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cp_create_zpd(MemoryRegion *sysmem)
{
    CpZpdPage *s = g_new0(CpZpdPage, 1);

    s->r = g_new0(uint32_t, CP_ZPD_PAGE / 4);
    memory_region_init_io(&s->mr, NULL, &cp_zpd_ops, s, "cp-zpd-window",
                          CP_ZPD_PAGE);
    memory_region_add_subregion_overlap(sysmem, CP_ZPD_BASE, &s->mr, 1);
}

/*
 * [A] cp-pcie-ep=respond: the four-byte handshake cell the loader waits on
 * (CP_PCIE_EP_* above). It is one 4-byte IO region and one alias of it at the
 * loader's 0x8_00107F00, so the 32-bit PA and the aliased view share one word.
 * Reads return JUMP while the stored word is STBY; every other read returns
 * the stored word. No interrupt, queue, link state or timing is modelled.
 */
typedef struct CpPcieEp {
    MemoryRegion mr;
    uint32_t word;
} CpPcieEp;

static uint64_t cp_pcie_ep_read(void *opaque, hwaddr off, unsigned size)
{
    CpPcieEp *s = opaque;
    uint32_t v = s->word;

    if (v == CP_PCIE_EP_STBY) {
        v = CP_PCIE_EP_JUMP;
    }
    return (v >> ((off & 3) * 8)) & MAKE_64BIT_MASK(0, size * 8);
}

static void cp_pcie_ep_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CpPcieEp *s = opaque;
    unsigned shift = (off & 3) * 8;
    uint32_t mask = MAKE_64BIT_MASK(0, size * 8) << shift;

    s->word = (s->word & ~mask) | (((uint32_t)val << shift) & mask);
}

static const MemoryRegionOps cp_pcie_ep_ops = {
    .read = cp_pcie_ep_read,
    .write = cp_pcie_ep_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void cp_create_pcie_ep(MemoryRegion *sysmem)
{
    CpPcieEp *s = g_new0(CpPcieEp, 1);
    MemoryRegion *alias = g_new0(MemoryRegion, 1);

    memory_region_init_io(&s->mr, NULL, &cp_pcie_ep_ops, s, "cp.pcie-ep",
                          CP_PCIE_EP_SIZE);
    memory_region_add_subregion_overlap(sysmem, CP_PCIE_EP_ADDR, &s->mr, 1);
    memory_region_init_alias(alias, NULL, "cp.pcie-ep-alias", &s->mr, 0,
                             CP_PCIE_EP_SIZE);
    memory_region_add_subregion_overlap(sysmem, CP_PCIE_EP_ALIAS, alias, 1);
}

/* cp-link publish hooks, implemented with the link endpoint further below. */
static void cp_link_publish(CpLinkChardev *l, uint32_t off,
                            const uint8_t *bytes, uint32_t len);
static bool cp_link_publish_flush(CpLinkChardev *l);

/*
 * The opt-in cp-dmac-model device (contract comment at the CP_DMAC_* defines).
 * One CpDmac per machine, created by cp_create_dmac_model below; its peer
 * shadow is a plain buffer the model owns, deliberately never registered as a
 * guest MemoryRegion.
 */
typedef struct CpDmacCopy {
    uint64_t local;      /* resolved CP DRAM address */
    uint32_t shadow;     /* resolved peer shadow offset */
    uint32_t len;
} CpDmacCopy;

typedef struct CpDmac {
    MemoryRegion mr;
    uint32_t status[2];                    /* bank A/B: bit q done, 16+q abort */
    bool armed[2][CP_DMAC_NQUEUE];        /* kick latched (C5) */
    uint32_t slot[2][CP_DMAC_NQUEUE][CP_DMAC_SLOT_WORDS];
    uint8_t *peer;                         /* model-internal, never guest-mapped */
    CpLinkChardev *link;                   /* cp-link endpoint; NULL = off */
    qemu_irq irq;                          /* INTID 403, level */
    hwaddr logged[CP_MAX_LOGGED];          /* (off << 1)|is_write, logged once */
    unsigned nlogged;
} CpDmac;

static void cp_dmac_log(const char *fmt, ...) G_GNUC_PRINTF(1, 2);

static void cp_dmac_log(const char *fmt, ...)
{
    ARMCPU *cpu = ARM_CPU(current_cpu);
    CPUARMState *env = cpu ? &cpu->env : NULL;
    va_list ap;

    fputs("a6700-cp: cp-dmac: ", stderr);
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    /* Pin the guest that made the access, exactly as cp_unmapped does. */
    if (env) {
        if (is_a64(env)) {
            fprintf(stderr, " pc=0x%016" PRIx64, env->pc);
        } else {
            fprintf(stderr, " pc=0x%08x", env->regs[15]);
        }
    }
    fputc('\n', stderr);
    fflush(stderr);
}

static bool cp_dmac_first(CpDmac *s, hwaddr off, bool is_write)
{
    hwaddr key = (off << 1) | (is_write ? 1 : 0);
    unsigned i;

    for (i = 0; i < s->nlogged; i++) {
        if (s->logged[i] == key) {
            return false;
        }
    }
    if (s->nlogged == CP_MAX_LOGGED) {
        return false;
    }
    s->logged[s->nlogged++] = key;
    return true;
}

static void cp_dmac_unmodelled_read(CpDmac *s, hwaddr w)
{
    if (cp_dmac_first(s, w, false)) {
        cp_dmac_log("read of unmodelled word +0x%03llx -> 0 (logged once)",
                    (unsigned long long)w);
    }
}

static void cp_dmac_unmodelled_write(CpDmac *s, hwaddr w, uint32_t val)
{
    if (cp_dmac_first(s, w, true)) {
        cp_dmac_log("refused write of unmodelled word +0x%03llx val 0x%x "
                    "(no state change)", (unsigned long long)w, val);
    }
}

/* [O]/C10+C16: guest-owned ranges a peer-supplied bank-B destination refuses. */
static const struct {
    hwaddr start;
    uint64_t len;
    const char *name;
} cp_dmac_protected[] = {
    { 0x03F80000ULL, 0x00080000ULL, "ring pages" },
    { 0x011DFA00ULL, 0x60ULL, "command-list buffer" },
    { 0x011A729CULL, 0x19CULL, "DMAC config/context" },
    { 0x016ADE20ULL, 0x420ULL, "ring/send contexts and DMAC status table" },
    { 0x019CA558ULL, 0x20ULL, "link flags" },
};

static bool cp_dmac_ranges_overlap(uint64_t a, uint64_t alen,
                                   uint64_t b, uint64_t blen)
{
    return a < b + blen && b < a + alen;
}

static bool cp_dmac_local_ok(uint64_t addr, uint32_t len)
{
    return addr < CP_DMAC_LOCAL_SIZE && len <= CP_DMAC_LOCAL_SIZE - addr;
}

/* C15: a peer operand's high word must be 8 and its page index 0..3. */
static bool cp_dmac_peer_off(uint64_t addr, uint32_t len, uint32_t *off)
{
    uint64_t low = addr & 0xFFFFFFFFULL;

    if ((addr >> 32) != 8 || low < 0x03F80000ULL || low >= 0x04000000ULL) {
        return false;
    }
    if (len > CP_DMAC_PEER_SIZE - (low - 0x03F80000ULL)) {
        return false;
    }
    *off = (uint32_t)(low - 0x03F80000ULL);
    return true;
}

static void cp_dmac_update_irq(CpDmac *s)
{
    qemu_set_irq(s->irq, s->status[0] != 0 || s->status[1] != 0);
}

/*
 * E9239 section 7.4 executor, two passes: validate the whole list first,
 * then the caller copies, so a refusal never moves a byte (C11). Returns
 * NULL with the copy plan filled into copies[] and *ncopies when the list
 * executes; otherwise a static reason string for the abort log.
 */
static const char *cp_dmac_plan(CpDmac *s, unsigned bank, uint64_t llp,
                                CpDmacCopy *copies, unsigned *ncopies)
{
    unsigned i, n = 0, k;
    static char reason[160];

    if (llp >= CP_DMAC_LOCAL_SIZE) {
        snprintf(reason, sizeof(reason),
                 "list entry 0 at 0x%llx is outside CP DRAM",
                 (unsigned long long)llp);
        return reason;
    }
    for (i = 0; ; i++) {
        uint32_t entry[6];
        uint64_t ea, src, dst;
        uint32_t kind, len, off;

        if (i >= CP_DMAC_LIST_CAP) {
            snprintf(reason, sizeof(reason),
                     "no kind 6/9 terminator within %u entries",
                     (unsigned)CP_DMAC_LIST_CAP);
            return reason;
        }
        ea = llp + 0x18ULL * i;
        if (ea + 0x18ULL > CP_DMAC_LOCAL_SIZE) {
            snprintf(reason, sizeof(reason),
                     "list entry %u at 0x%llx is outside CP DRAM",
                     i, (unsigned long long)ea);
            return reason;
        }
        address_space_rw(&address_space_memory, ea, MEMTXATTRS_UNSPECIFIED,
                         entry, 0x18, false);
        kind = entry[0];
        len = entry[1];
        src = (uint64_t)entry[2] | (uint64_t)entry[3] << 32;
        dst = (uint64_t)entry[4] | (uint64_t)entry[5] << 32;
        switch (kind) {
        case 6:
            *ncopies = n;
            return NULL;                /* stop/link element: no copy */
        case 1:
        case 9:
            break;                      /* data copies, 9 = last data element */
        default:
            snprintf(reason, sizeof(reason),
                     "entry %u kind %u is not 1, 9 or 6", i, kind);
            return reason;
        }
        if (len == 0 || len > CP_DMAC_MAX_LEN) {
            snprintf(reason, sizeof(reason),
                     "entry %u len 0x%x is 0 or above 0x100000", i, len);
            return reason;
        }
        if (bank == 0) {
            /* C9: bank A is local -> peer; a local dst is the loopback. */
            if (!cp_dmac_local_ok(src, len)) {
                snprintf(reason, sizeof(reason),
                         "entry %u src 0x%llx is not CP DRAM [0, 0x10000000)",
                         i, (unsigned long long)src);
                return reason;
            }
            if (!cp_dmac_peer_off(dst, len, &off)) {
                snprintf(reason, sizeof(reason),
                         "entry %u dst 0x%llx is not the peer page set "
                         "0x8_03f80000..0x8_03ffffff",
                         i, (unsigned long long)dst);
                return reason;
            }
            copies[n].local = src;
            copies[n].shadow = off;
        } else {
            /* C10: bank B is peer -> local, dst never guest-owned. */
            if (!cp_dmac_peer_off(src, len, &off)) {
                snprintf(reason, sizeof(reason),
                         "entry %u src 0x%llx is not the peer page set "
                         "0x8_03f80000..0x8_03ffffff",
                         i, (unsigned long long)src);
                return reason;
            }
            if (!cp_dmac_local_ok(dst, len)) {
                snprintf(reason, sizeof(reason),
                         "entry %u dst 0x%llx is not CP DRAM [0, 0x10000000)",
                         i, (unsigned long long)dst);
                return reason;
            }
            for (k = 0; k < ARRAY_SIZE(cp_dmac_protected); k++) {
                if (cp_dmac_ranges_overlap(dst, len,
                                           cp_dmac_protected[k].start,
                                           cp_dmac_protected[k].len)) {
                    snprintf(reason, sizeof(reason),
                             "entry %u dst 0x%llx overlaps the guest-owned %s",
                             i, (unsigned long long)dst,
                             cp_dmac_protected[k].name);
                    return reason;
                }
            }
            copies[n].local = dst;
            copies[n].shadow = off;
        }
        copies[n].len = len;
        n++;
        if (kind == 9) {
            *ncopies = n;
            return NULL;                /* last data element: copy then break */
        }
    }
}

static uint64_t cp_dmac_do_copies(CpDmac *s, unsigned bank,
                                  const CpDmacCopy *copies, unsigned n)
{
    uint8_t buf[0x100];
    uint64_t total = 0;
    unsigned k;

    for (k = 0; k < n; k++) {
        uint64_t local = copies[k].local;
        uint32_t shadow = copies[k].shadow, left = copies[k].len;

        while (left) {
            uint32_t chunk = MIN(left, (uint32_t)sizeof(buf));

            if (bank == 0) {
                address_space_rw(&address_space_memory, local,
                                 MEMTXATTRS_UNSPECIFIED, buf, chunk, false);
                memcpy(s->peer + shadow, buf, chunk);
            } else {
                memcpy(buf, s->peer + shadow, chunk);
                address_space_rw(&address_space_memory, local,
                                 MEMTXATTRS_UNSPECIFIED, buf, chunk, true);
            }
            local += chunk;
            shadow += chunk;
            left -= chunk;
        }
        if (bank == 0) {
            cp_dmac_log("copy bank A entry %u: local 0x%08llx -> peer shadow "
                        "0x%05x len 0x%x", k, (unsigned long long)copies[k].local,
                        copies[k].shadow, copies[k].len);
            /*
             * cp-link: the bytes the model just placed in its peer shadow are
             * what the peer page holds, so they leave as one ordered WRITE
             * frame part (space AP, PA 0x403f80000 + shadow offset).  The
             * frame is flushed after the whole list, and a refusal is visible
             * without changing the copy that already happened.
             */
            if (s->link) {
                cp_link_publish(s->link, copies[k].shadow,
                                s->peer + copies[k].shadow, copies[k].len);
            }
        } else {
            cp_dmac_log("copy bank B entry %u: peer shadow 0x%05x -> local "
                        "0x%08llx len 0x%x", k, copies[k].shadow,
                        (unsigned long long)copies[k].local, copies[k].len);
        }
        total += copies[k].len;
    }
    return total;
}

static void cp_dmac_issue(CpDmac *s, unsigned bank, uint32_t q)
{
    CpDmacCopy copies[CP_DMAC_LIST_CAP];
    unsigned ncopies = 0;
    const char *reason;
    uint64_t llp, total;

    if (q >= CP_DMAC_NQUEUE) {
        cp_dmac_log("refused issue bank %c q %u: q is outside 0..7 "
                    "(no state change)", bank ? 'B' : 'A', q);
        return;
    }
    /* C13: the guest serialises submits; a second issue while the queue's
     * completion is uncleared is a protocol error, never queued. */
    if (s->status[bank] & ((1u << q) | (1u << (16 + q)))) {
        cp_dmac_log("refused issue bank %c q %u: a completion is still "
                    "uncleared (no queueing)", bank ? 'B' : 'A', q);
        return;
    }
    if (!s->armed[bank][q]) {
        cp_dmac_log("refused issue bank %c q %u: the queue was never kicked "
                    "(no state change)", bank ? 'B' : 'A', q);
        return;
    }
    /* C7: list mode only; the inline form (control 8) is never half-executed. */
    if (s->slot[bank][q][0] != 0x300) {
        cp_dmac_log("refused issue bank %c q %u: control 0x%08x is not the "
                    "list form 0x300 (not half-executed)",
                    bank ? 'B' : 'A', q, s->slot[bank][q][0]);
        return;
    }
    llp = s->slot[bank][q][7] | (uint64_t)s->slot[bank][q][8] << 32;
    cp_dmac_log("issue bank %c q %u", bank ? 'B' : 'A', q);
    reason = cp_dmac_plan(s, bank, llp, copies, &ncopies);
    if (reason) {
        s->status[bank] |= 1u << (16 + q);
        cp_dmac_update_irq(s);
        cp_dmac_log("abort bank %c q %u: %s; no copy performed; status 0x%08x, "
                    "INTID %d line %d", bank ? 'B' : 'A', q, reason,
                    s->status[bank], CP_DMAC_INTID,
                    s->status[0] != 0 || s->status[1] != 0);
        return;
    }
    total = cp_dmac_do_copies(s, bank, copies, ncopies);
    if (bank == 0 && s->link && !cp_link_publish_flush(s->link)) {
        cp_dmac_log("bank A q %u: the peer link refused the WRITE frame; the "
                    "copy stays in the model shadow and nothing was published",
                    q);
    }
    s->status[bank] |= 1u << q;
    cp_dmac_update_irq(s);
    cp_dmac_log("done bank %c q %u: %u entries, %llu bytes; status 0x%08x, "
                "INTID %d line %d", bank ? 'B' : 'A', q, ncopies,
                (unsigned long long)total, s->status[bank], CP_DMAC_INTID,
                s->status[0] != 0 || s->status[1] != 0);
}

static uint32_t cp_dmac_word_read(CpDmac *s, hwaddr w)
{
    unsigned bank, q, block;

    if (w == 0x04c || w == 0x0a0) {
        return s->status[w == 0x0a0];
    }
    if ((w >= 0x128 && w < 0x148) || (w >= 0x168 && w < 0x188)) {
        bank = w >= 0x168;
        q = (w - (bank ? 0x168 : 0x128)) >> 2;
        return s->armed[bank][q] ? 1 : 0;
    }
    if (w >= 0x200 && w < CP_DMAC_WINDOW) {
        block = (w - 0x200) >> 8;
        return s->slot[block & 1][block >> 1][(w & 0xff) >> 2];
    }
    cp_dmac_unmodelled_read(s, w);
    return 0;
}

static void cp_dmac_word_write(CpDmac *s, hwaddr w, uint32_t val)
{
    unsigned bank, q, block;

    if (w == 0x010 || w == 0x030) {
        cp_dmac_issue(s, w == 0x030, val);
        return;
    }
    if (w == 0x04c || w == 0x0a0) {
        /* [I] The census reads the status words only (E9239 section 2.2). */
        if (cp_dmac_first(s, w, true)) {
            cp_dmac_log("refused write of read-only status word +0x%03llx "
                        "(no state change)", (unsigned long long)w);
        }
        return;
    }
    if (w == 0x058 || w == 0x0ac) {
        bank = w == 0x0ac;
        s->status[bank] &= ~val;        /* C2: exactly the written bits, never stored */
        cp_dmac_update_irq(s);
        cp_dmac_log("clear bank %c <- 0x%08x: status 0x%08x, INTID %d line %d",
                    bank ? 'B' : 'A', val, s->status[bank], CP_DMAC_INTID,
                    s->status[0] != 0 || s->status[1] != 0);
        return;
    }
    if ((w >= 0x128 && w < 0x148) || (w >= 0x168 && w < 0x188)) {
        bank = w >= 0x168;
        q = (w - (bank ? 0x168 : 0x128)) >> 2;
        if (val == 1) {
            s->armed[bank][q] = true;   /* C5: armed only, never a transfer */
            cp_dmac_log("kick bank %c q %u -> armed (no transfer)",
                        bank ? 'B' : 'A', q);
        } else if (cp_dmac_first(s, w, true)) {
            cp_dmac_log("refused kick bank %c q %u <- 0x%x: the firmware "
                        "writes 1 only", bank ? 'B' : 'A', q, val);
        }
        return;
    }
    if (w >= 0x200 && w < CP_DMAC_WINDOW) {
        block = (w - 0x200) >> 8;
        bank = block & 1;
        q = block >> 1;
        s->slot[bank][q][(w & 0xff) >> 2] = val;
        if ((w & 0xff) == 0) {
            cp_dmac_log("control bank %c q %u <- 0x%08x",
                        bank ? 'B' : 'A', q, val);
        }
        return;
    }
    cp_dmac_unmodelled_write(s, w, val);
}

static uint64_t cp_dmac_read(void *opaque, hwaddr off, unsigned size)
{
    CpDmac *s = opaque;

    /* [O] Every measured access is an aligned 4- or 8-byte word (ldr/str and
     * the strd of the llp pair at slot +0x1C). */
    if (size == 4 && (off & 3) == 0) {
        return cp_dmac_word_read(s, off);
    }
    if (size == 8 && (off & 3) == 0) {
        return cp_dmac_word_read(s, off)
               | (uint64_t)cp_dmac_word_read(s, off + 4) << 32;
    }
    if (cp_dmac_first(s, off, false)) {
        cp_dmac_log("refused read +0x%03llx size %u: not an aligned 4/8-byte "
                    "word -> 0", (unsigned long long)off, size);
    }
    return 0;
}

static void cp_dmac_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CpDmac *s = opaque;

    if (size == 4 && (off & 3) == 0) {
        cp_dmac_word_write(s, off, (uint32_t)val);
        return;
    }
    if (size == 8 && (off & 3) == 0) {
        cp_dmac_word_write(s, off, (uint32_t)val);
        cp_dmac_word_write(s, off + 4, (uint32_t)(val >> 32));
        return;
    }
    if (cp_dmac_first(s, off, true)) {
        cp_dmac_log("refused write +0x%03llx size %u val 0x%llx: not an "
                    "aligned 4/8-byte word", (unsigned long long)off, size,
                    (unsigned long long)val);
    }
}

static const MemoryRegionOps cp_dmac_ops = {
    .read = cp_dmac_read,
    .write = cp_dmac_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 8 },
    .impl = { .min_access_size = 1, .max_access_size = 8 },
};

static CpDmac *cp_create_dmac_model(MemoryRegion *sysmem, qemu_irq irq)
{
    CpDmac *s = g_new0(CpDmac, 1);

    s->irq = irq;
    s->peer = g_malloc0(CP_DMAC_PEER_SIZE);
    memory_region_init_io(&s->mr, NULL, &cp_dmac_ops, s,
                          "cp.pcie-dmac-model", CP_DMAC_WINDOW);
    memory_region_add_subregion_overlap(sysmem, CP_DMAC_BASE, &s->mr, 1);
    cp_dmac_log("model on 0xF6780000: measured set 0x1200 bytes (C1-C16, "
                "fail-closed); peer shadow 0x80000 bytes separate from guest "
                "DRAM; INTID 403 line wired");
    return s;
}

/*
 * ---------------------------------------------------------------------------
 * cp-link=<chardev id>: the typed CP <-> AP link transport (E9254)
 * ---------------------------------------------------------------------------
 * Header, magic, version and the HELLO/ACK/NACK/ERROR bodies are those of
 * tools/research/a6700_link.py; WRITE/READ_REQ/READ_RESP/BELL are the shapes
 * docs/evidence/9241-a6700-cp-link-ap.md section 3 pins for the AP endpoint.
 * This side sends HELLO with role CP (2) and accepts only a peer HELLO with
 * role AP (1); no frame is applied before the handshake.  The outbound path
 * never waits for the peer: a short or refused qemu_chr_fe_write parks the
 * remainder in a bounded backlog that a 1 ms virtual-time timer retries, the
 * same non-blocking pattern as the AP endpoint (E9241 section 2.2/E9226 6.3),
 * and an overflow fails the link visibly instead of blocking the vCPU.
 *
 * Address spaces.  The wire's space names the receiver's memory, as on the AP
 * side (E9241 section 3.4):
 *
 *   CP_RING (0) + PA 0x03F8xxxx  -> the CP's own ring pages in guest DRAM
 *                                   (0x03F80000..0x03FFFFFF), never the shadow;
 *   AP (1)      + PA 0x403F8xxxx -> the model-internal peer shadow: the CP's
 *                                   copy of the AP page that the DMAC resolves
 *                                   from the 0x8_03F8xxxx peer operands, so a
 *                                   later bank-B list reads what the peer wrote;
 *   CP_POOL (2)                  -> READ_REQ only, served from CP DRAM.
 *
 * The two memories stay separate: a CP_RING write never reaches the shadow and
 * a shadow write never reaches guest DRAM (the loopback guard of E9215
 * section 8 and E9240 section 5.6).  A CP_RING write must not touch a word the
 * CP owns on its own page (E9240 section 5.4): the two heads, the two const
 * words and the two indices; the tails, slots and peer flags are writable.
 * The BELL frame raises the decoded AP doorbell line - INTID 290 for ch 0 and
 * 289 for ch 1, both edge, core 0 (E9240 section 1.3) - and nothing else ever
 * raises it: no status bit, no GPIO pin is derived from a frame.
 */
#define CP_LINK_MAGIC            0x4C41U     /* "AL", little endian */
#define CP_LINK_VERSION          1
#define CP_LINK_HEADER_SIZE      16
#define CP_LINK_MAX_PAYLOAD      0x1000      /* the CP send core's len <= 0x1000 */
#define CP_LINK_MIN_PAYLOAD      64
#define CP_LINK_RX_MAX           (CP_LINK_HEADER_SIZE + CP_LINK_MAX_PAYLOAD)

#define CP_LINK_F_HELLO          0x01
#define CP_LINK_F_ACK            0x02
#define CP_LINK_F_NACK           0x03
#define CP_LINK_F_ERROR          0x04
#define CP_LINK_F_BELL           0x20        /* Doorbell body: ch,kind,level */
#define CP_LINK_F_WRITE          0x30
#define CP_LINK_F_READ_REQ       0x31
#define CP_LINK_F_READ_RESP      0x32

#define CP_LINK_FLAG_ACK_REQ     0x0001U
#define CP_LINK_FLAG_MASK        0x0001U

#define CP_LINK_ROLE_AP          1
#define CP_LINK_ROLE_CP          2

#define CP_LINK_SPACE_CP_RING    0
#define CP_LINK_SPACE_AP         1
#define CP_LINK_SPACE_CP_POOL    2

#define CP_LINK_MAX_PARTS        4
#define CP_LINK_PART_SIZE        16          /* {u64 pa, u32 len, u32 rsv} */
#define CP_LINK_WRITE_HDR        8           /* space, nparts, 6 reserved */
#define CP_LINK_READ_REQ_SIZE    24
#define CP_LINK_READ_RESP_HDR    8           /* id, status, len */
#define CP_LINK_BELL_SIZE        4

/* Bounded outbound backlog (the AP endpoint's bound and retry interval). */
#define CP_LINK_TXQ_MAX          (8 * 1024)
#define CP_LINK_TX_RETRY_NS      1000000ULL
/* [A] The doorbell line is held 1 ms so an edge- or level-configured GIC
 * input both see exactly one event; the decoded contract is edge (E9240 1.3). */
#define CP_LINK_BELL_HOLD_NS     1000000ULL

#define CP_LINK_RING_BASE        0x03F80000ULL
#define CP_LINK_RING_END         0x04000000ULL
#define CP_LINK_PAGE_SIZE        CP_DMAC_PEER_SIZE / 4     /* one 128 KiB page */
#define CP_LINK_AP_PAGE_BASE     0x403F80000ULL
#define CP_LINK_AP_PAGE_END      0x404000000ULL
#define CP_LINK_DRAM_SIZE        CP_DMAC_LOCAL_SIZE

/* [O] E9240 section 1.3: INTID 290 (ch 0) / 289 (ch 1), edge, core 0. */
#define CP_LINK_INTID_CH0        290
#define CP_LINK_INTID_CH1        289
/* The GIC's external input line is SPI = INTID - 32 (E9246 CP_DMAC_SPI). */
#define CP_LINK_SPI_CH0          (CP_LINK_INTID_CH0 - 32)
#define CP_LINK_SPI_CH1          (CP_LINK_INTID_CH1 - 32)

struct CpLinkChardev {
    CharBackend chr;
    CpDmac *dmac;               /* peer-shadow owner; NULL when the model is off */
    qemu_irq bell[2];           /* GIC input lines of INTID 290 / 289 */
    QEMUTimer *tx_timer;
    QEMUTimer *bell_timer[2];
    uint8_t rx[CP_LINK_RX_MAX];
    size_t rx_len;
    uint32_t tx_seq, rx_seq;
    bool opened, hello_sent, ready, failed;
    /*
     * Bounded outbound backlog.  Every send site runs under the BQL (the
     * chardev handlers, the DMAC issue path and the drain timer), so it needs
     * no lock of its own.
     */
    uint8_t txq[CP_LINK_TXQ_MAX];
    size_t txq_len;
    unsigned txq_frames;
    unsigned txq_overflows;
    /* one pending outbound WRITE batch (parts, then their bytes) */
    unsigned nparts;
    uint64_t part_pa[CP_LINK_MAX_PARTS];
    uint32_t part_len[CP_LINK_MAX_PARTS];
    uint8_t tx_data[CP_LINK_MAX_PAYLOAD];
    size_t tx_len;
    unsigned writes_in, writes_out, reads_served, bells_in, errors;
    unsigned shadow_writes, bad_writes;
    unsigned bell_count[2], bell_holds[2];
    struct CpLinkBellCtx {
        struct CpLinkChardev *l;
        unsigned ch;
    } bell_ctx[2];
};

/* [O] E9240 section 5.4: the words the CP owns on its own ring page. */
static const struct {
    uint32_t off;
    const char *name;
} cp_link_protected[] = {
    { 0x0000, "the LOW head word (no decoded writer: guest-owned)" },
    { 0x1CE0, "the LOW const word" },
    { 0x1CE4, "the LOW send index" },
    { 0x2000, "the HIGH head word" },
    { 0x3CE0, "the HIGH const word" },
    { 0x3CE4, "the HIGH receive index" },
};

static void cp_link_fail(CpLinkChardev *l, const char *why);

static void cp_link_failf(CpLinkChardev *l, const char *fmt, ...)
    G_GNUC_PRINTF(2, 3);

static void cp_link_failf(CpLinkChardev *l, const char *fmt, ...)
{
    char why[200];
    va_list ap;

    va_start(ap, fmt);
    vsnprintf(why, sizeof(why), fmt, ap);
    va_end(ap);
    cp_link_fail(l, why);
}

static bool cp_link_txq_push(CpLinkChardev *l, const uint8_t *frame,
                             uint32_t len)
{
    if (l->txq_len + len > CP_LINK_TXQ_MAX) {
        return false;
    }
    memcpy(l->txq + l->txq_len, frame, len);
    l->txq_len += len;
    l->txq_frames++;
    if (l->txq_frames <= 8 || l->txq_frames % 100 == 0) {
        error_printf("a6700-cp-link: peer is not taking bytes: frame buffered "
                     "(%zu bytes pending, %u buffered so far)\n",
                     l->txq_len, l->txq_frames);
    }
    return true;
}

static void cp_link_txq_drain(CpLinkChardev *l)
{
    while (l->txq_len && !l->failed && l->opened) {
        int n = qemu_chr_fe_write(&l->chr, l->txq, l->txq_len);

        if (n <= 0) {
            break;                /* EAGAIN, or the chardev died (CLOSED follows) */
        }
        memmove(l->txq, l->txq + n, l->txq_len - n);
        l->txq_len -= n;
    }
    if (l->txq_len && !l->failed && l->opened) {
        timer_mod(l->tx_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  CP_LINK_TX_RETRY_NS);
    }
}

static void cp_link_txq_tick(void *opaque)
{
    cp_link_txq_drain(opaque);
}

static bool cp_link_send(CpLinkChardev *l, uint8_t type, const uint8_t *body,
                         uint32_t len)
{
    uint8_t frame[CP_LINK_RX_MAX];
    uint32_t total;
    int n;

    if (l->failed || !l->opened || len > CP_LINK_MAX_PAYLOAD) {
        return false;
    }
    stw_le_p(frame + 0, CP_LINK_MAGIC);
    frame[2] = CP_LINK_VERSION;
    frame[3] = type;
    stw_le_p(frame + 4, 0);                    /* flags: none set */
    stw_le_p(frame + 6, CP_LINK_HEADER_SIZE);
    stl_le_p(frame + 8, l->tx_seq);
    stl_le_p(frame + 12, len);
    memcpy(frame + CP_LINK_HEADER_SIZE, body, len);
    total = CP_LINK_HEADER_SIZE + len;

    if (l->txq_len) {
        /* Keep the stream in order: never write past a buffered frame. */
        if (!cp_link_txq_push(l, frame, total)) {
            goto overflow;
        }
    } else {
        n = qemu_chr_fe_write(&l->chr, frame, total);
        if (n < 0) {
            n = 0;                 /* EAGAIN: the whole frame is buffered */
        }
        if (n != (int)total && !cp_link_txq_push(l, frame + n, total - n)) {
            goto overflow;
        }
    }
    l->tx_seq++;
    if (l->txq_len) {
        cp_link_txq_drain(l);
    }
    return true;

overflow:
    l->txq_overflows++;
    error_printf("a6700-cp-link: outbound backlog is full (%zu of %d bytes "
                 "pending, overflow %u): the %u-byte %s frame is refused and "
                 "the link is closed\n", l->txq_len, CP_LINK_TXQ_MAX,
                 l->txq_overflows, total,
                 type == CP_LINK_F_HELLO ? "HELLO" :
                 type == CP_LINK_F_ACK ? "ACK" :
                 type == CP_LINK_F_WRITE ? "WRITE" :
                 type == CP_LINK_F_READ_RESP ? "READ_RESP" :
                 type == CP_LINK_F_BELL ? "BELL" : "ERROR");
    l->failed = true;
    l->rx_len = 0;
    return false;
}

static void cp_link_send_error(CpLinkChardev *l, const char *why)
{
    uint8_t body[4 + 120];
    size_t n = strlen(why);

    if (n > sizeof(body) - 4) {
        n = sizeof(body) - 4;
    }
    stw_le_p(body + 0, 1);                     /* [A] code 1: protocol */
    stw_le_p(body + 2, n);
    memcpy(body + 4, why, n);
    cp_link_send(l, CP_LINK_F_ERROR, body, 4 + n);
}

/*
 * Page-relative offset of a CP_RING part, or a static reason.  The part must
 * lie inside one of the four 128 KiB pages and must not overlap a CP-owned
 * word of E9240 section 5.4.
 */
static const char *cp_link_cp_ring_off(uint64_t pa, uint32_t len,
                                       uint32_t *off)
{
    uint32_t page_off;
    unsigned i;

    if (pa < CP_LINK_RING_BASE || pa >= CP_LINK_RING_END) {
        return "PA is outside the CP ring pages 0x03f80000..0x03ffffff";
    }
    if (pa - CP_LINK_RING_BASE + len > CP_LINK_RING_END - CP_LINK_RING_BASE) {
        return "part runs past the last CP ring page";
    }
    page_off = (uint32_t)((pa - CP_LINK_RING_BASE) &
                          (CP_LINK_PAGE_SIZE - 1));
    if (page_off + len > CP_LINK_PAGE_SIZE) {
        return "part crosses a 128 KiB ring page boundary";
    }
    for (i = 0; i < ARRAY_SIZE(cp_link_protected); i++) {
        uint32_t w = cp_link_protected[i].off;

        if (page_off < w + 4 && w < page_off + len) {
            return cp_link_protected[i].name;
        }
    }
    *off = page_off;
    return NULL;
}

/*
 * All-or-nothing application of an inbound WRITE: every part is validated
 * (space, bounds, protected words) before any byte is written.  CP_RING lands
 * in guest DRAM, AP lands in the model's peer shadow.
 */
static bool cp_link_apply_write(CpLinkChardev *l, unsigned space,
                                const uint8_t *p, size_t plen)
{
    uint64_t pa[CP_LINK_MAX_PARTS];
    uint32_t len[CP_LINK_MAX_PARTS];
    uint32_t data_len = 0;
    const uint8_t *data;
    unsigned i, n;

    if (plen < CP_LINK_WRITE_HDR) {
        cp_link_fail(l, "WRITE body is shorter than 8 bytes");
        return false;
    }
    n = p[1];
    if (p[2] || p[3] || p[4] || p[5] || p[6] || p[7]) {
        cp_link_fail(l, "WRITE reserved bytes are not zero");
        return false;
    }
    if (n < 1 || n > CP_LINK_MAX_PARTS ||
        plen < CP_LINK_WRITE_HDR + n * CP_LINK_PART_SIZE) {
        cp_link_fail(l, "WRITE part count or length is invalid");
        return false;
    }
    data = p + CP_LINK_WRITE_HDR + n * CP_LINK_PART_SIZE;
    for (i = 0; i < n; i++) {
        const uint8_t *e = p + CP_LINK_WRITE_HDR + i * CP_LINK_PART_SIZE;

        pa[i] = ldq_le_p(e);
        len[i] = ldl_le_p(e + 8);
        if (ldl_le_p(e + 12) != 0) {
            cp_link_fail(l, "WRITE part reserved word is not zero");
            return false;
        }
        if (len[i] == 0 || len[i] > CP_LINK_MAX_PAYLOAD ||
            data_len > CP_LINK_MAX_PAYLOAD - len[i]) {
            cp_link_fail(l, "WRITE part length is invalid");
            return false;
        }
        data_len += len[i];
    }
    if (CP_LINK_WRITE_HDR + n * CP_LINK_PART_SIZE + data_len != plen) {
        cp_link_fail(l, "WRITE declares parts that do not match its body");
        return false;
    }
    if (space != CP_LINK_SPACE_CP_RING && space != CP_LINK_SPACE_AP) {
        cp_link_failf(l, "WRITE space %u is neither CP_RING nor the AP peer "
                      "page", space);
        return false;
    }
    if (space == CP_LINK_SPACE_AP && !l->dmac) {
        cp_link_fail(l, "WRITE into the peer shadow while cp-dmac-model is "
                     "off: there is no shadow to write");
        return false;
    }
    for (i = 0; i < n; i++) {
        if (space == CP_LINK_SPACE_CP_RING) {
            uint32_t off;
            const char *why = cp_link_cp_ring_off(pa[i], len[i], &off);

            if (why) {
                cp_link_failf(l, "WRITE PA 0x%" PRIx64 " len %u is refused: %s",
                              pa[i], len[i], why);
                return false;
            }
        } else if (pa[i] < CP_LINK_AP_PAGE_BASE ||
                   pa[i] >= CP_LINK_AP_PAGE_END ||
                   pa[i] - CP_LINK_AP_PAGE_BASE + len[i] >
                   CP_DMAC_PEER_SIZE) {
            cp_link_failf(l, "WRITE PA 0x%" PRIx64 " len %u is outside the "
                          "peer page set 0x%llx..0x%llx", pa[i], len[i],
                          (unsigned long long)CP_LINK_AP_PAGE_BASE,
                          (unsigned long long)(CP_LINK_AP_PAGE_END - 1));
            return false;
        }
    }
    for (i = 0; i < n; i++) {
        if (space == CP_LINK_SPACE_CP_RING) {
            address_space_rw(&address_space_memory, pa[i],
                             MEMTXATTRS_UNSPECIFIED, (void *)data, len[i],
                             true);
        } else {
            memcpy(l->dmac->peer + (pa[i] - CP_LINK_AP_PAGE_BASE), data,
                   len[i]);
            l->shadow_writes++;
        }
        data += len[i];
    }
    l->writes_in++;
    {
        unsigned j;
        char hex[3 * 32 + 1];
        const uint8_t *first = p + CP_LINK_WRITE_HDR +
                               n * CP_LINK_PART_SIZE;
        unsigned shown = MIN(len[0], 32U);

        for (j = 0; j < shown; j++) {
            snprintf(hex + j * 3, 4, "%02x ", first[j]);
        }
        hex[shown * 3] = '\0';
        error_printf("a6700-cp-link: WRITE #%u space %s parts %u:",
                     l->writes_in,
                     space == CP_LINK_SPACE_CP_RING ? "CP_RING" : "AP(shadow)",
                     n);
        for (j = 0; j < n; j++) {
            error_printf(" [PA 0x%" PRIx64 " len %u]", pa[j], len[j]);
        }
        error_printf(" first %u bytes: %s\n", shown, hex);
    }
    return true;
}

/* Answer one READ_REQ from CP DRAM (CP_RING ring pages or CP_POOL). */
static void cp_link_serve_read(CpLinkChardev *l, const uint8_t *p,
                               uint32_t plen)
{
    uint8_t body[CP_LINK_READ_RESP_HDR + CP_LINK_MAX_PAYLOAD];
    uint8_t *data = body + CP_LINK_READ_RESP_HDR;
    uint32_t id, len;
    unsigned space;
    uint64_t pa;

    if (plen != CP_LINK_READ_REQ_SIZE) {
        cp_link_fail(l, "READ_REQ body is not 24 bytes");
        return;
    }
    id = ldl_le_p(p);
    space = p[4];
    if (p[5] || p[6] || p[7] || ldl_le_p(p + 20) != 0) {
        cp_link_fail(l, "READ_REQ reserved bytes are not zero");
        return;
    }
    pa = ldq_le_p(p + 8);
    len = ldl_le_p(p + 16);
    if (space != CP_LINK_SPACE_CP_RING && space != CP_LINK_SPACE_CP_POOL) {
        cp_link_failf(l, "READ_REQ space %u is neither CP_RING nor CP_POOL",
                      space);
        return;
    }
    if (len == 0 || len > CP_LINK_MAX_PAYLOAD - CP_LINK_READ_RESP_HDR) {
        cp_link_failf(l, "READ_REQ length %u is outside 1..%u", len,
                      CP_LINK_MAX_PAYLOAD - CP_LINK_READ_RESP_HDR);
        return;
    }
    if (space == CP_LINK_SPACE_CP_RING) {
        if (pa < CP_LINK_RING_BASE || pa >= CP_LINK_RING_END ||
            len > CP_LINK_RING_END - pa) {
            cp_link_failf(l, "READ_REQ PA 0x%" PRIx64 " len %u is outside the "
                          "CP ring pages", pa, len);
            return;
        }
    } else if (pa >= CP_LINK_DRAM_SIZE || len > CP_LINK_DRAM_SIZE - pa) {
        cp_link_failf(l, "READ_REQ PA 0x%" PRIx64 " len %u is outside CP DRAM",
                      pa, len);
        return;
    }
    address_space_rw(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED, data,
                     len, false);
    stl_le_p(body + 0, id);
    stw_le_p(body + 4, 0);                     /* status 0 = ok */
    stw_le_p(body + 6, len);
    l->reads_served++;
    if (!cp_link_send(l, CP_LINK_F_READ_RESP, body,
                      CP_LINK_READ_RESP_HDR + len)) {
        error_printf("a6700-cp-link: READ_RESP id %u could not be sent; the "
                     "request is unanswered\n", id);
        return;
    }
    error_printf("a6700-cp-link: READ_REQ id %u space %u PA 0x%" PRIx64
                 " len %u -> READ_RESP #%u\n", id, space, pa, len,
                 l->reads_served);
}

static void cp_link_bell_lower(void *opaque)
{
    struct CpLinkBellCtx *ctx = opaque;

    qemu_set_irq(ctx->l->bell[ctx->ch], 0);
}

static void cp_link_bell(CpLinkChardev *l, unsigned ch)
{
    l->bell_count[ch]++;
    /*
     * One rising edge per BELL frame.  The line is held 1 ms of virtual time
     * so a level-configured input would also see it; the decoded contract is
     * edge (E9240 1.3), and nothing else raises this line.
     */
    qemu_set_irq(l->bell[ch], 1);
    timer_mod(l->bell_timer[ch],
              qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + CP_LINK_BELL_HOLD_NS);
    l->bell_holds[ch]++;
    error_printf("a6700-cp-link: BELL ch %u -> INTID %u (GIC input line %u), "
                 "edge; bell %u on this line\n", ch,
                 ch == 0 ? CP_LINK_INTID_CH0 : CP_LINK_INTID_CH1,
                 ch == 0 ? CP_LINK_SPI_CH0 : CP_LINK_SPI_CH1,
                 l->bell_count[ch]);
}

static void cp_link_handle(CpLinkChardev *l, uint8_t type, uint16_t flags,
                           uint32_t sequence, const uint8_t *p, uint32_t plen)
{
    (void)flags;
    if (sequence != l->rx_seq) {
        cp_link_fail(l, "frame sequence is not the expected one");
        return;
    }
    l->rx_seq++;

    if (type == CP_LINK_F_HELLO) {
        uint32_t role, max_payload;

        if (l->hello_sent || plen != 8) {
            cp_link_fail(l, "HELLO is repeated or malformed");
            return;
        }
        role = ldl_le_p(p);
        max_payload = ldl_le_p(p + 4);
        if (role != CP_LINK_ROLE_AP ||
            max_payload < CP_LINK_MIN_PAYLOAD ||
            max_payload > CP_LINK_MAX_PAYLOAD) {
            cp_link_fail(l, "HELLO role or payload bound is not accepted");
            return;
        }
        l->hello_sent = true;
        l->ready = true;
        error_printf("a6700-cp-link: handshake open (AP role, max payload "
                     "%u)\n", max_payload);
        return;
    }
    if (!l->ready) {
        cp_link_fail(l, "frame before the HELLO handshake");
        return;
    }
    switch (type) {
    case CP_LINK_F_ACK:
        if (plen != 8 || ldl_le_p(p) >= l->tx_seq) {
            cp_link_fail(l, "ACK is malformed or names an unsent sequence");
        }
        return;
    case CP_LINK_F_NACK:
        if (plen != 8) {
            cp_link_fail(l, "NACK is malformed");
            return;
        }
        error_printf("a6700-cp-link: peer NACK sequence %u reason %u; link "
                     "closed\n", ldl_le_p(p), lduw_le_p(p + 4));
        l->failed = true;
        return;
    case CP_LINK_F_ERROR:
        if (plen < 4 || lduw_le_p(p + 2) != plen - 4) {
            cp_link_fail(l, "ERROR is malformed");
            return;
        }
        error_printf("a6700-cp-link: peer ERROR %u: %.*s; link closed\n",
                     lduw_le_p(p), (int)(plen - 4), (const char *)(p + 4));
        l->failed = true;
        return;
    case CP_LINK_F_WRITE:
        if (plen < 2) {
            cp_link_fail(l, "WRITE body is shorter than 2 bytes");
            return;
        }
        cp_link_apply_write(l, p[0], p, plen);
        return;
    case CP_LINK_F_READ_REQ:
        cp_link_serve_read(l, p, plen);
        return;
    case CP_LINK_F_READ_RESP:
        cp_link_fail(l, "READ_RESP from the peer: this endpoint sends no "
                     "READ_REQ");
        return;
    case CP_LINK_F_BELL:
        if (plen != CP_LINK_BELL_SIZE || p[0] > 1 ||
            (p[1] != 1 && p[1] != 2) || p[2] > 1 || p[3] != 0) {
            cp_link_fail(l, "BELL body is invalid");
            return;
        }
        l->bells_in++;
        cp_link_bell(l, p[0]);
        return;
    default:
        cp_link_fail(l, "unknown frame type");
        return;
    }
}

/* A malformed or contradictory frame is terminal for this connection. */
static void cp_link_fail(CpLinkChardev *l, const char *why)
{
    if (l->failed) {
        return;
    }
    l->errors++;
    error_printf("a6700-cp-link: ERROR: %s (error %u); no further frame is "
                 "applied\n", why, l->errors);
    cp_link_send_error(l, why);
    l->failed = true;
    l->rx_len = 0;
}

static int cp_link_can_read(void *opaque)
{
    CpLinkChardev *l = opaque;

    return sizeof(l->rx) - l->rx_len;
}

static void cp_link_read(void *opaque, const uint8_t *buf, int size)
{
    CpLinkChardev *l = opaque;

    if (l->failed || size <= 0) {
        return;
    }
    if ((size_t)size > sizeof(l->rx) - l->rx_len) {
        cp_link_fail(l, "receive buffer overflow");
        return;
    }
    memcpy(l->rx + l->rx_len, buf, size);
    l->rx_len += size;

    while (!l->failed && l->rx_len >= CP_LINK_HEADER_SIZE) {
        const uint8_t *h = l->rx;
        uint16_t magic = lduw_le_p(h);
        uint8_t version = h[2];
        uint8_t type = h[3];
        uint16_t flags = lduw_le_p(h + 4);
        uint16_t header_len = lduw_le_p(h + 6);
        uint32_t sequence = ldl_le_p(h + 8);
        uint32_t payload_len = ldl_le_p(h + 12);
        size_t frame_len;

        if (magic != CP_LINK_MAGIC) {
            cp_link_fail(l, "frame magic is not 0x4C41");
            break;
        }
        if (version != CP_LINK_VERSION) {
            cp_link_fail(l, "frame version is not 1");
            break;
        }
        if (header_len != CP_LINK_HEADER_SIZE) {
            cp_link_fail(l, "frame header length is not 16");
            break;
        }
        if (flags & ~CP_LINK_FLAG_MASK) {
            cp_link_fail(l, "frame has unknown flag bits");
            break;
        }
        if (payload_len > CP_LINK_MAX_PAYLOAD) {
            cp_link_fail(l, "frame payload exceeds 4096 bytes");
            break;
        }
        frame_len = CP_LINK_HEADER_SIZE + payload_len;
        if (l->rx_len < frame_len) {
            break;                 /* wait for the rest of the frame */
        }
        cp_link_handle(l, type, flags, sequence,
                       l->rx + CP_LINK_HEADER_SIZE, payload_len);
        if (!l->failed && (flags & CP_LINK_FLAG_ACK_REQ) &&
            type != CP_LINK_F_ACK) {
            uint8_t ack[8];

            stl_le_p(ack + 0, sequence);
            stl_le_p(ack + 4, 0);
            cp_link_send(l, CP_LINK_F_ACK, ack, sizeof(ack));
        }
        if (l->failed) {
            l->rx_len = 0;
            break;
        }
        memmove(l->rx, l->rx + frame_len, l->rx_len - frame_len);
        l->rx_len -= frame_len;
    }
    qemu_chr_fe_accept_input(&l->chr);
}

static void cp_link_event(void *opaque, QEMUChrEvent event)
{
    CpLinkChardev *l = opaque;

    if (event == CHR_EVENT_OPENED) {
        uint8_t hello[8];

        l->opened = true;
        l->failed = false;
        l->hello_sent = false;
        l->ready = false;
        l->rx_len = 0;
        if (l->txq_len) {
            error_printf("a6700-cp-link: discarding %zu stale backlog bytes "
                         "from the previous connection\n", l->txq_len);
            l->txq_len = 0;
        }
        l->tx_seq = 0;
        l->rx_seq = 0;
        l->nparts = 0;
        l->tx_len = 0;
        stl_le_p(hello + 0, CP_LINK_ROLE_CP);
        stl_le_p(hello + 4, CP_LINK_MAX_PAYLOAD);
        error_printf("a6700-cp-link: chardev opened; sending HELLO (CP role, "
                     "max payload %u)\n", CP_LINK_MAX_PAYLOAD);
        cp_link_send(l, CP_LINK_F_HELLO, hello, sizeof(hello));
    } else if (event == CHR_EVENT_CLOSED) {
        l->opened = false;
        l->ready = false;
        l->rx_len = 0;
        if (l->txq_len) {
            error_printf("a6700-cp-link: discarding %zu backlog bytes the peer "
                         "never took; the link is closed\n", l->txq_len);
            l->txq_len = 0;
        }
        error_printf("a6700-cp-link: chardev closed; the peer is no longer "
                     "ready\n");
    }
}

/*
 * Queue one bank-A copy as a WRITE part (space AP, PA 0x403f80000 + offset).
 * A part that cannot be represented in one frame is refused visibly; the copy
 * the model already made stays in its own shadow.
 */
static void cp_link_publish(CpLinkChardev *l, uint32_t off,
                            const uint8_t *bytes, uint32_t len)
{
    if (!l->ready || l->failed) {
        error_printf("a6700-cp-link: bank-A publish of %u bytes while the peer "
                     "is not ready; no frame is sent (the copy stays in the "
                     "model shadow)\n", len);
        return;
    }
    if (l->nparts >= CP_LINK_MAX_PARTS || len > CP_LINK_MAX_PAYLOAD - l->tx_len) {
        error_printf("a6700-cp-link: bank-A publish of %u bytes does not fit "
                     "one WRITE frame (%u parts, %zu bytes buffered); refused "
                     "and not published\n", len, l->nparts, l->tx_len);
        return;
    }
    l->part_pa[l->nparts] = CP_LINK_AP_PAGE_BASE + off;
    l->part_len[l->nparts] = len;
    memcpy(l->tx_data + l->tx_len, bytes, len);
    l->tx_len += len;
    l->nparts++;
}

static bool cp_link_publish_flush(CpLinkChardev *l)
{
    uint8_t body[CP_LINK_MAX_PAYLOAD];
    uint32_t body_len;
    bool ok = true;
    unsigned i;

    if (l->nparts == 0) {
        return true;
    }
    body_len = CP_LINK_WRITE_HDR + l->nparts * CP_LINK_PART_SIZE + l->tx_len;
    body[0] = CP_LINK_SPACE_AP;
    body[1] = l->nparts;
    memset(body + 2, 0, CP_LINK_WRITE_HDR - 2);
    for (i = 0; i < l->nparts; i++) {
        uint8_t *e = body + CP_LINK_WRITE_HDR + i * CP_LINK_PART_SIZE;

        stq_le_p(e, l->part_pa[i]);
        stl_le_p(e + 8, l->part_len[i]);
        stl_le_p(e + 12, 0);
    }
    memcpy(body + CP_LINK_WRITE_HDR + l->nparts * CP_LINK_PART_SIZE,
           l->tx_data, l->tx_len);
    if (cp_link_send(l, CP_LINK_F_WRITE, body, body_len)) {
        l->writes_out++;
        error_printf("a6700-cp-link: WRITE #%u to the peer: %u parts, %zu "
                     "data bytes\n", l->writes_out, l->nparts, l->tx_len);
        for (i = 0; i < l->nparts; i++) {
            error_printf("a6700-cp-link:   part %u PA 0x%" PRIx64 " len %u\n",
                         i, l->part_pa[i], l->part_len[i]);
        }
    } else {
        ok = false;
    }
    l->nparts = 0;
    l->tx_len = 0;
    return ok;
}

static CpLinkChardev *cp_link_chardev_create(const char *id, CpDmac *dmac,
                                             qemu_irq bell0, qemu_irq bell1)
{
    CpLinkChardev *l = g_new0(CpLinkChardev, 1);
    Chardev *chr = qemu_chr_find(id);
    Error *err = NULL;

    if (!chr) {
        error_report("cp-link=%s: no chardev with that id (add -chardev "
                     "...,id=%s)", id, id);
        exit(1);
    }
    l->dmac = dmac;
    /*
     * The pair: the link owns the peer shadow through l->dmac, and the DMAC
     * routes its bank-A copies to the link through dmac->link.  Without this
     * second assignment the copy path's "s->link" checks never pass and
     * cp_link_publish is never reached (E9280 section 11).  dmac is NULL when
     * cp-dmac-model is off, so the default configuration keeps link NULL.
     */
    if (dmac) {
        dmac->link = l;
    }
    l->bell[0] = bell0;
    l->bell[1] = bell1;
    if (!qemu_chr_fe_init(&l->chr, chr, &err)) {
        error_report_err(err);
        exit(1);
    }
    qemu_chr_fe_set_handlers(&l->chr, cp_link_can_read, cp_link_read,
                             cp_link_event, NULL, l, NULL, true);
    l->tx_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, cp_link_txq_tick, l);
    l->bell_ctx[0].l = l;
    l->bell_ctx[0].ch = 0;
    l->bell_ctx[1].l = l;
    l->bell_ctx[1].ch = 1;
    l->bell_timer[0] = timer_new_ns(QEMU_CLOCK_VIRTUAL, cp_link_bell_lower,
                                    &l->bell_ctx[0]);
    l->bell_timer[1] = timer_new_ns(QEMU_CLOCK_VIRTUAL, cp_link_bell_lower,
                                    &l->bell_ctx[1]);
    error_printf("a6700-cp-link: typed link backend on chardev '%s' "
                 "(HELLO role CP, WRITE/READ_REQ/READ_RESP/BELL/ERROR)\n", id);
    return l;
}

/*
 * [A] One CpResetCtx per CPU: the reset PC is CP_ENTRY on the default AArch32
 * path and the loader link base on cp-loader-exec. The reset hook is the only
 * place the board sets the start PC; the loader's own eret sets the rest.
 */
typedef struct CpResetCtx {
    ARMCPU *cpu;
    uint64_t pc;
} CpResetCtx;

static void cp_reset(void *opaque)
{
    CpResetCtx *ctx = opaque;

    /* CPU reset (registered earlier) left EL3/SVC mode, IRQ/FIQ masked, MMU off. */
    cpu_set_pc(CPU(ctx->cpu), ctx->pc);
}

/*
 * Cortex-A53/A57 CPUECTLR (mrrc/mcrr p15, 1, c15). The a15 model lacks it; this
 * constant-zero stand-in (as QEMU's own a57 entry) lets the SMPEN set/readback run.
 */
static const ARMCPRegInfo cp_ectlr = {
    .name = "CPUECTLR", .state = ARM_CP_STATE_AA32, .cp = 15, .opc1 = 1,
    .crm = 15, .access = PL1_RW, .type = ARM_CP_CONST | ARM_CP_64BIT,
    .resetvalue = 0,
};

static bool cp_range_inside(hwaddr addr, size_t len, hwaddr base, uint64_t size)
{
    uint64_t end;

    if (addr < base || addr > base + size || len > base + size - addr) {
        return false;
    }
    end = addr + len;
    return end <= base + size && end >= addr;
}

static bool cp_preload_target_ok(hwaddr addr, size_t len, bool loader)
{
    for (size_t i = 0; i < ARRAY_SIZE(cp_ram); i++) {
        if (cp_range_inside(addr, len, cp_ram[i].base, cp_ram[i].size)) {
            return true;
        }
    }
    if (loader) {
        for (size_t i = 0; i < ARRAY_SIZE(cp_loader_ram); i++) {
            if (cp_range_inside(addr, len, cp_loader_ram[i].base,
                                cp_loader_ram[i].size)) {
                return true;
            }
        }
    }
    return false;
}

/*
 * Opt-in loader-state preload: semicolon-separated ADDR=PATH entries. A target
 * inside the CP image (for example the resource/window tables) is patched into
 * the image buffer before the image ROM blob is registered, because QEMU
 * rejects two overlapping ROM regions. Every other target becomes a reset-time
 * blob after the image and Backup loaders. The target must be inside cp_ram, or
 * inside cp_loader_ram with cp-loader=on; anything else is refused before QEMU
 * starts, never mapped silently.
 */
typedef struct CpPreload {
    hwaddr addr;
    uint8_t *data;
    size_t len;
    bool image_patch;
} CpPreload;

static void cp_preload_free(gpointer opaque)
{
    CpPreload *p = opaque;

    g_free(p->data);
    g_free(p);
}

static GPtrArray *cp_parse_preloads(SonyA6700CpState *s)
{
    GPtrArray *out = g_ptr_array_new_with_free_func(cp_preload_free);
    gchar **items;

    if (!s->preload) {
        return out;
    }
    items = g_strsplit(s->preload, ";", -1);
    for (guint i = 0; items[i]; i++) {
        char *item = items[i];
        char *eq, *end;
        unsigned long long addr;
        gchar *data;
        gsize len;
        GError *err = NULL;
        CpPreload *p;

        if (*item == '\0') {
            continue;
        }
        eq = strchr(item, '=');
        if (!eq) {
            error_report("sony-a6700-cp: cp-preload entry needs ADDR=PATH: %s",
                         item);
            exit(1);
        }
        *eq = '\0';
        errno = 0;
        addr = g_ascii_strtoull(item, &end, 0);
        if (errno || end == item || *end || addr > UINT32_MAX) {
            error_report("sony-a6700-cp: cp-preload bad address: %s", item);
            exit(1);
        }
        if (!g_file_get_contents(eq + 1, &data, &len, &err)) {
            error_report("sony-a6700-cp: cannot read %s: %s", eq + 1,
                         err->message);
            exit(1);
        }
        if (len == 0 || !cp_preload_target_ok(addr, len, s->loader)) {
            error_report("sony-a6700-cp: cp-preload 0x%llx+0x%zx is outside "
                         "mapped RAM (cp-loader=%s)", addr, len,
                         s->loader ? "on" : "off");
            exit(1);
        }
        p = g_new0(CpPreload, 1);
        p->addr = addr;
        p->data = (uint8_t *)data;
        p->len = len;
        g_ptr_array_add(out, p);
    }
    g_strfreev(items);
    return out;
}

static void sony_a6700_cp_init(MachineState *machine)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(machine);
    MemoryRegion *sysmem = get_system_memory();
    MemoryRegion *catchall = g_new0(MemoryRegion, 1);
    DeviceState *gic = qdev_new(gic_class_name());
    SysBusDevice *gicbus = SYS_BUS_DEVICE(gic);
    DeviceState *timer;
    DeviceState *gpio;
    GError *err = NULL;
    GPtrArray *preloads;
    MemoryRegion *low_dram = NULL;
    CpDmac *dmac = NULL;
    uint8_t *data;
    gsize len;

    /*
     * cp-loader-exec is the AArch64 loader stage: cortex-a53 cores with
     * EL3/EL2, reset at the loader_spi.bin base. It needs the cp-loader
     * windows (the loader image, its tables and MIS live in 0xFE0...).
     *
     * Core count: every core resets at 0xFE049000 and the loader itself
     * decides what each one does from MPIDR (x19 = core id):
     *   - core 0 builds the EL3 tables, enables its MMU, writes the release
     *     mailbox at 0xFE005000 (byte +0x1c+cpu = 0 ready, word +0xc+4*cpu =
     *     entry) and runs the boot sequence;
     *   - cores 1..3 mark their own byte 0xFF and wait in the poll stub at
     *     0xFE0494C0 for that byte to read 0, then branch to the release word.
     * The loader releases twice: 0xFE049000 during the core-0 prologue (the
     * secondaries re-enter and park) and 0xFE0494F8 at the cpapp hand-off
     * (they eret to 0x00108000). cp-cores=1 is allowed and still reaches the
     * eret, but cpapp's four-slot boot-step barrier at 0x019E9614 can then
     * never complete; cp-cores=2..4 is the documented multi-core contract
     * [A]. The default (off) path keeps cortex-a15, no EL3/EL2 and CP_ENTRY.
     */
    if (s->loader_exec) {
        if (!s->loader) {
            error_report("sony-a6700-cp: cp-loader-exec=on requires cp-loader=on");
            exit(1);
        }
        machine->cpu_type = ARM_CPU_TYPE_NAME("cortex-a53");
    }
    if (s->pcie_ep && !s->loader_exec) {
        error_report("sony-a6700-cp: cp-pcie-ep=respond requires cp-loader-exec=on "
                     "(the handshake belongs to the loader stage)");
        exit(1);
    }

    /* TCG sizes its per-thread contexts from -smp, so it must equal cp-cores. */
    if (machine->smp.cpus != s->cp_cores) {
        error_report("sony-a6700-cp: -smp %u must equal cp-cores %u",
                     machine->smp.cpus, s->cp_cores);
        exit(1);
    }
    qdev_prop_set_uint32(gic, "revision", 2);
    qdev_prop_set_uint32(gic, "num-cpu", s->cp_cores);
    qdev_prop_set_uint32(gic, "num-irq", CP_NUM_SPI + GIC_INTERNAL);
    /*
     * [A] The GIC stays non-security-extended in both modes: no loader-stage
     * access to 0xF13A1000 is measured yet, so enabling the GICv2 security
     * extensions with EL3 would add an unmeasured contract.
     */
    qdev_prop_set_bit(gic, "has-security-extensions", false);
    sysbus_realize_and_unref(gicbus, &error_fatal);
    sysbus_mmio_map(gicbus, 0, CP_GIC_DIST);
    sysbus_mmio_map(gicbus, 1, CP_GIC_CPU);

    /*
     * [A] The CP uses the same PBL timer layout as the AP (ctrl +0x0, flags +0x4,
     * 0xF1042000 + ch*0x1000, word accesses; 16 channels cover the code's ch <= 8).
     * Same IP block on the CP LSI is assumed, not proven. The registered
     * a6700-timer type is reused by name. The compare-match IRQ is wired only with
     * cp-timer-irq=on (CP_TIMER_INTID0 above); the default keeps the timer as plain
     * storage with no compare event, which is what every pre-E9224 receipt shows.
     */
    timer = qdev_new("a6700-timer");
    if (s->timer_irq) {
        qdev_prop_set_bit(timer, "compare-irq", true);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(timer), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(timer), 0, 0xF1042000ULL);
    if (s->timer_irq) {
        /*
         * [O] INTIDs from the image's static INTNO table (CP_TIMER_INTID0 above).
         * This is a delivery contract only: the counter, the ctrl/compare
         * programming and the ISR are the guest's. No clock rate, tick period or
         * ADC conversion is implied.
         */
        for (uint32_t i = 0; i < CP_TIMER_NIRQ; i++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(timer), i,
                               qdev_get_gpio_in(gic, CP_TIMER_SPI0 + i));
        }
    }

    /*
     * TCG refuses aarch64=off on cortex-a53; the AArch32-only a15 is used on the
     * default path. QEMU builds MPIDR with Aff0 = cpu_index (8 cores per cluster),
     * which is the core number the image reads from CP15. All cores start at
     * 0x108000 together: [A] the real release mechanism is unknown. On
     * cp-loader-exec the cortex-a53 cores start in EL3 at 0xFE049000 and reach
     * cpapp only through the loader's own mailbox release and eret.
     */
    for (uint32_t i = 0; i < s->cp_cores; i++) {
        Object *cpuobj = object_new(machine->cpu_type);
        DeviceState *cpudev = DEVICE(cpuobj);
        int ppibase = CP_NUM_SPI + i * GIC_INTERNAL + GIC_NR_SGIS;
        CpResetCtx *rctx = g_new0(CpResetCtx, 1);

        object_property_set_bool(cpuobj, "has_el3", s->loader_exec, &error_fatal);
        object_property_set_bool(cpuobj, "has_el2", s->loader_exec, &error_fatal);
        if (!s->loader_exec) {
            /* AArch32 SVC on the default path. */
            define_one_arm_cp_reg(ARM_CPU(cpuobj), &cp_ectlr);
        }
        object_property_set_int(cpuobj, "reset-cbar", CP_GIC_CBAR, &error_fatal);
        /*
         * [I] 2 MHz: the image stores 0x1E8480 at 0x625104..0x625114 and 0x6252B4
         * (not shown to be written to CNTFRQ); the main machine also uses 2 MHz.
         * [O] The loader writes the same 0x1E8480 to CNTFRQ_EL0.
         */
        object_property_set_int(cpuobj, "cntfrq", 2000000, &error_fatal);
        qdev_realize(cpudev, NULL, &error_fatal);
        sysbus_connect_irq(gicbus, i, qdev_get_gpio_in(cpudev, ARM_CPU_IRQ));
        sysbus_connect_irq(gicbus, i + s->cp_cores,
                           qdev_get_gpio_in(cpudev, ARM_CPU_FIQ));
        /* Usual a15 PPI numbering (as QEMU virt). */
        qdev_connect_gpio_out(cpudev, GTIMER_PHYS, qdev_get_gpio_in(gic, ppibase + 14));
        qdev_connect_gpio_out(cpudev, GTIMER_VIRT, qdev_get_gpio_in(gic, ppibase + 11));
        qdev_connect_gpio_out(cpudev, GTIMER_HYP, qdev_get_gpio_in(gic, ppibase + 10));
        qdev_connect_gpio_out(cpudev, GTIMER_SEC, qdev_get_gpio_in(gic, ppibase + 13));
        rctx->cpu = ARM_CPU(cpuobj);
        rctx->pc = s->loader_exec ? CP_LOADER_ENTRY : CP_ENTRY;
        qemu_register_reset(cp_reset, rctx);
    }

    cp_mmio.stop = s->mmio_stop;
    memory_region_init_io(catchall, NULL, &cp_unmapped_ops, NULL, "cp.unmapped",
                          4 * GiB);
    memory_region_add_subregion_overlap(sysmem, 0, catchall, -1000);

    for (size_t i = 0; i < ARRAY_SIZE(cp_ram); i++) {
        MemoryRegion *mr = g_new0(MemoryRegion, 1);

        memory_region_init_ram(mr, NULL, cp_ram[i].name, cp_ram[i].size,
                               &error_fatal);
        memory_region_add_subregion(sysmem, cp_ram[i].base, mr);
        if (i == 0) {
            low_dram = mr;
        }
    }
    if (s->loader_exec) {
        /*
         * [O] The loader's EL3 tables map 0x8_00000000 (its stage-1 descriptor
         * list at file 0x2950 lists 0x800000000..0x800200000 and
         * 0x800200000..0x805000000), and the sequence touches 0x8_00107F00 and
         * 0x8_03E210FC. Both fall inside the first 256 MiB, so one alias of
         * cp_ram[0]'s head covers them; an access above 0x8_0FFFFFFF therefore
         * stays unmapped and is not silently answered.
         */
        MemoryRegion *alias = g_new0(MemoryRegion, 1);

        memory_region_init_alias(alias, NULL, "cp.dram-alias", low_dram, 0,
                                 CP_DRAM_ALIAS_SIZE);
        memory_region_add_subregion(sysmem, CP_DRAM_ALIAS, alias);
    }
    if (s->loader) {
        for (size_t i = 0; i < ARRAY_SIZE(cp_loader_ram); i++) {
            MemoryRegion *mr = g_new0(MemoryRegion, 1);

            memory_region_init_ram(mr, NULL, cp_loader_ram[i].name,
                                   cp_loader_ram[i].size, &error_fatal);
            memory_region_add_subregion(sysmem, cp_loader_ram[i].base, mr);
        }
    }

    /* [A] SCU at the main machine's 0xF1388000 (RESET(4) SET/CLR seen at 0x344/0x348). */
    cp_create_regs(sysmem, "cp-scu", 0xF1388000, 0x1000, true);
    /*
     * [O] Clock/reset controller at 0xF5400000..0xF540FFFF. The accessors
     * 0xb55434..0xb554d8 read/write [0xF5400000 + 0|4|8 + off] and copy the value
     * into the shadow at 0x19C1FF4; the switch tables of 0x51ec50 / 0x51f2b0 enable
     * one module with bits 1, 4, 0x10 at +off and 1, 4 at +off+0x800 (offsets up to
     * ~0xEF0), and 0xb58572 read-modify-writes the control words at +0x8000..+0x8048.
     * Plain storage is [A]: no clock, reset or power sequence is modelled.
     */
    cp_create_regs(sysmem, "cp-clk", 0xF5400000, 0x10000, false);
    /*
     * [O] 0xF5410000..0xF5411FFF is the CP's main pipeline/register block (1228
     * static references over 678 functions; config words +0x808..+0xAF8 and
     * +0x1000..+0x164C are read-modify-written, e.g. 0x52c310/0x52c450, and the
     * selector at +0x1000 is written with 2/3 by 0xb7f32a). Plain storage is [A]:
     * no pipeline runs and no status bit is produced here.
     */
    cp_create_regs(sysmem, "cp-pipe", 0xF5410000, 0x2000, false);
    /*
     * [A] Watchdog at 0xF1052000 (ctrl +0x0, timeout +0x4, counter +0x8, key +0xC,
     * status +0x10; decoded from 0x626EE0..0x626FE8): plain stored values, size
     * 0x1000 assumed. WDT EXPIRY/RESET IS NOT MODELLED: a CP or firmware hang
     * never triggers a watchdog reset here (known fidelity gap).
     */
    cp_create_regs(sysmem, "cp-wdt", 0xF1052000, 0x1000, false);
    /*
     * [A] PCIe PHY at 0xF11C0000 as plain stored values. The real PHY size
     * is unknown (the code uses offsets up to 0x20274); 0x40000 is assumed.
     * NOT modelled: PHY link-up or any hardware-set status bit, so a poll on
     * such a bit will spin.
     *
     * [A] The PCIe DMAC window at 0xF6780000 stays plain stored values (4
     * KiB, DesignWare-eDMA-like [I]) unless the opt-in cp-dmac-model below
     * replaces it with the E9239 C1-C16 contract (the CpDmac block): with
     * the model off the window is byte-identical to the E9228 receipts, no
     * DMA start/completion is answered and INTID 403 stays unwired, so a
     * poll on a hardware-set status bit will spin.
     */
    cp_create_regs(sysmem, "cp-pcie-phy", 0xF11C0000, 0x40000, false);
    if (s->dmac_model) {
        dmac = cp_create_dmac_model(sysmem, qdev_get_gpio_in(gic, CP_DMAC_SPI));
    } else {
        cp_create_regs(sysmem, "cp-pcie-dmac", 0xF6780000, 0x1000, false);
    }
    if (s->cp_link && *s->cp_link) {
        Error *blocker = NULL;

        /*
         * cp-link=<chardev id>: the typed CP <-> AP frame transport (contract
         * comment at the CP_LINK_* defines).  It needs the DMAC model for any
         * bank-A/B routing; without it the transport still serves WRITE,
         * READ_REQ and BELL, so the combination is logged, not refused.
         */
        if (!s->dmac_model) {
            error_printf("sony-a6700-cp: cp-link is on but cp-dmac-model is "
                         "off: the DMAC never routes, so no bank-A/B copy "
                         "reaches the link\n");
        }
        s->cp_link_dev = cp_link_chardev_create(
            s->cp_link, dmac,
            qdev_get_gpio_in(gic, CP_LINK_SPI_CH0),
            qdev_get_gpio_in(gic, CP_LINK_SPI_CH1));
        error_setg(&blocker, "cp-link keeps the typed frame endpoint, the "
                   "outbound backlog and the peer-shadow writes outside "
                   "vmstate; snapshots are blocked");
        migrate_add_blocker(&blocker, &error_fatal);
        error_printf("sony-a6700-cp: cp-link enabled (chardev '%s'): HELLO "
                     "role CP, WRITE into CP_RING or the AP peer shadow, "
                     "READ_REQ/READ_RESP from CP DRAM, BELL on INTID %d "
                     "(ch 0) / %d (ch 1); snapshots blocked\n", s->cp_link,
                     CP_LINK_INTID_CH0, CP_LINK_INTID_CH1);
    }

    /*
     * [A] GPIO: the registered a6700-gpio type, by name, at the main machine's
     * 0xF101D000 + port*0x1000 (19 ports). The CP's accesses match its layout
     * (DIR +0x0, SET/CLR +0x4/+0x8, RDATA +0x10, INEN +0x20.., FUNC +0x30.., WDATA
     * +0x40/+0x44/+0x48); the same block on the CP LSI is assumed. External input
     * pins reset low and none is driven; its IRQ lines stay unwired (the CP's GPIO
     * INTIDs, e.g. 311 and 378..393, are not tied to pins by anything verified).
     */
    /*
     * [A] Standard PL011 at the main machine's first UART address 0xF1000000
     * (0x1000 stride), same IP assumed on the CP LSI; serial 0 goes to the
     * -serial backend, IRQ unwired.
     */
    pl011_create(0xF1000000ULL, NULL, serial_hd(0));

    /*
     * [A] Five DesignWare-I2C-like controllers i2c0..i2c4 at 0xF1012000 + n*0x1000
     * as plain stored values (DW register map is [I]; the DT names i2c0/i2c1 with
     * INTIDs 248/249; IRQs unwired). After IC_ENABLE (+0x6C) = 0 a real controller
     * reads IC_ENABLE_STATUS (+0x9C) bit 0 = 0, so the disable poll passing on a
     * stored zero is consistent. COMP_PARAM_1 (+0xF4), COMP_VERSION (+0xF8) and
     * COMP_TYPE (+0xFC) are IP-configuration constants we do not know and read 0
     * (a real DW I2C has COMP_TYPE 0x44570140; not invented): any code branching
     * on depths/type runs on an invented zero. Transfers, FIFOs and interrupts are
     * NOT modelled: a poll on TFE/RFNE/ACTIVITY will spin or fail.
     */
    cp_create_regs(sysmem, "cp-i2c", 0xF1012000, 5 * 0x1000, false);
    /*
     * [A] Scaffold windows reached only after the unit-config stream resolves
     * and INIT1 continues past 0xC0135E (run 040, diagnostic mmio-stop=off):
     * 0xF1040000 is pbl_adc channel 0 and 0xF1041000 is pbl_adc channel 1
     * (16-bit registers +0x00..+0x50 in each page; the helpers compute
     * 0xF1040000 + (ch << 12) + off, and no 0xF1050xxx register reference
     * exists in cpapp-b.bin, docs/A6700_CP_STREAM_LINK.md §1/§4.1). The
     * "boot_init_dsp_drv_uart : BACKUP READ ERROR" line is a separate BK4
     * group-0x76 lookup, not this block. 0xF4830000/0xF4840000/0xF4850000 are
     * the three 8-channel stream-link instances (+0xF8/+0x100 writes of
     * 0/0x3FF) and 0xF4930000 is their global control page (+0xE4..+0xEC
     * writes). Plain stored values are [A]: no ADC conversion, link transfer,
     * clock or reset behaviour is modelled, and a poll on a status bit that
     * only hardware sets will spin. Each block is one 4 KiB page until an
     * access proves a larger extent.
     */
    cp_create_regs(sysmem, "cp-adc0", 0xF1040000, 0x1000, false);
    cp_create_regs(sysmem, "cp-adc1", 0xF1041000, 0x1000, false);
    cp_create_regs(sysmem, "cp-dev-f483", 0xF4830000, 0x1000, false);
    cp_create_regs(sysmem, "cp-dev-f484", 0xF4840000, 0x1000, false);
    cp_create_regs(sysmem, "cp-dev-f485", 0xF4850000, 0x1000, false);
    cp_create_regs(sysmem, "cp-dev-f493", 0xF4930000, 0x1000, false);
    /* [A] The same stream-link accessor library continues at +0x4200..+0x4500. */
    cp_create_regs(sysmem, "cp-hs", 0xF4800000, 0x10000, false);
    if (s->dma_window) {
        /*
         * [A] cp-dma-window: the two PL330/DMA330 controller pages the entry-0x96
         * initialiser (0xBD9C38) resets and probes at +0x0 (CP_DMA0_BASE above).
         * Plain storage, reset 0, no command execution and no completion IRQ; the
         * per-channel config page 0xF1058000 is deliberately not mapped.
         */
        cp_create_regs(sysmem, "cp-dma0", CP_DMA0_BASE, CP_DMA_PAGE, false);
        cp_create_regs(sysmem, "cp-dma1", CP_DMA1_BASE, CP_DMA_PAGE, false);
    }
    if (s->aif_window) {
        /*
         * [A] cp-aif-window: the single AIF/AIC port register page the first
         * post-tsk_init task touches (CP_AIF_PORT0_BASE above). Plain storage,
         * reset 0, no status bit, no clock gate, no transfer. One page only:
         * the rest of the port family stays fail-closed.
         */
        cp_create_regs(sysmem, "cp-aif-port0", CP_AIF_PORT0_BASE, CP_AIF_PAGE, false);
    }
    if (s->aif_window2) {
        /*
         * [A] cp-aif-window2: the CAM1 AIF/AIC port register page, the
         * second page of the measured first-touch order (CP_AIF_PORT17_BASE
         * above, the stop of E9228 cp-run-116). Plain storage, reset 0, no
         * status bit, no clock gate, no transfer. One page only, behind its
         * own guard: the rest of the port family stays fail-closed.
         */
        cp_create_regs(sysmem, "cp-aif-port17", CP_AIF_PORT17_BASE, CP_AIF_PAGE, false);
    }
    for (unsigned i = 0; i < s->aif_family; i++) {
        /*
         * [A] cp-aif-family: the first s->aif_family pages of the measured
         * remaining order (cp_aif_family_bases above). Plain storage, reset 0,
         * no status bit, no clock gate, no transfer, no interrupt. Only the
         * pages below the measured count exist; the next one stays unmapped
         * and fail-closed (E9237 §8.2).
         */
        g_autofree char *name = g_strdup_printf("cp-aif-family%d", (int)i);

        cp_create_regs(sysmem, name, cp_aif_family_bases[i], CP_AIF_PAGE, false);
    }
    if (s->f348_window) {
        for (unsigned i = 0; i < CP_F348_WINDOW_PAGES; i++) {
            /*
             * [A] cp-f348-window: exactly the four measured sub-pages of the
             * CamCore IIF/SGC group (cp_f348_window_bases above; E9247 §7).
             * Plain storage, reset 0, no side effect, no status, no
             * interrupt, no clock, no transfer. One page at a time: the
             * 0xF3482000/0xF3484000 pages and everything above 0xF3485FFF
             * stay fail-closed.
             */
            g_autofree char *name = g_strdup_printf("cp-f348-window%d", (int)i);

            cp_create_regs(sysmem, name, cp_f348_window_bases[i], CP_F348_PAGE,
                           false);
        }
    }
    if (s->zpd_window) {
        /*
         * [A] cp-zpd-window: exactly the one measured ZPD CamCore page
         * 0xF5800000 (CP_ZPD_BASE above; E9260 §7). Plain storage, reset 0,
         * except the +0x904 status/ack word, which reads 0 and discards
         * writes; no other 0xF580 page is mapped, so 0xF5801000,
         * 0xF5807000 and 0xF5808000..0xF580FFFF stay fail-closed.
         */
        cp_create_zpd(sysmem);
    }
    if (s->camtdl_window) {
        /*
         * [A] cp-camtdl-window: exactly the one measured CamTdl control page
         * 0xF3400000 (CP_CAMTDL_BASE above; E9262 §7). Plain storage, reset 0,
         * no exception word and no side effect; no other 0xF340 page is
         * mapped, so 0xF3401000, 0xF3402000 and 0xF3403000..0xF340FFFF stay
         * fail-closed.
         */
        cp_create_regs(sysmem, "cp-camtdl-window", CP_CAMTDL_BASE, CP_CAMTDL_PAGE,
                       false);
    }
    MemoryRegion *aif_mr[CP_TDLAIF_PORTS_PAGES] = { 0 };

    for (unsigned i = 0; i < s->tdlaif_ports; i++) {
        /*
         * [A] cp-tdlaif-ports: the first s->tdlaif_ports pages of the
         * measured TDL group AIF order (cp_tdlaif_ports_bases above; E9264,
         * E9277 §6). One 4 KiB plain-storage region each, reset 0, writes
         * read back, no exception word and no side effect; page N+1 stays
         * fail-closed.
         * [I] (E9272 §2.3, E9277 §5) The storage kept here is the pair's one
         * register file: when cp-camtdl-ports covers the same group, the AIC
         * base below is mapped as an alias of this storage, never as a second
         * storage.
         */
        g_autofree char *name = g_strdup_printf("cp-tdlaif-ports%d", (int)i);

        aif_mr[i] = cp_create_regs(sysmem, name, cp_tdlaif_ports_bases[i],
                                   CP_TDLAIF_PORTS_PAGE, false);
    }
    for (unsigned i = 0; i < s->camtdl_ports; i++) {
        /*
         * [A] cp-camtdl-ports: the first s->camtdl_ports pages of the
         * measured AIC port family order (cp_camtdl_ports_bases above;
         * E9268 §7). One 4 KiB plain-storage region each, reset 0, writes
         * read back, no exception word and no side effect; page N+1 and the
         * sibling AIF pages stay fail-closed.
         * [I] (E9272 §2.3, E9277 §5) For a group whose AIF page is also
         * mapped, this page is the coupled alias of that one storage
         * (cp_alias_regs), so a word written through either view is read
         * through the other. The pair is matched by group index; groups 3 and
         * 4 (dual-role pages) have no separate AIF page and stay plain.
         */
        if (i < CP_TDLAIF_PORTS_PAGES && aif_mr[i]) {
            g_autofree char *name =
                g_strdup_printf("cp-camtdl-ports%d-alias", (int)i);

            cp_alias_regs(sysmem, name, cp_camtdl_ports_bases[i], aif_mr[i],
                          CP_TDLAIF_PORTS_PAGE);
            continue;
        }
        g_autofree char *name = g_strdup_printf("cp-camtdl-ports%d", (int)i);

        cp_create_regs(sysmem, name, cp_camtdl_ports_bases[i],
                       CP_CAMTDL_PORTS_PAGE, false);
    }
    for (unsigned i = 0; i < s->rdcl0_groups; i++) {
        /*
         * [A] cp-rdcl0-groups: for each of the first N groups (E9291 §8.1),
         * exactly the two measured pages B (control, E9291 §4.1 entries
         * 1..11) and B + 0x2000 (sub-block page, entries 6..7). Plain
         * storage, reset 0, writes read back. Page B + 0x1000 is deliberately
         * not created here: it is the AIF port page of cp-aif-window /
         * cp-aif-window2, and this family never maps it.
         */
        g_autofree char *name = g_strdup_printf("cp-rdcl0-group%d", (int)i);
        g_autofree char *sub = g_strdup_printf("cp-rdcl0-group%d-sub", (int)i);

        cp_create_regs(sysmem, name, cp_rdcl0_group_bases[i], CP_RDCL0_PAGE,
                       false);
        cp_create_regs(sysmem, sub,
                       cp_rdcl0_group_bases[i] + CP_RDCL0_SUB_OFFSET,
                       CP_RDCL0_PAGE, false);
    }
    if (s->loader_exec) {
        /*
         * [A] The loader's PCIe controller register traffic (diagnostic
         * cp-run-067, loader file 0x3268..0x32DC and 0x3470..0x3574):
         * 0xF6400000/08/0C/18/1C/2C/34/3C/710/80C/890 and 0xF6500010..24.
         * Two plain 4 KiB pages of stored values, no PCIe core, link, timer or
         * interrupt behaviour. Declared only in loader-exec mode so the default
         * AArch32 path and its fail-closed map are unchanged.
         */
        cp_create_regs(sysmem, "cp-loader-pcie0", 0xF6400000, 0x1000, false);
        cp_create_regs(sysmem, "cp-loader-pcie1", 0xF6500000, 0x1000, false);
    }
    if (s->pcie_ep) {
        cp_create_pcie_ep(sysmem);
    }

    gpio = qdev_new("a6700-gpio");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(gpio), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(gpio), 0, 0xF101D000ULL);

    if (!s->cp_image) {
        error_report("sony-a6700-cp: cp-image=<path> is required");
        exit(1);
    }
    if (!g_file_get_contents(s->cp_image, (gchar **)&data, &len, &err)) {
        error_report("sony-a6700-cp: cannot read %s: %s", s->cp_image,
                     err->message);
        exit(1);
    }
    if (CP_ENTRY + len > cp_ram[0].size) {
        error_report("sony-a6700-cp: image does not fit DRAM");
        exit(1);
    }
    preloads = cp_parse_preloads(s);
    for (guint i = 0; i < preloads->len; i++) {
        CpPreload *p = g_ptr_array_index(preloads, i);

        if (p->addr < CP_ENTRY + len && p->addr + p->len > CP_ENTRY) {
            if (!cp_range_inside(p->addr, p->len, CP_ENTRY, len)) {
                error_report("sony-a6700-cp: cp-preload 0x%llx+0x%zx crosses "
                             "the cp-image end", p->addr, p->len);
                exit(1);
            }
            memcpy(data + (p->addr - CP_ENTRY), p->data, p->len);
            p->image_patch = true;
        }
    }
    rom_add_blob_fixed("cp-image", data, len, CP_ENTRY);
    g_free(data);

    /*
     * Opt-in tomco.txt at PA 0x00100000 [O] (0x6007C8 does strncmp(0x100000,
     * "[TOMCO]", 7); cp-link-static.md). [A] The real boot loader places it
     * there. The parser uses C-string helpers and stops at a NUL; RAM after the
     * file is zero, so it is NUL-terminated without an explicit byte.
     */
    if (s->tomco) {
        if (!g_file_get_contents(s->tomco, (gchar **)&data, &len, &err)) {
            error_report("sony-a6700-cp: cannot read %s: %s", s->tomco,
                         err->message);
            exit(1);
        }
        if (len == 0 || CP_TOMCO_ADDR + len >= CP_ENTRY) {
            error_report("sony-a6700-cp: tomco must be 1..0x7fff bytes");
            exit(1);
        }
        rom_add_blob_fixed("cp-tomco", data, len, CP_TOMCO_ADDR);
        g_free(data);
    }

    /*
     * Opt-in Backup.bin at PA 0x04000000. [O] The CP's backup init (0x551F48 /
     * 0x551FC0) expects BK4 blocks there: "BK4" at +0xC, entry count at +0x10,
     * 6-byte entries at +0x100, next block at base + u32[+0x18] + u32[+0x1C]
     * rounded up to 4 KiB; the AP's Backup.bin has BK4 headers at file offsets 0
     * and 0xE4000 whose first word is 0x04000000 (its own load address). [A] The
     * real loader places the unmodified file here (it may also validate/patch it).
     * The file is only read.
     */
    if (s->backup) {
        if (!g_file_get_contents(s->backup, (gchar **)&data, &len, &err)) {
            error_report("sony-a6700-cp: cannot read %s: %s", s->backup,
                         err->message);
            exit(1);
        }
        if (len == 0 || CP_BACKUP_ADDR + len > CP_BACKUP_LIMIT) {
            error_report("sony-a6700-cp: backup must end below 0x%llx",
                         (unsigned long long)CP_BACKUP_LIMIT);
            exit(1);
        }
        rom_add_blob_fixed("cp-backup", data, len, CP_BACKUP_ADDR);
        g_free(data);
    }
    for (guint i = 0; i < preloads->len; i++) {
        CpPreload *p = g_ptr_array_index(preloads, i);
        char *name;

        if (p->image_patch) {
            continue;
        }
        name = g_strdup_printf("cp-preload-%u", i);
        rom_add_blob_fixed(name, p->data, p->len, p->addr);
        g_free(name);
    }
    g_ptr_array_free(preloads, true);
}

static char *cp_get_image(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->cp_image);
}

static void cp_set_image(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->cp_image);
    s->cp_image = g_strdup(value);
}

static char *cp_get_tomco(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->tomco);
}

static void cp_set_tomco(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->tomco);
    s->tomco = g_strdup(value);
}

static char *cp_get_backup(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->backup);
}

static void cp_set_backup(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->backup);
    s->backup = g_strdup(value);
}

static char *cp_get_preload(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->preload);
}

static void cp_set_preload(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->preload);
    s->preload = g_strdup(value);
}

static bool cp_get_loader(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->loader;
}

static void cp_set_loader(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->loader = value;
}

static bool cp_get_loader_exec(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->loader_exec;
}

static void cp_set_loader_exec(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->loader_exec = value;
}

static char *cp_get_pcie_ep(Object *obj, Error **errp)
{
    return g_strdup(SONY_A6700_CP_MACHINE(obj)->pcie_ep ? "respond" : "");
}

static void cp_set_pcie_ep(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    if (!value || !*value || !g_ascii_strcasecmp(value, "off") ||
        !g_ascii_strcasecmp(value, "none") ||
        !g_ascii_strcasecmp(value, "false")) {
        s->pcie_ep = false;
    } else if (!g_ascii_strcasecmp(value, "respond") ||
               !g_ascii_strcasecmp(value, "on") ||
               !g_ascii_strcasecmp(value, "true")) {
        s->pcie_ep = true;
    } else {
        error_setg(errp, "cp-pcie-ep must be 'respond' (or off/none): %s", value);
    }
}

static bool cp_get_mmio_stop(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->mmio_stop;
}

static void cp_set_mmio_stop(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->mmio_stop = value;
}

static bool cp_get_timer_irq(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->timer_irq;
}

static void cp_set_timer_irq(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->timer_irq = value;
}

static bool cp_get_dma_window(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->dma_window;
}

static void cp_set_dma_window(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->dma_window = value;
}

static bool cp_get_aif_window(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->aif_window;
}

static void cp_set_aif_window(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->aif_window = value;
}

static bool cp_get_aif_window2(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->aif_window2;
}

static void cp_set_aif_window2(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->aif_window2 = value;
}

static void cp_get_aif_family(Object *obj, Visitor *v, const char *name, void *opaque,
                              Error **errp)
{
    visit_type_uint32(v, name, &SONY_A6700_CP_MACHINE(obj)->aif_family, errp);
}

static void cp_set_aif_family(Object *obj, Visitor *v, const char *name, void *opaque,
                              Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);
    uint32_t n;

    if (!visit_type_uint32(v, name, &n, errp)) {
        return;
    }
    if (n > CP_AIF_FAMILY_PAGES) {
        error_setg(errp, "cp-aif-family must be 0..%d", CP_AIF_FAMILY_PAGES);
        return;
    }
    s->aif_family = n;
}

static bool cp_get_f348_window(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->f348_window;
}

static void cp_set_f348_window(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->f348_window = value;
}

static bool cp_get_zpd_window(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->zpd_window;
}

static void cp_set_zpd_window(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->zpd_window = value;
}

static bool cp_get_camtdl_window(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->camtdl_window;
}

static void cp_set_camtdl_window(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->camtdl_window = value;
}

static void cp_get_tdlaif_ports(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &SONY_A6700_CP_MACHINE(obj)->tdlaif_ports, errp);
}

static void cp_set_tdlaif_ports(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);
    uint32_t n;

    if (!visit_type_uint32(v, name, &n, errp)) {
        return;
    }
    if (n > CP_TDLAIF_PORTS_PAGES) {
        error_setg(errp, "cp-tdlaif-ports must be 0..%d", CP_TDLAIF_PORTS_PAGES);
        return;
    }
    s->tdlaif_ports = n;
}

static void cp_get_camtdl_ports(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &SONY_A6700_CP_MACHINE(obj)->camtdl_ports, errp);
}

static void cp_set_camtdl_ports(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);
    uint32_t n;

    if (!visit_type_uint32(v, name, &n, errp)) {
        return;
    }
    if (n > CP_CAMTDL_PORTS_PAGES) {
        error_setg(errp, "cp-camtdl-ports must be 0..%d", CP_CAMTDL_PORTS_PAGES);
        return;
    }
    s->camtdl_ports = n;
}

static void cp_get_rdcl0_groups(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    visit_type_uint32(v, name, &SONY_A6700_CP_MACHINE(obj)->rdcl0_groups, errp);
}

static void cp_set_rdcl0_groups(Object *obj, Visitor *v, const char *name,
                                void *opaque, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);
    uint32_t n;

    if (!visit_type_uint32(v, name, &n, errp)) {
        return;
    }
    if (n > CP_RDCL0_GROUPS) {
        error_setg(errp, "cp-rdcl0-groups must be 0..%d", CP_RDCL0_GROUPS);
        return;
    }
    s->rdcl0_groups = n;
}

static bool cp_get_dmac_model(Object *obj, Error **errp)
{
    return SONY_A6700_CP_MACHINE(obj)->dmac_model;
}

static void cp_set_dmac_model(Object *obj, bool value, Error **errp)
{
    SONY_A6700_CP_MACHINE(obj)->dmac_model = value;
}

static char *cp_get_link(Object *obj, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    return g_strdup(s->cp_link ? s->cp_link : "");
}

static void cp_set_link(Object *obj, const char *value, Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);

    g_free(s->cp_link);
    s->cp_link = g_strdup(value ? value : "");
}

static void cp_get_cores(Object *obj, Visitor *v, const char *name, void *opaque,
                         Error **errp)
{
    visit_type_uint32(v, name, &SONY_A6700_CP_MACHINE(obj)->cp_cores, errp);
}

static void cp_set_cores(Object *obj, Visitor *v, const char *name, void *opaque,
                         Error **errp)
{
    SonyA6700CpState *s = SONY_A6700_CP_MACHINE(obj);
    uint32_t n;

    if (!visit_type_uint32(v, name, &n, errp)) {
        return;
    }
    if (n < 1 || n > CP_MAX_CORES) {
        error_setg(errp, "cp-cores must be 1..%d", CP_MAX_CORES);
        return;
    }
    s->cp_cores = n;
}

static void sony_a6700_cp_instance_init(Object *obj)
{
    SONY_A6700_CP_MACHINE(obj)->cp_cores = CP_MAX_CORES;
    SONY_A6700_CP_MACHINE(obj)->loader = false;
    SONY_A6700_CP_MACHINE(obj)->loader_exec = false;
    SONY_A6700_CP_MACHINE(obj)->pcie_ep = false;
    SONY_A6700_CP_MACHINE(obj)->timer_irq = false;
    SONY_A6700_CP_MACHINE(obj)->dma_window = false;
    SONY_A6700_CP_MACHINE(obj)->aif_window = false;
    SONY_A6700_CP_MACHINE(obj)->aif_window2 = false;
    SONY_A6700_CP_MACHINE(obj)->aif_family = 0;
    SONY_A6700_CP_MACHINE(obj)->f348_window = false;
    SONY_A6700_CP_MACHINE(obj)->zpd_window = false;
    SONY_A6700_CP_MACHINE(obj)->camtdl_window = false;
    SONY_A6700_CP_MACHINE(obj)->tdlaif_ports = 0;
    SONY_A6700_CP_MACHINE(obj)->camtdl_ports = 0;
    SONY_A6700_CP_MACHINE(obj)->rdcl0_groups = 0;
    SONY_A6700_CP_MACHINE(obj)->dmac_model = false;
    SONY_A6700_CP_MACHINE(obj)->cp_link = g_strdup("");
    SONY_A6700_CP_MACHINE(obj)->mmio_stop = true;
}

static void sony_a6700_cp_class_init(ObjectClass *oc, void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    mc->desc = "Sony ILCE-6700 co-processor firmware research machine";
    mc->init = sony_a6700_cp_init;
    mc->max_cpus = CP_MAX_CORES;
    mc->default_cpus = CP_MAX_CORES;
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a15");
    mc->default_ram_size = 0;
    mc->no_cdrom = true;
    mc->no_floppy = true;
    mc->no_parallel = true;

    object_class_property_add_str(oc, "cp-image", cp_get_image, cp_set_image);
    object_class_property_set_description(oc, "cp-image",
                                          "Flat CP image loaded and entered at 0x00108000");
    object_class_property_add(oc, "cp-cores", "uint32", cp_get_cores, cp_set_cores,
                              NULL, NULL);
    object_class_property_set_description(oc, "cp-cores",
                                          "Number of CP cores, 1..4 (default 4)");
    object_class_property_add_str(oc, "tomco", cp_get_tomco, cp_set_tomco);
    object_class_property_set_description(oc, "tomco",
                                          "File loaded at PA 0x00100000 before reset "
                                          "(default: none)");
    object_class_property_add_str(oc, "backup", cp_get_backup, cp_set_backup);
    object_class_property_set_description(oc, "backup",
                                          "Backup.bin loaded at PA 0x04000000 "
                                          "before reset (default: none)");
    object_class_property_add_bool(oc, "cp-loader", cp_get_loader, cp_set_loader);
    object_class_property_set_description(oc, "cp-loader",
                                          "Map the 0xFE000000/0xFE800000 loader windows "
                                          "as 5 MiB RAM each (default: off, fail-closed)");
    object_class_property_add_bool(oc, "cp-loader-exec", cp_get_loader_exec,
                                   cp_set_loader_exec);
    object_class_property_set_description(oc, "cp-loader-exec",
                                          "Reset cortex-a53 cores at 0xFE049000 in EL3 with "
                                          "EL2, map 0x8_00000000 over the first 256 MiB of "
                                          "DRAM and let the loader eret to 0x00108000 "
                                          "(requires cp-loader=on; the loader releases "
                                          "cp-cores 2..4 through 0xFE005000; default: off)");
    object_class_property_add_str(oc, "cp-pcie-ep", cp_get_pcie_ep, cp_set_pcie_ep);
    object_class_property_set_description(oc, "cp-pcie-ep",
                                          "Answer JUMP (0x504D554A) on reads of PA "
                                          "0x00107F00 while it holds STBY (0x59425453); "
                                          "'respond' enables it (requires cp-loader-exec=on; "
                                          "default: off)");
    object_class_property_add_str(oc, "cp-preload", cp_get_preload, cp_set_preload);
    object_class_property_set_description(oc, "cp-preload",
                                          "Semicolon-separated ADDR=PATH reset-time blobs "
                                          "inside mapped RAM (default: none)");
    object_class_property_add_bool(oc, "mmio-stop", cp_get_mmio_stop,
                                   cp_set_mmio_stop);
    object_class_property_set_description(oc, "mmio-stop",
                                          "Exit 2 on the first unmapped access (default: on); "
                                          "off logs the first 64 distinct addresses and "
                                          "returns 0 (diagnostic only)");
    object_class_property_add_bool(oc, "cp-timer-irq", cp_get_timer_irq,
                                   cp_set_timer_irq);
    object_class_property_set_description(oc, "cp-timer-irq",
                                          "Raise the PBL timer compare-match IRQ: the "
                                          "a6700-timer compare event on GIC INTIDs 413..416 "
                                          "(channels 0..3, the image's static INTNO table at "
                                          "0x00E8CB04) instead of plain storage with no "
                                          "compare event (default: off)");
    object_class_property_add_bool(oc, "cp-dma-window", cp_get_dma_window,
                                   cp_set_dma_window);
    object_class_property_set_description(oc, "cp-dma-window",
                                          "Map the two PL330/DMA330 controller pages "
                                          "0xF1056000/0xF1057000 (4 KiB each) as plain "
                                          "storage, reset 0 = idle, no command execution "
                                          "and no completion IRQ (default: off, fail-closed)");
    object_class_property_add_bool(oc, "cp-aif-window", cp_get_aif_window,
                                   cp_set_aif_window);
    object_class_property_set_description(oc, "cp-aif-window",
                                          "Map the AIF/AIC port register page 0xF3411000 "
                                          "(4 KiB, port rows 6/16/30/32) as plain storage, "
                                          "reset 0, no status bit, no clock gate and no "
                                          "transfer; the other port pages stay unmapped "
                                          "(default: off, fail-closed)");
    object_class_property_add_bool(oc, "cp-aif-window2", cp_get_aif_window2,
                                   cp_set_aif_window2);
    object_class_property_set_description(oc, "cp-aif-window2",
                                          "Map the AIF/AIC port register page 0xF3511000 "
                                          "(4 KiB, port rows 7/17/31/33, the CAM1 copy of "
                                          "the 0xF3411000 page) as plain storage, reset 0, "
                                          "no status bit, no clock gate and no transfer; "
                                          "independent from cp-aif-window, the other port "
                                          "pages stay unmapped (default: off, fail-closed)");
    object_class_property_add(oc, "cp-aif-family", "uint32", cp_get_aif_family,
                              cp_set_aif_family, NULL, NULL);
    object_class_property_set_description(oc, "cp-aif-family",
                                          "Map the first N (0..9) pages of the measured "
                                          "remaining AIF/AIC port order 0xF3C11000, "
                                          "0xF3822000, 0xF3922000, 0xF3C22000, "
                                          "0xF3832000, 0xF3932000, 0xF3C32000, "
                                          "0xF3580000, 0xF3582000 as plain 4 KiB storage "
                                          "(reset 0, no status bit, no clock gate, no "
                                          "transfer); only the pages up to N exist, no "
                                          "wide window, page N+1 stays fail-closed "
                                          "(E9237 §8.2, E9245; default: 0)");
    object_class_property_add_bool(oc, "cp-f348-window", cp_get_f348_window,
                                   cp_set_f348_window);
    object_class_property_set_description(oc, "cp-f348-window",
                                          "Map exactly the four measured 4 KiB "
                                          "sub-pages of the CamCore IIF/SGC "
                                          "group 0xF3480000, 0xF3481000, "
                                          "0xF3483000, 0xF3485000 as plain "
                                          "storage (reset 0, no side effect, "
                                          "no status, no interrupt, no clock, "
                                          "no transfer); 0xF3482000, "
                                          "0xF3484000 and everything above "
                                          "0xF3485FFF stay fail-closed "
                                          "(E9247; default: off)");
    object_class_property_add_bool(oc, "cp-zpd-window", cp_get_zpd_window,
                                   cp_set_zpd_window);
    object_class_property_set_description(oc, "cp-zpd-window",
                                          "Map exactly the one measured ZPD "
                                          "CamCore 4 KiB page 0xF5800000 "
                                          "(E9260) as plain storage, reset 0; "
                                          "the +0x904 status/ack word reads 0 "
                                          "and discards writes, and "
                                          "0xF5801000, 0xF5807000, "
                                          "0xF5808000..0xF580FFFF stay "
                                          "fail-closed (default: off)");
    object_class_property_add_bool(oc, "cp-camtdl-window", cp_get_camtdl_window,
                                   cp_set_camtdl_window);
    object_class_property_set_description(oc, "cp-camtdl-window",
                                          "Map exactly the one measured CamTdl "
                                          "control 4 KiB page 0xF3400000 "
                                          "(E9262) as plain storage, reset 0, "
                                          "writes read back, no exception word "
                                          "and no side effect; 0xF3401000, "
                                          "0xF3402000 and "
                                          "0xF3403000..0xF340FFFF stay "
                                          "fail-closed (default: off)");
    object_class_property_add(oc, "cp-tdlaif-ports", "uint32",
                              cp_get_tdlaif_ports, cp_set_tdlaif_ports,
                              NULL, NULL);
    object_class_property_set_description(oc, "cp-tdlaif-ports",
                                          "Map the first N (0..3) pages of the "
                                          "measured TDL group AIF order "
                                          "0xF3A2E000, 0xF3A2F000, 0xF3A58000 "
                                          "(E9264, E9277) as plain 4 KiB "
                                          "storage, reset 0, writes read "
                                          "back, no exception word and no "
                                          "side effect; when cp-camtdl-ports "
                                          "covers the same group, the AIC "
                                          "page (0xF382E000, 0xF382F000, "
                                          "0xF3858000) is one alias of the "
                                          "same storage (E9272 [I], E9277 "
                                          "section 5); the hardware status, "
                                          "descriptor producer, transfer, "
                                          "clock and interrupt stay out "
                                          "(default: 0/none)");
    object_class_property_add(oc, "cp-camtdl-ports", "uint32",
                              cp_get_camtdl_ports, cp_set_camtdl_ports,
                              NULL, NULL);
    object_class_property_set_description(oc, "cp-camtdl-ports",
                                          "Map the first N (0..5) pages of the "
                                          "measured AIC port family order "
                                          "0xF382E000, 0xF382F000, "
                                          "0xF3858000, 0xF40A0000, "
                                          "0xF3C80000 (E9268, E9266) as plain "
                                          "4 KiB storage, reset 0, writes "
                                          "read back, no exception word and "
                                          "no side effect; the hardware-set "
                                          "status bits, the AIF pages "
                                          "0xF3A2E000/0xF3A2F000/0xF3A58000 "
                                          "and any alias region stay out "
                                          "(default: 0/none)");
    object_class_property_add(oc, "cp-rdcl0-groups", "uint32",
                              cp_get_rdcl0_groups, cp_set_rdcl0_groups,
                              NULL, NULL);
    object_class_property_set_description(oc, "cp-rdcl0-groups",
                                          "Map the first N (0..2) RdcL0 groups "
                                          "(E9291): group 0 at 0xF3410000 "
                                          "(CAM0) and group 1 at 0xF3510000 "
                                          "(CAM1), each as exactly two 4 KiB "
                                          "plain-storage pages B and B+0x2000, "
                                          "reset 0, writes read back, no side "
                                          "effect; B+0x1000 (the AIF port page) "
                                          "is never mapped by this property "
                                          "(default: 0/none)");
    object_class_property_add_bool(oc, "cp-dmac-model", cp_get_dmac_model,
                                   cp_set_dmac_model);
    object_class_property_set_description(oc, "cp-dmac-model",
                                          "Replace the plain-storage PCIe DMAC "
                                          "window 0xF6780000 with the E9239 "
                                          "C1-C16 contract: measured register "
                                          "set (0x1200 bytes), W1C never "
                                          "stored, synchronous list executor, "
                                          "peer shadow separate from guest "
                                          "DRAM, INTID 403 completions, "
                                          "unmodelled words logged once and "
                                          "fail-closed (default: off, plain "
                                          "storage)");
    object_class_property_add_str(oc, "cp-link", cp_get_link, cp_set_link);
    object_class_property_set_description(oc, "cp-link",
                                          "Chardev id of the typed CP<->AP link "
                                          "peer (default: empty/off). Frames are "
                                          "HELLO (role CP), WRITE, "
                                          "READ_REQ/READ_RESP, BELL and ERROR over a "
                                          "16-byte-header little-endian stream; "
                                          "WRITE into CP_RING applies to the CP ring "
                                          "pages in guest DRAM (CP-owned head/const/"
                                          "index words refused), WRITE into the AP "
                                          "page set feeds the model peer shadow, "
                                          "READ_REQ is answered from CP DRAM, BELL "
                                          "raises INTID 290 (ch 0) / 289 (ch 1) as "
                                          "an edge, and bank A/B copies of "
                                          "cp-dmac-model=on become WRITE frames; "
                                          "outbound frames never block the vCPU "
                                          "(bounded backlog, 1 ms drain timer); "
                                          "blocks snapshots");
}

static const TypeInfo sony_a6700_cp_machine_type = {
    .name       = TYPE_SONY_A6700_CP_MACHINE,
    .parent     = TYPE_MACHINE,
    .instance_size = sizeof(SonyA6700CpState),
    .instance_init = sony_a6700_cp_instance_init,
    .class_init = sony_a6700_cp_class_init,
};

static void sony_a6700_cp_machine_register(void)
{
    type_register_static(&sony_a6700_cp_machine_type);
}

type_init(sony_a6700_cp_machine_register)
