/*
 * Sony ILCE-7RM2 (a7r2) — CXD90014 "BIONZ X" SoC machine model.
 *
 * Target: stock ILCE-7RM2 firmware 4.01. Derived from the A5000 board.
 * See STATUS.md for the scope of the high-level device models and
 * NOTICE.md for the provenance of inherited A5000/A6000 references.
 *
 *   0x80000000  DDR, 1024 MiB (kernel cmdline: mem=1024M@0x80000000@0)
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
#include <zlib.h>
#include "qemu/units.h"
#include "qemu/timer.h"
#include "qemu/error-report.h"
#include "qemu/cutils.h"
#include "qemu/log.h"
#include "qapi/error.h"
#include "cpu.h"
#include "hw/sysbus.h"
#include "hw/irq.h"
#include "hw/boards.h"
#include "hw/loader.h"
#include "hw/char/pl011.h"
#include "hw/cpu/a9mpcore.h"
#include "hw/misc/unimp.h"
#include "hw/arm/boot.h"
#include "hw/sd/sdhci.h"
#include "hw/misc/cxd90014_adc.h"
#include "hw/misc/cxd90014_sa.h"
#include "hw/misc/cxd90014_zima.h"
#include "hw/display/cxd90014_movie.h"
#include "hw/dma/cxd90014_aif.h"
#include "hw/misc/cxd90014_jog.h"
#include "ui/input.h"
#include "hw/misc/cxd90014_sio.h"
#include "hw/misc/a5k_nfc.h"
#include "hw/qdev-properties.h"
#include "hw/qdev-properties-system.h"
#include "net/net.h"
#include "system/blockdev.h"
#include "system/block-backend.h"
#include "system/system.h"
#include "system/address-spaces.h"
#include "system/reset.h"
#include "system/runstate.h"
#include "system/rtc.h"
#include "chardev/char.h"
#include "chardev/char-fe.h"
#include "monitor/qdev.h"
#include "qom/object.h"

#define A7R2_DDR_BASE        0x80000000ULL
#define A7R2_DDR_SIZE        (1024 * MiB)
#define A7R2_KERNEL_ADDR     0x80038000ULL
#define A7R2_INITRD_ADDR     0x80628000ULL
/* boot scratch inside memrsv 0x28000@0x80000000, clear of the MUMIN
 * hand-off (0x80000000+0x20000) and the wbimem page at 0x80021000 */
#define A7R2_ATAG_ADDR       0x80024000ULL
#define A7R2_STUB_ADDR       0x80025000ULL
#define A7R2_STUB_ENTRY      24  /* word: ldr pc literal (kernel entry) */
#define A7R2_STUB_TABLE      25  /* word: ITARGETSR table */
#define A7R2_HANDOFF_RTC_LOST 0x800210E4ULL  /* docs/RE_RTC.md section 2 */
/* hand-off page (wbimem=0x1000@0x80021000), docs/RE_WARM_RESUME.md 1.2 */
#define A7R2_HANDOFF_PAGE    0x80021000ULL
#define A7R2_HANDOFF_SIZE    0x1000
#define A7R2_HANDOFF_RESUME  0x80021054ULL   /* pm.resume= (resume vector) */
#define A7R2_HANDOFF_SUS_ERR 0x80021060ULL   /* pm.sus_error= */
#define A7R2_HOT_SP          0xC0020000u     /* HOT entry sp, see a7r2_boot_reset */
/* SS (WBI snapshot) resume vector: nflasha5 header +0x0C =
 * cxd90014_cpu_resume_ssboot (0x800523BC); sets cxd90014_ssboot_stat = 4,
 * then falls through to cxd90014_cpu_resume (docs/RE_WARM_RESUME.md 2.3) */
#define A7R2_SSBOOT_RESUME   0x800523BCu
#define A7R2_MACH_ID         0xDA8
#define A7R2_PERIPH_BASE     0xF8000000ULL
#define A7R2_L2C_BASE        0xF8002000ULL
#define A7R2_UART_BASE       0xF2000000ULL
#define A7R2_TIMER_BASE      0xF2403000ULL
#define A7R2_NUM_IRQ         256

#define GIC_ID(n)           ((n) - 32)

/* Exact command line passed by the real bootloader (recovered from the
 * WBI RAM snapshot; byte-identical to the updater's /setting/kemco.txt).
 * "-M sony-a7r2,console=ttyAM1|ttyAM0" swaps only the console=ttynull
 * token (see a7r2_console_token); the Sony PL011 driver additionally needs
 * amba2.console=1 to emit anything.  Override completely with -append. */
static const char a7r2_default_cmdline[] =
    "ramdisk_size=8192 rw noatime noalign lpj=1671168 "
    "heap_profile.records=0 "
    "snsc_workqueue.kipid=130 manage.irqd=129 softirq.sirqd=128 "
    "exception.reboot=1 exception.console_option=115200n8 "
    "softlockup_panic=0 softlockup_thresh=30 wdt.timeout=500 "
    "warm.mode=2 warm.tmo=50000 warm.resume_drop=0 warm.boot_drop=0 "
    "warm.ignore_drop=1 basic.prof_path=/log/ssbi_prof.bin "
    "pcie.pwr1=2,18 pcie.pwr2=2,23 pcie.pwr3=2,22 cfg.poff=0,10 "
    "pcie.refclk=9,2 error.led=0,0 page_alloc.minkb=256 console=ttynull "
    "xrstreq=1 wdt.mode=1 stack_usage=n cxd90014.bam=N ip=off "
    "cmpr.path=/system/sabin/ssboot.bin "
    "cmpr.path2=/system/sabin/ssboot_any.bin "
    "pcie.enable=Y pcie_ports=native pci=ecrc=on,hpiosize=0,hpprefsize=0 "
    "pciehp.pciehp_force=Y pcie_aspm.policy=performance pcie.pon_delay=35 "
    "nandc.ebi_en=1 nandc.ebi_burst_granularity=0x4 cfg.uart=5 "
    "tmonitor.addr=0x82000000 tmonitor.size=0x500000 tmonitor.mask=0 "
    "rootfstype=ext2 root=/dev/ram0 init=/sbin/init initrd=0x80628000,8M "
    "pm.resume=0x80021054 pm.sus_error=0x80021060 wbi_memclr=0x800210e8 "
    "em_console=0x800210ec wbimem=0x1000@0x80021000 "
    "wbimem=0xE5000@0x82D90000 wbimem=0x8000@0x82EAE000 "
    "wbimem=0x500000@0x82FC0000 wbimem=0x30000@0x8EA00000 "
    "wbimem=0x69000@0x8E800000 wbimem=0xEC000@0x8FE83000 "
    "wbimem=0x200000@0x90400000 wbimem=0x384E000@0xB9A08000 "
    "wbimem=0x882000@0xBD650000 cmpr.mem=0x8000@0x9A000000 "
    "warm.mem_dst=0xC00000@0x9B000000 warm.mem_work=0x600000@0x9C000000 "
    "wbi_cmpr.waddr=0x5D000000 wbi_cmpr.wsize=0x100000 wbi_cmpr.nbuf=12 "
    "boottime=0x20000@0x834C0000 klog.addr=0x834E0000 klog.size=0x20000 "
    "alog.addr=0x8345ffc0 alog.size=0x60040 alog.clock=cpu "
    "mem=1024M@0x80000000@0 memrsv=0x28000@0x80000000 "
    "memrsv=0x15B1000@0x82D90000 memrsv=0x31800000@0x8E800000";

#define TYPE_A7R2_MACHINE MACHINE_TYPE_NAME("sony-a7r2")
OBJECT_DECLARE_SIMPLE_TYPE(A7R2MachineState, A7R2_MACHINE)

struct A7R2MachineState {
    MachineState parent;
    bool research_hle;
    ARMCPU *cpu[4];
    hwaddr entry;
    bool debug_console;             /* alias for console=ttyAM1 */
    char *console;                  /* ttynull / ttyAM1 / ttyAM0, NULL=unset */
    char *shell_socket;             /* UART2 server address HOST:PORT */
    char *provision;
    char *nand_file;
    char *preload;
    char *loader;
    char *fb;
    char *osd;                      /* HLE panel OSD "addr,stride,w,h" */
    char *usb_socket;               /* A5KU server address HOST:PORT */
    char *nfc;                      /* NFC "virtual phone" chardev id */
    DeviceState *gpio;
    QEMUTimer *submicro_t;
    QEMUTimer *ca_timer;
    unsigned ca_phase, ca_left, ca_tries;
    int submicro_step;
    bool submicro;
    uint8_t *submicro_frames;
    int adc_key[4];                 /* qcode holding each ADC key ladder */
    bool key_shift;                 /* host Shift held (zoom speed) */
    bool key_s2;                    /* shutter fully pressed */
    DeviceState *adc[2];
    DeviceState *jog;               /* control-wheel counter */
    char *submicro_file;
    /* sub-micro RTC (docs/RE_RTC.md section 7) */
    time_t rtc_offset;              /* seconds added to qemu_get_timedate */
    uint8_t rtc_set[6];             /* last applied TX clock write */
    bool rtc_set_valid;
    int rtc_ack;                    /* replies that still echo rtc_set */
    bool rtc_lost;
    bool wifi_off;                  /* wifi=off: mmc1 bus left empty */
    /* E-mount lens (docs/RE_LENS_EMOUNT.md section 5) */
    char *lens;
    bool still_capture;
    bool sd_uhs_u3;
    bool audio_capture;
    bool pcie_linkup;
    bool beaune;
    MemoryRegion pcie_config;
    MemoryRegion beaune_mem[3];
    MemoryRegion beaune_params;
    MemoryRegion beaune_picture_info;
    uint8_t beaune_picture_data[1024];
    uint8_t beaune_picture_staging[512];
    unsigned beaune_picture_used;
    uint8_t *vdo_compressed, *vdo_ready, *vdo_current;
    unsigned vdo_size, vdo_used, vdo_sides;
    uint32_t vdo_base;
    uint8_t beaune_data[64 * KiB];
    unsigned beaune_first, beaune_end;
    bool beaune_mirror;
    bool beaune_avc;
    bool beaune_stream;
    bool beaune_pcm;
    bool beaune_player;
    bool beaune_player_rings;
    uint64_t beaune_read_end[4], beaune_read_pos[4];
    uint32_t beaune_occupied[4];
    uint32_t pcm_start, pcm_next, ainfo_start, ainfo_next;
    uint32_t beaune_video_next, beaune_info_next;
    uint32_t beaune_video_start, beaune_info_start;
    uint8_t beaune_config[256];
    CharBackend beaune_link;
    qemu_irq beaune_irq;
    qemu_irq syshs_irq;
    uint32_t beaune_regs[0x10000 / 4];
    uint32_t beaune_epoch;
    unsigned beaune_window;
    unsigned beaune_pending;
    uint8_t beaune_rx[8 + 64];
    unsigned beaune_used;
    bool beaune_running;
    bool beaune_vrequest;
    MemoryRegion pcie_dbi;
    MemoryRegion pcie_bridge;
    uint8_t pcie_regs[0x2000];
    uint32_t pcie_bridge_regs[0x1000 / 4];
    char *still_source;
    CxdStill *still;
    CxdMovieScene movie_scene;
    uint8_t *scene_z;
    unsigned scene_size, scene_used;
    DeviceState *movie_vph;
    bool movie_p, movie_r;
    bool lens_ekit;
    bool lens_pwr_req;              /* slot-B TX TLV 0x0A data[1] bit0 */
    DeviceState *lens_dev;          /* a5k-lens (lens=ekit) */
    uint16_t sio4_sum;              /* SIO4 block loader */
    uint8_t sio4_seq;
    /* sub-micro power-off (docs/RE_REBOOT.md section A.5, 4.4) */
    uint8_t poff_req;               /* slot-B TX TLV 0x0A data[1] & 0x42 */
    bool poff_ack_logged;
    bool sm_rd_pending;             /* previous slot-A TX was a 0x41 */
    uint8_t sm_rd_hdr[5];           /* its bytes 1..5 (address, length) */
    uint8_t sm_mem[4][0x180];       /* micro memory regions (A.4 table) */
    uint8_t sa_tx_last[128];        /* last normal slot-A TX packet */
    uint8_t sa_tx_boot[128];        /* the first one after reset */
    bool sa_tx_valid, sa_tx_boot_valid;
    int poff_level;                 /* p0.10 latch as last reported */
    int poff_mode;                  /* A7R2_POFF_* from poff= (auto) */
    char *poff;
    QEMUTimer *poff_t;
    /* boot shoot-mode (docs/RE_MODE_DIAL.md): there is no mode-dial hardware
     * on the a7r2 -- the "dial" is a soft dial persisted in Backup.  This
     * optional machine knob makes the stage-1 loader pre-set it in the RAM
     * Backup copy so the camera powers up in P/A/S/M/SCN instead of SCN. */
    char *shoot_mode;               /* -M shoot-mode=p|a|s|m|scn (name) */
    bool shoot_mode_set;            /* a valid name was parsed */
    uint8_t shoot_mode_enum;        /* Backup 0x1070009 exposure-mode value */
    uint8_t shoot_mode_dial;        /* Backup 0x10708BF mode-dial position */
    /* off kinds and the power lever (RE_REBOOT.md B.4, B.5, B.7) */
    uint8_t off_info[0x22];         /* slot-A TX +0x13..+0x21 (frame offs) */
    bool off_info_valid;            /* latched; cleared on power-on */
    bool powered_off;               /* VM suspended = camera off */
    bool lever_on;                  /* power slide switch, kept on reset */
    Notifier wakeup;
    Notifier suspend;
    int reset_kind;                 /* A7R2_RESET_* consumed on reset */
    /* warm off -> HOT resume (docs/RE_WARM_RESUME.md section 3) */
    bool warm_resume;               /* -M warm-resume=on|off */
    char *wbi_snapshot;             /* -M wbi-snapshot=DIR (ram.bin+map.tsv):
                                     * SS factory-snapshot boot (device-private,
                                     * loaded at runtime; docs/RE_WARM_RESUME) */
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

static void a7r2_write_atags(const char *cmdline, uint32_t initrd_size)
{
    uint32_t buf[1024];
    int n = 0;

    buf[n++] = 5; buf[n++] = ATAG_CORE;
    buf[n++] = 1; buf[n++] = 4096; buf[n++] = 0;

    buf[n++] = 4; buf[n++] = ATAG_MEM;
    buf[n++] = 1024 * MiB; buf[n++] = 0x80000000;

    if (initrd_size) {
        buf[n++] = 4; buf[n++] = ATAG_INITRD2;
        buf[n++] = A7R2_INITRD_ADDR; buf[n++] = initrd_size;
    }

    size_t len = strlen(cmdline) + 1;
    if (len > 3000) {
        error_report("sony-a7r2: command line too long");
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
    rom_add_blob_fixed("a5k.atags", buf, n * 4, A7R2_ATAG_ADDR);
}

/*
 * The Sony head.S never validates r2/ATAGs (its early init clobbers r2).
 * The bootloader instead hands over the command line through a magic
 * block at PA 0x80033000: "kemco" followed by the cmdline (setup_arch:
 * strncmp(p, "kemco", 5), then copies from p+5, '\n'/'\r' -> ' ').
 * Memory layout then comes from the mem=/memrsv= parameters.
 */
#define A7R2_KEMCO_ADDR      0x80033000ULL
static void a7r2_write_kemco(const char *cmdline)
{
    size_t len = strlen(cmdline);
    if (len + 6 > 0x1000) {
        error_report("sony-a7r2: command line too long for kemco block");
        exit(1);
    }
    char *buf = g_malloc0(len + 6);
    memcpy(buf, "kemco", 5);
    memcpy(buf + 5, cmdline, len);
    address_space_write(&address_space_memory, A7R2_KEMCO_ADDR,
                        MEMTXATTRS_UNSPECIFIED, buf, len + 6);
    g_free(buf);
}

/*
 * GICD_ITARGETSR8..63 (SPIs 32..255), inherited A5000 routing defaults:
 * read from the real camera (re/device/hwdump/GICD.BIN, offset 0x820, fw
 * 1.10, running system).  Sony's gic_dist_init never programs targets and
 * irq_select_affinity (0x4004f0d8) derives each IRQ's affinity from this
 * byte, so it decides which CPU gets which interrupt -- e.g. the per-CPU
 * tick timers 153/155/156/157 -> CPU0/1/2/3 (without that, CPUs 1-3 get no
 * tick, RCU callbacks never run there and rcu_barrier() hangs umount).
 * Bytes that are 0 (IRQ unused on the real camera) become CPU0 here so a
 * source that is enabled anyway is not lost [deviation, harmless].
 */
static const uint32_t a7r2_gicd_itargetsr[56] = {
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

static void a7r2_write_stub(void)
{
    /*
     * What the Sony bootloader does before entering the kernel:
     *  - program the SPI targets (a7r2_gicd_itargetsr, real-camera values);
     *  - make the ack-less frame sources edge-triggered: SYSV 98/99 and the
     *    VPH vsyncs 101/102 (their av-cam handlers never touch the device,
     *    as level interrupts they would re-enter endlessly) [hypothesis];
     *  - same for the NFC data-ready IRQ 125 (P0.4, ICFGR7 bit 27): its
     *    ISR nfc_rsrc_irq only posts an event, one reader command must be
     *    one ISR run (docs/RE_NFC.md section 4.3) [hypothesis];
     *  - the sub-micro strobe on P0.12 is also one event per edge.
     *    IRQ 133 otherwise retriggers until the GPIO pulse ends.
     *    The adjacent DFE source 136 remains level-sensitive.
     *  - r0 = 0, r1 = machine id, r2 = tags, jump to the kernel.
     */
    uint32_t stub[A7R2_STUB_TABLE + 56] = {
        0xe59f3040,             /* ldr r3, =0xF8001820        */
        0xe59f4040,             /* ldr r4, =0xF8001900        */
        0xe28f6054,             /* add r6, pc, #0x54 (table)  */
        0xe4965004,             /* 1: ldr r5, [r6], #4        */
        0xe4835004,             /* str r5, [r3], #4           */
        0xe1530004,             /* cmp r3, r4                 */
        0x3afffffb,             /* blo 1b                     */
        0xe59f302c,             /* ldr r3, =0xF8001C18 (ICFGR6) */
        0xe59f502c,             /* ldr r5, =0x28A0            */
        0xe5835000,             /* str r5, [r3]               */
        0xe3a05302,             /* mov r5, #0x08000000        */
        0xe5835004,             /* str r5, [r3, #4] (ICFGR7)  */
        0xe3a05b02,             /* mov r5, #0x800 (IRQ 133)   */
        0xe5835008,             /* str r5, [r3, #8] (ICFGR8)  */
        0xe3a00000,             /* mov r0, #0                 */
        0xe59f1014,             /* ldr r1, =A7R2_MACH_ID       */
        0xe59f2014,             /* ldr r2, =A7R2_ATAG_ADDR     */
        0xe59ff014,             /* ldr pc, =A7R2_KERNEL_ADDR   */
        0xf8001820,
        0xf8001900,
        0xf8001c18,
        0x000028a0,             /* IRQ 98, 99, 101, 102 edge-triggered */
        A7R2_MACH_ID,
        (uint32_t)A7R2_ATAG_ADDR,
        (uint32_t)A7R2_KERNEL_ADDR,
    };
    for (int i = 0; i < 56; i++) {
        uint32_t w = a7r2_gicd_itargetsr[i];
        for (int b = 0; b < 4; b++) {
            if (!((w >> (8 * b)) & 0xff)) {
                w |= 1u << (8 * b);
            }
        }
        stub[A7R2_STUB_TABLE + i] = w;
    }
    for (size_t i = 0; i < ARRAY_SIZE(stub); i++) {
        stub[i] = cpu_to_le32(stub[i]);
    }
    /* the kernel entry literal (word A7R2_STUB_ENTRY) is left out of the ROM
     * blobs: a7r2_boot_reset() writes it on every reset (normally
     * A7R2_KERNEL_ADDR; the updater core enters elsewhere) */
    rom_add_blob_fixed("a5k.stub", stub, A7R2_STUB_ENTRY * 4, A7R2_STUB_ADDR);
    rom_add_blob_fixed("a5k.stub-gicd", &stub[A7R2_STUB_TABLE], 56 * 4,
                       A7R2_STUB_ADDR + A7R2_STUB_TABLE * 4);
}

/*
 * Secondary-core boot ROM behaviour: wait for an event, then jump to the
 * address the boot CPU stored at 0xC0005010 + 4*(cpu-1)
 * (cxd90014_smp_init writes cxd90014_secondary_entry there and issues SEV).
 */
#define A7R2_SMP_STUB_ADDR   0x80025200ULL
static void a7r2_write_smp_stub(void)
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
    rom_add_blob_fixed("a5k.smpstub", stub, sizeof(stub), A7R2_SMP_STUB_ADDR);
}

static void a7r2_cpu_reset(void *opaque)
{
    ARMCPU *cpu = opaque;
    CPUState *cs = CPU(cpu);

    cpu_reset(cs);
    if (cs->cpu_index == 0) {
        cpu_set_pc(cs, A7R2_STUB_ADDR);
    } else {
        cpu_set_pc(cs, A7R2_SMP_STUB_ADDR);
    }
}

static void a7r2_regfile_ex(const char *name, hwaddr base, uint64_t size,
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

static void a7r2_regfile(const char *name, hwaddr base, uint64_t size)
{
    a7r2_regfile_ex(name, base, size, NULL, NULL, -1000);
}

/*
 * Sub-micro (power/front micro) HLE, transport level only
 * (docs/RE_SUBMICRO_LINK.md).  The micro strobes p0.12 (IRQ 133, link event
 * 0) while its request line p3.17 stays low; av-cam then runs one 128-byte
 * full-duplex exchange: CPU status frame (type 0x31) out, micro status frame
 * (0x30) in.  On its periodic tick the CPU also clocks a 128-byte slot-A
 * packet; the micro's slot-A (0x20) comes back.  Both reply frames are the
 * real camera's own frames from the WBI snapshot (data/submicro_frames.bin;
 * the power-off flag in TLV 3 cleared, CRC-16/CCITT-FALSE recomputed).
 * Contents are replayed as-is, never synthesised.
 */
/* CRC-16/CCITT-FALSE over bytes 0..125, stored little-endian at 126 */
static void a7r2_submicro_crc(uint8_t *f)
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
 * A7R II SIO4, command family 0x39. Compare AlphaPrism's A7C / A7R IIIA
 * ch0 transport. Local 4.01 builds blocks at 0x43733028 and checks replies
 * at 0x43734340/0x437343d0. No uploaded code is stored or executed here.
 */
static void a7r2_sio4_xfer(void *opaque, int ch, uint8_t *buf, int len)
{
    A7R2MachineState *s = opaque;
    uint8_t cmd, mode;
    uint16_t previous;

    if (len < 8 || buf[0] != 0x39) {
        return;
    }
    cmd = buf[1];
    mode = buf[5];
    previous = s->sio4_sum;
    switch (cmd) {
    case 0x0a:
        /* Query response observed on the A7C. */
        memset(buf, 0, len);
        buf[0] = 0xff;
        buf[1] = 0x7f;
        buf[7] = 0xaa;
        return;
    case 0x0d:
        s->sio4_seq = (buf[3] & 7) << 4;
        break;
    case 0x0e:
        s->sio4_sum = previous = 0;
        break;
    case 0x0f:
        /* Full duplex. The reply carries the sum before this block. */
        if (len != 8 + 4 * ((buf[4] << 8) | buf[5])) {
            return;
        }
        for (int i = 6; i < len - 2; i += 2) {
            s->sio4_sum += (buf[i] << 8) | buf[i + 1];
        }
        break;
    case 5 ... 8:
        /* 0x43730990 consumes 50 halfwords, including the final XOR. */
        if (len != 100) {
            return;
        }
        memset(buf, 0, len);
        buf[2] = cmd;
        if (cmd == 8) {
            /* Report the requested mode. 0x437305a8 reads this byte.
             * The actuator and gyro are not simulated. */
            buf[0x1c] = mode;
        }
        buf[98] = buf[99] = 0x0f;
        for (int i = 2; i < 98; i++) {
            buf[98 + (i & 1)] ^= buf[i];
        }
        return;
    default:
        return;
    }
    memset(buf, 0, len);
    buf[3] = s->sio4_seq;
    buf[4] = previous >> 8;
    buf[5] = previous;
}

/*
 * The media-slot switches are read by the sub-micro and reported in slot A:
 * byte 2 bit4 = slot 0 (SD/MS combo) card present, bit0 = slot 0 second
 * flag [? lock], bit5/bit1 = slot 1 (av-cam 439161D4/439162A8, used when the
 * slot config mode is <= 1; task 48 turns them into the 0x28017C front-media
 * notify that mcmn_drv forwards to libInfraMediaDetect).  The snapshot frame
 * says "no card"; with an SD drive attached, model the closed switch.
 */
static void a7r2_submicro_card_inserted(uint8_t *frames)
{
    frames[2] |= 0x10;
    a7r2_submicro_crc(frames);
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
#define A7R2_LEVER_BIT       0
static void a7r2_submicro_front_key(A7R2MachineState *s, int bit, bool down)
{
    if (!s->submicro_frames) {
        return;
    }
    if (down) {
        s->submicro_frames[28] |= 1 << bit;
    } else {
        s->submicro_frames[28] &= ~(1 << bit);
    }
    a7r2_submicro_crc(s->submicro_frames);
}

/*
 * Battery-backed clock of the sub-micro (docs/RE_RTC.md sections 1.1, 7).
 * RX slot A bytes 6..12 = {status 2 = valid, yy, mon, day, hour, min, sec},
 * binary, UTC, year 2000 + yy (av-cam 43AC65FA).  Time source: the QEMU RTC
 * (-rtc base=...) plus a session offset set by the CPU's clock writes.
 */
static void a7r2_rtc_now(A7R2MachineState *s, uint8_t *b)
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
#define A7R2_RTC_ACK_REPLIES 20      /* hypothesis: cap of ~1 s of ticks */

static void a7r2_rtc_tx(A7R2MachineState *s, const uint8_t *tx)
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
        qemu_log_mask(LOG_GUEST_ERROR, "sony-a7r2: bad RTC write "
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
    s->rtc_ack = A7R2_RTC_ACK_REPLIES;
    info_report("sony-a7r2: sub-micro RTC set to 20%02u-%02u-%02u "
                "%02u:%02u:%02u UTC", w[0], w[1], w[2], w[3], w[4], w[5]);
}

/*
 * Micro memory read/written through slot-A packets 0x41 (docs/RE_REBOOT.md
 * section A.4): the four regions of av-cam's table 0x43EA797C.  On a cold
 * power-off av-cam reads 0x20000500 and 0x00030100 (256 bytes each) and
 * only commits the micro's power mode 0x0D20 once both reads completed.
 * hypothesis: the real content is unknown; nothing on the off path checks
 * it, so zero-filled regions stand in.
 */
static const struct {
    uint32_t addr, len;
} a7r2_sm_regions[4] = {
    { 0x00010100, 0x080 },
    { 0x00020280, 0x180 },
    { 0x20000500, 0x100 },
    { 0x00030100, 0x100 },
};

static uint8_t *a7r2_sm_mem(A7R2MachineState *s, uint32_t addr, int n)
{
    for (int i = 0; i < ARRAY_SIZE(a7r2_sm_regions); i++) {
        uint32_t off = addr - a7r2_sm_regions[i].addr;
        if (addr >= a7r2_sm_regions[i].addr &&
            off + n <= a7r2_sm_regions[i].len) {
            return s->sm_mem[i] + off;
        }
    }
    qemu_log_mask(LOG_UNIMP, "sony-a7r2: sub-micro memory 0x%08x+%d "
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
static void a7r2_submicro_mem_reply(A7R2MachineState *s, uint8_t *out)
{
    uint32_t addr = ldl_le_p(s->sm_rd_hdr);
    bool wr = s->sm_rd_hdr[4] & 0x80;
    int n = wr ? 0 : MIN(s->sm_rd_hdr[4] & 0x7f, 0x78);
    uint8_t *m = n ? a7r2_sm_mem(s, addr, n) : NULL;

    memset(out, 0, 128);
    out[0] = 0x40;
    memcpy(out + 1, s->sm_rd_hdr, 4);
    out[5] = n;
    if (m) {
        memcpy(out + 6, m, n);
    }
    a7r2_submicro_crc(out);
}

static void a7r2_submicro_mem_tx(A7R2MachineState *s, const uint8_t *tx)
{
    s->sm_rd_pending = tx[0] == 0x41;
    if (!s->sm_rd_pending) {
        return;
    }
    memcpy(s->sm_rd_hdr, tx + 1, 5);
    if (tx[5] & 0x80) {
        int n = MIN(tx[5] & 0x7f, 0x78);
        uint8_t *m = a7r2_sm_mem(s, ldl_le_p(tx + 1), n);
        if (m) {
            memcpy(m, tx + 6, n);
        }
    }
}

/*
 * Off data in the slot-A TX frame (docs/RE_REBOOT.md B.1, B.4).  upm
 * k_upm_snd_hcrn_ura sends the end data (factor, warm, restart) to av-cam;
 * av-cam's TX item 38 writer 439126DC fills +0x1B (0x80 | warm), +0x1C..+0x1D
 * (439121A8: restart kind delay, returns next boot 32 / 33), +0x1E = factor,
 * +0x1F..+0x21 = wake masks (Backup 0x28000D for factor 7, 0x28000A for the
 * factors listed in 0x28000F, else 00 01 81); item 42 writer 43915AC0 sets
 * +0x13 bit 0 = off data valid, +0x14 = factor, +0x15 = next boot code
 * (0x20 = power up again, 0x21 = stay off).  The micro acts on the last
 * valid set at the p0.10 drop, so it is latched until power-on.
 */
#define A7R2_OFF_VALID       0x13    /* bit 0 */
#define A7R2_OFF_FACTOR      0x14
#define A7R2_OFF_NEXT        0x15    /* 0x20 restart, 0x21 (0x1F) stay off */
#define A7R2_OFF_WARM        0x1B    /* bit 0: 1 warm (type 27), 0 cold */
#define A7R2_OFF_WAKE        0x1F    /* +0x1F..+0x21 wake masks */
#define A7R2_OFF_NEXT_RESTART 0x20

static void a7r2_submicro_off_latch(A7R2MachineState *s, const uint8_t *tx)
{
    const uint8_t *o = s->off_info;

    if (tx[0] != 0x21 || !(tx[A7R2_OFF_VALID] & 1)) {
        return;
    }
    if (s->off_info_valid &&
        !memcmp(s->off_info + A7R2_OFF_VALID, tx + A7R2_OFF_VALID,
                sizeof(s->off_info) - A7R2_OFF_VALID)) {
        return;
    }
    memcpy(s->off_info + A7R2_OFF_VALID, tx + A7R2_OFF_VALID,
           sizeof(s->off_info) - A7R2_OFF_VALID);
    s->off_info_valid = true;
    info_report("sony-a7r2: sub-micro off data: factor %d, next 0x%02x "
                "(%s), %s, wake %02x %02x %02x", o[A7R2_OFF_FACTOR],
                o[A7R2_OFF_NEXT],
                o[A7R2_OFF_NEXT] == A7R2_OFF_NEXT_RESTART ? "restart" : "off",
                (o[A7R2_OFF_WARM] & 1) ? "warm" : "cold", o[A7R2_OFF_WAKE],
                o[A7R2_OFF_WAKE + 1], o[A7R2_OFF_WAKE + 2]);
}

static void a7r2_submicro_slot_a(A7R2MachineState *s, const uint8_t *tx,
                                uint8_t *out)
{
    if (s->sm_rd_pending) {
        a7r2_submicro_mem_reply(s, out);
    } else {
        memcpy(out, s->submicro_frames, 128);
        out[6] = 2;                 /* clock valid (bit 1 = write ack) */
        if (s->rtc_ack > 0) {
            s->rtc_ack--;
            memcpy(out + 7, s->rtc_set, 6);
        } else {
            a7r2_rtc_now(s, out + 7);
        }
        a7r2_submicro_crc(out);
    }
    a7r2_submicro_mem_tx(s, tx);
    a7r2_submicro_off_latch(s, tx);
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
static uint8_t *a7r2_submicro_tlv(uint8_t *f, int id, int minlen)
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
 * Power mode of the link (docs/RE_REBOOT.md sections A.2, A.3): the CPU asks
 * for mode 0x0D20 (cold power-off) with TX TLV 0x0A data[1] bit 6 and for
 * 0x0D09 with bit 1 (av-cam 4369C580); the slot-B RX parser 4369B88C only
 * commits the mode once the micro reports RX TLV 0x03 data[1] bit 6 (resp.
 * bit 0 for 0x0D09 [? static only, not exercised]).  The snapshot frame
 * comes from a camera that was powering off (bit 6 set; mkdata.py clears
 * it), so the ack follows the request: set while requested.  Answered in
 * the same exchange [? real micro latency unknown; 4369B88C re-checks every
 * frame].
 */
static void a7r2_submicro_slot_b(A7R2MachineState *s, uint8_t *tx, uint8_t *out)
{
    uint8_t *t;
    bool dirty = false;

    if (tx[0] == 0x31 && (t = a7r2_submicro_tlv(tx, 0x0a, 2))) {
        s->lens_pwr_req = t[1] & 1;
        if (s->lens_dev) {
            /* the micro switches the lens supply with its ack */
            qemu_set_irq(qdev_get_gpio_in(s->lens_dev, 2), s->lens_pwr_req);
        }
        s->poff_req = t[1] & 0x42;
    }
    memcpy(out, s->submicro_frames + 128, 128);
    if (s->lens_ekit && s->lens_pwr_req &&
        (t = a7r2_submicro_tlv(out, 0x03, 4))) {
        t[3] |= 1;
        dirty = true;
    }
    if (s->poff_req && (t = a7r2_submicro_tlv(out, 0x03, 2))) {
        if (s->poff_req & 0x40) {
            t[1] |= 0x40;
        }
        if (s->poff_req & 0x02) {
            t[1] |= 0x01;
        }
        dirty = true;
        if (!s->poff_ack_logged) {
            s->poff_ack_logged = true;
            info_report("sony-a7r2: sub-micro power-off request "
                        "acknowledged (TLV 0x0a data[1] = 0x%02x)",
                        s->poff_req);
        }
    }
    if (dirty) {
        a7r2_submicro_crc(out);
    }
}

/*
 * Single-shot CAIF on the same SIO3 bus as the two status slots. See
 * RE_FRONTEND.md for 4.01 addresses and the AlphaPrism link comparison.
 * The micro sends an 8-byte header, then one strobe for the entire payload.
 * Polls ask the CPU for its queued settings. Incoming sensor metadata is
 * zero-filled. Neither actual pixels nor a file are produced by this link.
 */
enum {
    CA_IDLE, CA_START, CA_SETTINGS, CA_FOCAL, CA_PUPIL,
    CA_WAIT_EXP, CA_BEFORE, CA_EXPOSING, CA_END, CA_WAIT_READ,
    CA_OPEN, CA_OPEN_END, CA_DATA, CA_EBC, CA_RESUME,
};

static const struct {
    uint8_t cmd;
    uint16_t size;
    bool poll;
} ca_packet[] = {
    [CA_START]    = { 0, 11 },
    [CA_SETTINGS] = { 1, 31, true },
    [CA_FOCAL]    = { 2, 75 },
    [CA_PUPIL]    = { 10, 2 },
    [CA_END]      = { 3, 2 },
    [CA_DATA]     = { 5, 1536 },
    [CA_EBC]      = { 12, 6 },
};

static void a7r2_ca_next(A7R2MachineState *s, unsigned phase, int ms)
{
    s->ca_phase = phase;
    s->ca_left = 0;
    s->ca_tries = 0;
    timer_del(s->ca_timer);
    if (ms) {
        timer_mod(s->ca_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  ms * SCALE_MS);
    }
}

static void a7r2_ca_pin(void *opaque, int pin, int level)
{
    A7R2MachineState *s = opaque;

    /* 4.01 reads S2REQ back via P7 input (0x436f86a8, 0x436f7cb0).
     * It drives the latch with DIR clear. Reflect the board line locally
     * without changing the direction model of unrelated GPIOs. */
    if (pin == 16) {
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 7 * 32 + pin), level);
    }
    if (!level) {
        return;
    }
    switch (pin) {
    case 16: /* S2REQ */
        if (s->ca_phase == CA_IDLE || s->ca_phase == CA_RESUME) {
            a7r2_ca_next(s, CA_START, 20);
        }
        break;
    case 15: /* EXP_READY */
        if (s->ca_phase == CA_WAIT_EXP) {
            a7r2_ca_next(s, CA_BEFORE, 10);
        }
        break;
    case 13: /* READ_START */
        if (s->ca_phase == CA_WAIT_READ) {
            a7r2_ca_next(s, CA_OPEN, 5);
        }
        break;
    }
}

static void a7r2_ca_tick(void *opaque)
{
    A7R2MachineState *s = opaque;
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);

    switch (s->ca_phase) {
    case CA_BEFORE:
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 16), 1);
        a7r2_ca_next(s, CA_EXPOSING, 10);
        return;
    case CA_EXPOSING:
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 16), 0);
        a7r2_ca_next(s, CA_END, 50);
        return;
    case CA_OPEN:
        /* READ_START registers a new falling-edge callback on P0.16
         * (43889c0e -> 436f70e8), consumed by 43889eca. */
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 16), 1);
        a7r2_ca_next(s, CA_OPEN_END, 10);
        return;
    case CA_OPEN_END:
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 16), 0);
        a7r2_ca_next(s, CA_DATA, 5);
        return;
    case CA_IDLE:
    case CA_WAIT_EXP:
    case CA_WAIT_READ:
    case CA_RESUME:
        return;
    }
    /* A status slot A already in flight needs a low-request slot B
     * strobe before the link can accept a command header. */
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 3 * 32 + 17),
                 s->ca_left || !(s->ca_tries++ & 1));
    s->submicro_step = 1;
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 12), 1);
    timer_mod(s->submicro_t, now + 200 * SCALE_US);
    timer_mod(s->ca_timer, now + 500 * SCALE_MS);
}

static bool a7r2_ca_xfer(A7R2MachineState *s, uint8_t *buf, int len)
{
    unsigned p = s->ca_phase;

    if (p == CA_RESUME && len == 128 && buf[0] == 0x21) {
        a7r2_ca_next(s, CA_IDLE, 0);
        return false;
    }
    if (p >= ARRAY_SIZE(ca_packet) || !ca_packet[p].size) {
        return false;
    }
    if (!s->ca_left) {
        if (len != 8) {
            return false;
        }
        memset(buf, 0, 8);
        buf[1] = 3;
        buf[2] = ca_packet[p].cmd;
        buf[3] = ca_packet[p].poll ? 2 : 0;
        s->ca_left = ca_packet[p].size;
        stw_le_p(buf + 4, s->ca_left);
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 3 * 32 + 17), 1);
        timer_mod(s->ca_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  2 * SCALE_MS);
        return true;
    }
    timer_del(s->ca_timer);
    if (!ca_packet[p].poll) {
        memset(buf, 0, len);
    }
    if (len < s->ca_left) {
        s->ca_left -= len;
        return true;
    }
    if (p == CA_EBC) {
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 3 * 32 + 17), 0);
    }
    /* The next phase depends on the CPU's handshake lines after the
     * settings exchange and at the end of exposure. */
    switch (p) {
    case CA_PUPIL:
        /* In the no-lens path 0x438899a2 skips DefocusValueNotify.
         * A poll for (3,11) would wait forever for an unqueued message. */
        a7r2_ca_next(s, CA_WAIT_EXP, 0);
        break;
    case CA_END:
        a7r2_ca_next(s, CA_WAIT_READ, 0);
        break;
    case CA_EBC:
        a7r2_ca_next(s, CA_RESUME, 0);
        break;
    default:
        a7r2_ca_next(s, p + 1, p == CA_DATA ? 80 : 30);
        break;
    }
    return true;
}

static void a7r2_submicro_xfer(void *opaque, int ch, uint8_t *buf, int len)
{
    A7R2MachineState *s = opaque;
    uint8_t out[256];

    if (ch == 3 && s->ca_phase != CA_IDLE && a7r2_ca_xfer(s, buf, len)) {
        return;
    }
    if (len < 128 || !s->submicro_frames) {
        memset(buf, 0, len);            /* 8-byte header phase: nothing */
        return;
    }
    /* buf holds the CPU's TX packet(s) until it is overwritten below */
    if (buf[0] == 0x31) {
        a7r2_submicro_slot_b(s, buf, out);
    } else {
        a7r2_rtc_tx(s, buf);
        a7r2_submicro_slot_a(s, buf, out);
    }
    if (len > 128) {
        /* 256-byte exchange: slot A followed by slot B */
        a7r2_submicro_slot_b(s, buf + 128, out + 128);
    }
    memcpy(buf, out, MIN(len, 256));
}

static void a7r2_submicro_tick(void *opaque)
{
    A7R2MachineState *s = opaque;
    if (!s->gpio) {
        return;
    }
    /* p0.12 must be LOW when the engine tick samples it, otherwise the CPU
     * skips its slot-A exchange ("FrtComSkip"): give a 1 ms strobe every
     * 50 ms (each edge is a link event 0; the trailing one is ignored in
     * the states it lands in). */
    if (s->ca_phase != CA_IDLE) {
        s->submicro_step = 0;
        qemu_set_irq(qdev_get_gpio_in(s->gpio, 12), 0);
        timer_mod(s->submicro_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  49 * SCALE_MS);
        return;
    }
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 3 * 32 + 17), 0); /* request low */
    s->submicro_step ^= 1;
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 12), s->submicro_step);
    timer_mod(s->submicro_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (s->submicro_step ? SCALE_MS : 49 * SCALE_MS));
}

/*
 * Camera buttons from the host keyboard (QEMU window or HMP "sendkey").
 * Wiring from input.ko's key table (Backup 0x1120000, docs/RE_INPUT_I2C_POWER.md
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
 * Delete/Backspace = delete, R = MOVIE, T/W = zoom tele/wide (slow; with
 * Shift held = fast), S = shutter half press, Shift+S or S+Space = full.
 * Band mid-points are used.
 */
static void a7r2_adc_key(A7R2MachineState *s, int ch, int qcode, bool down,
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
        cxd90014_adc_set(s->adc[1], ch, 1023);
    }
}

/*
 * Shutter: S1 (half) = p0.1 + p0.11, S2 (full) = p1.5 + p0.13, active low
 * (see hw/gpio/cxd90014_gpio.c reset).  Each switch drives both of its
 * interrupt lines [? two lines per switch inferred from av-cam's IRQ set].
 */
static void a7r2_shutter(A7R2MachineState *s, bool s1, bool s2)
{
    if (!s->gpio) {
        return;
    }
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 1), !s1);
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 11), !s1);
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 1 * 32 + 5), !s2);
    qemu_set_irq(qdev_get_gpio_in(s->gpio, 0 * 32 + 13), !s2);
}

static void a7r2_power_on(A7R2MachineState *s, const char *why);

/*
 * Power lever (host key O, RE_REBOOT.md B.5, B.7 step 4): each key-down
 * flips the slide switch; key-up is ignored.  While on, ON -> OFF lets the
 * firmware power off by itself (factor 7); while off, OFF -> ON powers on.
 */
static void a7r2_power_lever(A7R2MachineState *s)
{
    s->lever_on = !s->lever_on;
    a7r2_submicro_front_key(s, A7R2_LEVER_BIT, s->lever_on);
    info_report("sony-a7r2: power lever %s", s->lever_on ? "ON" : "OFF");
    if (s->powered_off && s->lever_on) {
        a7r2_power_on(s, "power lever");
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
static bool a7r2_off_key(A7R2MachineState *s, int qcode, bool down)
{
    int f = s->off_info_valid ? s->off_info[A7R2_OFF_FACTOR] : -1;

    if (!s->powered_off) {
        return false;
    }
    if (down && s->lever_on && (f == 8 || f == 9) &&
        (qcode == Q_KEY_CODE_S || qcode == Q_KEY_CODE_M ||
         qcode == Q_KEY_CODE_P)) {
        a7r2_power_on(s, qcode == Q_KEY_CODE_S ? "shutter" :
                        qcode == Q_KEY_CODE_M ? "MENU" : "PLAY");
    }
    return true;
}

static void a7r2_key_event(DeviceState *dev, QemuConsole *src,
                          InputEvent *evt)
{
    A7R2MachineState *s = A7R2_MACHINE(qdev_get_machine());
    InputKeyEvent *key = evt->u.key.data;
    int qcode = qemu_input_key_value_to_qcode(key->key);
    bool down = key->down;

    if (qcode == Q_KEY_CODE_O) {
        if (down) {
            a7r2_power_lever(s);
        }
        return;
    }
    if (qcode == Q_KEY_CODE_SHIFT || qcode == Q_KEY_CODE_SHIFT_R) {
        s->key_shift = down;
        return;
    }
    if (a7r2_off_key(s, qcode, down)) {
        return;
    }
    switch (qcode) {
    case Q_KEY_CODE_S:
        /* S = half press, Shift+S = full press (passes through S1) */
        if (down) {
            s->key_s2 = s->key_shift;
            a7r2_shutter(s, true, s->key_s2);
        } else {
            s->key_s2 = false;
            a7r2_shutter(s, false, false);
        }
        break;
    case Q_KEY_CODE_SPC:
        /* Space while S is held = full press */
        s->key_s2 = down;
        a7r2_shutter(s, true, down);
        if (!down) {
            a7r2_shutter(s, false, false);
        }
        break;
    case Q_KEY_CODE_BRACKET_RIGHT:
    case Q_KEY_CODE_BRACKET_LEFT:
        /* control wheel: ] = CW (event0 525), [ = CCW (526); Shift = x4 */
        if (down && s->jog) {
            int n = s->key_shift ? 4 : 1;
            cxd90014_jog_step(s->jog,
                              qcode == Q_KEY_CODE_BRACKET_RIGHT ? n : -n);
        }
        break;
    case Q_KEY_CODE_T:
        /* tele: ADC value 0x8001/0x8002 -> event0 610 (docs/RE_WHEEL_ZOOM_DATE.md 2.3) */
        a7r2_adc_key(s, 3, qcode, down, s->key_shift ? 301 : 400);
        break;
    case Q_KEY_CODE_W:
        /* wide: ADC value 1/2 -> event0 611 */
        a7r2_adc_key(s, 3, qcode, down, s->key_shift ? 162 : 478);
        break;
    case Q_KEY_CODE_RET:
    case Q_KEY_CODE_KP_ENTER:
        a7r2_adc_key(s, 1, qcode, down, 45);
        break;
    case Q_KEY_CODE_UP:
        a7r2_adc_key(s, 1, qcode, down, 182);
        break;
    case Q_KEY_CODE_LEFT:
        a7r2_adc_key(s, 1, qcode, down, 356);
        break;
    case Q_KEY_CODE_DOWN:
        a7r2_adc_key(s, 1, qcode, down, 520);
        break;
    case Q_KEY_CODE_RIGHT:
        a7r2_adc_key(s, 1, qcode, down, 686);
        break;
    case Q_KEY_CODE_DELETE:
    case Q_KEY_CODE_BACKSPACE:
        a7r2_adc_key(s, 0, qcode, down, 45);
        break;
    case Q_KEY_CODE_M:
        a7r2_submicro_front_key(s, 2, down);
        break;
    case Q_KEY_CODE_P:
        if (down && !s->movie_p && !s->key_shift) {
            s->movie_p = cxd90014_movie_key(s->movie_vph, 'P');
        }
        if (s->movie_p) {
            s->movie_p = down;
            break;
        }
        a7r2_submicro_front_key(s, 1, down);
        break;
    case Q_KEY_CODE_R:
        if (down && !s->movie_r) {
            s->movie_r = cxd90014_movie_key(s->movie_vph, 'R');
        }
        if (s->movie_r) {
            s->movie_r = down;
            break;
        }
        if (s->gpio) {
            qemu_set_irq(qdev_get_gpio_in(s->gpio, 10 * 32 + 10), !down);
        }
        break;
    default:
        break;
    }
}

static const QemuInputHandler a7r2_key_handler = {
    .name  = "sony-a7r2 buttons",
    .mask  = INPUT_EVENT_MASK_KEY,
    .event = a7r2_key_event,
};

/* ---- per-reset boot (a legacy reset handler; it is registered before
 * rom_reset, so it must not write into ROM blobs) ---- */

#define A7R2_LOADER_DESC     0x80027000ULL
#define A7R2_DESC_MAGIC      0x424b3541      /* "A5KB" */
/*
 * Optional descriptor extension (words 5..7): {"A5KX", kdst, idst}.
 * Stage 1 writes it when it boots an image whose load addresses are not
 * the normal ones -- the updater core on nflasha1 (/boot/loadaddr.txt
 * "0x81528000,0x80628000": a zImage entered at its load address, cramfs
 * initrd at 0x80628000).  See docs/RE_UPDATER_BOOT.md.
 */
#define A7R2_DESC_XMAGIC     0x584b3541      /* "A5KX" */
#define A7R2_STUB_ENTRY_LIT  (A7R2_STUB_ADDR + A7R2_STUB_ENTRY * 4)
#define A7R2_SMP_MBOX        0xC0005010ULL

/*
 * Reset kinds (docs/RE_REBOOT.md section 4.1, docs/RE_WARM_RESUME.md 3).
 * A SoC reset (SYSCTL +0x44, WDT, HMP system_reset) keeps the DDR contents.
 * A cold power-on by the sub-micro (power cycle, or power-on after a cold
 * off) loses them, so a7r2_boot_reset clears all of DDR and IRAM before
 * rom_reset restores the ROM blobs (zero stands in for the undefined
 * content after power loss).  A HOT power-on after a warm off keeps DDR
 * (self-refresh) and only loses IRAM.
 */
enum {
    A7R2_RESET_SOC = 0,
    A7R2_RESET_POWER,
    A7R2_RESET_HOT,      /* power-on after a warm off: DDR kept (RE_WARM_RESUME) */
};

#define A7R2_IRAM_BASE       0xC0000000ULL
#define A7R2_IRAM_SIZE       (16 * MiB)
#define A7R2_GPIO_BASE       0xF2910000ULL
#define A7R2_POFF_PIN        10      /* p0.10, cfg.poff=0,10 */
#define A7R2_POFF_DELAY_MS   100     /* hypothesis: lets the wfi loop settle */

static void a7r2_dump_sa_tx(const char *what, const uint8_t *f)
{
    for (int o = 0; o < 64; o += 16) {
        info_report("sony-a7r2: slot-A TX %s +0x%02x: %02x %02x %02x %02x "
                    "%02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x "
                    "%02x", what, o, f[o], f[o + 1], f[o + 2], f[o + 3],
                    f[o + 4], f[o + 5], f[o + 6], f[o + 7], f[o + 8],
                    f[o + 9], f[o + 10], f[o + 11], f[o + 12], f[o + 13],
                    f[o + 14], f[o + 15]);
    }
}

/*
 * What the sub-micro does on the p0.10 drop (docs/RE_REBOOT.md B.4): with
 * poff=auto (default) it follows the latched off data, +0x15 == 0x20 = power
 * cycle (SWITCH_MODE factor 13, UI reset factor 20), anything else = stay
 * off (idle power save factor 8, power lever factor 7, battery, heat, ...);
 * no off data latched = stay off [? micro default, never observed].
 * poff=restart / poff=off force one of the two.
 */
enum {
    A7R2_POFF_AUTO = 0,
    A7R2_POFF_RESTART,
    A7R2_POFF_OFF,
};

static int a7r2_off_factor(A7R2MachineState *s)
{
    return s->off_info_valid ? s->off_info[A7R2_OFF_FACTOR] : -1;
}

static void a7r2_poff_cycle(void *opaque)
{
    A7R2MachineState *s = opaque;

    info_report("sony-a7r2: sub-micro power cycle (factor %d)",
                a7r2_off_factor(s));
    s->reset_kind = A7R2_RESET_POWER;
    qemu_system_reset_request(SHUTDOWN_CAUSE_GUEST_RESET);
}

/*
 * Camera off = suspended VM: the vCPUs stop, QEMU keeps running, and the
 * input layer still delivers key events (ui/input.c accepts RUNNING and
 * SUSPENDED), so the micro model below can watch its wake sources.  A
 * wakeup (power lever, APO wake key, HMP system_wakeup) runs
 * a7r2_power_wakeup, which powers the SoC up: after a warm off (type 27,
 * sus_error 0) with warm-resume=on a HOT resume from the kept DDR image
 * (docs/RE_WARM_RESUME.md 3.1, 3.2), otherwise like the power cycle: DDR and
 * IRAM cleared, cold boot.
 */
static void a7r2_power_off(A7R2MachineState *s)
{
    const uint8_t *o = s->off_info;

    if (s->off_info_valid) {
        info_report("sony-a7r2: sub-micro power off (factor %d, %s, wake "
                    "%02x %02x %02x)", o[A7R2_OFF_FACTOR],
                    (o[A7R2_OFF_WARM] & 1) ? "warm" : "cold", o[A7R2_OFF_WAKE],
                    o[A7R2_OFF_WAKE + 1], o[A7R2_OFF_WAKE + 2]);
    } else {
        info_report("sony-a7r2: sub-micro power off (factor -1, no off "
                    "data)");
    }
    /*
     * Warm off (+0x1B bit 0) with pm.sus_error == 0: the micro keeps DDR
     * powered (the IRAM code left it in self-refresh) and the bootloader
     * will resume from it (docs/RE_WARM_RESUME.md 1.3, 3.1).  sus_error is
     * the bootloader's check; it is read here and again at power-on.
     */
    s->dram_retained = false;
    if (s->warm_resume && s->off_info_valid && (o[A7R2_OFF_WARM] & 1)) {
        uint32_t sus_error = ldl_le_phys(&address_space_memory,
                                         A7R2_HANDOFF_SUS_ERR);
        s->dram_retained = sus_error == 0;
        info_report("sony-a7r2: warm off, sus_error %u: DDR %s", sus_error,
                    s->dram_retained ? "kept (self-refresh)" : "dropped");
    }
    s->powered_off = true;
    qemu_system_suspend_request();
}

static void a7r2_power_on(A7R2MachineState *s, const char *why)
{
    if (!s->powered_off) {
        return;
    }
    info_report("sony-a7r2: sub-micro power on (%s)", why);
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
static void a7r2_power_suspended(Notifier *n, void *data)
{
    A7R2MachineState *s = container_of(n, A7R2MachineState, suspend);

    if (s->powered_off) {
        qemu_clock_enable(QEMU_CLOCK_VIRTUAL, true);
    }
}

static bool a7r2_ddr_range(uint32_t pa, uint32_t len);

/*
 * The hand-off page is the preload= ROM blob, and rom_reset runs after
 * a7r2_boot_reset, so a reset would put the factory page back over the live
 * one (resume vector, sus_error, RTC word).  For a HOT power-on the live page
 * goes into the blob; the factory copy is put back before any other reset
 * (docs/RE_WARM_RESUME.md 3.2 step 3).
 */
static void a7r2_handoff_keep_live(A7R2MachineState *s)
{
    uint8_t *blob = rom_ptr(A7R2_HANDOFF_PAGE, A7R2_HANDOFF_SIZE);

    if (!blob) {
        return;                 /* no preloaded page: nothing overwrites it */
    }
    if (!s->handoff_pristine) {
        s->handoff_pristine = g_memdup2(blob, A7R2_HANDOFF_SIZE);
    }
    address_space_read(&address_space_memory, A7R2_HANDOFF_PAGE,
                       MEMTXATTRS_UNSPECIFIED, blob, A7R2_HANDOFF_SIZE);
    s->handoff_live = true;
}

static void a7r2_handoff_restore(A7R2MachineState *s)
{
    uint8_t *blob = rom_ptr(A7R2_HANDOFF_PAGE, A7R2_HANDOFF_SIZE);

    if (s->handoff_live && blob && s->handoff_pristine) {
        memcpy(blob, s->handoff_pristine, A7R2_HANDOFF_SIZE);
    }
    s->handoff_live = false;
}

/*
 * Bootloader stand-in for the HOT decision [? the bootloader is not in the
 * update package; RE_WARM_RESUME.md 2.1, 2.2]: resume only with sus_error 0
 * and a resume vector inside DDR, else boot cold.
 */
static bool a7r2_hot_resume_ok(A7R2MachineState *s)
{
    uint32_t entry = ldl_le_phys(&address_space_memory, A7R2_HANDOFF_RESUME);
    uint32_t sus_error = ldl_le_phys(&address_space_memory,
                                     A7R2_HANDOFF_SUS_ERR);

    if (sus_error || !a7r2_ddr_range(entry, 4) || (entry & 3)) {
        info_report("sony-a7r2: HOT resume refused (resume vector 0x%08x, "
                    "sus_error %u), cold boot", entry, sus_error);
        return false;
    }
    s->hot_entry = entry;
    return true;
}

static void a7r2_power_wakeup(Notifier *n, void *data)
{
    A7R2MachineState *s = container_of(n, A7R2MachineState, wakeup);

    if (!s->powered_off) {
        return;
    }
    s->powered_off = false;
    if (s->dram_retained && a7r2_hot_resume_ok(s)) {
        a7r2_handoff_keep_live(s);
        s->reset_kind = A7R2_RESET_HOT;
    } else {
        s->reset_kind = A7R2_RESET_POWER;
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
static void a7r2_poff_line(void *opaque, int n, int level)
{
    A7R2MachineState *s = opaque;
    bool fall = s->poff_level && !level;
    bool restart;

    s->poff_level = level;
    if (!fall) {
        return;
    }
    /* r15 is only exact to the translation block: enough to tell IRAM */
    uint32_t pc = current_cpu ? ARM_CPU(current_cpu)->env.regs[15] : 0;
    info_report("sony-a7r2: power-off line p0.10 low (pc ~0x%08x, "
                "off request 0x%02x)", pc, s->poff_req);
    if (s->sa_tx_boot_valid) {
        a7r2_dump_sa_tx("at boot", s->sa_tx_boot);
    }
    if (s->sa_tx_valid) {
        a7r2_dump_sa_tx("at off", s->sa_tx_last);
    }
    switch (s->poff_mode) {
    case A7R2_POFF_RESTART:
        restart = true;
        break;
    case A7R2_POFF_OFF:
        restart = false;
        break;
    default:
        restart = s->off_info_valid &&
                  s->off_info[A7R2_OFF_NEXT] == A7R2_OFF_NEXT_RESTART;
        break;
    }
    info_report("sony-a7r2: sub-micro off decision: %s (poff=%s, off data "
                "%s, next 0x%02x, sus_error %u)",
                restart ? "power cycle" : "stay off",
                s->poff_mode == A7R2_POFF_RESTART ? "restart" :
                s->poff_mode == A7R2_POFF_OFF ? "off" : "auto",
                s->off_info_valid ? "latched" : "none",
                s->off_info_valid ? s->off_info[A7R2_OFF_NEXT] : 0,
                ldl_le_phys(&address_space_memory, A7R2_HANDOFF_SUS_ERR));
    if (restart) {
        timer_mod(s->poff_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  A7R2_POFF_DELAY_MS * SCALE_MS);
    } else {
        a7r2_power_off(s);
    }
}

/*
 * Bootloader stand-in: p0.10 is left driven high ("power hold") at power-on
 * [hypothesis: Linux never configures p0.10 (p0 dir = 0x40, out = 0x01 at
 * the shooting screen) yet the sleep code drives it low to power off, so it
 * must have been driven high before the kernel].  Runs after the device
 * reset cleared the GPIO latch.
 */
static void a7r2_poff_hold(A7R2MachineState *s)
{
    uint32_t bit = cpu_to_le32(1u << A7R2_POFF_PIN);

    s->poff_level = 0;
    if (!s->gpio) {
        return;
    }
    address_space_write(&address_space_memory, A7R2_GPIO_BASE + 0x44,
                        MEMTXATTRS_UNSPECIFIED, &bit, 4);   /* out set */
    address_space_write(&address_space_memory, A7R2_GPIO_BASE + 0x04,
                        MEMTXATTRS_UNSPECIFIED, &bit, 4);   /* dir set */
}

/* sub-micro power-off / memory-read state (micro side, RE_REBOOT.md A.5) */
static void a7r2_submicro_poff_reset(A7R2MachineState *s)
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

static bool a7r2_ddr_range(uint32_t pa, uint32_t len)
{
    return pa >= A7R2_DDR_BASE && len <= A7R2_DDR_SIZE &&
           pa - A7R2_DDR_BASE <= A7R2_DDR_SIZE - len;
}

/*
 * Bootloader load table preload (docs/RE_RAW_DEVELOP.md §3.2,
 * RE_COLD_BOOT_MODE.md §3, §5.4).  Stage 1 copies the load-table rows of
 * Backup prop 0xFA0080 that lie inside a wbimem= region (sa_dfdet.bin ->
 * 0x9EC00000) and records them at A7R2_PRELOAD_DESC {"A5KM", n, {start,
 * end} x n}.  The kernel's wbi_cmdline_parse_mem (0x4033B56C) would clear
 * every wbimem region above 0x80028000 while hand-off wbi_memclr
 * (0x800210E8) == 1, wiping the preloaded file; so for this boot the board
 * presents wbi_memclr = 0 and clears the other wbimem regions itself (their
 * content must not depend on what stage-1 Linux left in DDR).
 * hypothesis: what the real bootloader presents on a cold boot (no code).
 */
#define A7R2_PRELOAD_DESC    0x80027040ULL
#define A7R2_PRELOAD_MAGIC   0x4d4b3541      /* "A5KM" */
#define A7R2_PRELOAD_MAX     8
#define A7R2_HANDOFF_MEMCLR  0x800210E8ULL

static void a7r2_wbimem_preload(A7R2MachineState *s)
{
    AddressSpace *as = &address_space_memory;
    uint32_t d[2 + 2 * A7R2_PRELOAD_MAX], zero = 0;
    const char *p = s->cmdline;
    uint8_t *blob;
    uint32_t n;

    address_space_read(as, A7R2_PRELOAD_DESC, MEMTXATTRS_UNSPECIFIED, d,
                       sizeof(d));
    for (int i = 0; i < ARRAY_SIZE(d); i++) {
        d[i] = le32_to_cpu(d[i]);
    }
    n = d[1];
    if (d[0] != A7R2_PRELOAD_MAGIC || !n || n > A7R2_PRELOAD_MAX) {
        return;
    }
    address_space_write(as, A7R2_PRELOAD_DESC, MEMTXATTRS_UNSPECIFIED, &zero,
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
        if (addr <= 0x80028000 || !a7r2_ddr_range(addr, size)) {
            continue;               /* the kernel skips these as well */
        }
        for (uint32_t i = 0; i < n; i++) {
            if (d[2 + 2 * i] <= addr + size - 1 && addr <= d[3 + 2 * i]) {
                keep = true;
            }
        }
        if (keep) {
            info_report("sony-a7r2: wbimem 0x%" PRIx64 "@0x%" PRIx64
                        " preloaded by stage 1, kept", size, addr);
        } else {
            address_space_set(as, addr, 0, size, MEMTXATTRS_UNSPECIFIED);
        }
    }
    /* the hand-off page is a ROM blob (rom_reset runs after this handler):
     * patch the blob, a7r2_handoff_restore puts the factory page back on
     * the next reset */
    blob = rom_ptr(A7R2_HANDOFF_PAGE, A7R2_HANDOFF_SIZE);
    if (blob) {
        if (!s->handoff_pristine) {
            s->handoff_pristine = g_memdup2(blob, A7R2_HANDOFF_SIZE);
        }
        stl_le_p(blob + (A7R2_HANDOFF_MEMCLR - A7R2_HANDOFF_PAGE), 0);
        s->handoff_live = true;
    } else {
        address_space_write(as, A7R2_HANDOFF_MEMCLR, MEMTXATTRS_UNSPECIFIED,
                            &zero, 4);
    }
    info_report("sony-a7r2: stage 2 — wbi_memclr = 0, other wbimem "
                "regions cleared by the board");
}

/*
 * SS (WBI snapshot) boot (docs/RE_WARM_RESUME.md 2.3, docs/RE/boot/0002):
 * the real camera, on a cold power-on with a valid WBI (DDR lost), does not
 * full-cold-boot vmlinux+initrd (boot mode 1).  The bootloader loads the
 * factory RAM snapshot (nflasha5, 1073 sections, lz77) into DDR and jumps to
 * the header resume vector 0x800523BC (boot mode 11 SS); the already-booted
 * kernel resumes in place in ~1 s.  Here the snapshot is supplied, already
 * decompressed, as a device-private directory (ram.bin + map.tsv rows
 * "offset pa va len", from tools/wbi.py); the bootloader's lz77 decompressor
 * is not reimplemented.  The snapshot BYTES are never committed; the path is
 * a runtime -M wbi-snapshot=DIR option.
 */
static void a7r2_ssboot_load(A7R2MachineState *s)
{
    AddressSpace *as = &address_space_memory;
    g_autofree char *mp = g_build_filename(s->wbi_snapshot, "map.tsv", NULL);
    g_autofree char *rp = g_build_filename(s->wbi_snapshot, "ram.bin", NULL);
    g_autoptr(GError) err = NULL;
    g_autoptr(GMappedFile) ram = g_mapped_file_new(rp, FALSE, &err);
    g_autofree char *mapdata = NULL;
    const uint8_t *rbuf;
    gsize rlen, maplen;
    char *save = NULL, *line;
    uint32_t nsec = 0, nskip = 0;
    uint64_t total = 0;

    if (!ram) {
        error_report("sony-a7r2: wbi-snapshot: %s", err->message);
        exit(1);
    }
    rbuf = (const uint8_t *)g_mapped_file_get_contents(ram);
    rlen = g_mapped_file_get_length(ram);
    if (!g_file_get_contents(mp, &mapdata, &maplen, &err)) {
        error_report("sony-a7r2: wbi-snapshot: %s", err->message);
        exit(1);
    }
    for (line = strtok_r(mapdata, "\n", &save); line;
         line = strtok_r(NULL, "\n", &save)) {
        uint64_t off, pa, va, len;

        if (sscanf(line, "%" SCNx64 " %" SCNx64 " %" SCNx64 " %" SCNx64,
                   &off, &pa, &va, &len) != 4) {
            continue;
        }
        if (off + len > rlen) {
            error_report("sony-a7r2: wbi-snapshot: section 0x%" PRIx64
                         "@0x%" PRIx64 " past end of ram.bin (%zu B)",
                         len, off, (size_t)rlen);
            exit(1);
        }
        if (!a7r2_ddr_range(pa, len)) {
            nskip++;                /* section outside DDR: skip */
            continue;
        }
        address_space_write(as, pa, MEMTXATTRS_UNSPECIFIED, rbuf + off, len);
        nsec++;
        total += len;
    }
    info_report("sony-a7r2: WBI snapshot restored: %u sections, %" PRIu64
                " B to DDR (%u skipped) from %s", nsec, total, nskip,
                s->wbi_snapshot);

    /*
     * The WBI snapshot deliberately omits the MUMIN FTL hand-off at
     * 0x80000000..0x80021000 (memrsv 0x28000@0x80000000).  On the real camera
     * the bootloader does the NAND duties and leaves this region; on a cold
     * boot the emulator's stage-1 nand.ko (boot_mode=1) rebuilds it from the
     * NAND (docs/RE_REBOOT.md, header magic "iMuM").  SS skips stage 1, so
     * without it mumindrv_resume fails ("mumin_register_devctrl_info ...
     * stat 0") and the UDIF resume chain aborts before liro/display.
     *
     * The region is NAND-content-dependent (block translation tables), not a
     * small static structure, so it is not reproduced in C (that would mean
     * reimplementing the MUMIN FTL).  Like ram.bin/map.tsv it is supplied as a
     * device-private runtime artifact next to the snapshot
     * ("nand_lowmem.bin", bytes never committed), captured once from a cold
     * boot (pmemsave 0x80000000 0x21000); A7R2_SS_LOWMEM overrides the path.
     * Loaded last so the snapshot's own 0x80021000 hand-off page is intact.
     * This is the board standing in for the bootloader's NAND hand-off on SS.
     */
    const char *env = getenv("A7R2_SS_LOWMEM");
    g_autofree char *dflt = g_build_filename(s->wbi_snapshot, "nand_lowmem.bin",
                                             NULL);
    const char *low = (env && *env) ? env : dflt;
    g_autofree char *ldata = NULL;
    gsize llen;
    g_autoptr(GError) lerr = NULL;

    if (g_file_get_contents(low, &ldata, &llen, &lerr)) {
        if (llen > 0x21000) {
            llen = 0x21000;         /* do not cross into the snapshot page */
        }
        address_space_write(as, A7R2_DDR_BASE, MEMTXATTRS_UNSPECIFIED, ldata,
                            llen);
        info_report("sony-a7r2: SS NAND/MUMIN hand-off: %zu B to 0x80000000 "
                    "from %s", (size_t)llen, low);
    } else if (env && *env) {
        error_report("sony-a7r2: A7R2_SS_LOWMEM: %s", lerr->message);
        exit(1);
    } else {
        warn_report("sony-a7r2: SS NAND/MUMIN hand-off missing (%s): "
                    "mumindrv will not resume and the UI will not come up; "
                    "capture it once with 'pmemsave 0x80000000 0x21000 ...' "
                    "from a cold boot (docs/RE_WARM_RESUME.md)", low);
    }
}

static void a7r2_boot_reset(void *opaque)
{
    A7R2MachineState *s = opaque;
    AddressSpace *as = &address_space_memory;
    uint32_t d[8];
    bool ext;

    bool hot = s->reset_kind == A7R2_RESET_HOT;
    /* SS WBI-snapshot boot replaces the full cold boot whenever a snapshot is
     * supplied and this is not a HOT (DDR-kept) resume (docs/RE_WARM_RESUME
     * 2.3): initial power-on, a cold power cycle, or a SoC reset/reboot. */
    bool ss = s->wbi_snapshot && s->wbi_snapshot[0] && !hot;

    s->sio4_seq = 0;
    s->sio4_sum = 0;
    if (s->ca_timer) {
        a7r2_ca_next(s, CA_IDLE, 0);
    }
    if (hot) {
        /*
         * HOT power-on (docs/RE_WARM_RESUME.md 3.2): DDR stayed in
         * self-refresh, only the SoC lost power.  IRAM is gone (rom_reset
         * then restores the bootloader's IRAM/SRAM data as on every
         * power-on); kernel, initrd, kemco and the loader descriptor are
         * not touched (the live kernel owns that memory).
         */
        address_space_set(as, A7R2_IRAM_BASE, 0, A7R2_IRAM_SIZE,
                          MEMTXATTRS_UNSPECIFIED);
        info_report("sony-a7r2: power-on, HOT resume (DDR kept) -> "
                    "0x%08x", s->hot_entry);
        s->off_info_valid = false;          /* micro: off data consumed */
    } else {
        a7r2_handoff_restore(s);             /* factory page for this boot */
    }
    if (ss) {
        /*
         * Cold power-on with a valid WBI (docs/RE_WARM_RESUME.md 2.3): DDR
         * and IRAM were lost, so clear both as for a power cycle, then the
         * bootloader restores the factory snapshot into DDR.  The hand-off
         * page (0x80021000) is a ROM blob restored by rom_reset after this
         * handler (factory +0x54 = resume vector, matching the snapshot), so
         * loading the snapshot over it is harmless.  Enter at the header SS
         * resume vector; the saved CPU context (sleep_save_sp, page tables)
         * comes from the snapshot, exactly like a HOT resume.
         */
        address_space_set(as, A7R2_DDR_BASE, 0, A7R2_DDR_SIZE,
                          MEMTXATTRS_UNSPECIFIED);
        address_space_set(as, A7R2_IRAM_BASE, 0, A7R2_IRAM_SIZE,
                          MEMTXATTRS_UNSPECIFIED);
        a7r2_ssboot_load(s);
        info_report("sony-a7r2: power-on, SS WBI-snapshot boot -> 0x%08x",
                    A7R2_SSBOOT_RESUME);
        s->off_info_valid = false;          /* micro: off data consumed */
    } else if (s->reset_kind == A7R2_RESET_POWER) {
        /* power loss: DDR and IRAM content gone, ROM blobs come back next */
        address_space_set(as, A7R2_DDR_BASE, 0, A7R2_DDR_SIZE,
                          MEMTXATTRS_UNSPECIFIED);
        address_space_set(as, A7R2_IRAM_BASE, 0, A7R2_IRAM_SIZE,
                          MEMTXATTRS_UNSPECIFIED);
        info_report("sony-a7r2: power-on (DDR and IRAM cleared)");
        s->off_info_valid = false;          /* micro: off data consumed */
    }
    s->reset_kind = A7R2_RESET_SOC;
    a7r2_poff_hold(s);
    a7r2_submicro_poff_reset(s);

    address_space_read(as, A7R2_LOADER_DESC, MEMTXATTRS_UNSPECIFIED, d,
                       sizeof(d));
    for (int i = 0; i < 8; i++) {
        d[i] = le32_to_cpu(d[i]);
    }
    /*
     * A reset sends the secondaries back to the boot-ROM wait loop
     * (a7r2_write_smp_stub); the release mailbox written by the previous
     * kernel's cxd90014_smp_init must not survive it, or they jump into
     * that kernel's (now stale) secondary entry before the new kernel
     * releases them.  On power-on the IRAM is zero, which is the state
     * reproduced here [hypothesis: the real boot ROM/bootloader clears
     * it; the normal boot only worked because stage 2 reloads the same
     * kernel at the same address].
     */
    uint32_t mbox[3] = { 0 };
    address_space_write(as, A7R2_SMP_MBOX, MEMTXATTRS_UNSPECIFIED, mbox,
                        sizeof(mbox));

    uint32_t entry = cpu_to_le32(hot ? s->hot_entry :
                                 ss ? A7R2_SSBOOT_RESUME : A7R2_KERNEL_ADDR);
    address_space_write(as, A7R2_STUB_ENTRY_LIT, MEMTXATTRS_UNSPECIFIED,
                        &entry, 4);
    if (hot || ss) {
        /*
         * HOT and SS both enter a kernel resume vector with the MMU off; the
         * stub still programs the GIC (ITARGETSR, ICFGR); r0..r2 are not used.
         * cxd90014_cpu_resume calls pl310_init and cxd90014_smp_init before
         * it restores the saved sp, so it runs on the bootloader's stack:
         * without one (sp = 0 after the CPU reset) the first push faults
         * (DFAR 0xffffffe4).  hypothesis: IRAM top of the sleep-code area,
         * 0xC0020000 (the sp the IRAM sleep code itself ran on at the off,
         * RE_WARM_RESUME.md 1.2); the a7r2_cpu_reset handlers ran before
         * this one, so the value sticks.  For SS the snapshot's own
         * sleep_save_sp (in DDR) is used once cxd90014_cpu_resume restores it.
         */
        s->cpu[0]->env.regs[13] = A7R2_HOT_SP;
        goto out;
    }

    ext = d[0] == A7R2_DESC_MAGIC && d[5] == A7R2_DESC_XMAGIC &&
          a7r2_ddr_range(d[6], d[2]) && a7r2_ddr_range(d[7], d[4]) &&
          (d[6] >= d[7] + d[4] || d[7] >= d[6] + d[2]);
    if (d[0] == A7R2_DESC_MAGIC && d[2] &&
        (ext || (d[2] <= A7R2_INITRD_ADDR - A7R2_KERNEL_ADDR &&
                 d[4] <= 8 * MiB))) {
        /* stage 2: kernel + initrd read from NAND by stage 1 */
        uint32_t kdst = ext ? d[6] : A7R2_KERNEL_ADDR;
        uint32_t idst = ext ? d[7] : A7R2_INITRD_ADDR;
        g_autofree uint8_t *k = g_malloc(d[2]);
        g_autofree uint8_t *r = g_malloc(MAX(d[4], 1));
        address_space_read(as, d[1], MEMTXATTRS_UNSPECIFIED, k, d[2]);
        address_space_read(as, d[3], MEMTXATTRS_UNSPECIFIED, r, d[4]);
        address_space_write(as, kdst, MEMTXATTRS_UNSPECIFIED, k, d[2]);
        address_space_write(as, idst, MEMTXATTRS_UNSPECIFIED, r, d[4]);
        uint32_t zero[6] = { 0 };
        address_space_write(as, A7R2_LOADER_DESC, MEMTXATTRS_UNSPECIFIED,
                            zero, sizeof(zero));
        if (ext) {
            /* enter the image at its load address (boot stub literal) */
            entry = cpu_to_le32(kdst);
            address_space_write(as, A7R2_STUB_ENTRY_LIT,
                                MEMTXATTRS_UNSPECIFIED, &entry, 4);
            info_report("sony-a7r2: stage 2 — kernel %u B @0x%08x, "
                        "initrd %u B @0x%08x from NAND", d[2], kdst, d[4],
                        idst);
            /* this kernel carries its own built-in command line and has
             * no kemco parser: no kemco block */
            goto out;
        }
        info_report("sony-a7r2: stage 2 — kernel %u B, initrd %u B from NAND",
                    d[2], d[4]);
        a7r2_wbimem_preload(s);
    } else {
        address_space_write(as, A7R2_KERNEL_ADDR, MEMTXATTRS_UNSPECIFIED,
                            s->kernel, s->kernel_len);
        if (s->initrd_len) {
            address_space_write(as, A7R2_INITRD_ADDR, MEMTXATTRS_UNSPECIFIED,
                                s->initrd, s->initrd_len);
            /*
             * The cmdline declares an 8 MiB initrd window and the kernel
             * unpacks all of it; after a warm reset the rest still held
             * the previous kernel's data ("junk in compressed archive",
             * then a panic in mount_block_root).  The real bootloader's
             * ext2 initrd ignores trailing bytes; ours is a cpio, so clear
             * the remainder of the window (docs/RE_REBOOT.md).
             */
            if (s->initrd_len < 8 * MiB) {
                address_space_set(as, A7R2_INITRD_ADDR + s->initrd_len, 0,
                                  8 * MiB - s->initrd_len,
                                  MEMTXATTRS_UNSPECIFIED);
            }
        }
        if (s->loader) {
            info_report("sony-a7r2: stage 1 (loader)");
        }
    }
    a7r2_write_kemco(s->cmdline);
out:
    s->lens_pwr_req = false;
    s->rtc_ack = 0;
    if (s->submicro_t && s->submicro) {
        s->submicro_step = 0;
        timer_mod(s->submicro_t, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                  8 * NANOSECONDS_PER_SECOND);
    }
}

static void a7r2_init_done(Notifier *n, void *data)
{
    A7R2MachineState *s = container_of(n, A7R2MachineState, init_done);
    qemu_register_reset(a7r2_boot_reset, s);   /* before rom_reset */
}

/* ---- machine ---- */

/*
 * Kernel console selection (docs/RE_GUEST_SHELL.md sections 2, 4, 6.1).
 * Only the console=ttynull token of the stock cmdline is replaced:
 * - ttynull: stock, the cmdline stays exactly a7r2_default_cmdline.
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
static const char *a7r2_console_token(A7R2MachineState *s)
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
        error_report("sony-a7r2: shell-socket needs console=ttyAM1 "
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
         * (docs/RE_UART_RESUME.md).  Debug console only.
         */
        return "console=ttyAM1 amba2.console=1 loglevel=4";
    }
    warn_report("sony-a7r2: console=ttyAM0 conflicts with av-cam's "
                "monitor on UART0; the stock UI will not start "
                "(docs/RE_GUEST_SHELL.md section 2)");
    return "console=ttyAM0 amba2.console=1";
}

/*
 * Wi-Fi (docs/RE_WIFI.md section 7.1): mmc1 = F_SDH30 #1 (SDHCI v3,
 * vendor window 0x100+ in the io-f0 register file like mmc0) at 0xF0301000,
 * GIC 221 (RE_STORAGE_USB section 3; mmcioWrapper channel = Backup
 * 0x013E000C & 0xF = 1), with the soldered AR6003 SDIO module on its bus.
 * Module power: p1.4 = CHIP_PWD_L, p6.2/p6.3 = supplies [?]
 * (libWlanResource setPortToStartWlan_Stamina, RE_WIFI section 1.3).
 */
static void a7r2_wifi_init(A7R2MachineState *s, qemu_irq *pic)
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

/*
 * F_SDH30 voltage switch, mmc_drv.ko (ILCE-7RM2 4.01).
 * mmc_mmcp_detect_uhs waits for events 0x2000 and 0x4000. The shared
 * IRQ handler translates extension status bits 0 and 1 into those events.
 * Forward the standard control words to SDHCI, observing only the two
 * transitions during a switch. Ordinary SDCLK changes must not retrigger it.
 */
typedef struct A7R2SDWait {
    SDHCIState *host;
    MemoryRegion control, ext;
    QEMUTimer *timer;
    qemu_irq out;
    uint32_t enable, status;
    bool standard_irq;
    bool wait_clock;
} A7R2SDWait;

static void a7r2_sd_update(A7R2SDWait *w)
{
    qemu_set_irq(w->out, w->standard_irq || (w->status & w->enable));
}

static void a7r2_sd_standard_irq(void *opaque, int n, int level)
{
    A7R2SDWait *w = opaque;

    w->standard_irq = level;
    a7r2_sd_update(w);
}

static void a7r2_sd_elapsed(void *opaque)
{
    A7R2SDWait *w = opaque;

    w->status |= w->wait_clock ? BIT(0) : BIT(1);
    a7r2_sd_update(w);
}

static void a7r2_sd_reset(void *opaque)
{
    A7R2SDWait *w = opaque;

    timer_del(w->timer);
    w->wait_clock = false;
    w->status = w->enable = 0;
    a7r2_sd_update(w);
}

static uint64_t a7r2_sd_control_read(void *opaque, hwaddr off, unsigned size)
{
    SDHCIState *h = ((A7R2SDWait *)opaque)->host;

    return h->io_ops->read(h, 0x2c + off, size);
}

static void a7r2_sd_control_write(void *opaque, hwaddr off,
                                  uint64_t val, unsigned size)
{
    A7R2SDWait *w = opaque;
    SDHCIState *h = w->host;
    bool v18 = h->hostctl2 & BIT(3);
    bool clk = h->clkcon & BIT(2);

    h->io_ops->write(h, 0x2c + off, val, size);
    if (off + size == 4 && (val & BIT((size - 1) * 8))) {
        /* Software Reset All at +0x2f. */
        a7r2_sd_reset(w);
    } else if (v18 && !(h->hostctl2 & BIT(3))) {
        timer_del(w->timer);
        w->wait_clock = false;
        w->status = 0;
        a7r2_sd_update(w);
    } else if (!v18 && (h->hostctl2 & BIT(3))) {
        w->wait_clock = true;
        timer_mod(w->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 5000000);
    } else if (w->wait_clock && !clk && (h->clkcon & BIT(2)) &&
               !timer_pending(w->timer)) {
        w->wait_clock = false;
        timer_mod(w->timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 1000000);
    }
}

static uint64_t a7r2_sd_ext_read(void *opaque, hwaddr off, unsigned size)
{
    A7R2SDWait *w = opaque;

    return (off < 4 ? w->status : w->enable) >> (8 * (off & 3));
}

static void a7r2_sd_ext_write(void *opaque, hwaddr off, uint64_t val,
                              unsigned size)
{
    A7R2SDWait *w = opaque;
    unsigned shift = 8 * (off & 3);

    if (off < 4) {
        w->status &= ~(val << shift);
    } else {
        w->enable = deposit32(w->enable, shift, 8 * size, val);
    }
    a7r2_sd_update(w);
}

static const MemoryRegionOps a7r2_sd_control_ops = {
    .read = a7r2_sd_control_read,
    .write = a7r2_sd_control_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static const MemoryRegionOps a7r2_sd_ext_ops = {
    .read = a7r2_sd_ext_read,
    .write = a7r2_sd_ext_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static void a7r2_sd_uhs_init(DeviceState *dev, qemu_irq out)
{
    A7R2SDWait *w = g_new0(A7R2SDWait, 1);

    w->host = SYSBUS_SDHCI(dev);
    w->out = out;
    w->timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7r2_sd_elapsed, w);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                       qemu_allocate_irq(a7r2_sd_standard_irq, w, 0));
    memory_region_init_io(&w->control, OBJECT(dev), &a7r2_sd_control_ops, w,
                          "a7r2-sd-control", 0x14);
    memory_region_add_subregion_overlap(get_system_memory(), 0xf030002c,
                                        &w->control, 1);
    memory_region_init_io(&w->ext, OBJECT(dev), &a7r2_sd_ext_ops, w,
                          "a7r2-sd-wait", 8);
    memory_region_add_subregion_overlap(get_system_memory(), 0xf0300118,
                                        &w->ext, 1);
    qemu_register_reset(a7r2_sd_reset, w);
}

/*
 * 4.01 pcie_ctl_start (40050fc4) brings up the root complex during the
 * transition to XAVC S 4K. Compare AlphaPrism E0790. On this SoC the
 * control page immediately follows DBI. The next page belongs to MDMA.
 * Model an immediately trained link after the RC enable sequence. A
 * separate option adds a configuration target and passive BAR storage.
 */
#define A7R2_PCIE_CTRL 0x1000
#define A7R2_PCIE_UP   (1u << 30)

/*
 * beaune_drv maps BARs 4, 2 and 0, then loads its second image at
 * BAR4 + 0x1fc00000. Sizes and PCI class are estimates. Back the boot
 * window and the parameter area returned by command 0x02050000.
 */
#define BEAUNE_PARAMS 0x007f0000
#define BEAUNE_PICTURE_INFO 0x005f2e00
static const uint32_t beaune_size[] = { 64 * KiB, 1 * MiB, 512 * MiB };
static const uint32_t beaune_offset[] = { 0, 0, 0x1fc00000 };

static bool a7r2_pcie_up(A7R2MachineState *s)
{
    uint32_t ctrl = ldl_le_p(s->pcie_regs + A7R2_PCIE_CTRL);

    return (ctrl & 0x80000001u) == 0x80000001u;
}

/*
 * Optional local Beaune coprocessor link. Only send the handoff and digests
 * of the two images on reset release. The peer must have its own matching
 * 4.01 images. The peer can opt into ordered BAR4 parameter writes.
 */
static void beaune_reset_vdo(A7R2MachineState *s)
{
    g_clear_pointer(&s->vdo_compressed, g_free);
    g_clear_pointer(&s->vdo_ready, g_free);
    g_clear_pointer(&s->vdo_current, g_free);
    s->vdo_size = s->vdo_used = s->vdo_sides = 0;
    s->beaune_picture_used = 0;
}

static void beaune_clear_scene(A7R2MachineState *s);

static void beaune_reset_link(A7R2MachineState *s)
{
    beaune_clear_scene(s);
    s->beaune_epoch++;
    s->beaune_running = false;
    s->beaune_mirror = false;
    s->beaune_avc = false;
    s->beaune_stream = false;
    s->beaune_pcm = false;
    s->beaune_player = false;
    s->beaune_player_rings = false;
    beaune_reset_vdo(s);
    memset(s->beaune_picture_data, 0, sizeof(s->beaune_picture_data));
    memset(s->beaune_read_end, 0, sizeof(s->beaune_read_end));
    s->pcm_start = s->pcm_next = s->ainfo_start = s->ainfo_next = 0;
    s->beaune_video_next = s->beaune_info_next = 0;
    s->beaune_video_start = s->beaune_info_start = 0;
    s->beaune_first = s->beaune_end = 0;
    memset(s->beaune_data, 0, sizeof(s->beaune_data));
    s->beaune_vrequest = false;
    s->beaune_window = s->beaune_pending = 0;
    memset(s->beaune_regs, 0, sizeof(s->beaune_regs));
    qemu_irq_lower(s->beaune_irq);
}

static void beaune_link_send(A7R2MachineState *s, const char *type,
                             const uint8_t *data, size_t len)
{
    uint8_t frame[8 + 256] = { 0 };

    assert(len <= 256);
    memcpy(frame, type, 4);
    stl_le_p(frame + 4, s->beaune_epoch);
    memcpy(frame + 8, data, len);
    if (qemu_chr_fe_write(&s->beaune_link, frame, sizeof(frame)) != sizeof(frame)) {
        error_report("Beaune link write failed");
        beaune_reset_link(s);
        qemu_chr_fe_disconnect(&s->beaune_link);
    }
}

/* The ARM copy loop performs a readback after every word. Keep local
 * readback synchronous and coalesce contiguous writes for the peer. */
static void beaune_flush_params(A7R2MachineState *s)
{
    if (s->beaune_end > s->beaune_first && s->beaune_mirror) {
        uint8_t data[256];
        unsigned len = s->beaune_end - s->beaune_first;

        assert(len <= 252);
        stw_le_p(data, s->beaune_first);
        stw_le_p(data + 2, len);
        memcpy(data + 4, s->beaune_data + s->beaune_first, len);
        beaune_link_send(s, "PARM", data, len + 4);
    }
    s->beaune_first = s->beaune_end = 0;
}

static uint64_t beaune_param_read(void *opaque, hwaddr off, unsigned size)
{
    A7R2MachineState *s = opaque;
    return ldn_le_p(s->beaune_data + off, size);
}

static void beaune_param_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    A7R2MachineState *s = opaque;

    if (s->beaune_end && (s->beaune_end != off ||
                          off + size - s->beaune_first > 252)) {
        beaune_flush_params(s);
    }
    stn_le_p(s->beaune_data + off, size, v);
    if (s->beaune_running && s->beaune_mirror) {
        if (!s->beaune_end) {
            s->beaune_first = off;
        }
        s->beaune_end = off + size;
        if (!(s->beaune_end & 127)) {
            beaune_flush_params(s);
        }
    }
}

static const MemoryRegionOps beaune_param_ops = {
    .read = beaune_param_read,
    .write = beaune_param_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static uint64_t beaune_picture_read(void *opaque, hwaddr off, unsigned size)
{
    A7R2MachineState *s = opaque;

    return ldn_le_p(s->beaune_picture_data + off, size);
}

static const MemoryRegionOps beaune_picture_ops = {
    .read = beaune_picture_read,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* At most one outstanding sync request. Drop V edges while the peer
 * processes a previous edge or while a command burst is in flight. */
static void beaune_vsync(void *opaque, int n, int level)
{
    A7R2MachineState *s = opaque;
    const uint8_t reserved[4] = { 0 };

    qemu_set_irq(s->syshs_irq, level);
    if (level && s->beaune_running && s->beaune_end) {
        beaune_flush_params(s);
    }
    if (level && s->beaune_running && s->beaune_vrequest &&
        !s->beaune_pending && s->beaune_mem[0].enabled) {
        /* A 25p VFX job spans two SYSHS edges. Do not let the next
         * VDO pulse replace an unclaimed surface on the first edge.
         * The ARM and result mailbox remain runnable while it waits. */
        if (s->beaune_player_rings && s->vdo_ready) {
            return;
        }
        s->beaune_vrequest = false;
        beaune_link_send(s, "VSYN", reserved, sizeof(reserved));
    }
}

static void beaune_digest(const uint8_t *src, size_t size, uint8_t *dst)
{
    GChecksum *sum = g_checksum_new(G_CHECKSUM_SHA256);
    gsize len = 32;

    g_checksum_update(sum, src, size);
    g_checksum_get_digest(sum, dst, &len);
    g_checksum_free(sum);
}

static void beaune_boot(A7R2MachineState *s)
{
    uint8_t *ipl = memory_region_get_ram_ptr(&s->beaune_mem[2]);
    const uint32_t fwsize = 2953492;
    g_autofree uint8_t *fw = NULL;
    uint8_t boot[36 + 64];

    beaune_reset_link(s);
    memcpy(boot, ipl + 0x5fd0, 36);
    if (ldl_le_p(boot) != 0x94000000 || !(s->beaune_config[4] & 4) ||
        !s->beaune_mem[2].enabled) {
        return;
    }
    fw = g_malloc(fwsize);
    if (address_space_read(&address_space_memory, 0x94000000,
                           MEMTXATTRS_UNSPECIFIED, fw, fwsize) != MEMTX_OK) {
        return;
    }
    beaune_digest(ipl, 18892, boot + 36);
    beaune_digest(fw, fwsize, boot + 68);
    s->beaune_running = true;
    beaune_link_send(s, "BOOT", boot, sizeof(boot));
}

static int beaune_can_read(void *opaque)
{
    A7R2MachineState *s = opaque;

    return s->beaune_regs[0x4088 / 4] ? 0 :
           sizeof(s->beaune_rx) - s->beaune_used;
}

/* Ring DMA for the measured 4.01 PAL configuration only. The ARM
 * setup command grants sequential windows. Never interpret a peer
 * address as an arbitrary machine address. No interrupt is synthesized. */
#define BEAUNE_AVC_BUS  0x50e10000u
#define BEAUNE_INFO_BUS 0x43ef96f0u
#define BEAUNE_PCM_BUS  0x52e10000u
#define BEAUNE_AINFO_BUS 0x43ef56d0u
#define BEAUNE_PCM_BYTES (512 * KiB)
#define BEAUNE_VIDEO_BYTES (32 * MiB)
#define BEAUNE_LIST_BYTES (512 * 32)

/* ARM returns the last consumed byte and 32-byte record, both inclusive.
 * Derive the last reader position from committed writes. Never release
 * bytes still being transferred, even if SEND arrives before VEND. */
static void beaune_release(A7R2MachineState *s, const uint8_t *cmd)
{
    uint32_t info = ldl_le_p(cmd + 8), last = ldl_le_p(cmd + 12);
    uint32_t index = info & 0xffff, lane = info >> 24;
    uint32_t bytes = lane ? BEAUNE_PCM_BYTES : BEAUNE_VIDEO_BYTES;
    uint32_t data, records, released, returned;

    if (lane > 1 || last >= bytes || index >= 512 ||
        !s->beaune_video_start || (lane && !s->pcm_start)) {
        return;
    }
    data = lane ? s->pcm_start - BEAUNE_PCM_BUS :
                  s->beaune_video_start - BEAUNE_AVC_BUS;
    records = lane ? s->ainfo_start - BEAUNE_AINFO_BUS :
                     s->beaune_info_start - BEAUNE_INFO_BUS;
    released = (last + 1 - data + s->beaune_occupied[lane]) & (bytes - 1);
    returned = ((index + 1) * 32 - records + s->beaune_occupied[lane + 2])
               & (BEAUNE_LIST_BYTES - 1);
    if (released && returned && released <= s->beaune_occupied[lane] &&
        returned <= s->beaune_occupied[lane + 2]) {
        s->beaune_occupied[lane] -= released;
        s->beaune_occupied[lane + 2] -= returned;
    }
}

static uint32_t beaune_pcm_used(A7R2MachineState *s)
{
    /* A record can cross the ring boundary once. Keep the per-record cap. */
    return (s->pcm_next - s->pcm_start) & (BEAUNE_PCM_BYTES - 1);
}

static void beaune_video_write(A7R2MachineState *s, const uint8_t *body)
{
    uint32_t addr = ldl_le_p(body);
    uint32_t size = ldl_le_p(body + 4);
    uint32_t *cursor;
    uint32_t base, bytes, used, lane;
    uint32_t video = (s->beaune_video_next - s->beaune_video_start) &
                     (BEAUNE_VIDEO_BYTES - 1);
    uint32_t info = (s->beaune_info_next - s->beaune_info_start) &
                    (BEAUNE_LIST_BYTES - 1);

    if (!s->beaune_avc || !(s->beaune_config[4] & 4) || !size || size > 56 ||
        !s->beaune_video_next || !s->beaune_info_next) {
        return;
    }
    if (s->beaune_pcm && s->pcm_start && addr == s->pcm_next &&
        s->ainfo_start == s->ainfo_next &&
        addr <= BEAUNE_PCM_BUS + BEAUNE_PCM_BYTES - size &&
        beaune_pcm_used(s) <= 5760 - size) {
        cursor = &s->pcm_next;
        lane = 1;
        base = BEAUNE_PCM_BUS;
        bytes = BEAUNE_PCM_BYTES;
        used = beaune_pcm_used(s);
    } else if (s->beaune_pcm && s->ainfo_start && addr == s->ainfo_next &&
               beaune_pcm_used(s) &&
               addr <= BEAUNE_AINFO_BUS + 512 * 32 - size &&
               addr <= s->ainfo_start + 32 - size) {
        cursor = &s->ainfo_next;
        lane = 3;
        base = BEAUNE_AINFO_BUS;
        bytes = BEAUNE_LIST_BYTES;
        used = s->ainfo_next - s->ainfo_start;
    } else if (addr == s->beaune_video_next && !info &&
               video <= 2 * 0x204e00 + 4096 - size) {
        cursor = &s->beaune_video_next;
        lane = 0;
        base = BEAUNE_AVC_BUS;
        bytes = BEAUNE_VIDEO_BYTES;
        used = video;
    } else if (addr == s->beaune_info_next && video && info <= 64 - size) {
        cursor = &s->beaune_info_next;
        lane = 2;
        base = BEAUNE_INFO_BUS;
        bytes = BEAUNE_LIST_BYTES;
        used = info;
    } else {
        return;
    }
    if (addr < base || addr - base > bytes - size ||
        s->beaune_occupied[lane] + used + size >= bytes) {
        return;
    }
    if (address_space_write(&address_space_memory, addr + 0x40000000u,
                            MEMTXATTRS_UNSPECIFIED, body + 8, size) != MEMTX_OK) {
        error_report("Beaune stream DMA failed");
        s->beaune_avc = false;
        return;
    }
    *cursor += size;
    if (*cursor == base + bytes) {
        *cursor = base;
    }
    if (!s->beaune_stream && s->beaune_info_next == BEAUNE_INFO_BUS + 64) {
        s->beaune_avc = false;
    }
}

static void beaune_video_commit(A7R2MachineState *s, const uint8_t *body)
{
    uint32_t size = (s->beaune_info_next - s->beaune_info_start) &
                    (BEAUNE_LIST_BYTES - 1);
    uint32_t video = (s->beaune_video_next - s->beaune_video_start) &
                     (BEAUNE_VIDEO_BYTES - 1);
    uint32_t pcm = beaune_pcm_used(s);

    if (s->beaune_avc && s->beaune_pcm && (s->beaune_config[4] & 4) &&
        pcm && !(pcm & 3) && ((s->ainfo_next - s->ainfo_start) &
                              (BEAUNE_LIST_BYTES - 1)) == 32 &&
        ldl_le_p(body) == s->pcm_next && ldl_le_p(body + 4) == s->ainfo_next) {
        s->beaune_occupied[1] += pcm;
        s->beaune_occupied[3] += 32;
        s->pcm_start = s->pcm_next;
        s->ainfo_start = s->ainfo_next;
        beaune_link_send(s, "DACK", body, 8);
        return;
    }

    /* ACK only after every synchronous address_space_write succeeded.
     * The peer matches both exclusive cursors before raising MIPS IP3. */
    if (!s->beaune_stream || !s->beaune_avc || !(s->beaune_config[4] & 4) ||
        (size != 32 && size != 64) || !video ||
        ldl_le_p(body) != s->beaune_video_next || ldl_le_p(body + 4) != s->beaune_info_next) {
        s->beaune_avc = false;
        return;
    }
    s->beaune_occupied[0] += video;
    s->beaune_occupied[2] += size;
    s->beaune_video_start = s->beaune_video_next;
    s->beaune_info_start = s->beaune_info_next;
    beaune_link_send(s, "DACK", body, 8);
}

/* Measured 4.01 PAL player rings, in PCI bus address order. Only expose
 * bytes published by the ARM producer in this playback session. */
static const uint32_t player_base[] = {
    0x50d72000, 0x52d72000, 0x43edf630, 0x43ee4650
};
static const uint32_t player_capacity[] = {
    32 * MiB, 512 * KiB, 640 * 32, 640 * 32
};

static void beaune_player_command(A7R2MachineState *s, const uint8_t *cmd)
{
    uint32_t op = ldl_le_p(cmd);
    if (op == 0x0f010000 || op == 0x0e000000 || op == 0x02040000) {
        beaune_reset_vdo(s);
        s->beaune_player = op == 0x0f010000 && ldl_le_p(cmd + 8) == 0x23030001;
        s->beaune_player_rings = false;
        memset(s->beaune_read_end, 0, sizeof(s->beaune_read_end));
    } else if (s->beaune_player && op == 0x0a300000) {
        beaune_reset_vdo(s);
        s->beaune_player_rings = false;
        for (int i = 0; i < 4; i++) {
            if (ldl_le_p(cmd + 8 + i * 8) != player_base[i] - 0x40000000 ||
                ldl_le_p(cmd + 12 + i * 8) != player_capacity[i] / (i < 2 ? 1 : 32)) {
                return;
            }
        }
        s->beaune_player_rings = true;
        memset(s->beaune_read_end, 0, sizeof(s->beaune_read_end));
        memset(s->beaune_read_pos, 0, sizeof(s->beaune_read_pos));
    } else if (s->beaune_player_rings && op == 0x0a210000 &&
               ldl_le_p(cmd + 8) == 0x01010000) {
        /* PAL trick play republishes the IDR and its index at byte zero.
         * Keep the displayed image until VDO selects a replacement. */
        g_clear_pointer(&s->vdo_ready, g_free);
        memset(s->beaune_read_end, 0, sizeof(s->beaune_read_end));
        memset(s->beaune_read_pos, 0, sizeof(s->beaune_read_pos));
    } else if (s->beaune_player_rings && op == 0x04320000) {
        uint32_t info = ldl_le_p(cmd + 8);
        uint32_t index = info & 0xffff;
        uint32_t last = ldl_le_p(cmd + 12);
        unsigned lane = info >> 24;
        if (lane > 1 || index >= 640 || last >= player_capacity[lane]) {
            s->beaune_player_rings = false;
            return;
        }
        for (unsigned i = lane; i < 4; i += 2) {
            unsigned cap = player_capacity[i];
            unsigned end = i < 2 ? last + 1 : (index + 1) * 32;
            unsigned delta = (cap + end - s->beaune_read_end[i] % cap) % cap;
            if (!s->beaune_read_end[i] && end == cap) {
                delta = cap;
            }
            if (s->beaune_read_end[i] + delta > s->beaune_read_pos[i] + cap) {
                s->beaune_player_rings = false;
                return;
            }
            s->beaune_read_end[i] += delta;
        }
    }
}

static void beaune_player_read(A7R2MachineState *s, const uint8_t *body)
{
    uint32_t addr = ldl_le_p(body), count = ldl_le_p(body + 4);
    uint8_t reply[256] = { 0 };

    if (!s->beaune_player_rings || !(s->beaune_config[4] & 4) ||
        !count || count > sizeof(reply) - 8) {
        return;
    }
    for (int i = 0; i < 4; i++) {
        uint32_t offset = s->beaune_read_pos[i] % player_capacity[i];
        if (addr == player_base[i] + offset && count <= player_capacity[i] - offset &&
            s->beaune_read_pos[i] + count <= s->beaune_read_end[i]) {
            memcpy(reply, body, 8);
            if (address_space_read(&address_space_memory, addr + 0x40000000u,
                                   MEMTXATTRS_UNSPECIFIED, reply + 8,
                                   count) != MEMTX_OK) {
                return;
            }
            s->beaune_read_pos[i] += count;
            beaune_link_send(s, "PDAT", reply, count + 8);
            return;
        }
    }
}

/* Only the firmware's VFX descriptors select DDR destinations. VDO1
 * describes one compressed NV12 surface, followed by tagged VDAT chunks.
 * Never publish a partial or malformed picture to either AIF. */
static void beaune_vdo_packet(A7R2MachineState *s, const uint8_t *frame)
{
    if (!s->beaune_player_rings || !(s->beaune_config[4] & 4)) {
        return;
    }
    if (!memcmp(frame, "VDO1", 4)) {
        unsigned size = ldl_le_p(frame + 8);

        s->vdo_size = s->vdo_used = 0;
        g_clear_pointer(&s->vdo_compressed, g_free);
        if (size && size <= compressBound(A7R2_VDO_BYTES) &&
            ldl_le_p(frame + 12) == A7R2_VDO_BYTES) {
            s->vdo_size = size;
            s->vdo_compressed = g_malloc(size);
        }
        return;
    }
    if (!s->vdo_size) {
        return;
    }
    unsigned len = MIN(64u, s->vdo_size - s->vdo_used);
    memcpy(s->vdo_compressed + s->vdo_used, frame + 8, len);
    s->vdo_used += len;
    if (s->vdo_used == s->vdo_size) {
        uLongf bytes = A7R2_VDO_BYTES;
        g_autofree uint8_t *pixels = g_malloc(bytes);

        if (uncompress(pixels, &bytes, s->vdo_compressed, s->vdo_size) == Z_OK &&
            bytes == A7R2_VDO_BYTES) {
            g_free(s->vdo_ready);
            s->vdo_ready = g_steal_pointer(&pixels);
        }
        g_clear_pointer(&s->vdo_compressed, g_free);
        s->vdo_size = s->vdo_used = 0;
    }
}

static const uint8_t *beaune_vdo_frame(void *opaque, unsigned side, uint32_t base)
{
    A7R2MachineState *s = opaque;

    if (!s->beaune_player_rings || !(s->beaune_config[4] & 4)) {
        return NULL;
    }
    if (!s->vdo_sides || (s->vdo_sides & (1u << side)) || base != s->vdo_base) {
        s->vdo_base = base;
        s->vdo_sides = 0;
        if (s->vdo_ready) {
            g_free(s->vdo_current);
            s->vdo_current = g_steal_pointer(&s->vdo_ready);
        }
    }
    s->vdo_sides |= 1u << side;
    if (s->vdo_sides == 3) {
        s->vdo_sides = 0;
    }
    return s->vdo_current;
}

static void beaune_clear_scene(A7R2MachineState *s)
{
    g_clear_pointer(&s->movie_scene.current, g_free);
    g_clear_pointer(&s->movie_scene.poster, g_free);
    g_clear_pointer(&s->scene_z, g_free);
    s->scene_used = s->scene_size = 0;
}

/* The peer cannot choose a guest address. Stage one complete, bounded
 * NV12 preview before updating live view or the two movie thumbnails. */
static void beaune_scene_packet(A7R2MachineState *s, const uint8_t *frame)
{
    if (!s->still || !s->beaune_stream || s->beaune_player) {
        return;
    }
    if (!memcmp(frame, "SCN1", 4)) {
        unsigned n = ldl_le_p(frame + 8);
        g_clear_pointer(&s->scene_z, g_free);
        s->scene_used = s->scene_size = 0;
        if (n && n <= compressBound(A7R2_MON_BYTES) &&
            ldl_le_p(frame + 12) == A7R2_MON_BYTES) {
            s->scene_z = g_malloc(n);
            s->scene_size = n;
        }
    } else if (s->scene_size) {
        unsigned n = MIN(64u, s->scene_size - s->scene_used);
        memcpy(s->scene_z + s->scene_used, frame + 8, n);
        s->scene_used += n;
        if (s->scene_used == s->scene_size) {
            uLongf len = A7R2_MON_BYTES;
            g_autofree uint8_t *p = g_malloc(len);
            if (uncompress(p, &len, s->scene_z, s->scene_size) == Z_OK &&
                len == A7R2_MON_BYTES) {
                if (!s->movie_scene.poster) {
                    s->movie_scene.poster = g_malloc(len);
                    memcpy(s->movie_scene.poster, p, len);
                }
                g_free(s->movie_scene.current);
                s->movie_scene.current = g_steal_pointer(&p);
            }
            g_clear_pointer(&s->scene_z, g_free);
            s->scene_size = s->scene_used = 0;
        }
    }
}

static void beaune_receive(void *opaque, const uint8_t *buf, int size)
{
    A7R2MachineState *s = opaque;
    uint8_t *frame = s->beaune_rx;
    uint32_t *r = s->beaune_regs;

    if (size <= 0 || size > beaune_can_read(s)) {
        return;
    }
    memcpy(frame + s->beaune_used, buf, size);
    s->beaune_used += size;
    if (s->beaune_used != sizeof(s->beaune_rx)) {
        return;
    }
    s->beaune_used = 0;
    if (!s->beaune_running || ldl_le_p(frame + 4) != s->beaune_epoch ||
        !s->beaune_mem[0].enabled) {
        return;
    }
    if (!memcmp(frame, "FREE", 4)) {
        /* The initial FREE negotiates a bounded number of commands in
         * flight on the ordered socket. Legacy peers offer a single slot.
         * Subsequent FREE messages retire exactly one submitted command. */
        unsigned window = ldl_le_p(frame + 8);
        if (!s->beaune_window) {
            beaune_clear_scene(s);
            if (window > 16) {
                return;
            }
            s->beaune_window = window ? window : 1;
            s->beaune_mirror = ldl_le_p(frame + 12) == 1;
            s->beaune_stream = s->beaune_mirror && !memcmp(frame + 16, "AVC2", 4);
            s->beaune_pcm = s->beaune_stream && !memcmp(frame + 20, "PCM1", 4);
            s->beaune_avc = s->beaune_stream ||
                            (s->beaune_mirror && !memcmp(frame + 16, "AVC1", 4));
        } else if (!window && s->beaune_pending) {
            s->beaune_pending--;
        } else {
            return;
        }
        r[0x4000 / 4] = s->beaune_pending < s->beaune_window;
        return;
    }
    if (!memcmp(frame, "SCN1", 4) || !memcmp(frame, "SDAT", 4)) {
        beaune_scene_packet(s, frame);
        return;
    }
    if (!memcmp(frame, "PGET", 4)) {
        beaune_player_read(s, frame + 8);
        return;
    }
    /* 4.01 copies 512 bytes from BAR4 + 0x5f2e00 on result 0x0623.
     * Buffer an entire snapshot before making it visible to the ARM. */
    if (!memcmp(frame, "PINF", 4)) {
        if (s->beaune_player_rings && s->beaune_picture_used < 512) {
            memcpy(s->beaune_picture_staging + s->beaune_picture_used, frame + 8, 64);
            s->beaune_picture_used += 64;
        }
        return;
    }
    if (!memcmp(frame, "VDO1", 4) || !memcmp(frame, "VDAT", 4)) {
        beaune_vdo_packet(s, frame);
        return;
    }
    if (!memcmp(frame, "VDMA", 4)) {
        beaune_video_write(s, frame + 8);
        return;
    }
    if (!memcmp(frame, "VEND", 4)) {
        beaune_video_commit(s, frame + 8);
        return;
    }
    if (!memcmp(frame, "VREQ", 4)) {
        s->beaune_vrequest = true;
        return;
    }
    if (memcmp(frame, "RSLT", 4) || !frame[11] || frame[11] > 16) {
        return;
    }
    if (s->beaune_player_rings && ldl_le_p(frame + 8) == 0x06230000) {
        uint32_t offset = ldl_le_p(frame + 16) - BEAUNE_PICTURE_INFO;
        if (s->beaune_picture_used != 512 || (offset != 0 && offset != 512)) {
            return;
        }
        memcpy(s->beaune_picture_data + offset, s->beaune_picture_staging, 512);
        s->beaune_picture_used = 0;
    }
    for (int i = 0; i < 16; i++) {
        r[0x5200 / 4 + i] = ldl_le_p(frame + 8 + 4 * i);
    }
    r[0x4088 / 4] = 1;
    r[0x40a4 / 4] = 4;
    r[0x40b0 / 4] = 4;
    qemu_irq_raise(s->beaune_irq);
}

static void beaune_event(void *opaque, QEMUChrEvent event)
{
    A7R2MachineState *s = opaque;

    if (event == CHR_EVENT_CLOSED) {
        s->beaune_used = 0;
        beaune_reset_link(s);
    }
}

static uint64_t beaune_read(void *opaque, hwaddr off, unsigned size)
{
    A7R2MachineState *s = opaque;

    return s->beaune_regs[off / 4];
}

static void beaune_write(void *opaque, hwaddr off, uint64_t value, unsigned size)
{
    A7R2MachineState *s = opaque;
    uint32_t *r = s->beaune_regs;
    uint8_t command[256];

    switch (off) {
    case 0x2000:
        if (!value) {
            beaune_boot(s);
        } else {
            beaune_reset_link(s);
            r[off / 4] = value;
        }
        break;
    case 0x4000:
    case 0x4088:
    case 0x40a4:
    case 0x40b0:
        break;
    case 0x4004:
        if (value == 1 && r[0x4000 / 4]) {
            for (int i = 0; i < 64; i++) {
                stl_le_p(command + 4 * i, r[0x5000 / 4 + i]);
            }
            beaune_flush_params(s);
            if (!s->beaune_running) {
                break;
            }
            s->beaune_pending++;
            r[0x4000 / 4] = s->beaune_pending < s->beaune_window;
            beaune_player_command(s, command);
            if (s->beaune_avc && ldl_le_p(command) == 0x04310000) {
                beaune_release(s, command);
            }
            if (s->beaune_avc && !s->beaune_player && ldl_le_p(command) == 0x0a300000) {
                if (!s->beaune_video_next &&
                    ldl_le_p(command + 8) == BEAUNE_AVC_BUS - 0x40000000 &&
                    ldl_le_p(command + 12) == 32 * MiB &&
                    ldl_le_p(command + 24) == BEAUNE_INFO_BUS - 0x40000000 &&
                    ldl_le_p(command + 28) == 512) {
                    memset(s->beaune_occupied, 0, sizeof(s->beaune_occupied));
                    s->beaune_video_start = s->beaune_video_next = BEAUNE_AVC_BUS;
                    s->beaune_info_start = s->beaune_info_next = BEAUNE_INFO_BUS;
                    if (s->beaune_pcm &&
                        ldl_le_p(command + 16) == BEAUNE_PCM_BUS - 0x40000000 &&
                        ldl_le_p(command + 20) == 512 * KiB &&
                        ldl_le_p(command + 32) == BEAUNE_AINFO_BUS - 0x40000000 &&
                        ldl_le_p(command + 36) == 512) {
                        s->pcm_start = s->pcm_next = BEAUNE_PCM_BUS;
                        s->ainfo_start = s->ainfo_next = BEAUNE_AINFO_BUS;
                    }
                } else {
                    s->beaune_avc = false;
                }
            }
            beaune_link_send(s, "SEND", command, sizeof(command));
        }
        break;
    case 0x408c:
        if (value == 1 && r[0x4088 / 4]) {
            /* Drop the old windows only on an acknowledged successful close.
             * A subsequent take must configure every DMA window again. */
            if (s->beaune_stream && r[0x5200 / 4] == 0x02020000 &&
                !r[0x5204 / 4] && s->beaune_video_next == s->beaune_video_start &&
                s->beaune_info_next == s->beaune_info_start &&
                s->pcm_next == s->pcm_start && s->ainfo_next == s->ainfo_start) {
                s->beaune_video_start = s->beaune_video_next = 0;
                s->beaune_info_start = s->beaune_info_next = 0;
                s->pcm_start = s->pcm_next = 0;
                s->ainfo_start = s->ainfo_next = 0;
            }
            r[0x4088 / 4] = 0;
            r[0x40b0 / 4] = 0;
            qemu_irq_lower(s->beaune_irq);
            beaune_link_send(s, "RACK", s->beaune_rx + 8, 4);
            qemu_chr_fe_accept_input(&s->beaune_link);
        }
        break;
    default:
        if (off < 0x5200 || off >= 0x5240) {
            r[off / 4] = value;
        }
        break;
    }
}

static const MemoryRegionOps beaune_ops = {
    .read = beaune_read,
    .write = beaune_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static void a7r2_beaune_map(A7R2MachineState *s)
{
    if (!s->beaune) {
        return;
    }
    for (unsigned i = 0; i < ARRAY_SIZE(beaune_size); i++) {
        MemoryRegion *mr = &s->beaune_mem[i];
        uint32_t base = ldl_le_p(s->beaune_config + 0x10 + 8 * i) & ~15u;
        bool enable = a7r2_pcie_up(s) && (s->beaune_config[4] & 2) &&
                      base >= 0x40000000 && base <= 0x80000000 - beaune_size[i];

        if (enable) {
            memory_region_set_address(mr, base + beaune_offset[i]);
        }
        if (i == 2) {
            if (enable) {
                memory_region_set_address(&s->beaune_params, base + BEAUNE_PARAMS);
                memory_region_set_address(&s->beaune_picture_info,
                                          base + BEAUNE_PICTURE_INFO);
            }
            memory_region_set_enabled(&s->beaune_params, enable);
            memory_region_set_enabled(&s->beaune_picture_info, enable);
        }
        memory_region_set_enabled(mr, enable);
        if (!enable && i == 0 && s->beaune_running) {
            beaune_reset_link(s);
        }
    }
}

static void a7r2_pcie_reset(void *opaque)
{
    A7R2MachineState *s = opaque;
    uint8_t *dbi = s->pcie_regs;

    memset(dbi, 0, sizeof(s->pcie_regs));
    if (s->beaune_irq) {
        beaune_reset_link(s);
    }
    memset(s->pcie_bridge_regs, 0, sizeof(s->pcie_bridge_regs));
    stl_le_p(dbi, 0x200010cf); /* Placeholder IDs from the A7C model. */
    stw_le_p(dbi + 0x06, 0x10); /* Capabilities list */
    stw_le_p(dbi + 0x0a, 0x0604);
    dbi[0x0e] = 1;             /* Type 1 bridge */
    dbi[0x34] = 0x70;
    stl_le_p(dbi + 0x70, 0x01420010); /* PCIe v2 root port with slot */
    stl_le_p(dbi + 0x7c, 0x00100011); /* x1, 2.5 GT/s */
    stl_le_p(dbi + 0x84, 0x000c0042); /* Slot 1, hot plug, power control */
    stl_le_p(dbi + 0x88, s->beaune ? 0x00400400 : 0x400);
    memset(s->beaune_config, 0, sizeof(s->beaune_config));
    stl_le_p(s->beaune_config, 0x9093104d);
    stl_le_p(s->beaune_config + 8, 0x04800000);
    s->beaune_config[0x3d] = 1;
    for (unsigned i = 0; i < ARRAY_SIZE(beaune_size); i++) {
        s->beaune_config[0x10 + 8 * i] = 4; /* 64-bit memory BAR */
    }
    a7r2_beaune_map(s);
}

static uint64_t a7r2_pcie_read(void *opaque, hwaddr off, unsigned size)
{
    A7R2MachineState *s = opaque;
    uint32_t value = ldl_le_p(s->pcie_regs + (off & ~3u));
    bool up = a7r2_pcie_up(s);

    switch (off & ~3u) {
    case A7R2_PCIE_CTRL:
        value = (value & ~A7R2_PCIE_UP) | (up ? A7R2_PCIE_UP : 0);
        break;
    case 0x80:
        value = (value & 0xffffu) | (up ? 0x20110000u : 0);
        break;
    case 0x844:
        value = (value & ~0x40u) | (up ? 0x40u : 0);
        break;
    }
    return extract32(value, 8 * (off & 3), 8 * size);
}

static void a7r2_pcie_write(void *opaque, hwaddr off, uint64_t value,
                            unsigned size)
{
    A7R2MachineState *s = opaque;
    uint8_t *p = s->pcie_regs + (off & ~3u);
    uint32_t old = ldl_le_p(p);
    uint32_t v = deposit32(old, 8 * (off & 3), 8 * size, value);

    switch (off & ~3u) {
    case 0:
    case 8:
    case 0xc:
    case 0x10:
    case 0x14:
    case 0x34:
    case 0x38:
    case 0x70:
    case 0x74:
    case 0x7c:
    case 0x84:
        return;
    case 4:
    case 0x78:
    case 0x80:
    case 0x88:
    case 0x8c:
        v = (old & 0xffff0000u) | (v & 0xffff);
        break;
    }
    stl_le_p(p, v);
    if ((off & ~3u) == A7R2_PCIE_CTRL) {
        a7r2_beaune_map(s);
    }
}

static const MemoryRegionOps a7r2_pcie_ops = {
    .read = a7r2_pcie_read,
    .write = a7r2_pcie_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

/* pcie_ctl_init maps the separate outbound bridge at PA 0x3f000000.
 * Each configuration read clears bit 9 of +0x800 before checking it. */
static uint64_t a7r2_bridge_read(void *opaque, hwaddr off, unsigned size)
{
    A7R2MachineState *s = opaque;
    return s->pcie_bridge_regs[off / 4];
}

static void a7r2_bridge_write(void *opaque, hwaddr off, uint64_t value,
                              unsigned size)
{
    A7R2MachineState *s = opaque;
    if (off == 0x800) {
        s->pcie_bridge_regs[off / 4] &= ~value;
    } else {
        s->pcie_bridge_regs[off / 4] = value;
    }
}

static const MemoryRegionOps a7r2_bridge_ops = {
    .read = a7r2_bridge_read,
    .write = a7r2_bridge_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 4, .max_access_size = 4 },
};

static bool a7r2_config_selected(A7R2MachineState *s)
{
    uint32_t bdf = s->pcie_bridge_regs[0x200 / 4];

    if (s->beaune && a7r2_pcie_up(s) && bdf == 0x100) {
        return true;
    }
    s->pcie_bridge_regs[0x800 / 4] |= 0x200;
    return false;
}

static uint64_t a7r2_config_read(void *opaque, hwaddr off, unsigned size)
{
    A7R2MachineState *s = opaque;

    if (!a7r2_config_selected(s)) {
        return UINT32_MAX;
    }
    if (off >= sizeof(s->beaune_config)) {
        return 0;
    }
    return extract32(ldl_le_p(s->beaune_config + (off & ~3u)),
                     8 * (off & 3), 8 * size);
}

static void a7r2_config_write(void *opaque, hwaddr off, uint64_t value,
                              unsigned size)
{
    A7R2MachineState *s = opaque;
    unsigned reg = off & ~3u;
    uint8_t *p;
    uint32_t v;

    if (!a7r2_config_selected(s) || reg >= sizeof(s->beaune_config)) {
        return;
    }
    p = s->beaune_config + reg;
    v = deposit32(ldl_le_p(p), 8 * (off & 3), 8 * size, value);

    if (reg >= 0x10 && reg < 0x28) {
        unsigned i = (reg - 0x10) / 8;
        v = (reg & 4) ? 0 : ((v & -beaune_size[i]) | 4);
    } else if (reg == 4) {
        v &= 0xffff;
    } else if (reg == 0x3c) {
        v = (v & 0xff) | 0x100;
    } else {
        return;
    }
    stl_le_p(p, v);
    a7r2_beaune_map(s);
}

static const MemoryRegionOps a7r2_config_ops = {
    .read = a7r2_config_read,
    .write = a7r2_config_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
};

static bool a7r2_get_beaune(Object *obj, Error **errp)
{
    return A7R2_MACHINE(obj)->beaune;
}

static void a7r2_set_beaune(Object *obj, bool value, Error **errp)
{
    A7R2_MACHINE(obj)->beaune = value;
}

static bool a7r2_get_pcie_linkup(Object *obj, Error **errp)
{
    return A7R2_MACHINE(obj)->pcie_linkup;
}

static void a7r2_set_pcie_linkup(Object *obj, bool value, Error **errp)
{
    A7R2_MACHINE(obj)->pcie_linkup = value;
}

static bool a7r2_get_audio_capture(Object *obj, Error **errp)
{
    return A7R2_MACHINE(obj)->audio_capture;
}

static void a7r2_set_audio_capture(Object *obj, bool value, Error **errp)
{
    A7R2_MACHINE(obj)->audio_capture = value;
}

static bool a7r2_get_sd_uhs_u3(Object *obj, Error **errp)
{
    return A7R2_MACHINE(obj)->sd_uhs_u3;
}

static void a7r2_set_sd_uhs_u3(Object *obj, bool value, Error **errp)
{
    A7R2_MACHINE(obj)->sd_uhs_u3 = value;
}

static bool a7r2_get_still_capture(Object *obj, Error **errp)
{
    return A7R2_MACHINE(obj)->still_capture;
}

static void a7r2_set_still_capture(Object *obj, bool value, Error **errp)
{
    A7R2_MACHINE(obj)->still_capture = value;
}

static char *a7r2_get_still_source(Object *obj, Error **errp)
{
    return g_strdup(A7R2_MACHINE(obj)->still_source);
}

static void a7r2_set_still_source(Object *obj, const char *value, Error **errp)
{
    A7R2MachineState *s = A7R2_MACHINE(obj);

    g_free(s->still_source);
    s->still_source = g_strdup(value);
}

static void a7r2_init(MachineState *ms)
{
    A7R2MachineState *s = A7R2_MACHINE(ms);
    MemoryRegion *sysmem = get_system_memory();
    unsigned int ncpu = ms->smp.cpus;
    DeviceState *mp, *dev;
    qemu_irq pic[A7R2_NUM_IRQ - 32];

    if (!s->research_hle) {
        error_report("sony-a7r2: research-hle=on is required for this partial "
                     "board (boot handoff, register files and device replies)");
        exit(1);
    }
    if (ms->ram_size != A7R2_DDR_SIZE) {
        error_report("sony-a7r2: RAM is fixed at 1024M");
        exit(1);
    }
    memory_region_add_subregion(sysmem, A7R2_DDR_BASE, ms->ram);

    /* 16 MiB on-chip memory at PA 0xC0000000 (kernel map_io maps it at
     * VA 0xC0000000 cached and 0xC1000000 uncached).  0xC0005000 is the
     * secondary-CPU release mailbox written by cxd90014_smp_init. */
    memory_region_init_ram(&s->iram, NULL, "a5k.iram", 16 * MiB, &error_fatal);
    memory_region_add_subregion(sysmem, 0xC0000000, &s->iram);

    for (unsigned i = 0; i < ncpu; i++) {
        Object *o = object_new(ms->cpu_type);
        object_property_set_int(o, "reset-cbar", A7R2_PERIPH_BASE,
                                &error_abort);
        /* cxd90014_cpu_resume runs two instructions after its MMU enable
         * from an XN identity section (docs/RE_WARM_RESUME.md 3.3) */
        object_property_set_bool(o, "sctlr-fetch-delay", true,
                                 &error_abort);
        /* The kernel enters in SVC mode from a non-secure-agnostic
         * bootloader; keep EL3 so secure CP15 accesses behave. */
        qdev_realize(DEVICE(o), NULL, &error_fatal);
        s->cpu[i] = ARM_CPU(o);
        qemu_register_reset(a7r2_cpu_reset, s->cpu[i]);
    }

    /* ARM7 sub-CPU SRAM (UDIF "arm7_sram", 16 KiB at PA 0).  The Sony
     * bootloader leaves the NAND geometry at +0x3F00 for lld.ko
     * (boss_lld_direct_get_dev_info_save_sram).  The 13 words below are the
     * real camera's copy, recovered from lld's .bss (VA 0x3f018b78) in the
     * WBI RAM snapshot via its page tables. */
    memory_region_init_ram(&s->arm7_sram, NULL, "a5k.arm7-sram", 16 * KiB,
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
        rom_add_blob_fixed("a5k.nand-devinfo", le, sizeof(le), 0x3F00);

        /* ARM7 NAND firmware already running (SRAM+0x3F40 firm_status = 2):
         * on a cold boot lld.ko never (re)starts the ARM7. */
        uint32_t two = cpu_to_le32(2);
        rom_add_blob_fixed("a5k.arm7-status", &two, 4, 0x3F40);

        /* On-chip RAM left by the bootloader: initial bad-block list and
         * init_param + init_reg_param for nand.ko boot_mode=1/resume.
         * Both read from the real camera (/dev/mem, PA 0xC0000C00 /
         * 0xC0001500, re/device/hwdump/IRAM.BIN): u16 list {0x10 (factory
         * bad block of this unit), 0..5 (boot area)}, init_param[2] = 7. */
        static const uint16_t ibt[16] = {
            0x0010, 0, 1, 2, 3, 4, 5, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
            0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF, 0xFFFF,
        };
        rom_add_blob_fixed("a5k.nand-ibt", ibt, sizeof(ibt), 0xC0000C00);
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
        rom_add_blob_fixed("a5k.nand-initparam", ip, sizeof(ip), 0xC0001500);
    }

    /* Cortex-A5 MPCore private peripherals: same map as A9 MPCore. */
    mp = qdev_new(TYPE_A9MPCORE_PRIV);
    qdev_prop_set_uint32(mp, "num-cpu", ncpu);
    qdev_prop_set_uint32(mp, "num-irq", A7R2_NUM_IRQ);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(mp), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(mp), 0, A7R2_PERIPH_BASE);
    for (unsigned i = 0; i < ncpu; i++) {
        DeviceState *cd = DEVICE(s->cpu[i]);
        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i,
                           qdev_get_gpio_in(cd, ARM_CPU_IRQ));
        sysbus_connect_irq(SYS_BUS_DEVICE(mp), i + ncpu,
                           qdev_get_gpio_in(cd, ARM_CPU_FIQ));
    }
    for (int i = 0; i < A7R2_NUM_IRQ - 32; i++) {
        pic[i] = qdev_get_gpio_in(mp, i);
    }

    sysbus_create_varargs("l2x0", A7R2_L2C_BASE, NULL);

    /* UART0..2 = -serial #1..#3.  UART2 can also be a TCP server
     * (shell-socket=HOST:PORT) for the init shell on ttyAM1. */
    for (int i = 0; i < 3; i++) {
        Chardev *chr = serial_hd(i);
        if (i == 2 && s->shell_socket) {
            if (chr) {
                error_report("sony-a7r2: shell-socket and a third -serial "
                             "both claim UART2");
                exit(1);
            }
            g_autofree char *spec = g_strdup_printf(
                "tcp:%s,server=on,wait=off", s->shell_socket);
            chr = qemu_chr_new("a5k-shell", spec, NULL);
            if (!chr) {
                error_report("shell-socket=%s: cannot create the chardev",
                             s->shell_socket);
                exit(1);
            }
        }
        pl011_create(A7R2_UART_BASE + i * 0x1000, pic[GIC_ID(150 + i)], chr);
    }

    dev = qdev_new("cxd4115-timer");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, A7R2_TIMER_BASE);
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
        /* E0715: the card and slot must both support the 1.8 V switch.
         * 7RM2 experiment limited to SDR50, leaving Wi-Fi unchanged. */
        qdev_prop_set_uint8(h, "uhs", s->sd_uhs_u3 ? UHS_I : 0);
        qdev_prop_set_uint64(h, "capareg", s->sd_uhs_u3 ?
                             0x1057834b4ULL : 0x017834b4);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(h), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(h), 0, 0xF0300000);
        if (s->sd_uhs_u3) {
            a7r2_sd_uhs_init(h, pic[GIC_ID(218)]);
        } else {
            sysbus_connect_irq(SYS_BUS_DEVICE(h), 0, pic[GIC_ID(218)]);
        }
        if (sd) {
            DeviceState *card = qdev_new("sd-card");
            qdev_prop_set_bit(card, "sony-empty-cmd42", s->research_hle);
            if (s->sd_uhs_u3) {
                qdev_prop_set_uint8(card, "speed-class", 10);
                qdev_prop_set_uint8(card, "uhs-speed-grade", 3);
            }
            qdev_prop_set_drive_err(card, "drive", blk_by_legacy_dinfo(sd),
                                    &error_fatal);
            qdev_realize_and_unref(card, qdev_get_child_bus(h, "sd-bus"),
                                   &error_fatal);
        }
    }

    if (s->beaune && (!s->pcie_linkup || s->provision)) {
        error_report("beaune=on requires pcie-linkup=on and an unused PCI window");
        exit(1);
    }
    if (s->pcie_linkup) {
        memory_region_init_io(&s->pcie_dbi, OBJECT(s), &a7r2_pcie_ops, s,
                              "a7r2-pcie-dbi", sizeof(s->pcie_regs));
        memory_region_add_subregion(sysmem, 0xf0100000, &s->pcie_dbi);
        memory_region_init_io(&s->pcie_bridge, OBJECT(s), &a7r2_bridge_ops, s,
                              "a7r2-pcie-bridge", sizeof(s->pcie_bridge_regs));
        memory_region_add_subregion(sysmem, 0x3f000000, &s->pcie_bridge);
        memory_region_init_io(&s->pcie_config, OBJECT(s), &a7r2_config_ops, s,
                              "a7r2-pcie-config", 0x1000);
        memory_region_add_subregion(sysmem, 0x3c000000, &s->pcie_config);
        if (s->beaune) {
            Chardev *peer = qemu_chr_find("beaune");

            memory_region_init_io(&s->beaune_params, OBJECT(s), &beaune_param_ops,
                                  s, "beaune.params", sizeof(s->beaune_data));
            memory_region_set_enabled(&s->beaune_params, false);
            memory_region_add_subregion_overlap(sysmem, 0x40000000,
                                                &s->beaune_params, 3);
            memory_region_init_io(&s->beaune_picture_info, OBJECT(s),
                                  &beaune_picture_ops, s, "beaune.picture-info",
                                  sizeof(s->beaune_picture_data));
            memory_region_set_readonly(&s->beaune_picture_info, true);
            memory_region_set_enabled(&s->beaune_picture_info, false);
            memory_region_add_subregion_overlap(sysmem, 0x40000000,
                                                &s->beaune_picture_info, 3);

            for (unsigned i = 0; i < ARRAY_SIZE(beaune_size); i++) {
                g_autofree char *name = g_strdup_printf("beaune.bar%u", 2 * i);
                MemoryRegion *mr = &s->beaune_mem[i];

                if (i == 0 && peer) {
                    memory_region_init_io(mr, OBJECT(s), &beaune_ops, s,
                                          name, beaune_size[i]);
                } else {
                    memory_region_init_ram(mr, NULL, name,
                                           beaune_size[i] - beaune_offset[i],
                                           &error_fatal);
                }
                memory_region_set_enabled(mr, false);
                memory_region_add_subregion_overlap(sysmem, 0x40000000, mr, i + 1);
            }
            if (peer) {
                s->beaune_irq = pic[GIC_ID(240)];
                qemu_chr_fe_init(&s->beaune_link, peer, &error_fatal);
                qemu_chr_fe_set_handlers(&s->beaune_link, beaune_can_read,
                                         beaune_receive, beaune_event, NULL,
                                         s, NULL, true);
            }
        }
        qemu_register_reset(a7r2_pcie_reset, s);
    }
    if (s->audio_capture) {
        sysbus_create_simple("cxd90014-audio-capture", 0xf3421000, NULL);
        sysbus_create_simple("cxd90014-audio-capture", 0xf3421400, NULL);
    }

    dev = qdev_new("cxd90014-sysctl");
    qdev_prop_set_bit(dev, "sd-present", sd != NULL);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF2915000);

    /* GPIO ports p0..p17; pin IRQs p0.0-14 -> 121+, p0.16 -> 144,
     * p1.0-6 -> 137+ */
    dev = qdev_new("cxd90014-gpio");
    if (!s->lens || !strcmp(s->lens, "none")) {
        s->lens_ekit = false;
    } else if (!strcmp(s->lens, "ekit")) {
        s->lens_ekit = true;
    } else {
        error_report("sony-a7r2: lens=%s: expected none or ekit", s->lens);
        exit(1);
    }
    qdev_prop_set_bit(dev, "lens-attached", s->lens_ekit);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, A7R2_GPIO_BASE);
    for (int pn = 0; pn <= 16; pn++) {
        if (pn == 15) {
            continue;  /* GIC 136 belongs to DFE (4.01 table 0x4419def4) */
        }
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), pn,
                           pic[GIC_ID(pn < 16 ? 121 + pn : 144)]);
    }
    for (int pn = 0; pn <= 6; pn++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 17 + pn, pic[GIC_ID(137 + pn)]);
    }
    s->gpio = dev;
    s->submicro_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7r2_submicro_tick, s);
    if (s->submicro) {
        static const int pins[] = { 16, 15, 13 };

        s->ca_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7r2_ca_tick, s);
        for (unsigned i = 0; i < ARRAY_SIZE(pins); i++) {
            qdev_connect_gpio_out_named(dev, "out", 7 * 32 + pins[i],
                qemu_allocate_irq(a7r2_ca_pin, s, pins[i]));
        }
    }
    /* power-off line p0.10 -> sub-micro (power cycle / power off) */
    if (!s->poff || !strcmp(s->poff, "auto")) {
        s->poff_mode = A7R2_POFF_AUTO;
    } else if (!strcmp(s->poff, "restart")) {
        s->poff_mode = A7R2_POFF_RESTART;
    } else if (!strcmp(s->poff, "off")) {
        s->poff_mode = A7R2_POFF_OFF;
    } else {
        error_report("sony-a7r2: poff=%s: expected auto, restart or off",
                     s->poff);
        exit(1);
    }
    /* camera off = suspended VM; power-on through the wakeup path */
    qemu_register_wakeup_support();
    s->wakeup.notify = a7r2_power_wakeup;
    qemu_register_wakeup_notifier(&s->wakeup);
    s->suspend.notify = a7r2_power_suspended;
    qemu_register_suspend_notifier(&s->suspend);
    s->poff_t = timer_new_ns(QEMU_CLOCK_VIRTUAL, a7r2_poff_cycle, s);
    qdev_connect_gpio_out_named(dev, "out", 0 * 32 + A7R2_POFF_PIN,
                                qemu_allocate_irq(a7r2_poff_line, s, 0));

    /* ADC units 0/1 (resistor-ladder keys, zoom lever), GIC 215/216 */
    for (int u = 0; u < 2; u++) {
        s->adc[u] = sysbus_create_simple("cxd90014-adc",
                                         0xF2406000 + u * 0x1000,
                                         pic[GIC_ID(215 + u)]);
    }
    /* IMX251 GetImagerTemperature (43545358) reads unit 1, channel 11.
     * A 10k thermistor at 25 C with a 4.7k series resistor gives 696.
     * Full scale means an open circuit (return 5). Keep key inputs idle. */
    cxd90014_adc_set_default(s->adc[1], 11, 696);

    /* control-wheel TPU counter (docs/RE_WHEEL_ZOOM_DATE.md 1) */
    s->jog = qdev_new(TYPE_CXD90014_JOG);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(s->jog), &error_fatal);
    sysbus_mmio_map_overlap(SYS_BUS_DEVICE(s->jog), 0, 0xF2404000, 0);

    /* camera buttons from the host keyboard (after GPIO and ADC exist) */
    qemu_input_handler_activate(
        qemu_input_handler_register(NULL, &a7r2_key_handler));

    /* SIO ch0..4, GIC 201..205; sub-micro link on ch0 (frames) / ch3 */
    dev = qdev_new("cxd90014-sio");
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    if (s->submicro) {
        gsize flen;
        const char *fn = s->submicro_file ? s->submicro_file :
                         "emulator/data/submicro_frames.bin";
        if (!g_file_get_contents(fn, (gchar **)&s->submicro_frames, &flen,
                                 NULL) || flen < 256) {
            error_report("sony-a7r2: submicro frames %s missing", fn);
            exit(1);
        }
        if (sd) {
            a7r2_submicro_card_inserted(s->submicro_frames);
        }
        /* the power lever starts ON (snapshot byte 28 bit 0 = 1) */
        s->lever_on = true;
        a7r2_submicro_front_key(s, A7R2_LEVER_BIT, true);
        cxd90014_sio_attach(dev, 0, a7r2_submicro_xfer, s);
        cxd90014_sio_attach(dev, 1, a7r2_submicro_xfer, s);
        cxd90014_sio_attach(dev, 3, a7r2_submicro_xfer, s);
    }
    cxd90014_sio_attach(dev, 4, a7r2_sio4_xfer, s);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF2405000);
    for (int c = 0; c < 5; c++) {
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), c, pic[GIC_ID(201 + c)]);
    }

    /* NFC dynamic tag: SIO2, SW P7.10, SEL P7.14, RFDET P0.8, data-ready
     * IRQ GIC 125 (docs/RE_NFC.md section 4); nfc=ID = virtual phone */
    {
        Chardev *nfc_chr = NULL;
        if (s->nfc) {
            nfc_chr = qemu_chr_find(s->nfc);
            if (!nfc_chr) {
                error_report("sony-a7r2: nfc=%s: no such -chardev", s->nfc);
                exit(1);
            }
        }
        a5k_nfc_create(dev, s->gpio, pic[GIC_ID(125)], nfc_chr);
    }

    /* VPH display controller + SYSV frame timer: panel = console 0, HDMI
     * line output = console 1 (HMP: screendump FILE vph 1) */
    if (s->still_capture) {
        s->still = cxd90014_still_new(s->still_source, &error_fatal);
        cxd90014_still_set_movie(s->still, &s->movie_scene);
    } else if (s->still_source && *s->still_source) {
        error_report("still-source requires still-capture=on");
        exit(1);
    }
    dev = qdev_new("cxd90014-vph");
    qdev_prop_set_bit(dev, "pal-timing", true);
    qdev_prop_set_bit(dev, "uyvy-by-shape", s->still_capture);
    qdev_set_id(dev, g_strdup("vph"), &error_fatal);
    if (s->osd) {
        qdev_prop_set_string(dev, "osd", s->osd);
    }
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3440000);
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, 0xF3402000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(98)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1, pic[GIC_ID(101)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 2, pic[GIC_ID(102)]);
    s->syshs_irq = pic[GIC_ID(99)];
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 3, s->beaune ?
                       qemu_allocate_irq(beaune_vsync, s, 0) : s->syshs_irq);

    /* timing-event selector 0xF3C30000, IRQ 83 (8 ch) / 84 (10 src) */
    DeviceState *vph = dev;
    s->movie_vph = vph;
    dev = qdev_new("cxd90014-evsel");
    /* engine frame event (source 29) is driven by the SYSV V clock */
    qdev_prop_set_bit(dev, "ext-vd", true);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
    DeviceState *evsel = dev;
    sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3C30000);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(83)]);
    sysbus_connect_irq(SYS_BUS_DEVICE(dev), 1, pic[GIC_ID(84)]);

    /* MDMA1 is also the RC strip loader. Map both DMA units below. */
    DeviceState *rc_mdma = qdev_new("cxd90014-mdma");

    /* ---- camera front end (docs/RE_SENSOR_ISP.md §4.a) ---- */
    {
        DeviceState *dfe = qdev_new("cxd90014-dfe");
        SysBusDevice *bus = SYS_BUS_DEVICE(dfe);
        DeviceState *vd = qdev_new("split-irq");

        sysbus_realize_and_unref(bus, &error_fatal);
        sysbus_mmio_map(bus, 0, 0xFC01F000);
        sysbus_mmio_map(bus, 1, 0xFC0A1000);
        sysbus_mmio_map(bus, 2, 0xFC099000);
        sysbus_mmio_map(bus, 3, 0xFC0F0000);
        sysbus_mmio_map(bus, 4, 0xFC0A0000);
        sysbus_mmio_map(bus, 5, 0xFC01D000);
        sysbus_connect_irq(bus, 0, pic[GIC_ID(136)]);

        /* Accept the old starts before signalling the next frame. */
        qdev_prop_set_uint16(vd, "num-lines", 2);
        qdev_realize_and_unref(vd, NULL, &error_fatal);
        qdev_connect_gpio_out(vph, 0, qdev_get_gpio_in(vd, 0));
        qdev_connect_gpio_out(vd, 0, qdev_get_gpio_in_named(dfe, "frame", 0));
        qdev_connect_gpio_out(vd, 1, qdev_get_gpio_in(evsel, 0));

        /* P2S table at 0x43c8ce04 has two more units behind DFE. */
        for (int i = 0; i < 2; i++) {
            DeviceState *p2s = qdev_new("cxd90014-p2s");

            qdev_prop_set_bit(p2s, "dfe", true);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(p2s), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(p2s), 0, 0xFC088000 + i * 0x1000);
            sysbus_connect_irq(SYS_BUS_DEVICE(p2s), 0, qdev_get_gpio_in(dfe, i));
        }

        /* P2S sensor register writer, IRQ 38 */
        dev = qdev_new("cxd90014-p2s");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3C00000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(38)]);

        /* SIF sync-code counters, clocked by the input unit's frames */
        DeviceState *sif = qdev_new("cxd90014-sif");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(sif), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(sif), 0, 0xF3122000);

        /* AIF channel groups of the camera pipeline: table 0x43B278D4
         * {base, channels}; the CamCore unit groups follow their unit's
         * frame end, the others complete after a delay.  irq1/irq3 = GIC
         * line of channel 1 / 3 (0 = none): ISRs 438CB804.. watch these
         * channels' status nibbles (RC objects, docs/RE_SENSOR_ISP.md §7.1) */
        static const struct { hwaddr base; int nch, irq1, irq3; } aifg[] = {
            { 0xF3002000, 6 }, { 0xF3102000, 6 }, { 0xF3131000, 1 },
            { 0xF3020000, 4 }, { 0xF3041000, 2 },
            { 0xF3881000, 4, 40, 41 }, { 0xF3891000, 4, 42, 43 },
            { 0xF3981000, 4, 44, 45 }, { 0xF30A1000, 2, 46 },
            { 0xF30B1000, 2, 47 }, { 0xF31A1000, 2, 48 },
            { 0xF31B1000, 2, 49 }, { 0xF31C1000, 2, 50 },
            { 0xF3811000, 3 }, { 0xF3911000, 3 },
            { 0xF3800000, 5 }, { 0xF3900000, 5 }, { 0xF31D0000, 3 },
        };
        DeviceState *aif[ARRAY_SIZE(aifg)];
        DeviceState *rc_output[2] = { NULL, NULL };
        for (int i = 0; i < ARRAY_SIZE(aifg); i++) {
            aif[i] = qdev_new("cxd90014-aif");
            cxd90014_aif_set_scene(aif[i], &s->movie_scene);
            qdev_prop_set_uint64(aif[i], "base", aifg[i].base);
            qdev_prop_set_uint32(aif[i], "nch", aifg[i].nch);
            qdev_prop_set_bit(aif[i], "frame-sync", i < 2);
            if (s->still && aifg[i].base == 0xF3102000) {
                cxd90014_aif_set_raw(aif[i], cxd90014_still_raw, s->still);
            }
            qdev_prop_set_bit(aif[i], "m2m", s->still_capture &&
                              aifg[i].base >= 0xF30A1000 &&
                              aifg[i].base <= 0xF31C1000);
            /* As in Kagander's A6000 model, the still VFX/SRC strip
             * transfers must finish before the next strip is issued.
             * 100 us is an HLE timing assumption. */
            if (s->still_capture &&
                (aifg[i].base == 0xF3800000 || aifg[i].base == 0xF3900000 ||
                 (aifg[i].base >= 0xF30A1000 &&
                  aifg[i].base <= 0xF31C1000))) {
                qdev_prop_set_uint32(aif[i], "delay-us", 100);
            }
            if (aifg[i].base == 0xF3881000) {
                /* RC output ch26 = nibble 3 writes the ch51 live-view
                 * buffer; debug lv-source frames go there only
                 * (docs/RE_LIVEVIEW_IMAGE.md §2.1, §4) */
                qdev_prop_set_int32(aif[i], "lv-ch", 3);
                qdev_prop_set_uint32(aif[i], "lv-ram-size", 0x40000000);
            }
            sysbus_realize_and_unref(SYS_BUS_DEVICE(aif[i]), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(aif[i]), 0, aifg[i].base);
            if (s->still_capture) {
                unsigned side = (aifg[i].base >> 20) & 1;

                switch (aifg[i].base) {
                case 0xF3800000:
                case 0xF3900000:
                    cxd90014_aif_set_vdo(aif[i], beaune_vdo_frame, s, side);
                    break;
                case 0xF3881000:
                case 0xF3981000:
                    rc_output[side] = aif[i];
                    break;
                case 0xF3811000:
                case 0xF3911000:
                    /* SPICA input selector 2/3 consumes RC output 2. */
                    cxd90014_aif_set_rc(aif[i], rc_output[side], rc_mdma, side);
                    break;
                }
            }
            if (aifg[i].irq1) {
                sysbus_connect_irq(SYS_BUS_DEVICE(aif[i]), 1,
                                   pic[GIC_ID(aifg[i].irq1)]);
            }
            if (aifg[i].irq3) {
                sysbus_connect_irq(SYS_BUS_DEVICE(aif[i]), 3,
                                   pic[GIC_ID(aifg[i].irq3)]);
            }
        }

        /* IDT develop/FOPD control 0xF3020400 (IRQ 72), its frame ends on
         * the completion of AIF group 0xF3020000 = aif[3]; OPD units
         * 0xF3030000 (IRQs 67-70).  docs/RE_RAW_DEVELOP.md §7.2-§7.3 */
        dev = qdev_new("cxd90014-idt");
        qdev_prop_set_bit(dev, "ungated", true);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3020400);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(72)]);
        qdev_connect_gpio_out_named(aif[3], "done", 0,
                                    qdev_get_gpio_in(dev, 0));
        /* PRE status/enable at +4/+8 (4370c60c..4370c644).
         * IRQ 73 is dispatched by 4370c4b0 after the AIF job. */
        dev = qdev_new("cxd90014-pre");
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3040000);
        sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(73)]);
        qdev_connect_gpio_out_named(aif[4], "done", 0,
                                    qdev_get_gpio_in(dev, 0));

        /* APL DMA (436fec5c) and ZMA (43c0d6bc/43c0d6d0).
         * Share the RC live-view test source with the APL monitor path. */
        for (int u = 0; u < 2; u++) {
            dev = qdev_new("cxd90014-ppu");
            qdev_prop_set_uint32(dev, "index", u);
            if (s->still_capture) {
                object_property_set_link(OBJECT(dev), "preview", OBJECT(aif[5]),
                                         &error_fatal);
            }
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3850000 + u * 0x100000);
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(74 + u)]);

            dev = qdev_new("cxd90014-zma");
            qdev_prop_set_uint32(dev, "index", u);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3810000 + u * 0x100000);
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0, pic[GIC_ID(81 + u)]);
        }
        dev = qdev_new("cxd90014-opd");
        qdev_prop_set_bit(dev, "still-grid", true);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF3030000);
        for (int k = 0; k < 4; k++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), k, pic[GIC_ID(67 + k)]);
        }

        /* CamCore "Pig" frame/IRQ blocks: unit 0 (IRQ 36), unit 1 (37),
         * input unit 0xF3120000 (35). The second Iif, selected through
         * 0x44002f20 -> 0x43f78ee0 in 4.01, shares the input window. */
        static const struct { hwaddr base; int irq; } pig[] = {
            { 0xF3000000, 36 }, { 0xF3100000, 37 }, { 0xF3120000, 35 },
        };
        for (int i = 0; i < ARRAY_SIZE(pig); i++) {
            dev = qdev_new("cxd90014-campig");
            qdev_prop_set_uint64(dev, "base", pig[i].base);
            /* Sgc1 SG + Iif, docs/RE_CAPTURE_COMPLETION.md §5 */
            qdev_prop_set_bit(dev, "input-unit", pig[i].irq == 35);
            qdev_prop_set_bit(dev, "second-input", pig[i].irq == 35);
            /* 4.01 starts Iif on all three units. Only the input unit
             * generates SG. Its 750 x 1920 and 800 x 1800 rasters both
             * take 1,440,000 clocks per 40,000 us PAL frame. The clock
             * and the Iif time limit are inferred timings. */
            qdev_prop_set_uint32(dev, "sg-clock-hz", 36000000);
            qdev_prop_set_uint32(dev, "iif-max-us", 5000);
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
            sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, pig[i].base);
            if (pig[i].irq == 35) {
                sysbus_mmio_map(SYS_BUS_DEVICE(dev), 1, 0xF3121000);
            }
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), 0,
                               pic[GIC_ID(pig[i].irq)]);
            qdev_connect_gpio_out(dev, 0, i < 2 ?
                                  qdev_get_gpio_in(aif[i], 0) :
                                  qdev_get_gpio_in(sif, 0));
            if (i == 2) {
                for (int mode = 0; mode < 2; mode++) {
                    qdev_connect_gpio_out_named(dev, "raster", mode,
                        qdev_get_gpio_in_named(dfe, "raster", mode));
                }
            }
        }
    }

    /* ---- SA DSP cores (docs/RE_SA_DSP.md §5) ----
     * Four cores with A/B/C interrupts. Optional JPEG command handling
     * on ZMA0/1. ID strings from the task-44 compare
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
            if (i < 2 && s->still_capture) {
                cxd90014_sa_set_command_hle(dev, cxd90014_zima_command,
                                            cxd90014_zima_new(i, s->still));
            }
            sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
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
    dev = qdev_new("a5k-fbview");
    object_property_add_child(OBJECT(ms), "fbview", OBJECT(dev));
    object_property_set_str(OBJECT(dev), "fb", s->fb ? s->fb :
                            "0x8F758000,640,480,1280,rgb565", &error_fatal);
    sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);

    /* av-cam memory DMA, 2 x 8 channels, GIC 173..188 */
    for (int u = 0; u < 2; u++) {
        dev = u ? rc_mdma : qdev_new("cxd90014-mdma");
        qdev_prop_set_bit(dev, "rc-lists", u == 1 && s->still_capture);
        sysbus_realize_and_unref(SYS_BUS_DEVICE(dev), &error_fatal);
        sysbus_mmio_map(SYS_BUS_DEVICE(dev), 0, 0xF0102000 + u * 0x1000);
        for (int c = 0; c < 8; c++) {
            sysbus_connect_irq(SYS_BUS_DEVICE(dev), c,
                               pic[GIC_ID(173 + u * 8 + c)]);
        }
        if (u == 0 && s->lens_ekit) {
            /*
             * E-mount lens HLE (docs/RE_LENS_EMOUNT.md 9.7): UART1 bytes
             * through mdma ch0/ch1, handshake P5.4 -> P0.5, P2.11 -> P2.10
             */
            DeviceState *mdma = dev;
            s->lens_dev = qdev_new("a5k-lens");
            qdev_prop_set_bit(s->lens_dev, "short-pulse", true);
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

    /* DDR controller (IRAM sleep code, docs/RE_REBOOT.md 4.3) */
    sysbus_create_simple("cxd90014-ddrc", 0xF0104000, NULL);

    /* DMP SMAPH-S30 GPU (grm_gles.ko + libObj rm_*), GIC 76 */
    sysbus_create_simple("dmp-smaph-s30", 0xF1000000, pic[GIC_ID(76)]);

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
    a7r2_regfile("io-f0", 0xF0000000, 0x08000000);
    /* A7R2 0xF3C08000 block (counter/latch): av-cam @0x437246c0 writes 1 to
     * +0x1E0 and spins until it self-clears to 0. */
    a7r2_regfile_ex("a7r2-f3c08", 0xF3C08000, 0x1000, NULL, "0x1e0=0x1", -500);
    a7r2_regfile("io-f8", 0xF8000000, 0x00100000);
    a7r2_regfile("io-fa", 0xFA000000, 0x04000000);
    a7r2_regfile("io-38", 0x38000000, 0x00100000);
    create_unimplemented_device("a5k.nandc", 0x10000000, 0x10000);

    /* USB device side (docs/RE_USB_DEVICE_CONTROLLER.md): F_USB20HDC UDC
     * 0xF0210000 (GIC 227), its HDMAC 0xF0204000 (GIC 228/229, error only)
     * and the VBUS/ID glue 0xF2920000 (+0x10, GIC 232/233).  The A5KU
     * virtual cable is the device's "chardev" (usb-socket=HOST:PORT, or
     * -global cxd90014-usbhdc.chardev=ID); no client = no cable. */
    dev = qdev_new("cxd90014-usbhdc");
    object_property_add_child(OBJECT(ms), "usbhdc", OBJECT(dev));
    if (s->usb_socket) {
        g_autofree char *spec = g_strdup_printf(
            "tcp:%s,server=on,wait=off", s->usb_socket);
        Chardev *chr = qemu_chr_new("a5k-usb", spec, NULL);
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
     * QEMU console 1 (docs/RE_HDMI.md section 4.2). */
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

    a7r2_wifi_init(s, pic);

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
        prov_len = get_image_size(s->provision);
        if (prov_len <= 0 || prov_len > 0x3F000000) {
            error_report("sony-a7r2: bad provision image %s", s->provision);
            exit(1);
        }
        /* layout: +0 "A5KP" magic, +4 image length, +0x1000 image */
        memory_region_init_rom(&s->prov_rom, NULL, "a5k.provision",
                               ROUND_UP(prov_len, 4096) + 0x1000,
                               &error_fatal);
        memory_region_add_subregion(sysmem, 0x40000000, &s->prov_rom);
        uint8_t *rp = memory_region_get_ram_ptr(&s->prov_rom);
        memcpy(rp, "A5KP", 4);
        stl_le_p(rp + 4, prov_len);
        if (load_image_size(s->provision, rp + 0x1000,
                            prov_len) != prov_len) {
            error_report("sony-a7r2: cannot read %s", s->provision);
            exit(1);
        }
    }

    /* preload=FILE@ADDR[;FILE@ADDR...]: raw images placed in RAM before
     * the kernel starts (bootloader duties, see docs/BOOT.md) */
    if (s->preload) {
        g_auto(GStrv) items = g_strsplit(s->preload, ";", -1);
        for (int i = 0; items[i]; i++) {
            char *at = strrchr(items[i], '@');
            uint64_t addr;
            if (!at || qemu_strtou64(at + 1, NULL, 0, &addr) < 0) {
                error_report("sony-a7r2: bad preload item '%s'", items[i]);
                exit(1);
            }
            *at = 0;
            if (load_image_targphys(items[i], addr, 64 * MiB) < 0) {
                error_report("sony-a7r2: cannot preload %s", items[i]);
                exit(1);
            }
        }
    }

    /*
     * Hand-off word 0x800210E4 (read by udate_init_clock through Backup
     * 0x00FA00A5; docs/RE_RTC.md sections 2, 5, 7.3).  The factory page in
     * data/handoff_80021000.bin has 1, which makes udate mark the clock
     * UNSET and libObj start the first-boot area/date/time setup on every
     * boot.  A normal power-on with a retained clock presents 0
     * [hypothesis: the bootloader derives it from the micro's "RTC lost"
     * status]; rtc-lost=on keeps 1 (backup battery lost).  The preloaded
     * ROM blob is patched, so every reset presents the same value.
     */
    {
        uint32_t *w = rom_ptr(A7R2_HANDOFF_RTC_LOST, 4);
        if (w) {
            *w = cpu_to_le32(s->rtc_lost ? 1 : 0);
        } else if (s->rtc_lost) {
            error_report("sony-a7r2: rtc-lost=on needs the hand-off page "
                         "(preload=...@0x80021000)");
            exit(1);
        }
    }

    /* ---- load firmware images ----
     * Kernel, initrd and the kemco command line are (re)written on every
     * reset by a7r2_boot_reset() (none of them lies in a ROM blob):
     *  - stage 2: the loader descriptor "A5KB" at PA 0x80027000 is valid ->
     *    the kernel/initrd that stage 1 read from the emulated NAND are
     *    moved into place (what the Sony bootloader does);
     *  - otherwise (power-on, reboot): boot -kernel with the stage-1 loader
     *    initramfs (-M ...,loader=) or the -initrd given. */
    if (!ms->kernel_filename) {
        error_report("sony-a7r2: -kernel vmlinux.bin is required");
        exit(1);
    }
    gsize len;
    if (!g_file_get_contents(ms->kernel_filename, (gchar **)&s->kernel,
                             &len, NULL)) {
        error_report("sony-a7r2: cannot load kernel %s", ms->kernel_filename);
        exit(1);
    }
    s->kernel_len = len;
    const char *ird = s->loader ? s->loader : ms->initrd_filename;
    if (ird) {
        if (!g_file_get_contents(ird, (gchar **)&s->initrd, &len, NULL) ||
            len > 8 * MiB) {
            error_report("sony-a7r2: cannot load initrd %s", ird);
            exit(1);
        }
        s->initrd_len = len;
    }
    g_autofree char *dbg = NULL;
    const char *cmd = a7r2_default_cmdline;
    const char *con = a7r2_console_token(s);
    if (ms->kernel_cmdline && *ms->kernel_cmdline) {
        cmd = ms->kernel_cmdline;
    } else if (con) {
        g_autoptr(GString) g = g_string_new(a7r2_default_cmdline);
        g_string_replace(g, "console=ttynull", con, 1);
        dbg = g_string_free(g_steal_pointer(&g), false);
        cmd = dbg;
    }
    if (prov_len) {
        s->cmdline = g_strdup_printf("%s a5k.provlen=0x%" PRIx64, cmd, prov_len);
    } else {
        s->cmdline = g_strdup(cmd);
    }
    /*
     * shoot-mode=<name>: there is no mode-dial hardware (docs/RE_MODE_DIAL.md);
     * the shooting mode is a soft dial persisted in Backup (exposure-mode
     * 0x1070009, dial position 0x10708BF), read live by getRecViewFromDial and
     * applied by the on-screen mode-dial selector via
     * requestModelExecute("model/CAMERA", 0x10, {0x12A}).  The board cannot
     * write Backup, so it passes the values the selector would have written to
     * the stage-1 loader, which sets them in the RAM Backup copy
     * (a5kcopy -bkset) exactly like the persisted dial.  Default unset = stock
     * (token absent, cmdline byte-identical). */
    if (s->shoot_mode_set) {
        char *old = s->cmdline;
        s->cmdline = g_strdup_printf("%s a5kmodeset=%02x%02x", old,
                                     s->shoot_mode_enum, s->shoot_mode_dial);
        g_free(old);
    }
    a7r2_write_atags(s->cmdline, s->initrd_len);
    s->init_done.notify = a7r2_init_done;
    qemu_add_machine_init_done_notifier(&s->init_done);
    a7r2_write_stub();
    a7r2_write_smp_stub();
}

static bool a7r2_get_warmres(Object *o, Error **errp)
{
    return A7R2_MACHINE(o)->warm_resume;
}

static void a7r2_set_warmres(Object *o, bool v, Error **errp)
{
    A7R2_MACHINE(o)->warm_resume = v;
}

static bool a7r2_get_wifi(Object *o, Error **errp)
{
    return !A7R2_MACHINE(o)->wifi_off;
}

static void a7r2_set_wifi(Object *o, bool v, Error **errp)
{
    A7R2_MACHINE(o)->wifi_off = !v;
}

static bool a7r2_get_rtclost(Object *o, Error **errp)
{
    return A7R2_MACHINE(o)->rtc_lost;
}

static void a7r2_set_rtclost(Object *o, bool v, Error **errp)
{
    A7R2_MACHINE(o)->rtc_lost = v;
}

static char *a7r2_get_wbisnap(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->wbi_snapshot);
}
static void a7r2_set_wbisnap(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->wbi_snapshot);
    A7R2_MACHINE(o)->wbi_snapshot = g_strdup(v);
}

static char *a7r2_get_nfc(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->nfc);
}

static void a7r2_set_nfc(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->nfc);
    A7R2_MACHINE(o)->nfc = g_strdup(v);
}

static char *a7r2_get_usbsock(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->usb_socket);
}

static void a7r2_set_usbsock(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->usb_socket);
    A7R2_MACHINE(o)->usb_socket = g_strdup(v);
}

static char *a7r2_get_lens(Object *o, Error **errp)
{
    A7R2MachineState *s = A7R2_MACHINE(o);
    return g_strdup(s->lens ? s->lens : "none");
}

static void a7r2_set_lens(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->lens);
    A7R2_MACHINE(o)->lens = g_strdup(v);
}

static bool a7r2_get_dbgcon(Object *o, Error **errp)
{
    return A7R2_MACHINE(o)->debug_console;
}

static void a7r2_set_dbgcon(Object *o, bool v, Error **errp)
{
    A7R2_MACHINE(o)->debug_console = v;
}

static char *a7r2_get_console(Object *o, Error **errp)
{
    A7R2MachineState *s = A7R2_MACHINE(o);
    return g_strdup(s->console ? s->console : "ttynull");
}

static void a7r2_set_console(Object *o, const char *v, Error **errp)
{
    if (strcmp(v, "ttynull") && strcmp(v, "ttyAM1") && strcmp(v, "ttyAM0")) {
        error_setg(errp, "console=%s: expected ttynull, ttyAM1 or ttyAM0", v);
        return;
    }
    g_free(A7R2_MACHINE(o)->console);
    A7R2_MACHINE(o)->console = g_strdup(v);
}

static char *a7r2_get_shellsock(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->shell_socket);
}

static void a7r2_set_shellsock(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->shell_socket);
    A7R2_MACHINE(o)->shell_socket = g_strdup(v);
}

static char *a7r2_get_smcf(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->submicro_file);
}

static void a7r2_set_smcf(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->submicro_file);
    A7R2_MACHINE(o)->submicro_file = g_strdup(v);
}

/*
 * Debug only: "submicro-poke" = "IDX=VAL" patches one byte of the replayed
 * slot-A frame at run time (qom-set /machine submicro-poke 30=0x08), CRC
 * recomputed.  Used to locate which slot-A fields carry which inputs; never
 * set by default.
 */
/* "hdmi" can be changed at run time (qom-set /machine hdmi on): hot-plug */
static bool a7r2_get_hdmi(Object *o, Error **errp)
{
    return A7R2_MACHINE(o)->hdmi;
}

static void a7r2_set_hdmi(Object *o, bool v, Error **errp)
{
    A7R2MachineState *s = A7R2_MACHINE(o);
    s->hdmi = v;
    if (s->hdmi_tx) {
        object_property_set_bool(OBJECT(s->hdmi_tx), "hpd", v, errp);
        object_property_set_bool(OBJECT(s->cec), "connected", v, errp);
    }
}

static char *a7r2_get_hdmiedid(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->hdmi_edid);
}

static void a7r2_set_hdmiedid(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->hdmi_edid);
    A7R2_MACHINE(o)->hdmi_edid = g_strdup(v);
}

static char *a7r2_get_smpoke(Object *o, Error **errp)
{
    return g_strdup("");
}

static void a7r2_set_smpoke(Object *o, const char *v, Error **errp)
{
    A7R2MachineState *s = A7R2_MACHINE(o);
    char *e;
    unsigned long idx = strtoul(v, &e, 0);
    if (*e != '=' || idx >= 126 || !s->submicro_frames) {
        error_setg(errp, "submicro-poke: expected IDX=VAL, IDX < 126");
        return;
    }
    s->submicro_frames[idx] = strtoul(e + 1, NULL, 0);
    a7r2_submicro_crc(s->submicro_frames);
}

/* Debug only: "gpio-poke" = "PORT.PIN=LEVEL" drives an external GPIO input
 * (qom-set /machine gpio-poke 0.1=1); used to identify unmodelled inputs. */
static char *a7r2_get_gpoke(Object *o, Error **errp)
{
    return g_strdup("");
}

static void a7r2_set_gpoke(Object *o, const char *v, Error **errp)
{
    A7R2MachineState *s = A7R2_MACHINE(o);
    unsigned port, pin, level;
    if (sscanf(v, "%u.%u=%u", &port, &pin, &level) != 3 || port >= 18 ||
        pin >= 32 || !s->gpio) {
        error_setg(errp, "gpio-poke: expected PORT.PIN=LEVEL");
        return;
    }
    qemu_set_irq(qdev_get_gpio_in(s->gpio, port * 32 + pin), level);
}

static bool a7r2_get_smc(Object *o, Error **errp)
{
    return A7R2_MACHINE(o)->submicro;
}

static void a7r2_set_smc(Object *o, bool v, Error **errp)
{
    A7R2_MACHINE(o)->submicro = v;
}

static char *a7r2_get_fb(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->fb);
}

static void a7r2_set_fb(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->fb);
    A7R2_MACHINE(o)->fb = g_strdup(v);
}

static char *a7r2_get_osd(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->osd);
}

static void a7r2_set_osd(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->osd);
    A7R2_MACHINE(o)->osd = g_strdup(v);
}

static char *a7r2_get_loader(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->loader);
}

static void a7r2_set_loader(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->loader);
    A7R2_MACHINE(o)->loader = g_strdup(v);
}

static char *a7r2_get_poff(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->poff);
}

static void a7r2_set_poff(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->poff);
    A7R2_MACHINE(o)->poff = g_strdup(v);
}

/*
 * shoot-mode: the a7r2 has no physical mode dial; the shooting mode is a soft
 * dial.  Each name maps to the pair the on-screen mode-dial selector
 * (viewUnified8 ViewModeDialGuide / PAS_ModeDial) persists: the exposure-mode
 * enum (Backup 0x1070009, = model/CAMERA param 0x12A) and the dial position
 * (Backup 0x10708BF, mapped to the RecView by getRecViewFromDial).  Values are
 * from the selector's own writes (viewUnified8 sub_2B8C8 cases 0x1C..0x20);
 * p (enum 1) and m (enum 4) are verified on the OSD, a/s inferred from the
 * P-A-S-M case order, scn (enum 6) is the camera's default.  docs/RE_MODE_DIAL.md.
 */
static const struct {
    const char *name;
    uint8_t exp_enum;   /* Backup 0x1070009 */
    uint8_t dial_pos;   /* Backup 0x10708BF */
} a7r2_shoot_modes[] = {
    { "p",   1, 2 },    /* Program Auto      (verified: OSD "P")  */
    { "a",   2, 3 },    /* Aperture Priority (inferred)           */
    { "s",   3, 4 },    /* Shutter Priority  (inferred)           */
    { "m",   4, 5 },    /* Manual Exposure   (verified: OSD "M")  */
    { "scn", 6, 1 },    /* Scene Selection   (verified: default)  */
};

static char *a7r2_get_shootmode(Object *o, Error **errp)
{
    A7R2MachineState *s = A7R2_MACHINE(o);
    return g_strdup(s->shoot_mode ? s->shoot_mode : "");
}

static void a7r2_set_shootmode(Object *o, const char *v, Error **errp)
{
    A7R2MachineState *s = A7R2_MACHINE(o);

    for (size_t i = 0; i < ARRAY_SIZE(a7r2_shoot_modes); i++) {
        if (!strcasecmp(v, a7r2_shoot_modes[i].name)) {
            g_free(s->shoot_mode);
            s->shoot_mode = g_strdup(a7r2_shoot_modes[i].name);
            s->shoot_mode_enum = a7r2_shoot_modes[i].exp_enum;
            s->shoot_mode_dial = a7r2_shoot_modes[i].dial_pos;
            s->shoot_mode_set = true;
            return;
        }
    }
    error_setg(errp, "shoot-mode=%s: expected p, a, s, m or scn", v);
}

static char *a7r2_get_preload(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->preload);
}

static void a7r2_set_preload(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->preload);
    A7R2_MACHINE(o)->preload = g_strdup(v);
}

static char *a7r2_get_nand(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->nand_file);
}

static void a7r2_set_nand(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->nand_file);
    A7R2_MACHINE(o)->nand_file = g_strdup(v);
}

static char *a7r2_get_prov(Object *o, Error **errp)
{
    return g_strdup(A7R2_MACHINE(o)->provision);
}

static void a7r2_set_prov(Object *o, const char *v, Error **errp)
{
    g_free(A7R2_MACHINE(o)->provision);
    A7R2_MACHINE(o)->provision = g_strdup(v);
}

static bool a7r2_get_research_hle(Object *o, Error **errp)
{
    return A7R2_MACHINE(o)->research_hle;
}

static void a7r2_set_research_hle(Object *o, bool value, Error **errp)
{
    A7R2_MACHINE(o)->research_hle = value;
}

static void a7r2_class_init(ObjectClass *oc, const void *data)
{
    MachineClass *mc = MACHINE_CLASS(oc);

    object_class_property_add_bool(oc, "research-hle", a7r2_get_research_hle,
                                   a7r2_set_research_hle);
    object_class_property_set_description(oc, "research-hle",
        "Allow partial boot, register and peripheral models (required, default off)");
    object_class_property_add_bool(oc, "submicro", a7r2_get_smc, a7r2_set_smc);
    object_class_property_set_description(oc, "submicro",
        "Sub-micro (power micro) HLE replaying the real camera's frames");
    object_class_property_add_str(oc, "submicro-frames", a7r2_get_smcf,
                                  a7r2_set_smcf);
    object_class_property_add_str(oc, "gpio-poke", a7r2_get_gpoke,
                                  a7r2_set_gpoke);
    object_class_property_set_description(oc, "gpio-poke",
        "Debug: PORT.PIN=LEVEL drives an external GPIO input");
    object_class_property_add_str(oc, "submicro-poke", a7r2_get_smpoke,
                                  a7r2_set_smpoke);
    object_class_property_set_description(oc, "submicro-poke",
        "Debug: IDX=VAL patches a byte of the replayed slot-A frame");
    object_class_property_add_str(oc, "fb", a7r2_get_fb, a7r2_set_fb);
    object_class_property_add_str(oc, "osd", a7r2_get_osd, a7r2_set_osd);
    object_class_property_set_description(oc, "fb",
        "Debug frame-buffer view: addr,w,h,stride,fmt[;...]");
    object_class_property_add_str(oc, "loader", a7r2_get_loader,
                                  a7r2_set_loader);
    object_class_property_set_description(oc, "loader",
        "Stage-1 loader initramfs (bootloader NAND duties), see docs/BOOT.md");
    object_class_property_add_str(oc, "poff", a7r2_get_poff, a7r2_set_poff);
    object_class_property_set_description(oc, "poff",
        "auto|restart|off: what the sub-micro does when the power-off line "
        "p0.10 drops (default auto = follow the off data the CPU sent: "
        "power cycle or stay off)");
    object_class_property_add_str(oc, "preload", a7r2_get_preload,
                                  a7r2_set_preload);
    object_class_property_set_description(oc, "preload",
        "FILE@ADDR[;FILE@ADDR...] raw images placed in RAM at boot");
    object_class_property_add_str(oc, "shoot-mode", a7r2_get_shootmode,
                                  a7r2_set_shootmode);
    object_class_property_set_description(oc, "shoot-mode",
        "Power up in this shooting mode instead of SCN: p|a|s|m|scn.  The "
        "a7r2 has no mode-dial hardware; this pre-sets the soft dial in the "
        "RAM Backup copy via the loader (docs/RE_MODE_DIAL.md).  Default "
        "unset = stock (whatever Backup holds)");
    object_class_property_add_str(oc, "nand", a7r2_get_nand, a7r2_set_nand);
    object_class_property_set_description(oc, "nand",
        "Raw NAND backing file (created erased if missing)");
    object_class_property_add_str(oc, "provision", a7r2_get_prov,
                                  a7r2_set_prov);
    object_class_property_set_description(oc, "provision",
        "Logical NAND image exposed at PA 0x40000000 for programming");
    object_class_property_add_bool(oc, "debug-console", a7r2_get_dbgcon,
                                   a7r2_set_dbgcon);
    object_class_property_set_description(oc, "debug-console",
        "Alias for console=ttyAM1 (root shell on UART2, UI still runs)");
    object_class_property_add_str(oc, "console", a7r2_get_console,
                                  a7r2_set_console);
    object_class_property_set_description(oc, "console",
        "Kernel console: ttynull (stock, default), ttyAM1 (UART2 = third "
        "-serial: stock init root shell, UI runs) or ttyAM0 (UART0: "
        "early-boot log only, conflicts with av-cam, the UI does not "
        "start)");
    object_class_property_add_str(oc, "shell-socket", a7r2_get_shellsock,
                                  a7r2_set_shellsock);
    object_class_property_set_description(oc, "shell-socket",
        "HOST:PORT TCP server on UART2 (when no third -serial is given); "
        "implies console=ttyAM1");

    object_class_property_add_bool(oc, "wifi", a7r2_get_wifi, a7r2_set_wifi);
    object_class_property_set_description(oc, "wifi",
        "AR6003 SDIO Wi-Fi module on mmc1 (default on = stock hardware); "
        "-nic/-netdev + -global ar6003-sdio.netdev=ID give it a network, "
        "ar6003-sdio.aps= the virtual APs (docs/RE_WIFI.md)");
    object_class_property_add_bool(oc, "rtc-lost", a7r2_get_rtclost,
                                   a7r2_set_rtclost);
    object_class_property_set_description(oc, "rtc-lost",
        "Clock backup lost: hand-off word 0x800210E4 = 1 (first-boot "
        "area/date/time setup)");
    object_class_property_add_bool(oc, "warm-resume", a7r2_get_warmres,
                                   a7r2_set_warmres);
    object_class_property_set_description(oc, "warm-resume",
        "Resume a warm off (idle power save, power lever) from the kept DDR "
        "image like the real camera (HOT boot); off = always cold power-on");
    object_class_property_add_str(oc, "wbi-snapshot", a7r2_get_wbisnap,
                                  a7r2_set_wbisnap);
    object_class_property_set_description(oc, "wbi-snapshot",
        "Directory holding the factory WBI RAM snapshot (ram.bin + map.tsv, "
        "device-private, decompressed by tools/wbi.py): a cold power-on then "
        "restores that snapshot into DDR and resumes it (boot mode 11 SS, "
        "~1 s) like the real camera instead of a full cold boot "
        "(docs/RE_WARM_RESUME.md). The snapshot bytes are loaded at runtime "
        "and never committed");
    object_class_property_add_bool(oc, "beaune", a7r2_get_beaune, a7r2_set_beaune);
    object_class_property_set_description(oc, "beaune",
        "Experimental Beaune PCI function and boot memory (requires pcie-linkup)");
    object_class_property_add_bool(oc, "pcie-linkup", a7r2_get_pcie_linkup,
                                   a7r2_set_pcie_linkup);
    object_class_property_set_description(oc, "pcie-linkup",
        "Experimental PCIe root-port registers and link training (default off)");
    object_class_property_add_bool(oc, "audio-capture", a7r2_get_audio_capture,
                                   a7r2_set_audio_capture);
    object_class_property_set_description(oc, "audio-capture",
        "Experimental AudioIp capture of silent stereo PCM (default off)");
    object_class_property_add_bool(oc, "sd-uhs-u3", a7r2_get_sd_uhs_u3,
                                   a7r2_set_sd_uhs_u3);
    object_class_property_set_description(oc, "sd-uhs-u3",
        "Experimental UHS-I SDR50 slot and Class 10 / U3 card (default off)");
    object_class_property_add_bool(oc, "still-capture", a7r2_get_still_capture,
                                   a7r2_set_still_capture);
    object_class_property_set_description(oc, "still-capture",
        "Enable simulated JPEG and compressed RAW capture (default off)");
    object_class_property_add_str(oc, "still-source", a7r2_get_still_source,
                                  a7r2_set_still_source);
    object_class_property_set_description(oc, "still-source",
        "Still image for JPEG and RAW: bars (default) or file:PATH (P5/P6)");
    object_class_property_add_str(oc, "lens", a7r2_get_lens, a7r2_set_lens);
    object_class_property_set_description(oc, "lens",
        "E-mount lens: none (empty mount, default) or ekit (detect low, "
        "power ack, handshake and the a5k-lens serial HLE)");

    object_class_property_add_bool(oc, "hdmi", a7r2_get_hdmi, a7r2_set_hdmi);
    object_class_property_set_description(oc, "hdmi",
        "HDMI cable plugged into a virtual 1080p TV (default off = no "
        "cable); settable at run time for hot-plug. Picture on console 1");
    object_class_property_add_str(oc, "hdmi-edid", a7r2_get_hdmiedid,
                                  a7r2_set_hdmiedid);
    object_class_property_set_description(oc, "hdmi-edid",
        "128/256-byte EDID file of the virtual TV (default: built-in "
        "generic 1080p60 EDID)");

    object_class_property_add_str(oc, "usb-socket", a7r2_get_usbsock,
                                  a7r2_set_usbsock);
    object_class_property_set_description(oc, "usb-socket",
        "HOST:PORT of the A5KU USB cable server (docs/RE_USB_HOST_PATH.md); "
        "a connected client = cable plugged");

    object_class_property_add_str(oc, "nfc", a7r2_get_nfc, a7r2_set_nfc);
    object_class_property_set_description(oc, "nfc",
        "-chardev id of the NFC virtual phone (line protocol: field on|off, "
        "cmd <hex>, read, tap [ms], status; docs/RE_NFC.md section 4.4)");

    mc->desc = "Sony ILCE-7RM2 (CXD90014, Cortex-A5 MPCore)";
    mc->init = a7r2_init;
    mc->max_cpus = 4;
    mc->default_cpus = 4;   /* quad Cortex-A5: snapshot log "CPU1..3: shutdown" */
    mc->default_cpu_type = ARM_CPU_TYPE_NAME("cortex-a5");
    mc->default_ram_size = A7R2_DDR_SIZE;
    mc->default_ram_id = "a5k.ddr";
    mc->ignore_memory_transaction_failures = false;
}

static void a7r2_instance_init(Object *o)
{
    A7R2_MACHINE(o)->warm_resume = true;     /* stock: HOT resume */
}

static const TypeInfo a7r2_info = {
    .name = TYPE_A7R2_MACHINE,
    .parent = TYPE_MACHINE,
    .instance_size = sizeof(A7R2MachineState),
    .instance_init = a7r2_instance_init,
    .class_init = a7r2_class_init,
};

static void a7r2_register(void)
{
    type_register_static(&a7r2_info);
}
type_init(a7r2_register)
