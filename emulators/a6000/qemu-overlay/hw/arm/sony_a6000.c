/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * From voxivoid/a6000-qemu (commit 62cf3bc)
 *   qemu-overlay/hw/arm/sony_a6000.c,
 * ported to QEMU 11.1.3.  voxivoid/a6000-qemu adapts
 * Oein/a5000-emulator (GPL-2.0, Park SungHyun; base commit 6ad36bd) to
 * the ILCE-6000.  The original description follows; its docs/reference/
 * paths are files in voxivoid/a6000-qemu.
 */
/*
 * Sony ILCE-6000 (A6000) — CXD90014 "BIONZ X" SoC machine model.
 *
 * Goal: run the unmodified official firmware (3.21) exactly like the
 * real camera.  Hardware addresses were recovered from the firmware
 * itself; provenance and status: docs/reference/HARDWARE.md and
 * docs/A6000_ROADMAP.md.  Firmware code addresses quoted in comments
 * (av-cam, kernel, libObj, ...) come from the reference analysis in
 * docs/reference/ (an earlier firmware build of the same platform) unless
 * marked "3.21"; they must be re-found before relying on them.
 *
 *   0x80000000  DDR, 1 GiB (kernel cmdline: mem=256M@0x80000000,
 *               mem=576M@0x9C000000, secgrp sections in between)
 *   0xC0000000  on-chip memory, 16 MiB (SMP mailbox at +0x5000)
 *   0xF2000000  PL011 UART0 (ttyAM0, GIC 150)  +0x1000 UART1 (151)
 *               +0x2000 UART2 (152)
 *   0xF2402000  watchdog (CXD4115 channel, bit31 = reset)
 *   0xF2915000  system controller (chip id 0x500, reset request)
 *   0xF2403000  CXD4115 timer block (GIC 153..)
 *   0xF8000000  Cortex-A5 MPCore private region (SCU, GICC +0x100,
 *               global timer +0x200, private timers +0x600, GICD +0x1000)
 *   0xF8002000  L2C-310
 *
 * Kernel entry: raw Image at PA 0x80038000 (PAGE_OFFSET 0x40000000,
 * TEXT_OFFSET 0x38000), machine id 0xDA8 "ARM-CXD90014", ATAG boot.
 */

#include "qemu/osdep.h"
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "cpu.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/boards.h"
#include "hw/core/loader.h"
#include "hw/char/pl011.h"
#include "hw/cpu/a9mpcore.h"
#include "hw/misc/unimp.h"
#include "hw/arm/boot.h"
#include "hw/arm/machines-qom.h"
#include "hw/sd/sdhci.h"
#include "hw/misc/cxd90014_adc.h"
#include "hw/misc/cxd90014_sa.h"
#include "hw/misc/cxd90014_zima.h"
#include "hw/misc/cxd90014_jog.h"
#include "ui/input.h"
#include "hw/misc/cxd90014_sio.h"
#include "hw/misc/a6k_nfc.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/qdev-properties-system.h"
#include "net/net.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "system/system.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/rtc.h"
#include "chardev/char.h"
#include "monitor/qdev.h"
#include "qom/object.h"

#define A6K_DDR_BASE        0x80000000ULL
#define A6K_DDR_SIZE        (1024 * MiB)
#define A6K_KERNEL_ADDR     0x80038000ULL
#define A6K_INITRD_ADDR     0x80628000ULL
/* boot scratch inside memrsv 0x28000@0x80000000, clear of the MUMIN
 * hand-off (0x80000000+0x20000) and the wbimem page at 0x80021000 */
#define A6K_ATAG_ADDR       0x80024000ULL
#define A6K_STUB_ADDR       0x80025000ULL
#define A6K_STUB_ENTRY      28  /* word: ldr pc literal (kernel entry) */
#define A6K_STUB_TABLE      29  /* word: ITARGETSR table */
/* still-capture: SIO completion interrupt after the start of a transfer */
#define A6K_SIO_DONE_US     150
#define A6K_SIO_BYTE_US     1
#define A6K_HANDOFF_RTC_LOST 0x800210E4ULL  /* docs/reference/RE_RTC.md section 2 */
/* hand-off page (wbimem=0x1000@0x80021000), docs/reference/RE_WARM_RESUME.md 1.2 */
#define A6K_HANDOFF_PAGE    0x80021000ULL
#define A6K_HANDOFF_SIZE    0x1000
#define A6K_HANDOFF_RESUME  0x80021054ULL   /* pm.resume= (resume vector) */
#define A6K_HANDOFF_SUS_ERR 0x80021060ULL   /* pm.sus_error= */
#define A6K_HOT_SP          0xC0020000u     /* HOT entry sp, see a6k_boot_reset */
#define A6K_MACH_ID         0xDA8
#define A6K_PERIPH_BASE     0xF8000000ULL
#define A6K_L2C_BASE        0xF8002000ULL
#define A6K_UART_BASE       0xF2000000ULL
#define A6K_TIMER_BASE      0xF2403000ULL
#define A6K_NUM_IRQ         256

#define GIC_ID(n)           ((n) - 32)

/* Exact command line passed by the real bootloader: /setting/kemco.txt of
 * the official 3.21 updater (identical in the owner's NAND dump), "kemco"
 * header and the closing "*" line dropped, newlines -> spaces.
 * "-M sony-a6000,console=ttyAM1|ttyAM0" swaps only the console=ttynull
 * token (see a6k_console_token); the Sony PL011 driver additionally needs
 * amba2.console=1 to emit anything.  Override completely with -append.  DDR:
 * mem=256M@0x80000000 + mem=576M@0x9C000000 with 24 x 8 MiB secgrp
 * sections (offline at boot) in between = 0x80000000..0xBFFFFFFF, 1 GiB.
 * Bootloader load table (Backup 0xFA0080) matches: initrd 0x80628000,
 * sa_dfdet.bin 0x96800000, av-cam.bin still 0x83541000.  (H: the real
 * DDR size; only the cmdline's view of it is known.) */
static const char a6k_default_cmdline[] =
    "ramdisk_size=8192 rw noatime noalign lpj=1671168 "
    "heap_profile.records=0 dma_mapping.l2th=0x80000 "
    "snsc_workqueue.kipid=130 manage.irqd=129 softirq.sirqd=128 "
    "exception.reboot=1 softlockup_panic=0 softlockup_thresh=30 "
    "cfg.uart=5 wdt.timeout=500 warm.mode=2 warm.tmo=50000 "
    "warm.resume_drop=0 warm.boot_drop=0 warm.ignore_drop=1 "
    "basic.prof_path=/log/ssbi_prof.bin cfg.poff=0,10 error.led=0,0 "
    "page_alloc.minkb=256 console=ttynull xrstreq=1 wdt.mode=1 "
    "stack_usage=n cxd90014.bam=N ip=off "
    "cmpr.path=/system/sabin/ssboot.bin "
    "cmpr.path2=/system/sabin/ssboot_any.bin tmonitor.addr=0x82000000 "
    "tmonitor.size=0x500000 tmonitor.mask=0 rootfstype=ext2 "
    "root=/dev/ram0 init=/sbin/init initrd=0x80628000,8M "
    "pm.resume=0x80021054 pm.sus_error=0x80021060 "
    "wbi_memclr=0x800210e8 wbimem=0x1000@0x80021000 "
    "wbimem=0xE5000@0x82D90000 wbimem=0x8000@0x82EAE000 "
    "wbimem=0x500000@0x82FC0000 wbimem=0x30000@0x96800000 "
    "wbimem=0x80000@0x8E680000 wbimem=0x384E000@0x8F708000 "
    "wbimem=0x1E000@0x9334F000 wbimem=0x2000@0x93383000 "
    "wbimem=0x680000@0x933AD000 wbimem=0xEC000@0x96083000 "
    "wbimem=0x200000@0x96600000 cmpr.mem=0x8000@0x9A000000 "
    "warm.mem_dst=0xC00000@0x9B000000 "
    "warm.mem_work=0x600000@0x9C000000 wbi_cmpr.waddr=0x5D000000 "
    "wbi_cmpr.wsize=0x100000 wbi_cmpr.nbuf=12 "
    "boottime=0x20000@0x834C0000 klog.addr=0x834E0000 "
    "klog.size=0x20000 alog.addr=0x8345ffc0 alog.size=0x60040 "
    "alog.clock=cpu mem=256M@0x80000000@0 mem=576M@0x9C000000@2 "
    "memrsv=0x28000@0x80000000 memrsv=0x13B1000@0x82D90000 "
    "memrsv=0x1980000@0x8E680000 "
    "secgrp=8M@0x90000000@1:offline:0x90000000 "
    "secgrp=8M@0x90800000@1:offline:0x90800000 "
    "secgrp=8M@0x91000000@1:offline:0x91000000 "
    "secgrp=8M@0x91800000@1:offline:0x91800000 "
    "secgrp=8M@0x92000000@1:offline:0x92000000 "
    "secgrp=8M@0x92800000@1:offline:0x92800000 "
    "secgrp=8M@0x93000000@1:offline:0x93000000 "
    "secgrp=8M@0x93800000@1:offline:0x93800000 "
    "secgrp=8M@0x94000000@1:offline:0x94000000 "
    "secgrp=8M@0x94800000@1:offline:0x94800000 "
    "secgrp=8M@0x95000000@1:offline:0x95000000 "
    "secgrp=8M@0x95800000@1:offline:0x95800000 "
    "secgrp=8M@0x96000000@1:offline:0x96000000 "
    "secgrp=8M@0x96800000@1:offline:0x96800000 "
    "secgrp=8M@0x97000000@1:offline:0x97000000 "
    "secgrp=8M@0x97800000@1:offline:0x97800000 "
    "secgrp=8M@0x98000000@1:offline:0x98000000 "
    "secgrp=8M@0x98800000@1:offline:0x98800000 "
    "secgrp=8M@0x99000000@1:offline:0x99000000 "
    "secgrp=8M@0x99800000@1:offline:0x99800000 "
    "secgrp=8M@0x9a000000@1:offline:0x9a000000 "
    "secgrp=8M@0x9a800000@1:offline:0x9a800000 "
    "secgrp=8M@0x9b000000@1:offline:0x9b000000 "
    "secgrp=8M@0x9b800000@1:offline:0x9b800000 memrsv=576M@0x9C000000";

#define TYPE_A6K_MACHINE MACHINE_TYPE_NAME("sony-a6000")
OBJECT_DECLARE_SIMPLE_TYPE(A6KMachineState, A6K_MACHINE)

struct A6KMachineState {
    MachineState parent;
    ARMCPU *cpu[4];
    hwaddr entry;
    bool debug_console;             /* alias for console=ttyAM1 */
    char *console;                  /* ttynull / ttyAM1 / ttyAM0, NULL=unset */
    char *shell_socket;             /* UART2 server address HOST:PORT */
    char *provision;
    char *nand_file;
    bool nand_snapshot;             /* guest NAND writes are discarded */
    char *preload;
    char *loader;
    char *fb;
    char *usb_socket;               /* A6KU server address HOST:PORT */
    char *nfc;                      /* NFC "virtual phone" chardev id */
    DeviceState *gpio;
    QEMUTimer *submicro_t;
    int submicro_step;
    bool submicro;
    bool still_capture;             /* simulated still capture (opt-in) */
    char *still_source;             /* its picture: file:PATH or NULL */
    /* capture handshake (CAIF, category 3), a6k_caif_* */
    struct { uint8_t cat, cmd, dir; uint16_t len; } caif_q[16];
    unsigned caif_head, caif_tail;
    bool caif_active, caif_hdr_sent, caif_s2req;
    uint16_t caif_rem;
    uint8_t caif_cat, caif_cmd, caif_dir;
    uint16_t caif_len;
    QEMUTimer *caif_t;
    QEMUTimer *caif_exp_t;
    QEMUTimer *caif_fall_t;
    bool caif_slot_b_due;               /* CPU sent slot A, B outstanding */
    bool caif_frame_open;               /* a frame waits for its read-out */
    bool caif_start_pending;            /* S2REQ rose during that frame */
    unsigned caif_b_tries;
    int64_t link_busy_until;            /* a channel-3 transfer is in flight */
    int64_t caif_idle_until;
    bool caif_cmd_mode;                 /* link may still be in 1/0 */
    unsigned caif_unanswered;
    int caif_exp_step;
    uint32_t caif_exp_reads;            /* port 0 reads at the last step */
    unsigned caif_exp_wait;
    uint8_t *submicro_frames;
    int adc_key[4];                 /* qcode holding each ADC key ladder */
    int mode_dial;                  /* A6000 KEY_POS_MODE_DIAL value, 0 = none */
    bool key_shift;                 /* host Shift held (zoom speed) */
    bool key_s2;                    /* shutter fully pressed */
    DeviceState *adc[2];
    DeviceState *jog;               /* control-wheel counter */
    char *submicro_file;
    /* sub-micro RTC (docs/reference/RE_RTC.md section 7) */
    time_t rtc_offset;              /* seconds added to qemu_get_timedate */
    uint8_t rtc_set[6];             /* last applied TX clock write */
    bool rtc_set_valid;
    int rtc_ack;                    /* replies that still echo rtc_set */
    bool rtc_lost;
    bool wifi_off;                  /* wifi=off: mmc1 bus left empty */
    /* E-mount lens (docs/reference/RE_LENS_EMOUNT.md section 5) */
    char *lens;
    bool lens_ekit;
    bool lens_pwr_req;              /* slot-B TX TLV 0x0A data[1] bit0 */
    DeviceState *lens_dev;          /* a6k-lens (lens=ekit) */
    /* sub-micro power-off (docs/reference/RE_REBOOT.md section A.5, 4.4) */
    uint8_t poff_req;               /* slot-B TX TLV 0x0A data[1] & 0x42 */
    bool poff_ack_logged;
    bool sm_rd_pending;             /* previous slot-A TX was a 0x41 */
    uint8_t sm_rd_hdr[5];           /* its bytes 1..5 (address, length) */
    uint8_t sm_mem[4][0x180];       /* micro memory regions (A.4 table) */
    uint8_t sa_tx_last[128];        /* last normal slot-A TX packet */
    uint8_t sa_tx_boot[128];        /* the first one after reset */
    bool sa_tx_valid, sa_tx_boot_valid;
    int poff_level;                 /* p0.10 latch as last reported */
    int poff_mode;                  /* A6K_POFF_* from poff= (auto) */
    char *poff;
    QEMUTimer *poff_t;
    /* off kinds and the power lever (RE_REBOOT.md B.4, B.5, B.7) */
    uint8_t off_info[0x22];         /* slot-A TX +0x13..+0x21 (frame offs) */
    bool off_info_valid;            /* latched; cleared on power-on */
    bool powered_off;               /* VM suspended = camera off */
    bool lever_on;                  /* power slide switch, kept on reset */
    Notifier wakeup;
    Notifier suspend;
    int reset_kind;                 /* A6K_RESET_* consumed on reset */
    /* warm off -> HOT resume (docs/reference/RE_WARM_RESUME.md section 3) */
    bool warm_resume;               /* -M warm-resume=on|off */
    bool hdmi;                      /* -M hdmi=on|off: cable plugged */
    char *hdmi_edid;                /* -M hdmi-edid=FILE */
    DeviceState *hdmi_tx, *cec;
    bool dram_retained;             /* last off kept DDR in self-refresh */
    uint32_t hot_entry;             /* resume vector for the HOT reset */
    uint8_t *handoff_pristine;      /* factory hand-off ROM blob copy */
    bool handoff_live;              /* blob holds a live page copy */
    char *cmdline;
    uint8_t *kernel, *initrd;
    size_t kernel_len, initrd_len;
    Notifier init_done;
    MemoryRegion prov_rom;
    MemoryRegion iram;
    MemoryRegion arm7_sram;
};

/* ---- boot: ATAGs + a 4-instruction stub, like the Sony bootloader ---- */

#define ATAG_NONE    0x00000000
#define ATAG_CORE    0x54410001
#define ATAG_MEM     0x54410002
#define ATAG_INITRD2 0x54420005
#define ATAG_CMDLINE 0x54410009

static void a6k_write_atags(const char *cmdline, uint32_t initrd_size)
{
    uint32_t buf[1024];
    int n = 0;

    buf[n++] = 5; buf[n++] = ATAG_CORE;
    buf[n++] = 1; buf[n++] = 4096; buf[n++] = 0;

    /* the cmdline's mem= banks (the kernel ignores ATAGs anyway) */
    buf[n++] = 4; buf[n++] = ATAG_MEM;
    buf[n++] = 256 * MiB; buf[n++] = 0x80000000;
    buf[n++] = 4; buf[n++] = ATAG_MEM;
    buf[n++] = 576 * MiB; buf[n++] = 0x9C000000;

    if (initrd_size) {
        buf[n++] = 4; buf[n++] = ATAG_INITRD2;
        buf[n++] = A6K_INITRD_ADDR; buf[n++] = initrd_size;
    }

    size_t len = strlen(cmdline) + 1;
    if (len > 3000) {
        error_report("sony-a6000: command line too long");
        exit(1);
    }
    uint32_t words = (len + 3) / 4;
    buf[n++] = 2 + words; buf[n++] = ATAG_CMDLINE;
    memset(&buf[n], 0, words * 4);
    memcpy(&buf[n], cmdline, len);
    n += words;

    buf[n++] = 0; buf[n++] = ATAG_NONE;

    for (int i = 0; i < n; i++) {
        buf[i] = cpu_to_le32(buf[i]);
    }
    rom_add_blob_fixed("a6k.atags", buf, n * 4, A6K_ATAG_ADDR);
}

/*
 * The Sony head.S never validates r2/ATAGs (its early init clobbers r2).
 * The bootloader instead hands over the command line through a magic
 * block at PA 0x80033000: "kemco" followed by the cmdline (setup_arch:
 * strncmp(p, "kemco", 5), then copies from p+5, '\n'/'\r' -> ' ').
 * Memory layout then comes from the mem=/memrsv= parameters.
 */
#define A6K_KEMCO_ADDR      0x80033000ULL
static void a6k_write_kemco(const char *cmdline)
{
    size_t len = strlen(cmdline);
    if (len + 6 > 0x1000) {
        error_report("sony-a6000: command line too long for kemco block");
        exit(1);
    }
    char *buf = g_malloc0(len + 6);
    memcpy(buf, "kemco", 5);
    memcpy(buf + 5, cmdline, len);
    address_space_write(&address_space_memory, A6K_KEMCO_ADDR,
                        MEMTXATTRS_UNSPECIFIED, buf, len + 6);
    g_free(buf);
}

/*
 * GICD_ITARGETSR8..63 (SPIs 32..255) as the Sony bootloader leaves them:
 * read from the real camera (re/device/hwdump/GICD.BIN, offset 0x820, fw
 * 1.10, running system).  Sony's gic_dist_init never programs targets and
 * irq_select_affinity (0x4004f0d8) derives each IRQ's affinity from this
 * byte, so it decides which CPU gets which interrupt -- e.g. the per-CPU
 * tick timers 153/155/156/157 -> CPU0/1/2/3 (without that, CPUs 1-3 get no
 * tick, RCU callbacks never run there and rcu_barrier() hangs umount).
 * Bytes that are 0 (IRQ unused on the real camera) become CPU0 here so a
 * source that is enabled anyway is not lost [deviation, harmless].
 */
static const uint32_t a6k_gicd_itargetsr[56] = {
    0x04010102, 0x04040404, 0x02020202, 0x02020202,
    0x02020202, 0x02020202, 0x02020202, 0x02020202,
    0x04020202, 0x04040404, 0x04040404, 0x02020201,
    0x04020200, 0x01040404, 0x02020000, 0x00000400,
    0x02020000, 0x02020200, 0x02020202, 0x04000000,
    0x00000400, 0x00000000, 0x02040100, 0x01040101,
    0x01010101, 0x04040104, 0x01040004, 0x01040101,
    0x01010004, 0x04020101, 0x02010101, 0x02010804,
    0x04010804, 0x04040404, 0x01010104, 0x02040402,
    0x02040402, 0x02020204, 0x02020202, 0x01010102,
    0x00010101, 0x01010101, 0x01020100, 0x01010101,
    0x02020201, 0x01020202, 0x01010002, 0x00010100,
    0x01000101, 0x01010101, 0x01000101, 0x01010101,
    0x01010101, 0x01010101, 0x00000000, 0x01010000,
};

static void a6k_write_stub(void)
{
    /*
     * What the Sony bootloader does before entering the kernel:
     *  - program the SPI targets (a6k_gicd_itargetsr, real-camera values);
     *  - make the ack-less frame sources edge-triggered: SYSV 98/99 and the
     *    VPH vsyncs 101/102 (their av-cam handlers never touch the device,
     *    as level interrupts they would re-enter endlessly) [hypothesis];
     *  - same for the NFC data-ready IRQ 125 (P0.4, ICFGR7 bit 27): its
     *    ISR nfc_rsrc_irq only posts an event, one reader command must be
     *    one ISR run (docs/reference/RE_NFC.md section 4.3) [hypothesis];
     *  - same for every GPIO pin interrupt, 121..135 (p0.0-14), 137..143
     *    (p1.0-6) and 144 (p0.16); 136 is the DFE interrupt controller
     *    (cxd90014-dfe) and stays level.  The pin model holds the line
     *    for 1 ms after a pin edge ("pulse-us").  Level-triggered, the
     *    CPU took one pin edge about 30 times while the line was held
     *    (IRQ 133, the sub-micro link strobe p0.12: 45000 acknowledges in
     *    40 s instead of 1400, counted with -trace gic_acknowledge_irq),
     *    and an edge it could not take within that millisecond was lost
     *    (now and then a key press).  The handlers of these lines only
     *    post an event, so one pin edge must be one ISR run [hypothesis:
     *    the real bootloader's ICFGR values are not known];
     *  - r0 = 0, r1 = machine id, r2 = tags, jump to the kernel.
     */
    uint32_t stub[A6K_STUB_TABLE + 56] = {
        0xe59f3048,             /* ldr r3, =0xF8001820        */
        0xe59f4048,             /* ldr r4, =0xF8001900        */
        0xe28f6064,             /* add r6, pc, #0x64 (table)  */
        0xe4965004,             /* 1: ldr r5, [r6], #4        */
        0xe4835004,             /* str r5, [r3], #4           */
        0xe1530004,             /* cmp r3, r4                 */
        0x3afffffb,             /* blo 1b                     */
        0xe59f3034,             /* ldr r3, =0xF8001C18 (ICFGR6) */
        0xe59f5034,             /* ldr r5, =0x28A0            */
        0xe5835000,             /* str r5, [r3]               */
        0xe59f5030,             /* ldr r5, =0xAAA80000        */
        0xe5835004,             /* str r5, [r3, #4] (ICFGR7)  */
        0xe59f502c,             /* ldr r5, =0xAAA8AAAA        */
        0xe5835008,             /* str r5, [r3, #8] (ICFGR8)  */
        0xe3a05002,             /* mov r5, #2       (IRQ 144) */
        0xe583500c,             /* str r5, [r3, #12] (ICFGR9) */
        0xe3a00000,             /* mov r0, #0                 */
        0xe59f101c,             /* ldr r1, =A6K_MACH_ID       */
        0xe59f201c,             /* ldr r2, =A6K_ATAG_ADDR     */
        0xe59ff01c,             /* ldr pc, =A6K_KERNEL_ADDR   */
        0xf8001820,
        0xf8001900,
        0xf8001c18,
        0x000028a0,             /* IRQ 98, 99, 101, 102 edge-triggered */
        0xaaa80000,             /* IRQ 121..127 (p0.0-6) */
        0xaaa8aaaa,             /* IRQ 128..143 without 136 */
        A6K_MACH_ID,
        (uint32_t)A6K_ATAG_ADDR,
        (uint32_t)A6K_KERNEL_ADDR,
    };
    for (int i = 0; i < 56; i++) {
        uint32_t w = a6k_gicd_itargetsr[i];
        for (int b = 0; b < 4; b++) {
            if (!((w >> (8 * b)) & 0xff)) {
                w |= 1u << (8 * b);
            }
        }
        stub[A6K_STUB_TABLE + i] = w;
    }
    for (size_t i = 0; i < ARRAY_SIZE(stub); i++) {
        stub[i] = cpu_to_le32(stub[i]);
    }
    /* the kernel entry literal (word A6K_STUB_ENTRY) is left out of the ROM
     * blobs: a6k_boot_reset() writes it on every reset (normally
     * A6K_KERNEL_ADDR; the updater core enters elsewhere) */
    rom_add_blob_fixed("a6k.stub", stub, A6K_STUB_ENTRY * 4, A6K_STUB_ADDR);
    rom_add_blob_fixed("a6k.stub-gicd", &stub[A6K_STUB_TABLE], 56 * 4,
                       A6K_STUB_ADDR + A6K_STUB_TABLE * 4);
}

/*
 * Secondary-core boot ROM behaviour: wait for an event, then jump to the
 * address the boot CPU stored at 0xC0005010 + 4*(cpu-1)
 * (cxd90014_smp_init writes cxd90014_secondary_entry there and issues SEV).
 */
#define A6K_SMP_STUB_ADDR   0x80025200ULL
static void a6k_write_smp_stub(void)
{
    uint32_t stub[] = {
        0xee103fb0,             /* mrc p15, 0, r3, c0, c0, 5  (MPIDR) */
        0xe2033003,             /* and r3, r3, #3                     */
        0xe2433001,             /* sub r3, r3, #1                     */
        0xe59f2014,             /* ldr r2, =0xC0005010                */
        0xe0822103,             /* add r2, r2, r3, lsl #2             */
        0xe320f002,             /* 1: wfe                             */
        0xe5920000,             /* ldr r0, [r2]                       */
        0xe3500000,             /* cmp r0, #0                         */
        0x0afffffb,             /* beq 1b                             */
        0xe12fff10,             /* bx r0                              */
        0xc0005010,
    };
    for (size_t i = 0; i < ARRAY_SIZE(stub); i++) {
        stub[i] = cpu_to_le32(stub[i]);
    }
    rom_add_blob_fixed("a6k.smpstub", stub, sizeof(stub), A6K_SMP_STUB_ADDR);
}

static void a6k_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);

    cpu_reset(cs);
    if (cs->cpu_index == 0) {
        cpu_set_pc(cs, A6K_STUB_ADDR);
    } else {
        cpu_set_pc(cs, A6K_SMP_STUB_ADDR);
    }
}

static void a6k_regfile_ex(const char *name, hwaddr base, uint64_t size,
                           const char *init, const char *autoclear, int prio)
{
    DeviceState *d = qdev_new("cxd90014-regfile");
    qdev_prop_set_string(d, "name", name);
    qdev_prop_set_uint64(d, "size", size);
    qdev_prop_set_uint64(d, "base", base);
    if (init) {
        qdev_prop_set_string(d, "init", init);
    }
    if (autoclear) {
        qdev_prop_set_string(d, "autoclear", autoclear);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(d), 0, base, prio);
}

static void a6k_regfile(const char *name, hwaddr base, uint64_t size)
{
    a6k_regfile_ex(name, base, size, NULL, NULL, -1000);
}

/*
 * Sub-micro (power/front micro) HLE, transport level only
 * (docs/reference/RE_SUBMICRO_LINK.md).  The micro strobes p0.12 (IRQ 133, link event
 * 0) while its request line p3.17 stays low; av-cam then runs one 128-byte
 * full-duplex exchange: CPU status frame (type 0x31) out, micro status frame
 * (0x30) in.  On its periodic tick the CPU also clocks a 128-byte slot-A
 * packet; the micro's slot-A (0x20) comes back.  Both reply frames are the
 * real camera's own frames from the WBI snapshot (data/submicro_frames.bin;
 * the power-off flag in TLV 3 cleared, CRC-16/CCITT-FALSE recomputed).
 * Contents are replayed as-is, never synthesised.
 */
/* CRC-16/CCITT-FALSE over bytes 0..125, stored little-endian at 126 */
static void a6k_submicro_crc(uint8_t *f)
{
    uint16_t c = 0xffff;
    for (int i = 0; i < 126; i++) {
        c ^= f[i] << 8;
        for (int b = 0; b < 8; b++) {
            c = (c & 0x8000) ? (c << 1) ^ 0x1021 : c << 1;
        }
    }
    f[126] = c;
    f[127] = c >> 8;
}

/*
 * The media-slot switches are read by the sub-micro and reported in slot A:
 * byte 2 bit4 = slot 0 (SD/MS combo) card present, bit0 = slot 0 second
 * flag [? lock], bit5/bit1 = slot 1 (av-cam 439161D4/439162A8, used when the
 * slot config mode is <= 1; task 48 turns them into the 0x28017C front-media
 * notify that mcmn_drv forwards to libInfraMediaDetect).  The snapshot frame
 * says "no card"; with an SD drive attached, model the closed switch.
 */
static void a6k_submicro_card_inserted(uint8_t *frames)
{
    frames[2] |= 0x10;
    a6k_submicro_crc(frames);
}

/*
 * Front keys are read by the sub-micro too: slot A bytes 28/29 are the
 * "CAkey1" word (av-cam field parser 43AC73AE: b28 | b29 << 8, copied to the
 * task-48 state +24 = 0x43ED43C8 and served to input.ko on sync queue
 * 0x280132).  input.ko's key table (Backup 0x1120000): bit1 = PLAY (0x1F7),
 * bit2 = MENU (0x1AB), both active high; bit0 = the power lever, a held
 * two-position slide switch (BF_KEY_POWER_SLIDE), 1 = ON, input.ko keycode
 * 0x0002 POWER "pressed" while it is 0 (RE_REBOOT.md B.5).  The snapshot
 * word is 0x0201.
 */
#define A6K_LEVER_BIT       0
static void a6k_submicro_front_key(A6KMachineState *s, int bit, bool down)
{
    if (!s->submicro_frames) {
        return;
    }
    int i = 28 + bit / 8;               /* CAkey1 = bytes 28.. (bit 9 = byte 29) */

    if (down) {
        s->submicro_frames[i] |= 1 << (bit % 8);
    } else {
        s->submicro_frames[i] &= ~(1 << (bit % 8));
    }
    a6k_submicro_crc(s->submicro_frames);
}

/*
 * Battery-backed clock of the sub-micro (docs/reference/RE_RTC.md sections 1.1, 7).
 * RX slot A bytes 6..12 = {status 2 = valid, yy, mon, day, hour, min, sec},
 * binary, UTC, year 2000 + yy (av-cam 43AC65FA).  Time source: the QEMU RTC
 * (-rtc base=...) plus a session offset set by the CPU's clock writes.
 */
static void a6k_rtc_now(A6KMachineState *s, uint8_t *b)
{
    struct tm tm;

    qemu_get_timedate(&tm, s->rtc_offset);
    /*
     * udate_get_localtime clamps to [Backup default year (2014), 2037] and
     * rewrites the RTC when outside (RE_RTC.md section 2 step 5): keep the
     * reported year inside that range.
     */
    int year = MIN(MAX(tm.tm_year + 1900, 2014), 2037);
    b[0] = year - 2000;
    b[1] = tm.tm_mon + 1;
    b[2] = tm.tm_mday;
    b[3] = tm.tm_hour;
    b[4] = tm.tm_min;
    b[5] = tm.tm_sec;
}

/*
 * CPU -> micro "set clock": TX slot A (type 0x21) bytes 4..10 =
 * {0x02, yy, mon, day, hour, min, sec} UTC (av-cam 43AC663E).  The TX
 * builder 43914E28 keeps the request pending until rx[6] has bit 1 set and
 * rx[7..12] echo the written yy..ss, so the written bytes are reported
 * verbatim until the request is dropped, then the clock ticks on from them.
 * Observed: after the ack the CPU sends TX byte 4 = 0 again, so one request
 * is applied once (on its first packet) and the next write re-arms.
 */
#define A6K_RTC_ACK_REPLIES 20      /* hypothesis: cap of ~1 s of ticks */

static void a6k_rtc_tx(A6KMachineState *s, const uint8_t *tx)
{
    const uint8_t *w = tx + 5;
    struct tm want = { 0 }, now;

    if (tx[0] != 0x21) {
        return;
    }
    if (tx[4] != 2) {
        s->rtc_ack = 0;             /* request acknowledged and dropped */
        s->rtc_set_valid = false;
        return;
    }
    if (s->rtc_set_valid && !memcmp(s->rtc_set, w, 6)) {
        return;
    }
    if (w[1] < 1 || w[1] > 12 || w[2] < 1 || w[2] > 31 || w[3] > 23 ||
        w[4] > 59 || w[5] > 59) {
        qemu_log_mask(LOG_GUEST_ERROR, "sony-a6000: bad RTC write "
                      "%02x %02x %02x %02x %02x %02x\n",
                      w[0], w[1], w[2], w[3], w[4], w[5]);
        return;
    }
    want.tm_year = 100 + w[0];
    want.tm_mon = w[1] - 1;
    want.tm_mday = w[2];
    want.tm_hour = w[3];
    want.tm_min = w[4];
    want.tm_sec = w[5];
    qemu_get_timedate(&now, 0);
    s->rtc_offset = mktimegm(&want) - mktimegm(&now);
    memcpy(s->rtc_set, w, 6);
    s->rtc_set_valid = true;
    s->rtc_ack = A6K_RTC_ACK_REPLIES;
    info_report("sony-a6000: sub-micro RTC set to 20%02u-%02u-%02u "
                "%02u:%02u:%02u UTC", w[0], w[1], w[2], w[3], w[4], w[5]);
}

/*
 * Micro memory read/written through slot-A packets 0x41 (docs/reference/RE_REBOOT.md
 * section A.4): the four regions of av-cam's table 0x43EA797C.  On a cold
 * power-off av-cam reads 0x20000500 and 0x00030100 (256 bytes each) and
 * only commits the micro's power mode 0x0D20 once both reads completed.
 * hypothesis: the real content is unknown; nothing on the off path checks
 * it, so zero-filled regions stand in.
 */
static const struct {
    uint32_t addr, len;
} a6k_sm_regions[4] = {
    { 0x00010100, 0x080 },
    { 0x00020280, 0x180 },
    { 0x20000500, 0x100 },
    { 0x00030100, 0x100 },
};

static uint8_t *a6k_sm_mem(A6KMachineState *s, uint32_t addr, int n)
{
    for (int i = 0; i < ARRAY_SIZE(a6k_sm_regions); i++) {
        uint32_t off = addr - a6k_sm_regions[i].addr;
        if (addr >= a6k_sm_regions[i].addr &&
            off + n <= a6k_sm_regions[i].len) {
            return s->sm_mem[i] + off;
        }
    }
    qemu_log_mask(LOG_UNIMP, "sony-a6000: sub-micro memory 0x%08x+%d "
                  "outside the known regions (zeros)\n", addr, n);
    return NULL;
}

/*
 * Slot-A 0x41 = CPU memory request (av-cam 43915604/4391383C): bytes 1..4
 * micro address (LE), byte 5 = length (<= 0x78), bit 7 = write with the data
 * at 6...  The answer is due in the RX of the NEXT exchange (the micro loads
 * its TX before the transfer): type 0x40, bytes 1..4 address echo [? not
 * checked by av-cam], byte 5 length, data at 6.. (parser 439149F8/43913AC0).
 * A write is answered with length 0 [? write ack not decoded; not used on
 * the power-off path].
 */
static void a6k_submicro_mem_reply(A6KMachineState *s, uint8_t *out)
{
    uint32_t addr = ldl_le_p(s->sm_rd_hdr);
    bool wr = s->sm_rd_hdr[4] & 0x80;
    int n = wr ? 0 : MIN(s->sm_rd_hdr[4] & 0x7f, 0x78);
    uint8_t *m = n ? a6k_sm_mem(s, addr, n) : NULL;

    memset(out, 0, 128);
    out[0] = 0x40;
    memcpy(out + 1, s->sm_rd_hdr, 4);
    out[5] = n;
    if (m) {
        memcpy(out + 6, m, n);
    }
    a6k_submicro_crc(out);
}

static void a6k_submicro_mem_tx(A6KMachineState *s, const uint8_t *tx)
{
    s->sm_rd_pending = tx[0] == 0x41;
    if (!s->sm_rd_pending) {
        return;
    }
    memcpy(s->sm_rd_hdr, tx + 1, 5);
    if (tx[5] & 0x80) {
        int n = MIN(tx[5] & 0x7f, 0x78);
        uint8_t *m = a6k_sm_mem(s, ldl_le_p(tx + 1), n);
        if (m) {
            memcpy(m, tx + 6, n);
        }
    }
}

/*
 * Off data in the slot-A TX frame (docs/reference/RE_REBOOT.md B.1, B.4).  upm
 * k_upm_snd_hcrn_ura sends the end data (factor, warm, restart) to av-cam;
 * av-cam's TX item 38 writer 439126DC fills +0x1B (0x80 | warm), +0x1C..+0x1D
 * (439121A8: restart kind delay, returns next boot 32 / 33), +0x1E = factor,
 * +0x1F..+0x21 = wake masks (Backup 0x28000D for factor 7, 0x28000A for the
 * factors listed in 0x28000F, else 00 01 81); item 42 writer 43915AC0 sets
 * +0x13 bit 0 = off data valid, +0x14 = factor, +0x15 = next boot code
 * (0x20 = power up again, 0x21 = stay off).  The micro acts on the last
 * valid set at the p0.10 drop, so it is latched until power-on.
 */
#define A6K_OFF_VALID       0x13    /* bit 0 */
#define A6K_OFF_FACTOR      0x14
#define A6K_OFF_NEXT        0x15    /* 0x20 restart, 0x21 (0x1F) stay off */
#define A6K_OFF_WARM        0x1B    /* bit 0: 1 warm (type 27), 0 cold */
#define A6K_OFF_WAKE        0x1F    /* +0x1F..+0x21 wake masks */
#define A6K_OFF_NEXT_RESTART 0x20

static void a6k_submicro_off_latch(A6KMachineState *s, const uint8_t *tx)
{
    const uint8_t *o = s->off_info;

    if (tx[0] != 0x21 || !(tx[A6K_OFF_VALID] & 1)) {
        return;
    }
    if (s->off_info_valid &&
        !memcmp(s->off_info + A6K_OFF_VALID, tx + A6K_OFF_VALID,
                sizeof(s->off_info) - A6K_OFF_VALID)) {
        return;
    }
    memcpy(s->off_info + A6K_OFF_VALID, tx + A6K_OFF_VALID,
           sizeof(s->off_info) - A6K_OFF_VALID);
    s->off_info_valid = true;
    info_report("sony-a6000: sub-micro off data: factor %d, next 0x%02x "
                "(%s), %s, wake %02x %02x %02x", o[A6K_OFF_FACTOR],
                o[A6K_OFF_NEXT],
                o[A6K_OFF_NEXT] == A6K_OFF_NEXT_RESTART ? "restart" : "off",
                (o[A6K_OFF_WARM] & 1) ? "warm" : "cold", o[A6K_OFF_WAKE],
                o[A6K_OFF_WAKE + 1], o[A6K_OFF_WAKE + 2]);
}

static void a6k_submicro_slot_a(A6KMachineState *s, const uint8_t *tx,
                                uint8_t *out)
{
    if (s->sm_rd_pending) {
        a6k_submicro_mem_reply(s, out);
    } else {
        memcpy(out, s->submicro_frames, 128);
        out[6] = 2;                 /* clock valid (bit 1 = write ack) */
        if (s->rtc_ack > 0) {
            s->rtc_ack--;
            memcpy(out + 7, s->rtc_set, 6);
        } else {
            a6k_rtc_now(s, out + 7);
        }
        a6k_submicro_crc(out);
    }
    a6k_submicro_mem_tx(s, tx);
    a6k_submicro_off_latch(s, tx);
    if (tx[0] != 0x41) {
        memcpy(s->sa_tx_last, tx, 128);
        s->sa_tx_valid = true;
        if (!s->sa_tx_boot_valid) {
            memcpy(s->sa_tx_boot, tx, 128);
            s->sa_tx_boot_valid = true;
        }
    }
}

/* find TLV @id in a slot-B frame (RE_SUBMICRO_LINK.md section 3.1) */
static uint8_t *a6k_submicro_tlv(uint8_t *f, int id, int minlen)
{
    int end = MIN(4 + f[2], 126);

    for (int o = 4; o + 4 <= end; o += 4 + f[o + 1]) {
        if (f[o] == id) {
            return f[o + 1] >= minlen && o + 4 + minlen <= end ?
                   f + o + 4 : NULL;
        }
    }
    return NULL;
}

/*
 * Lens power is switched by the micro (Backup 0x01250007 = 1): the CPU asks
 * in its slot-B TLV 0x0A data[1] bit0 (av-cam 436B760C), the micro answers
 * in TLV 0x03 data[3] bit0 (consumer 436B75CC; RE_LENS_EMOUNT.md 2.3).  Only
 * acknowledged with a lens model attached (lens=ekit).
 *
 * Power mode of the link (docs/reference/RE_REBOOT.md sections A.2, A.3): the CPU asks
 * for mode 0x0D20 (cold power-off) with TX TLV 0x0A data[1] bit 6 and for
 * 0x0D09 with bit 1 (av-cam 4369C580); the slot-B RX parser 4369B88C only
 * commits the mode once the micro reports RX TLV 0x03 data[1] bit 6 (resp.
 * bit 0 for 0x0D09 [? static only, not exercised]).  The snapshot frame
 * comes from a camera that was powering off (bit 6 set; mkdata.py clears
 * it), so the ack follows the request: set while requested.  Answered in
 * the same exchange [? real micro latency unknown; 4369B88C re-checks every
 * frame].
 */
static void a6k_submicro_slot_b(A6KMachineState *s, uint8_t *tx, uint8_t *out)
{
    uint8_t *t;
    bool dirty = false;

    if (tx[0] == 0x31 && (t = a6k_submicro_tlv(tx, 0x0a, 2))) {
        s->lens_pwr_req = t[1] & 1;
        if (s->lens_dev) {
            /* the micro switches the lens supply with its ack */
            qemu_set_irq(qdev_get_gpio_in(s->lens_dev, 2), s->lens_pwr_req);
        }
        s->poff_req = t[1] & 0x42;
    }
    memcpy(out, s->submicro_frames + 128, 128);
    if (s->lens_ekit && s->lens_pwr_req &&
        (t = a6k_submicro_tlv(out, 0x03, 4))) {
        t[3] |= 1;
        dirty = true;
    }
    if (s->poff_req && (t = a6k_submicro_tlv(out, 0x03, 2))) {
        if (s->poff_req & 0x40) {
            t[1] |= 0x40;
        }
        if (s->poff_req & 0x02) {
            t[1] |= 0x01;
        }
        dirty = true;
        if (!s->poff_ack_logged) {
            s->poff_ack_logged = true;
            info_report("sony-a6000: sub-micro power-off request "
                        "acknowledged (TLV 0x0a data[1] = 0x%02x)",
                        s->poff_req);
        }
    }
    if (dirty) {
        a6k_submicro_crc(out);
    }
}

/*
 * Capture handshake (CAIF, link category 3), docs/reference/RE_SUBMICRO_LINK.md
 * sections 1.3/2/2.1.  The micro drives the mechanical shutter; av-cam's
 * CaptureUtilityCAIF talks to it with link command exchanges: the micro
 * raises the request line p3.17 and edges the strobe p0.12; the CPU clocks
 * an 8-byte header {x, cat, cmd, dir, len LE, 0, 0} on SIO ch3; dir 2 asks
 * the CPU for its queued data; for len != 0 the next strobe edge starts
 * the data phase (<= 128-byte segments).
 * Rows (av-cam 3.21: (cat, cmd) -> row table 0x43C900FE, row handlers
 * 0x43FE87F0, trace names 0x43FE82B8; minimum lengths from the rows'
 * allocate handlers).  Order from CaptureUtilityCAIF's error strings
 * ("[CA->EN]CAIF Recieve Error! Focal Length", CommandID check):
 *   S2REQ p10.3 high (CAP_REQ)      CPU   on the full press
 *   (3, 0)  CaptureStartRes  7      micro
 *   (3, 1)  CaptureSetting   poll   CPU   22 bytes in practice
 *   (3, 2)  FocalLength      75     micro
 *   (3, 10) PupilPosition    2      micro
 *   (3, 11) DefocusValue     poll   CPU
 *   EXP_READY p7.15 high            CPU   -> p0.16 edges, (3, 3)
 *   (3, 3)  ExposureEnd      2      micro (START_END)
 *   READ_START p7.13 high           CPU   -> (3, 5), (3, 12)
 *   (3, 5)  CaptureDataComm  1536   micro
 *   (3, 12) EBCCalcNotify    6      micro
 * Lengths: a row's allocate handler (436B8BC4 for (3, 0), table 43FE87F4)
 * allocates max(len, MIN) bytes and has the link store the len data bytes
 * at +8, so the real payload is at most MIN - 8 (MIN = 15, 83, 10, 10,
 * 1544, 14 for commands 0, 2, 3, 10, 5, 12).  Sent with len = MIN or more,
 * the data ran 8 bytes past its buffer: the 20-byte CaptureStartRes sat in
 * a 32-byte block of the OS message pool and zeroed the free-list link of
 * the next block.  The pool then ran dry as soon as the firmware used that
 * many blocks at once, every small allocation failed (0xFFFFFC01) and the
 * camera hung, in that capture or any time after it.
 * Line names from the link trace table (Backup F9045D/5E = p7.15,
 * F90457/58 = p7.13).  hypothesis: the payloads (all zero here), the
 * 50 ms exposure and the p0.16 edge order; the payload layouts are not
 * decoded.  The a6400 still-capture HLE (bionz-x-research qemu-a6400,
 * sony_a6400.c) uses the same category-3 commands.
 */
/*
 * The micro's side of the link, following av-cam 3.21's link task (table
 * machine, dispatcher 436BC140, state object 43E777E4 +0xE/+0xF; from
 * static analysis in Kagander/a6k-emulator, not re-derived here).  Its
 * events: 0 = strobe (one per p0.12 pulse),
 * 1 = SIO transfer done, 2 = request from another task, 4 = tick per V.
 *   4/1 idle      tick: start slot A (needs p10.3 low, p0.12 low) -> 4/2
 *                 strobe: p3.17 high -> 1/0 and header; low -> slot B
 *   4/2 slot A    done -> 4/3             (a strobe is latched)
 *   4/3           strobe: p3.17 low -> slot B -> 4/4; high: refused
 *   4/4 slot B    done -> 4/1
 *   1/0 command   strobe -> 8-byte header -> 3/1;  tick with p3.17 and
 *                 p10.3 low -> 4/1
 *   3/1 header    done; with len != 0 ONE strobe (before or after the
 *                 completion) starts the whole data phase, the driver
 *                 chains the <= 128-byte segments itself -> 3/2 -> 1/0;
 *                 direction 2 (poll) -> 2/2: strobe and a request queued
 *                 by the capture task, then the CPU sends -> 2/3 -> 1/0
 * The link has no timeouts.  So the micro gives exactly one pulse per
 * step, after the previous transfer has completed, and looks at what the
 * CPU clocks to know where the link is.  The timer only repeats a request
 * that got no answer for half a second (a tick can start slot A in the
 * same moment).
 */
/* run a6k_link_step after delay_us, and not before the transfer in flight
 * has completed */
static void a6k_link_at(A6KMachineState *s, int64_t delay_us)
{
    int64_t t = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                delay_us * SCALE_US;
    timer_mod(s->caif_t, MAX(t, s->link_busy_until));
}

static void a6k_caif_fall(void *opaque)
{
    A6KMachineState *s = opaque;
    s->submicro_step = 0;
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 12), 0);
}

/* one link event 0: a 200 us pulse on p0.12 (the rising edge interrupts) */
static void a6k_link_strobe(A6KMachineState *s, bool request)
{
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 3 * 32 + 17), request);
    s->submicro_step = 1;
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 12), 1);
    timer_mod(s->caif_fall_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              200 * SCALE_US);
}

static void a6k_link_step(void *opaque)
{
    A6KMachineState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    if (now < s->link_busy_until) {
        timer_mod(s->caif_t, s->link_busy_until);
        return;
    }
    if (s->caif_slot_b_due) {
        /* the CPU clocked slot A and waits in 4/3: slot B, request low */
        a6k_link_strobe(s, false);
        if (++s->caif_b_tries > 3) {
            s->caif_slot_b_due = false;     /* it is not waiting for one */
        }
        a6k_link_at(s, 100000);
        return;
    }
    if (!s->caif_active) {
        if (s->caif_head == s->caif_tail) {
            return;
        }
        if (now < s->caif_idle_until) {
            /* the capture task has to take the previous message first */
            timer_mod(s->caif_t, s->caif_idle_until);
            return;
        }
        s->caif_cat = s->caif_q[s->caif_head].cat;
        s->caif_cmd = s->caif_q[s->caif_head].cmd;
        s->caif_dir = s->caif_q[s->caif_head].dir;
        s->caif_len = s->caif_rem = s->caif_q[s->caif_head].len;
        s->caif_head = (s->caif_head + 1) % ARRAY_SIZE(s->caif_q);
        s->caif_active = true;
        s->caif_hdr_sent = false;
        s->caif_unanswered = 0;
        info_report("sony-a6000: CAIF %s (%u, %u) len 0x%x",
                    s->caif_dir == 2 ? "poll CPU ->" : "micro -> CPU",
                    s->caif_cat, s->caif_cmd, s->caif_len);
    }
    if (!s->caif_hdr_sent) {
        /* 4/1 or 1/0: request high and a strobe give the header.  Without
         * an answer the link may sit in 4/3 after a slot A the model did
         * not see as one: every other try is a slot-B strobe. */
        a6k_link_strobe(s, !(s->caif_unanswered++ & 1));
        /* Not sooner: the link has no timeout and answers late while the
         * CPU encodes earlier frames of a burst.  Every extra strobe is one
         * more event; one that is replayed in 1/0 after the message starts
         * a header exchange the micro has nothing to say in (the fourth
         * frame of a burst stalled after such retries at 20 ms). */
        a6k_link_at(s, 500000);
    } else if (s->caif_rem == s->caif_len) {
        /* header done: the one strobe of the data phase.  Repeating it is
         * harmless in 3/1 and 2/2 (a poll also waits for the capture
         * task's data), not once the data moves. */
        a6k_link_strobe(s, true);
        a6k_link_at(s, 500000);
    }
}

static void a6k_caif_kick(A6KMachineState *s)
{
    if (!s->caif_active && !timer_pending(s->caif_t)) {
        a6k_link_at(s, 150);
    }
}


static void a6k_caif_send(A6KMachineState *s, uint8_t cat, uint8_t cmd,
                          uint8_t dir, uint16_t len)
{
    unsigned next = (s->caif_tail + 1) % ARRAY_SIZE(s->caif_q);
    if (next == s->caif_head) {
        return;
    }
    s->caif_q[s->caif_tail].cat = cat;
    s->caif_q[s->caif_tail].cmd = cmd;
    s->caif_q[s->caif_tail].dir = dir;
    s->caif_q[s->caif_tail].len = len;
    s->caif_tail = next;
    a6k_caif_kick(s);
}

static void a6k_caif_s2req(void *opaque, int n, int level)
{
    A6KMachineState *s = opaque;
    bool rise = level && !s->caif_s2req;
    s->caif_s2req = level;
    s->caif_cmd_mode = true;
    info_report("sony-a6000: S2REQ %s", level ? "high" : "low");
    if (rise && s->caif_frame_open) {
        /* Continuous shooting and Sweep Panorama: the CPU requests the next
         * frame right after ExposureEnd, before it has started the read-out
         * of the current one.  Answered at once, the CaptureStartRes and the
         * settings poll of the next frame went out ahead of CaptureDataComm
         * and the capture task, which waits for that, never answered the
         * poll.  The next frame starts when READ_START has fallen.
         * hypothesis: that this is where the real micro resumes. */
        s->caif_start_pending = true;
    } else if (rise) {
        /*
         * The micro needs time to react.  Answering within 150 us reached
         * the link's receive handler before the capture task waited for
         * the message, and the link then stayed in state 3/2 in about half
         * of the runs.  hypothesis: 20 ms.
         */
        s->caif_frame_open = true;
        s->caif_idle_until = MAX(s->caif_idle_until,
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20 * SCALE_MS);
        a6k_caif_send(s, 3, 0, 0, 7);       /* >CaptureStartRes */
    }
}

/*
 * Exposure: the micro runs the mechanical shutter and reports through
 * p0.16 (GIC 144, av-cam's link logs "ExpBefore" / "ExpStartComp" on its
 * edges), then sends >ExposureEndNotify (3, 3).  hypothesis: the edge
 * order and the 50 ms exposure (the real shutter time is in the
 * CaptureSettingNotfy payload, not decoded).
 */
uint32_t cxd90014_gpio_in_reads(DeviceState *dev, int port);

static void a6k_caif_exposure(void *opaque)
{
    A6KMachineState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    uint32_t reads = cxd90014_gpio_in_reads(s->gpio, 0);

    /* The two p0.16 edges are separate link events and the firmware reads
     * the level for each.  On timers alone both could fire back to back
     * after the guest had been held up (the model encoding a JPEG, a busy
     * host): one interrupt, one level, and the capture task waited for the
     * other event for good (bursts stalled after ExposureEnd).  So each
     * step also waits until the firmware has read port 0 since the last
     * one, for at most half a second. */
    if (s->caif_exp_step && reads == s->caif_exp_reads &&
        s->caif_exp_wait++ < 100) {
        timer_mod(s->caif_exp_t, now + 5 * SCALE_MS);
        return;
    }
    s->caif_exp_reads = reads;
    s->caif_exp_wait = 0;
    switch (s->caif_exp_step++) {
    case 0:                             /* ExpBefore */
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 16), 1);
        timer_mod(s->caif_exp_t, now + 10 * SCALE_MS);
        break;
    case 1:                             /* ExpStartComp */
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 16), 0);
        timer_mod(s->caif_exp_t, now + 50 * SCALE_MS);
        break;
    default:
        a6k_caif_send(s, 3, 3, 0, 2);       /* >ExposureEndNotify */
        break;
    }
}

/* the micro's next step after a completed message */
static void a6k_caif_done(A6KMachineState *s, uint8_t cat, uint8_t cmd)
{
    if (cat != 3) {
        return;
    }
    switch (cmd) {
    case 0:                             /* >CaptureStartRes sent */
        a6k_caif_send(s, 3, 1, 2, 0x80);    /* poll <CaptureSettingNotfy */
        break;
    case 1:                             /* got the capture settings */
        a6k_caif_send(s, 3, 2, 0, 75);      /* >FocalLengthNotify */
        break;
    case 2:                             /* >FocalLengthNotify sent */
        a6k_caif_send(s, 3, 10, 0, 2);      /* >PupilPositionNotify */
        break;
    case 10:
        a6k_caif_send(s, 3, 11, 2, 0x80);   /* poll <DefocusValueNotify */
        break;
    }
}

/* EXP_READY (p7.15, CPU -> micro): run the shutter, then START_END */
static void a6k_caif_exp_ready(void *opaque, int n, int level)
{
    A6KMachineState *s = opaque;
    info_report("sony-a6000: EXP_READY %s", level ? "high" : "low");
    if (level) {
        s->caif_exp_step = 0;
        timer_mod(s->caif_exp_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  SCALE_MS);
    }
}

/* READ_START (p7.13, CPU -> micro): image read-out data and EBC */
static void a6k_caif_read_start(void *opaque, int n, int level)
{
    A6KMachineState *s = opaque;
    info_report("sony-a6000: READ_START %s", level ? "high" : "low");
    if (level) {
        s->caif_idle_until = MAX(s->caif_idle_until,
            qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20 * SCALE_MS);
        a6k_caif_send(s, 3, 5, 0, 1536);   /* >CaptureDataComm */
        a6k_caif_send(s, 3, 12, 0, 6);     /* >EBCCalcNotify */
    } else {
        s->caif_frame_open = false;
        if (s->caif_start_pending) {
            s->caif_start_pending = false;
            if (s->caif_s2req) {
                s->caif_frame_open = true;
                s->caif_idle_until = MAX(s->caif_idle_until,
                    qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 20 * SCALE_MS);
                a6k_caif_send(s, 3, 0, 0, 7);
            }
        }
    }
}

/* SIO transfer while a CAIF message is in flight; true if handled */
static bool a6k_caif_xfer(A6KMachineState *s, uint8_t *buf, int len)
{
    if (!s->caif_active) {
        return false;
    }
    if (!s->caif_hdr_sent) {
        if (len != 8) {
            return false;               /* a frame: a6k_submicro_xfer */
        }
        uint8_t hdr[8] = { 0, s->caif_cat, s->caif_cmd, s->caif_dir,
                           s->caif_len & 0xff, s->caif_len >> 8, 0, 0 };
        memcpy(buf, hdr, 8);
        s->caif_hdr_sent = true;
        s->caif_unanswered = 0;
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 3 * 32 + 17), 1);
        if (s->caif_len) {
            a6k_link_at(s, 0);          /* data strobe after the header */
            return true;
        }
    } else {
        int take = MIN(len, s->caif_rem);
        if (s->caif_dir != 2) {
            memset(buf, 0, len);        /* micro -> CPU payload */
        } else if (len < 128) {
            take = s->caif_rem;         /* CPU sent its last segment */
        }
        s->caif_rem -= take;
        if (s->caif_rem) {
            return true;                /* the driver chains the segments */
        }
    }
    s->caif_active = false;
    /* EBC follows CAP_DATA only after the capture task has taken it */
    s->caif_idle_until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                         (s->caif_cmd == 5 ? 80 : 30) * SCALE_MS;
    s->caif_cmd_mode = true;
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 3 * 32 + 17), 0);
    a6k_caif_done(s, s->caif_cat, s->caif_cmd);
    timer_mod(s->caif_t, s->caif_idle_until);
    return true;
}

static void a6k_submicro_xfer(void *opaque, int ch, uint8_t *buf, int len)
{
    A6KMachineState *s = opaque;
    uint8_t out[256];

    if (ch == 3 && s->still_capture) {
        /* no strobe before the completion interrupt of this transfer */
        s->link_busy_until = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
            (A6K_SIO_DONE_US + A6K_SIO_BYTE_US * len + 200) * SCALE_US;
    }
    /* The capture handshake runs on the link channel (3) only.  The CPU
     * also clocks 2 bytes on channel 0 about every 66 ms; taken as
     * handshake data, such a transfer ended a poll early and the link then
     * waited in 2/2 for good. */
    if (ch == 3 && s->still_capture && a6k_caif_xfer(s, buf, len)) {
        return;
    }
    if (len < 128 || !s->submicro_frames) {
        memset(buf, 0, len);            /* 8-byte header phase: nothing */
        return;
    }
    if (ch == 3 && s->still_capture) {
        /* a 128-byte slot A leaves the link in 4/3 until the strobe for
         * slot B; a message waits until that frame is through */
        s->caif_slot_b_due = len == 128 && buf[0] != 0x31;
        s->caif_b_tries = 0;
        s->caif_unanswered = 0;
        if (s->caif_slot_b_due || s->caif_active ||
            s->caif_head != s->caif_tail) {
            a6k_link_at(s, 0);
        }
    }
    /* buf holds the CPU's TX packet(s) until it is overwritten below */
    if (buf[0] != 0x31 && !s->caif_active && !s->caif_s2req) {
        s->caif_cmd_mode = false;       /* CPU slot A: back in frame mode */
    }
    if (buf[0] == 0x31) {
        a6k_submicro_slot_b(s, buf, out);
    } else {
        a6k_rtc_tx(s, buf);
        a6k_submicro_slot_a(s, buf, out);
    }
    if (len > 128) {
        /* 256-byte exchange: slot A followed by slot B */
        a6k_submicro_slot_b(s, buf + 128, out + 128);
    }
    memcpy(buf, out, MIN(len, 256));
}

static void a6k_submicro_tick(void *opaque)
{
    A6KMachineState *s = opaque;
    if (!s->gpio) {
        return;
    }
    if (!s->still_capture) {
        /* p0.12 must be LOW when the engine tick samples it, otherwise the
         * CPU skips its slot-A exchange ("FrtComSkip"): give a 1 ms strobe
         * every 50 ms (each edge is a link event 0; the trailing one is
         * ignored in the states it lands in). */
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 3 * 32 + 17), 0);
        s->submicro_step ^= 1;
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 12),
                     s->submicro_step);
        timer_mod(s->submicro_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  (s->submicro_step ? SCALE_MS : 49 * SCALE_MS));
        return;
    }
    timer_mod(s->submicro_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              50 * SCALE_MS);
    if (s->caif_s2req || s->caif_active || s->caif_cmd_mode ||
        s->caif_slot_b_due || s->caif_head != s->caif_tail ||
        qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) < s->link_busy_until) {
        /* No status strobe while the link is or may be in command mode: in
         * 1/0 it starts a header exchange, and answered with zeros that
         * left the link in 3/2.  The link stays in 1/0 after the last
         * message until its own tick sees p3.17 and S2REQ low and clocks
         * a slot-A frame, which clears caif_cmd_mode. */
        return;
    }
    /* status strobe: in 4/1 the CPU answers with a slot-B exchange.  p0.12
     * is low again long before the next tick samples it (a high level
     * makes the CPU skip its slot A, "FrtComSkip"). */
    a6k_link_strobe(s, false);
}

/*
 * Camera buttons from the host keyboard (QEMU window or HMP "sendkey").
 * Wiring from input.ko's key table (Backup 0x1120000, docs/reference/RE_INPUT_I2C_POWER.md
 * section 7); Sony key codes named by libObj's key-name table (file 0xEE1078:
 * {code, "KEY_TACT_..."}) and mapped to event0 codes by libInputServant
 * (0x3364: 0x03->103, 0x30->108, 0x1AF->106, 0x15->105, 0x1AC->232, ...):
 *   ADC ch 0x0D (= unit 1 ch 1) control-wheel resistor ladder, pressed bands
 *     0..91 ENTER (0x1AC), 92..273 UP (0x03), 274..439 LEFT (0x15),
 *     440..599 DOWN (0x30), 600..772 RIGHT (0x1AF); released = 1023
 *   ADC ch 0x0C (= unit 1 ch 0) 0..91 DELETE (0x1F8)
 *   ADC ch 0x0F (= unit 1 ch 3) zoom lever, one key 0x1BF whose value is
 *     the band: 80..244 = 2, 245..358 = 0x8002, 359..442 = 0x8001,
 *     443..514 = 1, 515..1023 = 0 (centre).  Reading 1/2 = tele slow/fast,
 *     0x8001/0x8002 = wide slow/fast [? sign bit = wide, not verified]
 *   GPIO P10.10 active low = STARTSTOP (0x1F0, the MOVIE button)
 *   sub-micro slot A byte 28 bit 2 MENU (0x1AB), bit 1 PLAY (0x1F7)
 *   GPIO p0.1/p0.11 S1 (0x1F1), p1.5/p0.13 S2 (0xA7), all active low
 * Host keys: arrows, Enter = centre, M = MENU, P = PLAY, O = power lever,
 * [ / ] = control wheel CCW / CW, , / . = top control dial CCW / CW,
 * Delete/Backspace = delete, R = MOVIE, T/W = zoom tele/wide (slow; with
 * Shift held = fast), S = shutter half press, Shift+S or S+Space = full.
 * Band mid-points are used.
 */
static void a6k_adc_key(A6KMachineState *s, int ch, int qcode, bool down,
                        int level)
{
    if (!s->adc[1]) {
        return;
    }
    if (down) {
        s->adc_key[ch] = qcode;
        cxd90014_adc_set(s->adc[1], ch, level);
    } else if (s->adc_key[ch] == qcode) {
        s->adc_key[ch] = 0;
        cxd90014_adc_set(s->adc[1], ch, cxd90014_adc_idle(s->adc[1], ch));
    }
}

/*
 * A6000 mode dial (input.ko key table in the A6000 Backup.bin, rows with key
 * 0x7025 KEY_POS_MODE_DIAL, opt 18/1/2): a position switch read as two
 * resistor ladders, ADC ch 0x0E (unit 1 ch 2) and ch 0x0F (unit 1 ch 3).
 * At every position exactly one of them sits in a band; the key's value is
 * the position number:
 *   ch 0x0E: 0..91 = 6, 92..273 = 4, 274..439 = 5, 440..599 = 3, 600..772 = 2
 *   ch 0x0F: 0..91 = 1, 92..273 = 11, 274..439 = 8, 440..599 = 10, 600..772 = 7
 * (no position 9).  Modes verified in the emulator by the OSD mode icon
 * (stock 3.21, each position set on its own): 1 iA, 2 Superior Auto, 3 P,
 * 5 A, 4 S, 6 M, 7 MR (Memory recall), 10 Movie, 8 Sweep Panorama, 11 SCN.
 * The table is in physical dial order.  The level is the channel's idle
 * level, so it survives resets.
 */
static const struct { int value, ch, level; const char *mode; } a6k_mode_dial[] = {
    { 1, 3, 45, "iA" }, { 2, 2, 686, "iA+" }, { 3, 2, 520, "P" },
    { 5, 2, 356, "A" }, { 4, 2, 182, "S" }, { 6, 2, 45, "M" },
    { 7, 3, 686, "MR" }, { 10, 3, 520, "Movie" }, { 8, 3, 356, "Panorama" },
    { 11, 3, 182, "SCN" },
};

static int a6k_mode_dial_index(int value)
{
    for (int i = 0; i < ARRAY_SIZE(a6k_mode_dial); i++) {
        if (a6k_mode_dial[i].value == value) {
            return i;
        }
    }
    return -1;
}

static void a6k_apply_mode_dial(A6KMachineState *s)
{
    int i = a6k_mode_dial_index(s->mode_dial);

    if (!s->adc[1]) {
        return;
    }
    if (s->adc[0] && s->still_capture) {
        /* Posture sensor: av-cam's judge 43A0B9C0 reads ADC unit 0
         * channels 6 and 7 and compares them with two thresholds
         * (0x1D1 / 0x210).  Both low = camera held level (Exif
         * orientation 1); with both at full scale every photo is tagged
         * as rotated by 180 degrees. */
        cxd90014_adc_set_idle(s->adc[0], 6, 0);
        cxd90014_adc_set_idle(s->adc[0], 7, 0);
    }
    cxd90014_adc_set_idle(s->adc[1], 2, 1023);
    cxd90014_adc_set_idle(s->adc[1], 3, 1023);
    if (i >= 0) {
        cxd90014_adc_set_idle(s->adc[1], a6k_mode_dial[i].ch,
                              a6k_mode_dial[i].level);
    }
    info_report("sony-a6000: mode dial %s (position %d)",
                i >= 0 ? a6k_mode_dial[i].mode : "none", s->mode_dial);
}

/* Page Up / Page Down: turn the dial one detent (physical order) */
static void a6k_step_mode_dial(A6KMachineState *s, int dir)
{
    int n = ARRAY_SIZE(a6k_mode_dial);
    int i = a6k_mode_dial_index(s->mode_dial);

    i = i < 0 ? 0 : (i + dir + n) % n;
    s->mode_dial = a6k_mode_dial[i].value;
    a6k_apply_mode_dial(s);
}

/*
 * Shutter: S1 (half) = p0.1 + p0.11, S2 (full) = p1.5 + p0.13, active low
 * (see hw/gpio/cxd90014_gpio.c reset).  Each switch drives both of its
 * interrupt lines [? two lines per switch inferred from av-cam's IRQ set].
 */
static void a6k_shutter(A6KMachineState *s, bool s1, bool s2)
{
    if (!s->gpio) {
        return;
    }
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 1), !s1);
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 11), !s1);
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 1 * 32 + 5), !s2);
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 13), !s2);
}

static void a6k_power_on(A6KMachineState *s, const char *why);

/*
 * Power lever (host key O, RE_REBOOT.md B.5, B.7 step 4): each key-down
 * flips the slide switch; key-up is ignored.  While on, ON -> OFF lets the
 * firmware power off by itself (factor 7); while off, OFF -> ON powers on.
 */
static void a6k_power_lever(A6KMachineState *s)
{
    s->lever_on = !s->lever_on;
    a6k_submicro_front_key(s, A6K_LEVER_BIT, s->lever_on);
    info_report("sony-a6000: power lever %s", s->lever_on ? "ON" : "OFF");
    if (s->powered_off && s->lever_on) {
        a6k_power_on(s, "power lever");
    }
}

/*
 * While off the SoC is unpowered and only the micro watches its wake
 * sources.  After an idle power save (factor 8/9, the Backup 0x28000F list
 * with wake mask Backup 0x28000A = 81 FF FE) the micro also wakes on keys:
 * hypothesis: S (shutter), M (MENU) and P (PLAY), the minimal set backed by
 * upm's BF_KEY_RELEASE_APO / MENU_APO / PLAY_APO boot factors; the mask bit
 * meaning is not decoded (RE_REBOOT.md B.2, B.7 step 5).  After a lever off
 * (mask 81 81 81) only the lever wakes it.  Returns true when the key is
 * consumed (never forwarded to the unpowered SoC).
 */
static bool a6k_off_key(A6KMachineState *s, int qcode, bool down)
{
    int f = s->off_info_valid ? s->off_info[A6K_OFF_FACTOR] : -1;

    if (!s->powered_off) {
        return false;
    }
    if (down && s->lever_on && (f == 8 || f == 9) &&
        (qcode == Q_KEY_CODE_S || qcode == Q_KEY_CODE_M ||
         qcode == Q_KEY_CODE_P)) {
        a6k_power_on(s, qcode == Q_KEY_CODE_S ? "shutter" :
                        qcode == Q_KEY_CODE_M ? "MENU" : "PLAY");
    }
    return true;
}

static void a6k_key_event(DeviceState *dev, QemuConsole *src,
                          QemuInputEvent *evt)
{
    A6KMachineState *s = A6K_MACHINE(qdev_get_machine());
    QemuInputKeyEvent *key = &evt->key;
    int qcode = qemu_input_linux_to_qcode(key->key);
    bool down = key->down;

    if (qcode == Q_KEY_CODE_O) {
        if (down) {
            a6k_power_lever(s);
        }
        return;
    }
    if (qcode == Q_KEY_CODE_SHIFT || qcode == Q_KEY_CODE_SHIFT_R) {
        s->key_shift = down;
        return;
    }
    if (a6k_off_key(s, qcode, down)) {
        return;
    }
    switch (qcode) {
    case Q_KEY_CODE_S:
        /* S = half press, Shift+S = full press (passes through S1) */
        if (down) {
            s->key_s2 = s->key_shift;
            a6k_shutter(s, true, s->key_s2);
        } else {
            s->key_s2 = false;
            a6k_shutter(s, false, false);
        }
        break;
    case Q_KEY_CODE_SPC:
        /* Space while S is held = full press */
        s->key_s2 = down;
        a6k_shutter(s, true, down);
        if (!down) {
            a6k_shutter(s, false, false);
        }
        break;
    case Q_KEY_CODE_BRACKET_RIGHT:
    case Q_KEY_CODE_BRACKET_LEFT:
        /*
         * control wheel: ] = CW (event0 525), [ = CCW (526); Shift = x4.
         * av-cam takes one wheel step per 4 counts of TPU channel 0 (S
         * mode: 1 count did nothing, 4 moved the shutter speed one stop
         * third, 8 two), so one key press is 4 counts; the top dial
         * (channel 1, below) steps once per count.
         */
        if (down && s->jog) {
            int n = (s->key_shift ? 4 : 1) * 4;
            cxd90014_jog_step(s->jog,
                              qcode == Q_KEY_CODE_BRACKET_RIGHT ? n : -n);
        }
        break;
    case Q_KEY_CODE_DOT:
    case Q_KEY_CODE_COMMA:
        /* top control dial (TPU channel 1): . = CW, , = CCW; Shift = x4 */
        if (down && s->jog) {
            int n = s->key_shift ? 4 : 1;
            cxd90014_jog_step_ch(s->jog, 1,
                                 qcode == Q_KEY_CODE_DOT ? n : -n);
        }
        break;
    /*
     * C1 / Fn / AEL on the DELETE ladder, ADC ch 0x0C (A6000 Backup.bin key
     * table; names from libObj's KEY_ table): 92..273 AEL (0x7090),
     * 274..439 Fn (0x7095), 440..599 C1 = KEY_TACT_CUSTOM (0x66).
     * Host keys A / F / C.
     */
    case Q_KEY_CODE_A:
        a6k_adc_key(s, 0, qcode, down, 182);
        break;
    case Q_KEY_CODE_F:
        a6k_adc_key(s, 0, qcode, down, 356);
        break;
    case Q_KEY_CODE_C:
        a6k_adc_key(s, 0, qcode, down, 520);
        break;
    case Q_KEY_CODE_PGUP:
    case Q_KEY_CODE_PGDN:
        if (down) {
            a6k_step_mode_dial(s, qcode == Q_KEY_CODE_PGUP ? 1 : -1);
        }
        break;
    /* flash pop-up button: sub-micro CAkey1 bit 9, active low (0x7094
     * KEY_TACT_FLASH_POPUP).  Host key H. */
    case Q_KEY_CODE_H:
        a6k_submicro_front_key(s, 9, !down);
        break;
    case Q_KEY_CODE_RET:
    case Q_KEY_CODE_KP_ENTER:
        a6k_adc_key(s, 1, qcode, down, 45);
        break;
    case Q_KEY_CODE_UP:
        a6k_adc_key(s, 1, qcode, down, 182);
        break;
    case Q_KEY_CODE_LEFT:
        a6k_adc_key(s, 1, qcode, down, 356);
        break;
    case Q_KEY_CODE_DOWN:
        a6k_adc_key(s, 1, qcode, down, 520);
        break;
    case Q_KEY_CODE_RIGHT:
        a6k_adc_key(s, 1, qcode, down, 686);
        break;
    case Q_KEY_CODE_DELETE:
    case Q_KEY_CODE_BACKSPACE:
        a6k_adc_key(s, 0, qcode, down, 45);
        break;
    case Q_KEY_CODE_M:
        a6k_submicro_front_key(s, 2, down);
        break;
    case Q_KEY_CODE_P:
        a6k_submicro_front_key(s, 1, down);
        break;
    case Q_KEY_CODE_R:
        if (s->gpio) {
            qemu_set_irq(qdev_get_gpio_in(s->gpio, 10 * 32 + 10), !down);
        }
        break;
    default:
        break;
    }
}

static const QemuInputHandler a6k_key_handler = {
    .name  = "sony-a6000 buttons",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = a6k_key_event,
};

/* ---- per-reset boot (a legacy reset handler; it is registered before
 * rom_reset, so it must not write into ROM blobs) ---- */

#define A6K_LOADER_DESC     0x80027000ULL
#define A6K_DESC_MAGIC      0x424b3641      /* "A6KB" */
/*
 * Optional descriptor extension (words 5..7): {"A6KX", kdst, idst}.
 * Stage 1 writes it when it boots an image whose load addresses are not
 * the normal ones -- the updater core on nflasha1 (/boot/loadaddr.txt
 * "0x81528000,0x80628000": a zImage entered at its load address, cramfs
 * initrd at 0x80628000).  See docs/reference/RE_UPDATER_BOOT.md.
 */
#define A6K_DESC_XMAGIC     0x584b3641      /* "A6KX" */
#define A6K_STUB_ENTRY_LIT  (A6K_STUB_ADDR + A6K_STUB_ENTRY * 4)
#define A6K_SMP_MBOX        0xC0005010ULL

/*
 * Reset kinds (docs/reference/RE_REBOOT.md section 4.1, docs/reference/RE_WARM_RESUME.md 3).
 * A SoC reset (SYSCTL +0x44, WDT, HMP system_reset) keeps the DDR contents.
 * A cold power-on by the sub-micro (power cycle, or power-on after a cold
 * off) loses them, so a6k_boot_reset clears all of DDR and IRAM before
 * rom_reset restores the ROM blobs (zero stands in for the undefined
 * content after power loss).  A HOT power-on after a warm off keeps DDR
 * (self-refresh) and only loses IRAM.
 */
enum {
    A6K_RESET_SOC = 0,
    A6K_RESET_POWER,
    A6K_RESET_HOT,      /* power-on after a warm off: DDR kept (RE_WARM_RESUME) */
};

#define A6K_IRAM_BASE       0xC0000000ULL
#define A6K_IRAM_SIZE       (16 * MiB)
#define A6K_GPIO_BASE       0xF2910000ULL
#define A6K_POFF_PIN        10      /* p0.10, cfg.poff=0,10 */
#define A6K_POFF_DELAY_MS   100     /* hypothesis: lets the wfi loop settle */

static void a6k_dump_sa_tx(const char *what, const uint8_t *f)
{
    for (int o = 0; o < 64; o += 16) {
        info_report("sony-a6000: slot-A TX %s +0x%02x: %02x %02x %02x %02x "
                    "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
                    "%02x", what, o, f[o], f[o + 1], f[o + 2], f[o + 3],
                    f[o + 4], f[o + 5], f[o + 6], f[o + 7], f[o + 8],
                    f[o + 9], f[o + 10], f[o + 11], f[o + 12], f[o + 13],
                    f[o + 14], f[o + 15]);
    }
}

/*
 * What the sub-micro does on the p0.10 drop (docs/reference/RE_REBOOT.md B.4): with
 * poff=auto (default) it follows the latched off data, +0x15 == 0x20 = power
 * cycle (SWITCH_MODE factor 13, UI reset factor 20), anything else = stay
 * off (idle power save factor 8, power lever factor 7, battery, heat, ...);
 * no off data latched = stay off [? micro default, never observed].
 * poff=restart / poff=off force one of the two.
 */
enum {
    A6K_POFF_AUTO = 0,
    A6K_POFF_RESTART,
    A6K_POFF_OFF,
};

static int a6k_off_factor(A6KMachineState *s)
{
    return s->off_info_valid ? s->off_info[A6K_OFF_FACTOR] : -1;
}

static void a6k_poff_cycle(void *opaque)
{
    A6KMachineState *s = opaque;

    info_report("sony-a6000: sub-micro power cycle (factor %d)",
                a6k_off_factor(s));
    s->reset_kind = A6K_RESET_POWER;
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

/*
 * Camera off = suspended VM: the vCPUs stop, QEMU keeps running, and the
 * input layer still delivers key events (ui/input.c accepts RUNNING and
 * SUSPENDED), so the micro model below can watch its wake sources.  A
 * wakeup (power lever, APO wake key, HMP system_wakeup) runs
 * a6k_power_wakeup, which powers the SoC up: after a warm off (type 27,
 * sus_error 0) with warm-resume=on a HOT resume from the kept DDR image
 * (docs/reference/RE_WARM_RESUME.md 3.1, 3.2), otherwise like the power cycle: DDR and
 * IRAM cleared, cold boot.
 */
static void a6k_power_off(A6KMachineState *s)
{
    const uint8_t *o = s->off_info;

    if (s->off_info_valid) {
        info_report("sony-a6000: sub-micro power off (factor %d, %s, wake "
                    "%02x %02x %02x)", o[A6K_OFF_FACTOR],
                    (o[A6K_OFF_WARM] & 1) ? "warm" : "cold", o[A6K_OFF_WAKE],
                    o[A6K_OFF_WAKE + 1], o[A6K_OFF_WAKE + 2]);
    } else {
        info_report("sony-a6000: sub-micro power off (factor -1, no off "
                    "data)");
    }
    /*
     * Warm off (+0x1B bit 0) with pm.sus_error == 0: the micro keeps DDR
     * powered (the IRAM code left it in self-refresh) and the bootloader
     * will resume from it (docs/reference/RE_WARM_RESUME.md 1.3, 3.1).  sus_error is
     * the bootloader's check; it is read here and again at power-on.
     */
    s->dram_retained = false;
    if (s->warm_resume && s->off_info_valid && (o[A6K_OFF_WARM] & 1)) {
        uint32_t sus_error = ldl_le_phys(&address_space_memory,
                                         A6K_HANDOFF_SUS_ERR);
        s->dram_retained = sus_error == 0;
        info_report("sony-a6000: warm off, sus_error %u: DDR %s", sus_error,
                    s->dram_retained ? "kept (self-refresh)" : "dropped");
    }
    s->powered_off = true;
    qemu_system_suspend_request();
}

static void a6k_power_on(A6KMachineState *s, const char *why)
{
    if (!s->powered_off) {
        return;
    }
    info_report("sony-a6000: sub-micro power on (%s)", why);
    qemu_system_wakeup_request(QEMU_WAKEUP_REASON_OTHER, NULL);
}

/*
 * pause_all_vcpus() (qemu_system_suspend) also stops QEMU_CLOCK_VIRTUAL
 * timers.  The sub-micro stays alive while the SoC is off, and so must
 * the host input path: HMP sendkey releases a key and sends the next one
 * from a QEMU_CLOCK_VIRTUAL timer (ui/input.c qemu_input_queue_delay), so
 * with the clock stopped only the first key press of an off period would
 * ever arrive.  Keep the virtual clock running while off; the vCPUs stay
 * paused, and the power-on reset rebuilds every SoC device anyway.
 */
static void a6k_power_suspended(Notifier *n, void *data)
{
    A6KMachineState *s = container_of(n, A6KMachineState, suspend);

    if (s->powered_off) {
        qemu_clock_enable(QEMU_CLOCK_VIRTUAL, true);
    }
}

static bool a6k_ddr_range(uint32_t pa, uint32_t len);

/*
 * The hand-off page is the preload= ROM blob, and rom_reset runs after
 * a6k_boot_reset, so a reset would put the factory page back over the live
 * one (resume vector, sus_error, RTC word).  For a HOT power-on the live page
 * goes into the blob; the factory copy is put back before any other reset
 * (docs/reference/RE_WARM_RESUME.md 3.2 step 3).
 */
static void a6k_handoff_keep_live(A6KMachineState *s)
{
    uint8_t *blob = rom_ptr(A6K_HANDOFF_PAGE, A6K_HANDOFF_SIZE);

    if (!blob) {
        return;                 /* no preloaded page: nothing overwrites it */
    }
    if (!s->handoff_pristine) {
        s->handoff_pristine = g_memdup2(blob, A6K_HANDOFF_SIZE);
    }
    address_space_read(&address_space_memory, A6K_HANDOFF_PAGE,
                       MEMTXATTRS_UNSPECIFIED, blob, A6K_HANDOFF_SIZE);
    s->handoff_live = true;
}

static void a6k_handoff_restore(A6KMachineState *s)
{
    uint8_t *blob = rom_ptr(A6K_HANDOFF_PAGE, A6K_HANDOFF_SIZE);

    if (s->handoff_live && blob && s->handoff_pristine) {
        memcpy(blob, s->handoff_pristine, A6K_HANDOFF_SIZE);
    }
    s->handoff_live = false;
}

/*
 * Bootloader stand-in for the HOT decision [? the bootloader is not in the
 * update package; RE_WARM_RESUME.md 2.1, 2.2]: resume only with sus_error 0
 * and a resume vector inside DDR, else boot cold.
 */
static bool a6k_hot_resume_ok(A6KMachineState *s)
{
    uint32_t entry = ldl_le_phys(&address_space_memory, A6K_HANDOFF_RESUME);
    uint32_t sus_error = ldl_le_phys(&address_space_memory,
                                     A6K_HANDOFF_SUS_ERR);

    if (sus_error || !a6k_ddr_range(entry, 4) || (entry & 3)) {
        info_report("sony-a6000: HOT resume refused (resume vector 0x%08x, "
                    "sus_error %u), cold boot", entry, sus_error);
        return false;
    }
    s->hot_entry = entry;
    return true;
}

static void a6k_power_wakeup(Notifier *n, void *data)
{
    A6KMachineState *s = container_of(n, A6KMachineState, wakeup);

    if (!s->powered_off) {
        return;
    }
    s->powered_off = false;
    if (s->dram_retained && a6k_hot_resume_ok(s)) {
        a6k_handoff_keep_live(s);
        s->reset_kind = A6K_RESET_HOT;
    } else {
        s->reset_kind = A6K_RESET_POWER;
    }
    s->dram_retained = false;
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

/*
 * Power-off line p0.10 (RE_REBOOT.md 1.4 step 3, 4.4): the IRAM sleep code
 * at 0xC00200C8 writes 0xF2910048 = 0x400 (p0 output clear, from the
 * kernel's cfg.poff=0,10) and then loops on wfi; the sub-micro sees the line
 * drop and removes power.  With restart requested it powers the SoC up
 * again (power cycle), otherwise it stays off.
 */
static void a6k_poff_line(void *opaque, int n, int level)
{
    A6KMachineState *s = opaque;
    bool fall = s->poff_level && !level;
    bool restart;

    s->poff_level = level;
    if (!fall) {
        return;
    }
    /* r15 is only exact to the translation block: enough to tell IRAM */
    uint32_t pc = current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
    info_report("sony-a6000: power-off line p0.10 low (pc ~0x%08x, "
                "off request 0x%02x)", pc, s->poff_req);
    if (s->sa_tx_boot_valid) {
        a6k_dump_sa_tx("at boot", s->sa_tx_boot);
    }
    if (s->sa_tx_valid) {
        a6k_dump_sa_tx("at off", s->sa_tx_last);
    }
    switch (s->poff_mode) {
    case A6K_POFF_RESTART:
        restart = true;
        break;
    case A6K_POFF_OFF:
        restart = false;
        break;
    default:
        restart = s->off_info_valid &&
                  s->off_info[A6K_OFF_NEXT] == A6K_OFF_NEXT_RESTART;
        break;
    }
    info_report("sony-a6000: sub-micro off decision: %s (poff=%s, off data "
                "%s, next 0x%02x, sus_error %u)",
                restart ? "power cycle" : "stay off",
                s->poff_mode == A6K_POFF_RESTART ? "restart" :
                s->poff_mode == A6K_POFF_OFF ? "off" : "auto",
                s->off_info_valid ? "latched" : "none",
                s->off_info_valid ? s->off_info[A6K_OFF_NEXT] : 0,
                ldl_le_phys(&address_space_memory, A6K_HANDOFF_SUS_ERR));
    if (restart) {
        timer_mod(s->poff_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  A6K_POFF_DELAY_MS * SCALE_MS);
    } else {
        a6k_power_off(s);
    }
}

/*
 * Bootloader stand-in: p0.10 is left driven high ("power hold") at power-on
 * [hypothesis: Linux never configures p0.10 (p0 dir = 0x40, out = 0x01 at
 * the shooting screen) yet the sleep code drives it low to power off, so it
 * must have been driven high before the kernel].  Runs after the device
 * reset cleared the GPIO latch.
 */
static void a6k_poff_hold(A6KMachineState *s)
{
    uint32_t bit = cpu_to_le32(1u << A6K_POFF_PIN);

    s->poff_level = 0;
    if (!s->gpio) {
        return;
    }
    address_space_write(&address_space_memory, A6K_GPIO_BASE + 0x44,
                        MEMTXATTRS_UNSPECIFIED, &bit, 4);   /* out set */
    address_space_write(&address_space_memory, A6K_GPIO_BASE + 0x04,
                        MEMTXATTRS_UNSPECIFIED, &bit, 4);   /* dir set */
}

/* sub-micro power-off / memory-read state (micro side, RE_REBOOT.md A.5) */
static void a6k_submicro_poff_reset(A6KMachineState *s)
{
    s->poff_req = 0;
    s->poff_ack_logged = false;
    s->sm_rd_pending = false;
    memset(s->sm_mem, 0, sizeof(s->sm_mem));
    s->sa_tx_valid = s->sa_tx_boot_valid = false;
    if (s->poff_t) {
        timer_del(s->poff_t);
    }
}

static bool a6k_ddr_range(uint32_t pa, uint32_t len)
{
    return pa >= A6K_DDR_BASE && len <= A6K_DDR_SIZE &&
           pa - A6K_DDR_BASE <= A6K_DDR_SIZE - len;
}

/*
 * Bootloader load table preload (docs/reference/RE_RAW_DEVELOP.md §3.2,
 * RE_COLD_BOOT_MODE.md §3, §5.4).  Stage 1 copies the load-table rows of
 * Backup prop 0xFA0080 that lie inside a wbimem= region (sa_dfdet.bin ->
 * 0x9EC00000) and records them at A6K_PRELOAD_DESC {"A6KM", n, {start,
 * end} x n}.  The kernel's wbi_cmdline_parse_mem (0x4033B56C) would clear
 * every wbimem region above 0x80028000 while hand-off wbi_memclr
 * (0x800210E8) == 1, wiping the preloaded file; so for this boot the board
 * presents wbi_memclr = 0 and clears the other wbimem regions itself (their
 * content must not depend on what stage-1 Linux left in DDR).
 * hypothesis: what the real bootloader presents on a cold boot (no code).
 */
#define A6K_PRELOAD_DESC    0x80027040ULL
#define A6K_PRELOAD_MAGIC   0x4d4b3641      /* "A6KM" */
#define A6K_PRELOAD_MAX     8
#define A6K_HANDOFF_MEMCLR  0x800210E8ULL

static void a6k_wbimem_preload(A6KMachineState *s)
{
    AddressSpace *as = &address_space_memory;
    uint32_t d[2 + 2 * A6K_PRELOAD_MAX], zero = 0;
    const char *p = s->cmdline;
    uint8_t *blob;
    uint32_t n;

    address_space_read(as, A6K_PRELOAD_DESC, MEMTXATTRS_UNSPECIFIED, d,
                       sizeof(d));
    for (int i = 0; i < ARRAY_SIZE(d); i++) {
        d[i] = le32_to_cpu(d[i]);
    }
    n = d[1];
    if (d[0] != A6K_PRELOAD_MAGIC || !n || n > A6K_PRELOAD_MAX) {
        return;
    }
    address_space_write(as, A6K_PRELOAD_DESC, MEMTXATTRS_UNSPECIFIED, &zero,
                        4);
    while (p && (p = strstr(p, "wbimem=")) != NULL) {
        char *end;
        uint64_t size = strtoull(p + 7, &end, 0), addr;
        bool keep = false;

        p = end;
        if (*end != '@') {
            continue;
        }
        addr = strtoull(end + 1, &end, 0);
        p = end;
        if (addr <= 0x80028000 || !a6k_ddr_range(addr, size)) {
            continue;               /* the kernel skips these as well */
        }
        for (uint32_t i = 0; i < n; i++) {
            if (d[2 + 2 * i] <= addr + size - 1 && addr <= d[3 + 2 * i]) {
                keep = true;
            }
        }
        if (keep) {
            info_report("sony-a6000: wbimem 0x%" PRIx64 "@0x%" PRIx64
                        " preloaded by stage 1, kept", size, addr);
        } else {
            address_space_set(as, addr, 0, size, MEMTXATTRS_UNSPECIFIED);
        }
    }
    /* the hand-off page is a ROM blob (rom_reset runs after this handler):
     * patch the blob, a6k_handoff_restore puts the factory page back on
     * the next reset */
    blob = rom_ptr(A6K_HANDOFF_PAGE, A6K_HANDOFF_SIZE);
    if (blob) {
        if (!s->handoff_pristine) {
            s->handoff_pristine = g_memdup2(blob, A6K_HANDOFF_SIZE);
        }
        stl_le_p(blob + (A6K_HANDOFF_MEMCLR - A6K_HANDOFF_PAGE), 0);
        s->handoff_live = true;
    } else {
        address_space_write(as, A6K_HANDOFF_MEMCLR, MEMTXATTRS_UNSPECIFIED,
                            &zero, 4);
    }
    info_report("sony-a6000: stage 2 — wbi_memclr = 0, other wbimem "
                "regions cleared by the board");
}

static void a6k_boot_reset(void *opaque)
{
    A6KMachineState *s = opaque;
    AddressSpace *as = &address_space_memory;
    uint32_t d[8];
    bool ext;

    bool hot = s->reset_kind == A6K_RESET_HOT;

    if (hot) {
        /*
         * HOT power-on (docs/reference/RE_WARM_RESUME.md 3.2): DDR stayed in
         * self-refresh, only the SoC lost power.  IRAM is gone (rom_reset
         * then restores the bootloader's IRAM/SRAM data as on every
         * power-on); kernel, initrd, kemco and the loader descriptor are
         * not touched (the live kernel owns that memory).
         */
        address_space_set(as, A6K_IRAM_BASE, 0, A6K_IRAM_SIZE,
                          MEMTXATTRS_UNSPECIFIED);
        info_report("sony-a6000: power-on, HOT resume (DDR kept) -> "
                    "0x%08x", s->hot_entry);
        s->off_info_valid = false;          /* micro: off data consumed */
    } else {
        a6k_handoff_restore(s);             /* factory page for this boot */
    }
    if (s->reset_kind == A6K_RESET_POWER) {
        /* power loss: DDR and IRAM content gone, ROM blobs come back next */
        address_space_set(as, A6K_DDR_BASE, 0, A6K_DDR_SIZE,
                          MEMTXATTRS_UNSPECIFIED);
        address_space_set(as, A6K_IRAM_BASE, 0, A6K_IRAM_SIZE,
                          MEMTXATTRS_UNSPECIFIED);
        info_report("sony-a6000: power-on (DDR and IRAM cleared)");
        s->off_info_valid = false;          /* micro: off data consumed */
    }
    s->reset_kind = A6K_RESET_SOC;
    /* any reset powers the SoC: a host system_reset while off (not via the
     * wakeup path) would otherwise leave powered_off set and a6k_off_key
     * would swallow every key */
    s->powered_off = false;
    a6k_poff_hold(s);
    a6k_submicro_poff_reset(s);

    address_space_read(as, A6K_LOADER_DESC, MEMTXATTRS_UNSPECIFIED, d,
                       sizeof(d));
    for (int i = 0; i < 8; i++) {
        d[i] = le32_to_cpu(d[i]);
    }
    /*
     * A reset sends the secondaries back to the boot-ROM wait loop
     * (a6k_write_smp_stub); the release mailbox written by the previous
     * kernel's cxd90014_smp_init must not survive it, or they jump into
     * that kernel's (now stale) secondary entry before the new kernel
     * releases them.  On power-on the IRAM is zero, which is the state
     * reproduced here [hypothesis: the real boot ROM/bootloader clears
     * it; the normal boot only worked because stage 2 reloads the same
     * kernel at the same address].
     */
    uint32_t mbox[3] = { 0 };
    address_space_write(as, A6K_SMP_MBOX, MEMTXATTRS_UNSPECIFIED, mbox,
                        sizeof(mbox));

    uint32_t entry = cpu_to_le32(hot ? s->hot_entry : A6K_KERNEL_ADDR);
    address_space_write(as, A6K_STUB_ENTRY_LIT, MEMTXATTRS_UNSPECIFIED,
                        &entry, 4);
    if (hot) {
        /*
         * The stub still programs the GIC (ITARGETSR, ICFGR) and enters
         * the resume vector with the MMU off; r0..r2 are not used.
         * cxd90014_cpu_resume calls pl310_init and cxd90014_smp_init before
         * it restores the saved sp, so it runs on the bootloader's stack:
         * without one (sp = 0 after the CPU reset) the first push faults
         * (DFAR 0xffffffe4).  hypothesis: IRAM top of the sleep-code area,
         * 0xC0020000 (the sp the IRAM sleep code itself ran on at the off,
         * RE_WARM_RESUME.md 1.2); the a6k_cpu_reset handlers ran before
         * this one, so the value sticks.
         */
        s->cpu[0]->env.regs[13] = A6K_HOT_SP;
        goto out;
    }

    ext = d[0] == A6K_DESC_MAGIC && d[5] == A6K_DESC_XMAGIC &&
          a6k_ddr_range(d[6], d[2]) && a6k_ddr_range(d[7], d[4]) &&
          (d[6] >= d[7] + d[4] || d[7] >= d[6] + d[2]);
    if (d[0] == A6K_DESC_MAGIC && d[2] &&
        (ext || (d[2] <= A6K_INITRD_ADDR - A6K_KERNEL_ADDR &&
                 d[4] <= 8 * MiB))) {
        /* stage 2: kernel + initrd read from NAND by stage 1 */
        uint32_t kdst = ext ? d[6] : A6K_KERNEL_ADDR;
        uint32_t idst = ext ? d[7] : A6K_INITRD_ADDR;
        g_autofree uint8_t *k = g_malloc(d[2]);
        g_autofree uint8_t *r = g_malloc(MAX(d[4], 1));
        address_space_read(as, d[1], MEMTXATTRS_UNSPECIFIED, k, d[2]);
        address_space_read(as, d[3], MEMTXATTRS_UNSPECIFIED, r, d[4]);
        address_space_write(as, kdst, MEMTXATTRS_UNSPECIFIED, k, d[2]);
        address_space_write(as, idst, MEMTXATTRS_UNSPECIFIED, r, d[4]);
        uint32_t zero[6] = { 0 };
        address_space_write(as, A6K_LOADER_DESC, MEMTXATTRS_UNSPECIFIED,
                            zero, sizeof(zero));
        if (ext) {
            /* enter the image at its load address (boot stub literal) */
            entry = cpu_to_le32(kdst);
            address_space_write(as, A6K_STUB_ENTRY_LIT,
                                MEMTXATTRS_UNSPECIFIED, &entry, 4);
            info_report("sony-a6000: stage 2 — kernel %u B @0x%08x, "
                        "initrd %u B @0x%08x from NAND", d[2], kdst, d[4],
                        idst);
            /* this kernel carries its own built-in command line and has
             * no kemco parser: no kemco block */
            goto out;
        }
        info_report("sony-a6000: stage 2 — kernel %u B, initrd %u B from NAND",
                    d[2], d[4]);
        a6k_wbimem_preload(s);
    } else {
        address_space_write(as, A6K_KERNEL_ADDR, MEMTXATTRS_UNSPECIFIED,
                            s->kernel, s->kernel_len);
        if (s->initrd_len) {
            address_space_write(as, A6K_INITRD_ADDR, MEMTXATTRS_UNSPECIFIED,
                                s->initrd, s->initrd_len);
            /*
             * The cmdline declares an 8 MiB initrd window and the kernel
             * unpacks all of it; after a warm reset the rest still held
             * the previous kernel's data ("junk in compressed archive",
             * then a panic in mount_block_root).  The real bootloader's
             * ext2 initrd ignores trailing bytes; ours is a cpio, so clear
             * the remainder of the window (docs/reference/RE_REBOOT.md).
             */
            if (s->initrd_len < 8 * MiB) {
                address_space_set(as, A6K_INITRD_ADDR + s->initrd_len, 0,
                                  8 * MiB - s->initrd_len,
                                  MEMTXATTRS_UNSPECIFIED);
            }
        }
        if (s->loader) {
            info_report("sony-a6000: stage 1 (loader)");
        }
    }
    a6k_write_kemco(s->cmdline);
out:
    s->lens_pwr_req = false;
    s->rtc_ack = 0;
    s->caif_active = false;
    s->caif_frame_open = s->caif_start_pending = false;
    s->caif_head = s->caif_tail = 0;
    if (s->caif_t) {
        timer_del(s->caif_t);
        timer_del(s->caif_exp_t);
    }
    if (s->submicro_t && s->submicro) {
        s->submicro_step = 0;
        timer_mod(s->submicro_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  8 * NANOSECONDS_PER_SECOND);
    }
}

static void a6k_init_done(Notifier *n, void *data)
{
    A6KMachineState *s = container_of(n, A6KMachineState, init_done);
    qemu_register_reset(a6k_boot_reset, s);   /* before rom_reset */
}

/* ---- machine ---- */

/*
 * Kernel console selection (docs/reference/RE_GUEST_SHELL.md sections 2, 4, 6.1).
 * Only the console=ttynull token of the stock cmdline is replaced:
 * - ttynull: stock, the cmdline stays exactly a6k_default_cmdline.
 * - ttyAM1 (UART2, 0xF2002000, GIC 152): nobody else uses this port
 *   (/proc/interrupts 152 = cxd90014-uart, 150 = liro-150).  Stock init
 *   reopens fds 0-2 on /dev/console and runs its own root shell there
 *   (/sbin/init shell_loop_pvt@0x96a4); the UI comes up normally.
 * - ttyAM0 (UART0): init parse_cmdline@0x934c matches console=ttyAM0 and
 *   opens /dev/ttycons, so Linux takes IRQ 150 before av-cam; av-cam's
 *   monitor def_inh(150) then returns -33 and the system ends in the
 *   exception monitor at ~70 s.  Early-boot logs only, no UI.
 * Returns the replacement text, or NULL for the stock token.
 */
static const char *a6k_console_token(A6KMachineState *s)
{
    const char *con = s->console;

    if (!con) {
        if (s->shell_socket) {
            con = "ttyAM1";
        } else if (s->debug_console) {
            con = "ttyAM1";
        } else {
            con = "ttynull";
        }
    }
    if (s->shell_socket && strcmp(con, "ttyAM1") != 0) {
        error_report("sony-a6000: shell-socket needs console=ttyAM1 "
                     "(got console=%s)", con);
        exit(1);
    }
    if (!strcmp(con, "ttynull")) {
        return NULL;
    }
    if (!strcmp(con, "ttyAM1")) {
        /*
         * loglevel=4: Sony's pl011_int prints "amba2:%d:TXRIS" under the
         * port lock; on this RT kernel that printk flushes queued messages
         * to the same console and re-takes the lock (BUG in
         * rt_spin_lock_slowlock) when warnings are queued, as after a HOT
         * resume.  Levels 0-3 still reach the shell console
         * (docs/reference/RE_UART_RESUME.md).  Debug console only.
         */
        return "console=ttyAM1 amba2.console=1 loglevel=4";
    }
    warn_report("sony-a6000: console=ttyAM0 conflicts with av-cam's "
                "monitor on UART0; the stock UI will not start "
                "(docs/reference/RE_GUEST_SHELL.md section 2)");
    return "console=ttyAM0 amba2.console=1";
}

/*
 * Wi-Fi (docs/reference/RE_WIFI.md section 7.1): mmc1 = F_SDH30 #1 (SDHCI v3,
 * vendor window 0x100+ in the io-f0 register file like mmc0) at 0xF0301000,
 * GIC 221 (RE_STORAGE_USB section 3; mmcioWrapper channel = Backup
 * 0x013E000C & 0xF = 1), with the soldered AR6003 SDIO module on its bus.
 * Module power: p1.4 = CHIP_PWD_L, p6.2/p6.3 = supplies [?]
 * (libWlanResource setPortToStartWlan_Stamina, RE_WIFI section 1.3).
 */
static void a6k_wifi_init(A6KMachineState *s, qemu_irq *pic)
{
    DeviceState *h = qdev_new("generic-sdhci");

    qdev_prop_set_uint8(h, "sd-spec-version", 3);
    qdev_prop_set_uint8(h, "uhs", 0);
    qdev_prop_set_uint64(h, "capareg", 0x017834b4);   /* as mmc0 */
    sysbus_realize_and_unref(SYS_BUS_DEVICE(h), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(h), 0, 0xF0301000);
    sysbus_connect_irq(SYS_BUS_DEVICE(h), 0, pic[GIC_ID(221)]);
    if (s->wifi_off) {
        return;
    }
    DeviceState *card = qdev_new("ar6003-sdio");
    object_property_add_child(OBJECT(s), "ar6003", OBJECT(card));
    qemu_configure_nic_device(card, false, NULL);
    qdev_realize_and_unref(card, qdev_get_child_bus(h, "sd-bus"),
                           &error_fatal);
    qdev_connect_gpio_out_named(s->gpio, "out", 1 * 32 + 4,
                                qdev_get_gpio_in_named(card, "pwd", 0));
    qdev_connect_gpio_out_named(s->gpio, "out", 6 * 32 + 2,
                                qdev_get_gpio_in_named(card, "vdd", 0));
    qdev_connect_gpio_out_named(s->gpio, "out", 6 * 32 + 3,
                                qdev_get_gpio_in_named(card, "vdd", 1));
}

static void a6k_init(MachineState *ms)
{
    A6KMachineState *s = A6K_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();
    unsigned int ncpu = ms->smp.cpus;
    DeviceState *mp, *dev;
    qemu_irq pic[A6K_NUM_IRQ - 32];

    if (ms->ram_size != A6K_DDR_SIZE) {
        error_report("sony-a6000: RAM is fixed at 1G");
        exit(1);
    }
    memory_region_add_subregion(sysmem, A6K_DDR_BASE, ms->ram);

    /* 16 MiB on-chip memory at PA 0xC0000000 (kernel map_io maps it at
     * VA 0xC0000000 cached and 0xC1000000 uncached).  0xC0005000 is the
     * secondary-CPU release mailbox written by cxd90014_smp_init. */
    memory_region_init_ram(&s->iram, NULL, "a6k.iram", 16 * MiB, &error_fatal);
    memory_region_add_subregion(sysmem, 0xC0000000, &s->iram);

    for (unsigned i = 0; i < ncpu; i++) {
        Object *o = object_new(ms->cpu_type);
        object_property_set_int(o, "reset-cbar", A6K_PERIPH_BASE,
                                &error_abort);
        /* cxd90014_cpu_resume runs two instructions after its MMU enable
         * from an XN identity section (docs/reference/RE_WARM_RESUME.md 3.3) */
        object_property_set_bool(o, "sctlr-fetch-delay", true,
                                 &error_abort);
        /* The kernel enters in SVC mode from a non-secure-agnostic
         * bootloader; keep EL3 so secure CP15 accesses behave. */
        qdev_realize(DEVICE(o), NULL, &error_fatal);
        s->cpu[i] = ARM_CPU(o);
        qemu_register_reset(a6k_cpu_reset, s->cpu[i]);
    }

    /* ARM7 sub-CPU SRAM (UDIF "arm7_sram", 16 KiB at PA 0).  The Sony
     * bootloader leaves the NAND geometry at +0x3F00 for lld.ko
     * (boss_lld_direct_get_dev_info_save_sram).  The 13 words below are the
     * real camera's copy, recovered from lld's .bss (VA 0x3f018b78) in the
     * WBI RAM snapshot via its page tables. */
    memory_region_init_ram(&s->arm7_sram, NULL, "a6k.arm7-sram", 16 * KiB,
                           &error_fatal);
    memory_region_add_subregion(sysmem, 0x00000000, &s->arm7_sram);
    {
        static const uint32_t nand_devinfo[13] = {
            0x00000000, 0xc0000c00, 0x00000006, 0x00000001, 0x00000800,
            0x0000002e, 0x00000005, 0x0000c350, 0, 0, 0, 0, 0x00000004,
        };
        uint32_t le[13];
        for (int i = 0; i < 13; i++) {
            le[i] = cpu_to_le32(nand_devinfo[i]);
        }
        rom_add_blob_fixed("a6k.nand-devinfo", le, sizeof(le), 0x3F00);

        /* ARM7 NAND firmware already running (SRAM+0x3F40 firm_status = 2):
         * on a cold boot lld.ko never (re)starts the ARM7. */
        uint32_t two = cpu_to_le32(2);
        rom_add_blob_fixed("a6k.arm7-status", &two, 4, 0x3F40);

        /* On-chip RAM left by the bootloader: initial bad-block list and
         * init_param + init_reg_param for nand.ko boot_mode=1/resume.
         * Both read from the real camera (/dev/mem, PA 0xC0000C00 /
         * 0xC0001500, re/device/hwdump/IRAM.BIN): u16 list {0x10 (factory
         * bad block of this unit), 0..5 (boot area)}, init_param[2] = 7. */
        static const uint16_t ibt[16] = {
            0x0010, 0, 1, 2, 3, 4, 5, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
            0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
        };
        rom_add_blob_fixed("a6k.nand-ibt", ibt, sizeof(ibt), 0xC0000C00);
        static const uint32_t ip[5 + 50] = {
            0x00000000, 0xC0000C00, 0x00000007, 0x00000004, 0xC0001514,
            0x00000000, 0x000001f4, 0x000001f4, 0x000001f4, 0x000001f4,
            0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x00000000,
            0x00000000, 0x00000001, 0x00000001, 0x00000001, 0x00001f1f,
            0x00000b4d, 0x0000001a, 0x0000000c, 0x00000000, 0x00000040,
            0x00000001, 0x00001000, 0x00000100, 0x00000000, 0x00000000,
            0x00420010, 0x00000000, 0x00000000, 0x00000000, 0x00000008,
            0x00000003, 0x00000001, 0x0001a000, 0x00000000, 0x0000ffff,
            0x00000001, 0x00000000, 0x00000000, 0x00000000, 0x0000001a,
            0x001f013b, 0x0000ffff, 0x000000ec, 0x00000000, 0x00000010,
            0x00000001, 0x00000800, 0x0000002e, 0x00000005, 0x0000c350,
        };
        rom_add_blob_fixed("a6k.nand-initparam", ip, sizeof(ip), 0xC0001500);
    }

    /* Cortex-A5 MPCore private peripherals: same map as A9 MPCore. */
    mp = qdev_new(TYPE_A9MPCORE_PRIV);
    qdev_prop_set_uint32(mp, "num-cpu", ncpu);
    qdev_prop_set_uint32(mp, "num-irq", A6K_NUM_IRQ);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(mp), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mp), 0, A6K_PERIPH_BASE);
    for (unsigned i = 0; i < ncpu; i++) {
        DeviceState *cd = DEVICE(s->cpu[i]);
        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i,
                           qdev_get_gpio_in(cd, ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i + ncpu,
                           qdev_get_gpio_in(cd, ARM_CPU_FIQ));
    }
    for (int i = 0; i < A6K_NUM_IRQ - 32; i++) {
        pic[i] = qdev_get_gpio_in(mp, i);
    }

    sysbus_create_varargs("l2x0", A6K_L2C_BASE, NULL);

    /* UART0..2 = -serial #1..#3.  UART2 can also be a TCP server
     * (shell-socket=HOST:PORT) for the init shell on ttyAM1. */
    for (int i = 0; i < 3; i++) {
        Chardev *chr = serial_hd(i);
        if (i == 2 && s->shell_socket) {
            if (chr) {
                error_report("sony-a6000: shell-socket and a third -serial "
                             "both claim UART2");
                exit(1);
            }
            g_autofree char *spec = g_strdup_printf(
                "tcp:%s,server=on,wait=off", s->shell_socket);
            chr = qemu_chr_new("a6k-shell", spec, NULL);
            if (!chr) {
                error_report("shell-socket=%s: cannot create the chardev",
                             s->shell_socket);
                exit(1);
            }
        }
        pl011_create(A6K_UART_BASE + i * 0x1000, pic[GIC_ID(150 + i)], chr);
    }

    dev = qdev_new("cxd4115-timer");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, A6K_TIMER_BASE);
    for (int i = 0; i < 16; i++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), i, pic[GIC_ID(153 + i)]);
    }

    /* Watchdog: a CXD4115 timer channel whose CTRL bit31 resets the SoC. */
    dev = qdev_new("cxd4115-timer");
    qdev_prop_set_uint32(dev, "num-channels", 1);
    qdev_prop_set_bit(dev, "watchdog", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF2402000);

    /* SD slot: Fujitsu F_SDH30 = SDHCI v3 (vendor regs 0x100+ fall into the
     * register file), mmc0 @0xF0300000 GIC 218.  -drive if=sd,file=... */
    DriveInfo *sd = drive_get(IF_SD, 0, 0);
    {
        DeviceState *h = qdev_new("generic-sdhci");
        qdev_prop_set_uint8(h, "sd-spec-version", 3);
        qdev_prop_set_uint8(h, "uhs", 0);
        qdev_prop_set_uint64(h, "capareg", 0x017834b4);  /* 3.3V, HS, ADMA2, SDMA */
        sysbus_realize_and_unref(SYS_BUS_DEVICE(h), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(h), 0, 0xF0300000);
        sysbus_connect_irq(SYS_BUS_DEVICE(h), 0, pic[GIC_ID(218)]);
        if (sd) {
            DeviceState *card = qdev_new("sd-card");
            qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(sd),
                                    &error_fatal);
            qdev_realize_and_unref(card, qdev_get_child_bus(h, "sd-bus"),
                                   &error_fatal);
        }
    }

    dev = qdev_new("cxd90014-sysctl");
    qdev_prop_set_bit(dev, "sd-present", sd != NULL);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF2915000);

    /* GPIO ports p0..p17; pin IRQs p0.0-15 -> 121+, p0.16 -> 144,
     * p1.0-6 -> 137+ */
    dev = qdev_new("cxd90014-gpio");
    if (s->still_capture) {
        /*
         * P10.3 = S2REQ reads back its output latch although its direction
         * bit is clear: av-cam sets it through the latch only (dir10 =
         * 0x40, out10 = 0x48 during a capture) and its link task reads it
         * back to decide whether to stay in command mode.  P0.12, the link
         * strobe, interrupts on its rising edge only (one link event per
         * pulse) [hypothesis: rising, not falling].  "rearm-pulse" drops
         * the interrupt line before raising it, so an edge-configured GIC
         * input latches every pin edge, also one inside the hold time.
         */
        qdev_prop_set_string(dev, "latch-readback", "10.3");
        qdev_prop_set_string(dev, "rising-only", "0.12");
        qdev_prop_set_bit(dev, "rearm-pulse", true);
    }
    if (!s->lens || !strcmp(s->lens, "none")) {
        s->lens_ekit = false;
    } else if (!strcmp(s->lens, "ekit")) {
        s->lens_ekit = true;
    } else {
        error_report("sony-a6000: lens=%s: expected none or ekit", s->lens);
        exit(1);
    }
    /*
     * Board reset levels of the active-low inputs (idle high):
     *   p5.2, p10.10     keys released
     *   p0.1, p0.11      S1 (half press) and its second interrupt line
     *   p1.5, p0.13      S2 (full press) and its second interrupt line
     *   p0.9             E-mount lens detect, low = attached (av-cam
     *                    439939C0); high on an empty mount [hypothesis]
     *   p1.6             EVF eye sensor, low = eye at the finder (av-cam
     *                    4359251A sends key 0x708B = 1 when it is low).
     *                    Idle low, the firmware saw an eye and, with
     *                    FINDER/MONITOR on Auto, moved the picture to the
     *                    EVF after a mode change: the LCD went black.
     */
    qdev_prop_set_string(dev, "reset-high",
                         s->lens_ekit ? "5.2,10.10,0.1,0.11,0.13,1.5,1.6"
                                      : "5.2,10.10,0.1,0.11,0.13,1.5,1.6,0.9");
    /* pin IRQ pulse width as in the a5000 model */
    qdev_prop_set_uint32(dev, "pulse-us", 1000);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, A6K_GPIO_BASE);
    for (int pn = 0; pn <= 16; pn++) {
        if (pn == 15) {
            /* GIC 136 is the DFE interrupt in av-cam 3.21 (IRQ table
             * 0x43FD5E30), cxd90014-dfe below; p0.15 is not a source */
            continue;
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), pn,
                           pic[GIC_ID(pn < 16 ? 121 + pn : 144)]);
    }
    for (int pn = 0; pn <= 6; pn++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 17 + pn, pic[GIC_ID(137 + pn)]);
    }
    s->gpio = dev;
    s->submicro_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6k_submicro_tick, s);
    s->caif_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6k_link_step, s);
    s->caif_exp_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6k_caif_exposure, s);
    s->caif_fall_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6k_caif_fall, s);
    if (s->still_capture) {
        /* S2REQ p10.3, EXP_READY p7.15, READ_START p7.13 -> simulated
         * sub-micro capture handshake */
        qdev_connect_gpio_out_named(dev, "out", 10 * 32 + 3,
            qemu_allocate_irq(a6k_caif_s2req, s, 0));
        qdev_connect_gpio_out_named(dev, "out", 7 * 32 + 15,
            qemu_allocate_irq(a6k_caif_exp_ready, s, 0));
        qdev_connect_gpio_out_named(dev, "out", 7 * 32 + 13,
            qemu_allocate_irq(a6k_caif_read_start, s, 0));
    }
    /* power-off line p0.10 -> sub-micro (power cycle / power off) */
    if (!s->poff || !strcmp(s->poff, "auto")) {
        s->poff_mode = A6K_POFF_AUTO;
    } else if (!strcmp(s->poff, "restart")) {
        s->poff_mode = A6K_POFF_RESTART;
    } else if (!strcmp(s->poff, "off")) {
        s->poff_mode = A6K_POFF_OFF;
    } else {
        error_report("sony-a6000: poff=%s: expected auto, restart or off",
                     s->poff);
        exit(1);
    }
    /* camera off = suspended VM; power-on through the wakeup path */
    qemu_register_wakeup_support();
    s->wakeup.notify = a6k_power_wakeup;
    qemu_register_wakeup_notifier(&s->wakeup);
    s->suspend.notify = a6k_power_suspended;
    qemu_register_suspend_notifier(&s->suspend);
    s->poff_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, a6k_poff_cycle, s);
    qdev_connect_gpio_out_named(dev, "out", 0 * 32 + A6K_POFF_PIN,
                                qemu_allocate_irq(a6k_poff_line, s, 0));

    /* ADC units 0/1 (resistor-ladder keys, zoom lever), GIC 215/216 */
    for (int u = 0; u < 2; u++) {
        s->adc[u] = sysbus_create_simple("cxd90014-adc",
                                         0xF2406000 + u * 0x1000,
                                         pic[GIC_ID(215 + u)]);
    }
    a6k_apply_mode_dial(s);

    /*
     * AudioIp system-sound player (hw/audio/cxd90014_audio.c).  The
     * player is guest-visible and always there; the host hears it only
     * with -M audiodev=ID and a matching -audiodev.
     */
    {
        DeviceState *aip = qdev_new("cxd90014-audio");
        if (ms->audiodev) {
            qdev_prop_set_string(aip, "audiodev", ms->audiodev);
        }
        object_property_add_child(OBJECT(ms), "audio", OBJECT(aip));
        sysbus_realize_and_unref(SYS_BUS_DEVICE(aip), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(aip), 0, 0xF3420000, 0);
    }

    /* control-wheel TPU counter (docs/reference/RE_WHEEL_ZOOM_DATE.md 1) */
    s->jog = qdev_new(TYPE_CXD90014_JOG);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->jog), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(s->jog), 0, 0xF2404000, 0);

    /* camera buttons from the host keyboard (after GPIO and ADC exist) */
    qemu_input_handler_activate(
        qemu_input_handler_register(NULL, &a6k_key_handler));

    /* SIO ch0..4, GIC 201..205; sub-micro link on ch0 (frames) / ch3 */
    dev = qdev_new("cxd90014-sio");
    if (s->still_capture) {
        /* completion after the driver has recorded the transfer */
        qdev_prop_set_uint32(dev, "done-us", A6K_SIO_DONE_US);
        qdev_prop_set_uint32(dev, "done-byte-us", A6K_SIO_BYTE_US);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    if (s->submicro) {
        gsize flen;
        const char *fn = s->submicro_file ? s->submicro_file :
                         "emulator/data/submicro_frames.bin";
        if (!g_file_get_contents(fn, (gchar **)&s->submicro_frames, &flen,
                                 NULL) || flen < 256) {
            error_report("sony-a6000: submicro frames %s missing", fn);
            exit(1);
        }
        if (sd) {
            a6k_submicro_card_inserted(s->submicro_frames);
        }
        /* the power lever starts ON (snapshot byte 28 bit 0 = 1) */
        s->lever_on = true;
        a6k_submicro_front_key(s, A6K_LEVER_BIT, true);
        cxd90014_sio_attach(dev, 0, a6k_submicro_xfer, s);
        cxd90014_sio_attach(dev, 3, a6k_submicro_xfer, s);
    }
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF2405000);
    for (int c = 0; c < 5; c++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), c, pic[GIC_ID(201 + c)]);
    }

    /* NFC dynamic tag: SIO2, SW P7.10, SEL P7.14, RFDET P0.8, data-ready
     * IRQ GIC 125 (docs/reference/RE_NFC.md section 4); nfc=ID = virtual phone */
    {
        Chardev *nfc_chr = NULL;
        if (s->nfc) {
            nfc_chr = qemu_chr_find(s->nfc);
            if (!nfc_chr) {
                error_report("sony-a6000: nfc=%s: no such -chardev", s->nfc);
                exit(1);
            }
        }
        a6k_nfc_create(dev, s->gpio, pic[GIC_ID(125)], nfc_chr);
    }

    /* VPH display controller + SYSV frame timer: panel = console 0, HDMI
     * line output = console 1 (HMP: screendump FILE vph 1) */
    dev = qdev_new("cxd90014-vph");
    qdev_set_id(dev, g_strdup("vph"), &error_fatal);
    qdev_prop_set_bit(dev, "scan-without-arm", true);
    /* Playback and histogram layers are packed 4:2:2 */
    qdev_prop_set_bit(dev, "uyvy-by-shape", s->still_capture);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3440000);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, 0xF3402000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(98)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1, pic[GIC_ID(101)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 2, pic[GIC_ID(102)]);

    /* timing-event selector 0xF3C30000, IRQ 83 (8 ch) / 84 (10 src) */
    DeviceState *vph = dev;
    dev = qdev_new("cxd90014-evsel");
    /* engine frame event (source 29) is driven by the SYSV V clock */
    qdev_prop_set_bit(dev, "ext-vd", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    qdev_connect_gpio_out(vph, 0, qdev_get_gpio_in(dev, 0));
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3C30000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(83)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1, pic[GIC_ID(84)]);

    /* ---- camera front end (docs/reference/RE_SENSOR_ISP.md §4.a) ---- */
    {
        /* P2S sensor register writer, IRQ 38 */
        dev = qdev_new("cxd90014-p2s");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3C00000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(38)]);

        /*
         * DFE: interrupt source controller (GIC 136), sync-generator
         * start bits and the two DFE P2S units, hw/misc/cxd90014_dfe.c.
         * av-cam 3.21 drives the imager through P2S DFE0 (0xFC088000)
         * during the high-speed live-view sequence of a half press.
         */
        /* ZMA still/JPEG codec units (GIC 81 / 82), hw/misc/cxd90014_zma.c */
        for (int u = 0; s->still_capture && u < 2; u++) {
            DeviceState *zma = qdev_new("cxd90014-zma");
            qdev_prop_set_uint32(zma, "index", u);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(zma), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(zma), 0,
                                    0xF3810000 + u * 0x100000, -500);
            sysbus_connect_irq(SYS_BUS_DEVICE(zma), 0, pic[GIC_ID(81 + u)]);
        }
        /* still pipeline units 0xF3850000 / 0xF3950000 (GIC 74 / 75),
         * hw/misc/cxd90014_ppu.c */
        for (int u = 0; s->still_capture && u < 2; u++) {
            DeviceState *ppu = qdev_new("cxd90014-ppu");
            qdev_prop_set_uint32(ppu, "index", u);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(ppu), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(ppu), 0,
                                    0xF3850000 + u * 0x100000, -500);
            sysbus_connect_irq(SYS_BUS_DEVICE(ppu), 0, pic[GIC_ID(74 + u)]);
        }

        DeviceState *dfe = qdev_new("cxd90014-dfe");
        qdev_prop_set_bit(dfe, "still", s->still_capture);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dfe), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dfe), 0, 0xFC01F000, -500);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dfe), 1, 0xFC0A0000, -500);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dfe), 2, 0xFC099000, -500);
        if (s->still_capture) {
            /* HDMAC completions (DFE sources 4..7) */
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dfe), 3, 0xFC01D000,
                                    -500);
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(dfe), 0, pic[GIC_ID(136)]);
        for (int u = 0; u < 2; u++) {
            DeviceState *p2s = qdev_new("cxd90014-p2s");
            qdev_prop_set_uint64(p2s, "base", 0xFC088000 + u * 0x1000);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(p2s), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(p2s), 0,
                                    0xFC088000 + u * 0x1000, -500);
            sysbus_connect_irq(SYS_BUS_DEVICE(p2s), 0,
                               qdev_get_gpio_in(dfe, u));
        }

        /* SIF sync-code counters, clocked by the input unit's frames */
        DeviceState *sif = qdev_new("cxd90014-sif");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sif), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(sif), 0, 0xF3122000);

        /* AIF channel groups of the camera pipeline: table 0x43B278D4
         * {base, channels}; the CamCore unit groups follow their unit's
         * frame end, the others complete after a delay.  irq1/irq3 = GIC
         * line of channel 1 / 3 (0 = none): ISRs 438CB804.. watch these
         * channels' status nibbles (RC objects, docs/reference/RE_SENSOR_ISP.md §7.1) */
        static const struct { hwaddr base; int nch, irq1, irq3; } aifg[] = {
            { 0xF3002000, 6 }, { 0xF3102000, 6 }, { 0xF3131000, 1 },
            { 0xF3020000, 4 }, { 0xF3041000, 2 },
            { 0xF3881000, 4, 40, 41 }, { 0xF3891000, 4, 42, 43 },
            { 0xF3981000, 4, 44, 45 }, { 0xF30A1000, 2, 46 },
            { 0xF30B1000, 2, 47 }, { 0xF31A1000, 2, 48 },
            { 0xF31B1000, 2, 49 }, { 0xF31C1000, 2, 50 },
            { 0xF3811000, 3 }, { 0xF3911000, 3 },
            { 0xF3800000, 5, 0, 77 }, { 0xF3900000, 5, 0, 78 },
            { 0xF31D0000, 3 },
        };
        DeviceState *aif[ARRAY_SIZE(aifg)];
        for (int i = 0; i < ARRAY_SIZE(aifg); i++) {
            aif[i] = qdev_new("cxd90014-aif");
            qdev_prop_set_uint64(aif[i], "base", aifg[i].base);
            qdev_prop_set_uint32(aif[i], "nch", aifg[i].nch);
            qdev_prop_set_bit(aif[i], "frame-sync", i < 2);
            if (s->still_capture &&
                (aifg[i].base == 0xF3800000 || aifg[i].base == 0xF3900000 ||
                 (aifg[i].base >= 0xF30A1000 &&
                  aifg[i].base <= 0xF31C1000))) {
                /* VFX and SRC strip transfers of the still pipeline: the
                 * last strips of SDF CCNR_ENCODE are started back to back.
                 * A VFX start while the previous transfer is still running
                 * fails with VFX driver error 2.  The SRC channels (the
                 * driver takes a free unit of 0xF30A1000..0xF31C1000) are
                 * stopped about 1 ms after the last start, which loses a
                 * slower completion (CallbackSrc never comes). */
                qdev_prop_set_uint32(aif[i], "delay-us", 100);
            }
            /* scaler units: Playback resizes the decoded JPEG from DRAM
             * into the display buffer */
            qdev_prop_set_bit(aif[i], "m2m", s->still_capture &&
                              aifg[i].base >= 0xF30A1000 &&
                              aifg[i].base <= 0xF31C1000);
            qdev_prop_set_bit(aif[i], "lv-black", s->still_capture);
            if (aifg[i].base == 0xF3881000) {
                /* RC output ch26 = nibble 3 writes the ch51 live-view
                 * buffer; debug lv-source frames go there only
                 * (docs/reference/RE_LIVEVIEW_IMAGE.md §2.1, §4) */
                qdev_prop_set_int32(aif[i], "lv-ch", 3);
            }
            sysbus_realize_and_unref(SYS_BUS_DEVICE(aif[i]), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(aif[i]), 0, aifg[i].base);
            if (aifg[i].irq1) {
                sysbus_connect_irq(SYS_BUS_DEVICE(aif[i]), 1,
                                   pic[GIC_ID(aifg[i].irq1)]);
            }
            if (aifg[i].irq3 && (s->still_capture || aifg[i].irq3 < 77 ||
                                 aifg[i].irq3 > 78)) {
                sysbus_connect_irq(SYS_BUS_DEVICE(aif[i]), 3,
                                   pic[GIC_ID(aifg[i].irq3)]);
            }
        }

        /* IDT develop/FOPD control 0xF3020400 (IRQ 72), its frame ends on
         * the completion of AIF group 0xF3020000 = aif[3]; OPD units
         * 0xF3030000 (IRQs 67-70).  docs/reference/RE_RAW_DEVELOP.md §7.2-§7.3 */
        dev = qdev_new("cxd90014-idt");
        qdev_prop_set_bit(dev, "ungated", s->still_capture);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3020400);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(72)]);
        qdev_connect_gpio_out_named(aif[3], "done", 0,
                                    qdev_get_gpio_in(dev, 0));
        /* front-end unit 0xF3040000 (IRQ 73): its job ends with AIF group
         * 0xF3041000 = aif[4], hw/misc/cxd90014_pre.c */
        if (s->still_capture) {
            dev = qdev_new("cxd90014-pre");
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            sysbus_mmio_map_overlap(SYS_BUS_DEVICE(dev), 0, 0xF3040000,
                                    -500);
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(73)]);
            qdev_connect_gpio_out_named(aif[4], "done", 0,
                                        qdev_get_gpio_in(dev, 0));
        }
        dev = qdev_new("cxd90014-opd");
        qdev_prop_set_bit(dev, "still-grid", s->still_capture);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3030000);
        for (int k = 0; k < 4; k++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), k, pic[GIC_ID(67 + k)]);
        }

        /* CamCore "Pig" frame/IRQ blocks: unit 0 (IRQ 36), unit 1 (37),
         * input unit 0xF3120000 (35) */
        static const struct { hwaddr base; int irq; } pig[] = {
            { 0xF3000000, 36 }, { 0xF3100000, 37 }, { 0xF3120000, 35 },
        };
        for (int i = 0; i < ARRAY_SIZE(pig); i++) {
            dev = qdev_new("cxd90014-campig");
            qdev_prop_set_uint64(dev, "base", pig[i].base);
            /* Sgc1 SG + Iif, docs/reference/RE_CAPTURE_COMPLETION.md §5 */
            qdev_prop_set_bit(dev, "input-unit", pig[i].irq == 35);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, pig[i].base);
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                               pic[GIC_ID(pig[i].irq)]);
            qdev_connect_gpio_out(dev, 0, i < 2 ?
                                  qdev_get_gpio_in(aif[i], 0) :
                                  qdev_get_gpio_in(sif, 0));
            if (i == 2 && s->still_capture) {
                qdev_connect_gpio_out_named(dev, "oneshot", 0,
                    qdev_get_gpio_in_named(dfe, "still-end", 0));
            }
        }
    }

    /* ---- SA DSP cores, "null SA" (docs/reference/RE_SA_DSP.md §5) ----
     * Four cores (av-cam accessors 43923E74..43924660), each with source
     * A/B/C interrupts.  A GO completes on source A with factor 0x01; B and
     * C are wired but never raised.  ID strings from the task-44 compare
     * table 4391B334.  These blocks were on the io-f0 register file before;
     * the clock/reset block 0xF3400000 stays there. */
    {
        static const struct {
            hwaddr base; int irq[3]; const char *id;
        } sa[] = {
            { 0xF34A0000, { 51, 52, 53 }, "ZMA0V1.0SA5_V1.0" },
            { 0xF34B0000, { 54, 55, 56 }, "ZMA1V1.0SA5_V1.0" },
            { 0xF34C0000, { 61, 62, 63 }, "SA0_V1.0SA5_V1.0" },
            { 0xF35C0000, { 64, 65, 66 }, "SA1_V1.0SA5_V1.0" },
        };
        for (int i = 0; i < ARRAY_SIZE(sa); i++) {
            dev = qdev_new("cxd90014-sa");
            qdev_prop_set_uint32(dev, "index", i);
            qdev_prop_set_uint64(dev, "base", sa[i].base);
            qdev_prop_set_string(dev, "core-id", sa[i].id);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            if (s->still_capture && i < 2) {
                /* ZIMA still JPEG commands, simulated (cxd90014_zima.c) */
                cxd90014_sa_set_command_hle(dev, cxd90014_zima_command,
                    cxd90014_zima_new(i, s->still_source));
            }
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, sa[i].base);
            for (int k = 0; k < 3; k++) {
                sysbus_connect_irq(SYS_BUS_DEVICE(dev), k,
                                   pic[GIC_ID(sa[i].irq[k])]);
            }
        }
    }

    /* Debug view of guest frame buffers in a QEMU window (no MMIO; the
     * firmware cannot see it).  -M ...,fb=addr,w,h,stride,fmt[;...] or at
     * run time: qom-set /machine/fbview fb "..." */
    dev = qdev_new("a6k-fbview");
    object_property_add_child(OBJECT(ms), "fbview", OBJECT(dev));
    object_property_set_str(OBJECT(dev), "fb", s->fb ? s->fb :
                            "0x8F758000,640,480,1280,rgb565", &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    /* av-cam memory DMA, 2 x 8 channels, GIC 173..188 */
    for (int u = 0; u < 2; u++) {
        dev = qdev_new("cxd90014-mdma");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF0102000 + u * 0x1000);
        for (int c = 0; c < 8; c++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), c,
                               pic[GIC_ID(173 + u * 8 + c)]);
        }
        if (u == 0 && s->lens_ekit) {
            /*
             * E-mount lens HLE (docs/reference/RE_LENS_EMOUNT.md 9.7): UART1 bytes
             * through mdma ch0/ch1, handshake P5.4 -> P0.5, P2.11 -> P2.10
             */
            DeviceState *mdma = dev;
            s->lens_dev = qdev_new("a6k-lens");
            object_property_set_link(OBJECT(s->lens_dev), "mdma", OBJECT(mdma),
                                     &error_fatal);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(s->lens_dev), &error_fatal);
            qdev_connect_gpio_out_named(s->gpio, "out", 5 * 32 + 4,
                                        qdev_get_gpio_in(s->lens_dev, 0));
            qdev_connect_gpio_out_named(s->gpio, "out", 2 * 32 + 11,
                                        qdev_get_gpio_in(s->lens_dev, 1));
            qdev_connect_gpio_out(s->lens_dev, 0,
                                  qdev_get_gpio_in(s->gpio, 0 * 32 + 5));
            qdev_connect_gpio_out(s->lens_dev, 1,
                                  qdev_get_gpio_in(s->gpio, 2 * 32 + 10));
        }
    }

    /* DDR controller (IRAM sleep code, docs/reference/RE_REBOOT.md 4.3) */
    sysbus_create_simple("cxd90014-ddrc", 0xF0104000, NULL);

    /* DMP SMAPH-S30 GPU (grm_gles.ko + libObj rm_*), GIC 76 */
    dev = qdev_new("dmp-smaph-s30");
    qdev_set_id(dev, g_strdup("gpu"), &error_fatal);
    /* Playback index thumbnails: YUV sheet texture and its programs */
    qdev_prop_set_bit(dev, "tex-yuv422", s->still_capture);
    qdev_prop_set_bit(dev, "shader-accum-bank", s->still_capture);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF1000000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(76)]);

    /* BOSS LDEC LZ77 decoder (memory mode, /dev/ldec), GIC 171 */
    dev = qdev_new("cxd90014-ldec");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF2903000);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, 0xF0020000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(171)]);

    /* BOSS mem-to-mem DMA: two units of four channels, GIC 189..196 */
    for (int u = 0; u < 2; u++) {
        dev = qdev_new("cxd90014-dmac");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF0000000 + u * 0x10000);
        for (int c = 0; c < 4; c++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), c,
                               pic[GIC_ID(189 + u * 4 + c)]);
        }
    }

    /* Everything not yet modelled: a logging register file (reads back
     * the last value written, -d unimp shows every access), underneath the
     * real models at priority -1000. */
    a6k_regfile("io-f0", 0xF0000000, 0x08000000);
    a6k_regfile("io-f8", 0xF8000000, 0x00100000);
    a6k_regfile("io-fa", 0xFA000000, 0x04000000);
    a6k_regfile("io-38", 0x38000000, 0x00100000);
    create_unimplemented_device("a6k.nandc", 0x10000000, 0x10000);

    /* USB device side (docs/reference/RE_USB_DEVICE_CONTROLLER.md): F_USB20HDC UDC
     * 0xF0210000 (GIC 227), its HDMAC 0xF0204000 (GIC 228/229, error only)
     * and the VBUS/ID glue 0xF2920000 (+0x10, GIC 232/233).  The A6KU
     * virtual cable is the device's "chardev" (usb-socket=HOST:PORT, or
     * -global cxd90014-usbhdc.chardev=ID); no client = no cable. */
    dev = qdev_new("cxd90014-usbhdc");
    object_property_add_child(OBJECT(ms), "usbhdc", OBJECT(dev));
    if (s->usb_socket) {
        g_autofree char *spec = g_strdup_printf(
            "tcp:%s,server=on,wait=off", s->usb_socket);
        Chardev *chr = qemu_chr_new("a6k-usb", spec, NULL);
        if (!chr) {
            error_report("usb-socket=%s: cannot create the chardev",
                         s->usb_socket);
            exit(1);
        }
        qdev_prop_set_chr(dev, "chardev", chr);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF0210000);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, 0xF0204000);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2, 0xF2920000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(227)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1, pic[GIC_ID(228)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 2, pic[GIC_ID(229)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 3, pic[GIC_ID(232)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 4, pic[GIC_ID(233)]);

    /* HDMI TX core 0xF2A24000 (hdmi.ko, polled, no IRQ) and CEC
     * 0xF3C10000 (cec.ko); -M hdmi=on plugs the cable (default off = no
     * cable, stock).  TMDS active drives the VPH line output, shown on
     * QEMU console 1 (docs/reference/RE_HDMI.md section 4.2). */
    dev = qdev_new("cxd90014-hdmi");
    object_property_add_child(OBJECT(ms), "hdmi-tx", OBJECT(dev));
    if (s->hdmi_edid) {
        qdev_prop_set_string(dev, "edid", s->hdmi_edid);
    }
    object_property_set_bool(OBJECT(dev), "hpd", s->hdmi, &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF2A24000);
    qdev_connect_gpio_out(dev, 0, qdev_get_gpio_in_named(vph, "hdmi-tmds", 0));
    s->hdmi_tx = dev;
    dev = qdev_new("cxd90014-cec");
    object_property_add_child(OBJECT(ms), "cec", OBJECT(dev));
    object_property_set_bool(OBJECT(dev), "connected", s->hdmi, &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3C10000);
    s->cec = dev;

    a6k_wifi_init(s, pic);

    /* clock generators (PLL lock / self-clearing update request) */
    static const hwaddr clkgen[] = {
        0xF2A01000, 0xF2A02000, 0xF2A11000, 0xF2A12000, 0xF2A21000,
        0xF2A22000, 0xF2901000, 0xF2A31000, 0xF2A32000,
    };
    for (int i = 0; i < ARRAY_SIZE(clkgen); i++) {
        DeviceState *d = qdev_new("cxd90014-regfile");
        qdev_prop_set_string(d, "name", "clkgen");
        qdev_prop_set_uint64(d, "base", clkgen[i]);
        qdev_prop_set_bit(d, "clkgen", true);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(d), &error_fatal);
        sysbus_mmio_map_overlap(SYS_BUS_DEVICE(d), 0, clkgen[i], -500);
    }

    /* NAND subsystem: controller regs (GIC 172) + ARM7 sub-CPU I/O (170) */
    dev = qdev_new("cxd90014-nand");
    if (s->nand_file) {
        qdev_prop_set_string(dev, "file", s->nand_file);
        qdev_prop_set_bit(dev, "snapshot", s->nand_snapshot);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0x00020000);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, 0x00011000);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 2, 0xF2900000);    /* clkrst3 */
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(172)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1, pic[GIC_ID(170)]);

    /* Provisioning window: a host image (e.g. backup/NAND.BIN, the logical
     * /dev/nflasha) exposed read-only at PA 0x40000000 for the factory-style
     * programming initramfs (emulator/provision).  Absent in normal runs. */
    int64_t prov_len = 0;
    if (s->provision) {
        prov_len = get_image_size(s->provision, &error_fatal);
        if (prov_len <= 0 || prov_len > 0x3F000000) {
            error_report("sony-a6000: bad provision image %s", s->provision);
            exit(1);
        }
        /* layout: +0 "A6KP" magic, +4 image length, +0x1000 image */
        memory_region_init_rom(&s->prov_rom, NULL, "a6k.provision",
                               ROUND_UP(prov_len, 4096) + 0x1000,
                               &error_fatal);
        memory_region_add_subregion(sysmem, 0x40000000, &s->prov_rom);
        uint8_t *rp = memory_region_get_ram_ptr(&s->prov_rom);
        memcpy(rp, "A6KP", 4);
        stl_le_p(rp + 4, prov_len);
        if (load_image_size(s->provision, rp + 0x1000,
                            prov_len) != prov_len) {
            error_report("sony-a6000: cannot read %s", s->provision);
            exit(1);
        }
    }

    /* preload=FILE@ADDR[;FILE@ADDR...]: raw images placed in RAM before
     * the kernel starts (bootloader duties, see docs/reference/BOOT.md) */
    if (s->preload) {
        g_auto(GStrv) items = g_strsplit(s->preload, ";", -1);
        for (int i = 0; items[i]; i++) {
            char *at = strrchr(items[i], '@');
            uint64_t addr;
            if (!at || qemu_strtou64(at + 1, NULL, 0, &addr) < 0) {
                error_report("sony-a6000: bad preload item '%s'", items[i]);
                exit(1);
            }
            *at = 0;
            if (load_image_targphys(items[i], addr, 64 * MiB, NULL) < 0) {
                error_report("sony-a6000: cannot preload %s", items[i]);
                exit(1);
            }
        }
    }

    /*
     * Hand-off word 0x800210E4 (read by udate_init_clock through Backup
     * 0x00FA00A5; docs/reference/RE_RTC.md sections 2, 5, 7.3).  The factory page in
     * data/handoff_80021000.bin has 1, which makes udate mark the clock
     * UNSET and libObj start the first-boot area/date/time setup on every
     * boot.  A normal power-on with a retained clock presents 0
     * [hypothesis: the bootloader derives it from the micro's "RTC lost"
     * status]; rtc-lost=on keeps 1 (backup battery lost).  The preloaded
     * ROM blob is patched, so every reset presents the same value.
     */
    {
        uint32_t *w = rom_ptr(A6K_HANDOFF_RTC_LOST, 4);
        if (w) {
            *w = cpu_to_le32(s->rtc_lost ? 1 : 0);
        } else if (s->rtc_lost) {
            error_report("sony-a6000: rtc-lost=on needs the hand-off page "
                         "(preload=...@0x80021000)");
            exit(1);
        }
    }

    /* ---- load firmware images ----
     * Kernel, initrd and the kemco command line are (re)written on every
     * reset by a6k_boot_reset() (none of them lies in a ROM blob):
     *  - stage 2: the loader descriptor "A6KB" at PA 0x80027000 is valid ->
     *    the kernel/initrd that stage 1 read from the emulated NAND are
     *    moved into place (what the Sony bootloader does);
     *  - otherwise (power-on, reboot): boot -kernel with the stage-1 loader
     *    initramfs (-M ...,loader=) or the -initrd given. */
    if (!ms->kernel_filename) {
        error_report("sony-a6000: -kernel vmlinux.bin is required");
        exit(1);
    }
    gsize len;
    if (!g_file_get_contents(ms->kernel_filename, (gchar **)&s->kernel,
                             &len, NULL)) {
        error_report("sony-a6000: cannot load kernel %s", ms->kernel_filename);
        exit(1);
    }
    s->kernel_len = len;
    const char *ird = s->loader ? s->loader : ms->initrd_filename;
    if (ird) {
        if (!g_file_get_contents(ird, (gchar **)&s->initrd, &len, NULL) ||
            len > 8 * MiB) {
            error_report("sony-a6000: cannot load initrd %s", ird);
            exit(1);
        }
        s->initrd_len = len;
    }
    g_autofree char *dbg = NULL;
    const char *cmd = a6k_default_cmdline;
    const char *con = a6k_console_token(s);
    if (ms->kernel_cmdline && *ms->kernel_cmdline) {
        cmd = ms->kernel_cmdline;
    } else if (con) {
        /* g_string_replace() needs GLib 2.68; QEMU caps the API at 2.66 */
        const char *tok = "console=ttynull";
        const char *at = strstr(a6k_default_cmdline, tok);
        if (at) {
            dbg = g_strdup_printf("%.*s%s%s",
                                  (int)(at - a6k_default_cmdline),
                                  a6k_default_cmdline, con, at + strlen(tok));
        } else {
            dbg = g_strdup(a6k_default_cmdline);
        }
        cmd = dbg;
    }
    if (prov_len) {
        s->cmdline = g_strdup_printf("%s a6k.provlen=0x%" PRIx64, cmd, prov_len);
    } else {
        s->cmdline = g_strdup(cmd);
    }
    a6k_write_atags(s->cmdline, s->initrd_len);
    s->init_done.notify = a6k_init_done;
    qemu_add_machine_init_done_notifier(&s->init_done);
    a6k_write_stub();
    a6k_write_smp_stub();
}

static bool a6k_get_warmres(Object *o, Error **errp)
{
    return A6K_MACHINE(o)->warm_resume;
}

static void a6k_set_warmres(Object *o, bool v, Error **errp)
{
    A6K_MACHINE(o)->warm_resume = v;
}

static bool a6k_get_wifi(Object *o, Error **errp)
{
    return !A6K_MACHINE(o)->wifi_off;
}

static void a6k_set_wifi(Object *o, bool v, Error **errp)
{
    A6K_MACHINE(o)->wifi_off = !v;
}

static bool a6k_get_rtclost(Object *o, Error **errp)
{
    return A6K_MACHINE(o)->rtc_lost;
}

static void a6k_set_rtclost(Object *o, bool v, Error **errp)
{
    A6K_MACHINE(o)->rtc_lost = v;
}

static char *a6k_get_mode_dial(Object *o, Error **errp)
{
    return g_strdup_printf("%d", A6K_MACHINE(o)->mode_dial);
}

static void a6k_set_mode_dial(Object *o, const char *v, Error **errp)
{
    A6KMachineState *s = A6K_MACHINE(o);
    int n = atoi(v);

    if (a6k_mode_dial_index(n) < 0) {
        error_setg(errp, "mode-dial: position 1..8, 10 or 11");
        return;
    }
    s->mode_dial = n;
    a6k_apply_mode_dial(s);     /* no-op before the ADC exists */
}

static char *a6k_get_nfc(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->nfc);
}

static void a6k_set_nfc(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->nfc);
    A6K_MACHINE(o)->nfc = g_strdup(v);
}

static char *a6k_get_usbsock(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->usb_socket);
}

static void a6k_set_usbsock(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->usb_socket);
    A6K_MACHINE(o)->usb_socket = g_strdup(v);
}

static char *a6k_get_lens(Object *o, Error **errp)
{
    A6KMachineState *s = A6K_MACHINE(o);
    return g_strdup(s->lens ? s->lens : "none");
}

static void a6k_set_lens(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->lens);
    A6K_MACHINE(o)->lens = g_strdup(v);
}

static bool a6k_get_dbgcon(Object *o, Error **errp)
{
    return A6K_MACHINE(o)->debug_console;
}

static void a6k_set_dbgcon(Object *o, bool v, Error **errp)
{
    A6K_MACHINE(o)->debug_console = v;
}

static char *a6k_get_console(Object *o, Error **errp)
{
    A6KMachineState *s = A6K_MACHINE(o);
    return g_strdup(s->console ? s->console : "ttynull");
}

static void a6k_set_console(Object *o, const char *v, Error **errp)
{
    if (strcmp(v, "ttynull") && strcmp(v, "ttyAM1") && strcmp(v, "ttyAM0")) {
        error_setg(errp, "console=%s: expected ttynull, ttyAM1 or ttyAM0", v);
        return;
    }
    g_free(A6K_MACHINE(o)->console);
    A6K_MACHINE(o)->console = g_strdup(v);
}

static char *a6k_get_shellsock(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->shell_socket);
}

static void a6k_set_shellsock(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->shell_socket);
    A6K_MACHINE(o)->shell_socket = g_strdup(v);
}

static char *a6k_get_smcf(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->submicro_file);
}

static void a6k_set_smcf(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->submicro_file);
    A6K_MACHINE(o)->submicro_file = g_strdup(v);
}

/*
 * Debug only: "submicro-poke" = "IDX=VAL" patches one byte of the replayed
 * slot-A frame at run time (qom-set /machine submicro-poke 30=0x08), CRC
 * recomputed.  Used to locate which slot-A fields carry which inputs; never
 * set by default.
 */
/* "hdmi" can be changed at run time (qom-set /machine hdmi on): hot-plug */
static bool a6k_get_hdmi(Object *o, Error **errp)
{
    return A6K_MACHINE(o)->hdmi;
}

static void a6k_set_hdmi(Object *o, bool v, Error **errp)
{
    A6KMachineState *s = A6K_MACHINE(o);
    s->hdmi = v;
    if (s->hdmi_tx) {
        object_property_set_bool(OBJECT(s->hdmi_tx), "hpd", v, errp);
        object_property_set_bool(OBJECT(s->cec), "connected", v, errp);
    }
}

static char *a6k_get_hdmiedid(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->hdmi_edid);
}

static void a6k_set_hdmiedid(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->hdmi_edid);
    A6K_MACHINE(o)->hdmi_edid = g_strdup(v);
}

static char *a6k_get_smpoke(Object *o, Error **errp)
{
    return g_strdup("");
}

static void a6k_set_smpoke(Object *o, const char *v, Error **errp)
{
    A6KMachineState *s = A6K_MACHINE(o);
    char *e;
    unsigned long idx = strtoul(v, &e, 0);
    if (*e != '=' || idx >= 126 || !s->submicro_frames) {
        error_setg(errp, "submicro-poke: expected IDX=VAL, IDX < 126");
        return;
    }
    s->submicro_frames[idx] = strtoul(e + 1, NULL, 0);
    a6k_submicro_crc(s->submicro_frames);
}

/* Debug only: "gpio-poke" = "PORT.PIN=LEVEL" drives an external GPIO input
 * (qom-set /machine gpio-poke 0.1=1); used to identify unmodelled inputs. */
static char *a6k_get_gpoke(Object *o, Error **errp)
{
    return g_strdup("");
}

static void a6k_set_gpoke(Object *o, const char *v, Error **errp)
{
    A6KMachineState *s = A6K_MACHINE(o);
    unsigned port, pin, level;
    if (sscanf(v, "%u.%u=%u", &port, &pin, &level) != 3 || port >= 18 ||
        pin >= 32 || !s->gpio) {
        error_setg(errp, "gpio-poke: expected PORT.PIN=LEVEL");
        return;
    }
    qemu_set_irq(qdev_get_gpio_in(s->gpio, port * 32 + pin), level);
}

static bool a6k_get_smc(Object *o, Error **errp)
{
    return A6K_MACHINE(o)->submicro;
}

static void a6k_set_smc(Object *o, bool v, Error **errp)
{
    A6K_MACHINE(o)->submicro = v;
}

static char *a6k_get_fb(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->fb);
}

static void a6k_set_fb(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->fb);
    A6K_MACHINE(o)->fb = g_strdup(v);
}

static char *a6k_get_loader(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->loader);
}

static void a6k_set_loader(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->loader);
    A6K_MACHINE(o)->loader = g_strdup(v);
}

static char *a6k_get_poff(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->poff);
}

static void a6k_set_poff(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->poff);
    A6K_MACHINE(o)->poff = g_strdup(v);
}

static char *a6k_get_preload(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->preload);
}

static void a6k_set_preload(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->preload);
    A6K_MACHINE(o)->preload = g_strdup(v);
}

static char *a6k_get_nand(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->nand_file);
}

static void a6k_set_nand(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->nand_file);
    A6K_MACHINE(o)->nand_file = g_strdup(v);
}

static bool a6k_get_nandsnap(Object *o, Error **errp)
{
    return A6K_MACHINE(o)->nand_snapshot;
}

static void a6k_set_nandsnap(Object *o, bool v, Error **errp)
{
    A6K_MACHINE(o)->nand_snapshot = v;
}

static bool a6k_get_stillcap(Object *o, Error **errp)
{
    return A6K_MACHINE(o)->still_capture;
}

static void a6k_set_stillcap(Object *o, bool v, Error **errp)
{
    A6K_MACHINE(o)->still_capture = v;
}

static char *a6k_get_stillsrc(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->still_source);
}

static void a6k_set_stillsrc(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->still_source);
    A6K_MACHINE(o)->still_source = g_strdup(v);
}

static char *a6k_get_prov(Object *o, Error **errp)
{
    return g_strdup(A6K_MACHINE(o)->provision);
}

static void a6k_set_prov(Object *o, const char *v, Error **errp)
{
    g_free(A6K_MACHINE(o)->provision);
    A6K_MACHINE(o)->provision = g_strdup(v);
}

/*
 * Opt-in properties of the shared GPU model that this machine turns on.
 * They are machine defaults, so "-global dmp-smaph-s30.NAME=VALUE" still
 * overrides them (and can set "async=on", which is left off because the
 * documented run uses -icount).
 */
static GlobalProperty a6k_gpu_defaults[] = {
    { "dmp-smaph-s30", "long-sublists", "on" },
    { "dmp-smaph-s30", "threads", "4" },
};

static void a6k_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    compat_props_add(mc->compat_props, a6k_gpu_defaults,
                     G_N_ELEMENTS(a6k_gpu_defaults));

    object_class_property_add_bool(oc, "submicro", a6k_get_smc, a6k_set_smc);
    object_class_property_set_description(oc, "submicro",
        "Sub-micro (power micro) HLE replaying the real camera's frames");
    object_class_property_add_str(oc, "submicro-frames", a6k_get_smcf,
                                  a6k_set_smcf);
    object_class_property_add_str(oc, "gpio-poke", a6k_get_gpoke,
                                  a6k_set_gpoke);
    object_class_property_set_description(oc, "gpio-poke",
        "Debug: PORT.PIN=LEVEL drives an external GPIO input");
    object_class_property_add_str(oc, "submicro-poke", a6k_get_smpoke,
                                  a6k_set_smpoke);
    object_class_property_set_description(oc, "submicro-poke",
        "Debug: IDX=VAL patches a byte of the replayed slot-A frame");
    object_class_property_add_str(oc, "fb", a6k_get_fb, a6k_set_fb);
    object_class_property_set_description(oc, "fb",
        "Debug frame-buffer view: addr,w,h,stride,fmt[;...]");
    object_class_property_add_str(oc, "loader", a6k_get_loader,
                                  a6k_set_loader);
    object_class_property_set_description(oc, "loader",
        "Stage-1 loader initramfs (bootloader NAND duties), see docs/reference/BOOT.md");
    object_class_property_add_str(oc, "poff", a6k_get_poff, a6k_set_poff);
    object_class_property_set_description(oc, "poff",
        "auto|restart|off: what the sub-micro does when the power-off line "
        "p0.10 drops (default auto = follow the off data the CPU sent: "
        "power cycle or stay off)");
    object_class_property_add_str(oc, "preload", a6k_get_preload,
                                  a6k_set_preload);
    object_class_property_set_description(oc, "preload",
        "FILE@ADDR[;FILE@ADDR...] raw images placed in RAM at boot");
    object_class_property_add_bool(oc, "nand-snapshot", a6k_get_nandsnap,
                                   a6k_set_nandsnap);
    object_class_property_set_description(oc, "nand-snapshot",
        "open the nand= file read-only and discard guest writes on exit");
    object_class_property_add_bool(oc, "still-capture", a6k_get_stillcap,
                                   a6k_set_stillcap);
    object_class_property_set_description(oc, "still-capture",
        "Simulated still capture and Playback decode: the sub-micro's "
        "capture handshake with zero payloads, completions of the still "
        "pipeline units and a JPEG codec that renders a test picture "
        "(default off)");
    object_class_property_add_str(oc, "still-source", a6k_get_stillsrc,
                                  a6k_set_stillsrc);
    object_class_property_set_description(oc, "still-source",
        "still-capture: file:PATH of a binary PGM/PPM rendered as the "
        "shot (default: colour bars)");
    object_class_property_add_str(oc, "nand", a6k_get_nand, a6k_set_nand);
    object_class_property_set_description(oc, "nand",
        "Raw NAND backing file (created erased if missing)");
    object_class_property_add_str(oc, "provision", a6k_get_prov,
                                  a6k_set_prov);
    object_class_property_set_description(oc, "provision",
        "Logical NAND image exposed at PA 0x40000000 for programming");
    object_class_property_add_bool(oc, "debug-console", a6k_get_dbgcon,
                                   a6k_set_dbgcon);
    object_class_property_set_description(oc, "debug-console",
        "Alias for console=ttyAM1 (root shell on UART2, UI still runs)");
    object_class_property_add_str(oc, "console", a6k_get_console,
                                  a6k_set_console);
    object_class_property_set_description(oc, "console",
        "Kernel console: ttynull (stock, default), ttyAM1 (UART2 = third "
        "-serial: stock init root shell, UI runs) or ttyAM0 (UART0: "
        "early-boot log only, conflicts with av-cam, the UI does not "
        "start)");
    object_class_property_add_str(oc, "shell-socket", a6k_get_shellsock,
                                  a6k_set_shellsock);
    object_class_property_set_description(oc, "shell-socket",
        "HOST:PORT TCP server on UART2 (when no third -serial is given); "
        "implies console=ttyAM1");

    object_class_property_add_bool(oc, "wifi", a6k_get_wifi, a6k_set_wifi);
    object_class_property_set_description(oc, "wifi",
        "AR6003 SDIO Wi-Fi module on mmc1 (default on = stock hardware); "
        "-nic/-netdev + -global ar6003-sdio.netdev=ID give it a network, "
        "ar6003-sdio.aps= the virtual APs (docs/reference/RE_WIFI.md)");
    object_class_property_add_bool(oc, "rtc-lost", a6k_get_rtclost,
                                   a6k_set_rtclost);
    object_class_property_set_description(oc, "rtc-lost",
        "Clock backup lost: hand-off word 0x800210E4 = 1 (first-boot "
        "area/date/time setup)");
    object_class_property_add_bool(oc, "warm-resume", a6k_get_warmres,
                                   a6k_set_warmres);
    object_class_property_set_description(oc, "warm-resume",
        "Resume a warm off (idle power save, power lever) from the kept DDR "
        "image like the real camera (HOT boot); off = always cold power-on");
    object_class_property_add_str(oc, "lens", a6k_get_lens, a6k_set_lens);
    object_class_property_set_description(oc, "lens",
        "E-mount lens: none (empty mount, default) or ekit (detect low, "
        "power ack, handshake and the a6k-lens serial HLE)");

    object_class_property_add_bool(oc, "hdmi", a6k_get_hdmi, a6k_set_hdmi);
    object_class_property_set_description(oc, "hdmi",
        "HDMI cable plugged into a virtual 1080p TV (default off = no "
        "cable); settable at run time for hot-plug. Picture on console 1");
    object_class_property_add_str(oc, "hdmi-edid", a6k_get_hdmiedid,
                                  a6k_set_hdmiedid);
    object_class_property_set_description(oc, "hdmi-edid",
        "128/256-byte EDID file of the virtual TV (default: built-in "
        "generic 1080p60 EDID)");

    object_class_property_add_str(oc, "usb-socket", a6k_get_usbsock,
                                  a6k_set_usbsock);
    object_class_property_set_description(oc, "usb-socket",
        "HOST:PORT of the A6KU USB cable server (docs/reference/RE_USB_HOST_PATH.md); "
        "a connected client = cable plugged");

    object_class_property_add_str(oc, "nfc", a6k_get_nfc, a6k_set_nfc);
    object_class_property_set_description(oc, "nfc",
        "-chardev id of the NFC virtual phone (line protocol: field on|off, "
        "cmd <hex>, read, tap [ms], status; docs/reference/RE_NFC.md section 4.4)");

    mc->desc = "Sony ILCE-6000 (CXD90014, Cortex-A5 MPCore)";
    object_class_property_add_str(oc, "mode-dial", a6k_get_mode_dial,
                                  a6k_set_mode_dial);
    object_class_property_set_description(oc, "mode-dial",
        "Mode dial position (KEY_POS_MODE_DIAL value 1..8, 10, 11; 3 = P); "
        "settable at run time with qom-set /machine mode-dial N");
    mc->init = a6k_init;
    mc->max_cpus = 4;
    mc->default_cpus = 4;   /* quad Cortex-A5: snapshot log "CPU1..3: shutdown" */
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a5");
    mc->default_ram_size = 1024 * MiB;
    mc->default_ram_id = "a6k.ddr";
    machine_add_audiodev_property(mc);
    mc->ignore_memory_transaction_failures = false;
}

static void a6k_instance_init(Object *o)
{
    A6K_MACHINE(o)->warm_resume = true;     /* stock: HOT resume */
    A6K_MACHINE(o)->mode_dial = 3;          /* P: a real dial always rests somewhere */
}

static const TypeInfo a6k_info = {
    .name = TYPE_A6K_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(A6KMachineState),
    .instance_init = a6k_instance_init,
    .class_init = a6k_class_init,
    .interfaces = arm_machine_interfaces,
};

static void a6k_register(void)
{
    type_register_static(&a6k_info);
}
type_init(a6k_register)
