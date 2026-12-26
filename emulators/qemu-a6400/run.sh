#!/bin/bash
# Boot the main (nflasha3) a6400 firmware on the sony-a6400 QEMU machine.
#
# Reproduces what the Sony bootloader leaves in RAM before entering the
# kernel (E0521; same contract as Oein/a5000-emulator docs/BOOT.md):
#   - kernel Image at PA 0x00108000, initrd at 0x00700000 (board code)
#   - "kemco"+cmdline block at 0x00103000 (board code, from -append);
#     the cmdline is the main-boot /setting/kemco.txt, with only
#     console=ttynull swapped for the ttyAM0 console
#   - /setting/Backup.bin copied to the PA in its header word 0
#     (backup.ko Backup_load=0 expects it already in RAM)
#   - /system/av-cam.bin copied to 0x035C6000 (liro.ko adrs=035c6000)
# The eMMC image is never written: every run uses a fresh qcow2 overlay.
#
# Env overrides: A6400_QEMU_DIR, A6400_QEMU_DATA_DIR (verified prepared inputs),
# RUN_DIR, AVCAM (legacy mode only: path to av-cam.bin),
# TIMEOUT (seconds, 0 = none), EXTRA (appended cmdline tokens),
# QEMU_EXTRA (extra QEMU options; default "-icount shift=0,sleep=on" ties
# virtual time to executed instructions, E0522; set QEMU_EXTRA= to disable),
# EVSEL_LATE_US (opt-in source-30 delay in us, E0557; unset = off),
# CAMPIG_ENABLE_READBACK=1 (opt-in CamPig IRQ enable register, E0566),
# SGC1_EVENT_A=1 (opt-in Sgc1 event A and IRQ 35, E0569).
# DFE_SENSOR=1 (opt-in CXD90045 DFE sensor front-end: Leo CRG, DFE mailbox,
#   DfeTop, SyncSeq, DrvSGC0/1, P2S Ch 1 frame-sync gate, SLVS-EC, RdcW0).
# DFE_PATH_END=1 (with DFE_SENSOR=1: DfeTop +0x14/+0x20/+0x2C read as status; newly enabled
#   path-end bits latch after 5 ms on VIC channel 23; ILCE-7M3 DFECore complex callbacks).
# SYSV_COLD=1 (opt-in cold SYSV start: hold SYSV 0xF3402000 stopped at reset
#   until guest writes SYSV control).
# GATE_FORCE_PROBE=1 (declared stimulus cond. PROBE gate-force: one-shot patch
# of the av-cam step-26 producer cbz at PA 0x03874fd0 to a NOP; not a fix).
# AVCAM_VTOTAL_BIAS=0x140 (declared stimulus, ILCE-7M3 4.04 only: the run-dir copy of
#   the verified av-cam gets its four FUN_63b652d0 add.w #0x1000 immediates raised by this
#   bias (tools.research.avcam_a7m3_vtotal_bias); the source file is never changed; not a fix).
# AVCAM_MODE_VMAX=19=4064[,22=4064] (declared stimulus, ILCE-7M3 4.04 only: the run-dir copy of
#   the verified av-cam gets these per-mode sensor VMAX words (0x63e20f58 + n*0x18 + 4) changed
#   (tools.research.avcam_a7m3_vmax_patch); not with AVCAM_VTOTAL_BIAS; not a fix).
# AVCAM_WINDOW_PATCH=tall32 (declared stimulus, ILCE-7M3 4.04 only: the run-dir copy of
#   av-cam.bin gets a taller readout window on one movie mode, see
#   tools.research.avcam_a7m3_window_patch; not with AVCAM_VTOTAL_BIAS or AVCAM_MODE_VMAX;
#   the emulated sensor does not check it; not a fix).
# ENTRY_FORCE_PROBE=1 (declared stimulus cond. PROBE entry-force: while the
# camera-control state is 240, force the first av-cam entry to r0 = 1; not a fix).
# LIVEVIEW_SOURCE (opt-in bars, ramp, none, or pgm:PATH, E0591).
# P2S_TRACE=1 (log the first 64 sensor-writer transfers).
# USB_VBUS_TEST=1 (enable the runtime usb-vbus QMP property).
# USB_CID_HIGH=1 (opt-in FUSB CID bit 1 high / peripheral idle, E0587).
# DWC3_GADGET (default on, E0590): CXD90045 DWC3 gadget at 0xF020C000 and IRQ 229.
# Set DWC3_GADGET=0 to disable it.
# WATCHDOG (default on, E0636): CXD4115 hardware watchdog at 0xF2402000; expiry follows
# QEMU -action watchdog=. Set WATCHDOG=0 to drop the writes (unmodelled baseline).
# WORK_DMA=1 (opt-in work DMA copy channel at 0xF0102000, E0641).
# F30A_FILL=1 (opt-in 0xF30A memory-fill engine at 0xF30A1280, E0642).
# DDRB_CONTROL=1 (opt-in initialized DDR-B idle/active-mode sequence).
# DFS_CONTROL=1 (opt-in DFS clock-switch completion handshake).
# ZMA1_STARTUP=1 (opt-in captured ZMA1 startup interrupt, not JPEG decode).
# ZMA1_JPEG_FILL=1 (opt-in DGI neutral fill; requires ZMA1_STARTUP=1).
# LOWMEM_ABORT=1 (opt-in bus error on PA 0x000F8000 in the reserved first MiB, as on the
# camera, E0647; guest log under -d guest_errors).
# STRICT_BUS_ABORT=1 (opt-in synchronous external abort on PA 0x000F8000 and all unmapped
# physical address holes, E0647).
# PL310=1 (opt-in ARM PL310 L2 cache controller at 0xF8002000, E0416/E0655).
# CRCDC_MODEL=1 (opt-in stateful CRCDC clock block at 0xF2A31000 with self-clearing +0x30 bit 0, E0423).
# PCIE_LINKUP=1 (opt-in PCIe RC0/RC1 DBI shells at 0xF0140000/0xF0180000 reporting link up at
# +0x20000 bit 30; empty bus, no root port or endpoint; ILCE-7M3 pcie_ctl_start contract).
# PCIE_ROOTPORT=1 (with PCIE_LINKUP=1: RC1 type-1 root-port header, slot 2 hot-plug, and an
# empty config window at 0xBFE00000; no endpoint; qemu-a7c contract).
# PCIE_CARD_READER=1 (with PCIE_ROOTPORT=1: O2 Micro 1217:8520 SDHCI card reader behind RC1 on
# GIC 240, empty slot; qemu-a7c contract).
# PCIE_CARD_READER_DEVICE=0x8750|0x8751|0x8750+0x8751 (with PCIE_CARD_READER=1: the reader's PCI device id;
# ILCE-7RM4A mmc_drv maps only 1217:8750 / 8751 to its PCI-bus slots, E0813; default 0x8520).
# CAIF_CAPTURE_SYNC=1 (opt-in, ILCE-7RM4A still capture, E0820: recovers lost sub-micro CAIF capture frames --
#   body re-strobe every 1 ms, SM_REQ re-edge while a header waits, (3,12) EBC 500 us after CAP_DATA, and no
#   50 ms heartbeat edge while CAIF is busy).
# CAIF_FRAME_PAD=0 (opt-out; default on, E0821: the (3,0) and (3,12) capture frames go out as 24 B, since the
#   model's 20 B / 14 B overrun av-cam's osal_uipc receive message and corrupt the pool on ILCE-6400 2.00 and
#   ILCE-7RM4A 1.13; 0 reproduces the overrun).
# FE_DMAC_POLL=1 (opt-in polled Front-End DMAC at 0xFC01D000, channels 0..5: FE-local copies
# without IRQ mode complete at once with +0x14 status 5; ILCE-7M3 av-cam 0x637AB50C contract;
# with STILL_CAPTURE / MOVIE_CODEC_HLE it covers channel 5 only, above the Front-End DMAC model).
# DFE_DDR_READY=1 (opt-in DFE DDR3 status: Denali 0xFC01C0E8 reads bits 16|3, DdyPhy 0xFC02CF20
# busy bit 0 reads clear; ILCE-7M3 av-cam DFE DDR3 Init, qemu-a7c Denali contract; DRAM not modelled).
# DFE_DDR_LP=1 (with DFE_DDR_READY=1: Denali 0xFC01C060 low-power state 0x24/0x33 in bits 21:16
#   right after command 0x066/0x16E; ILCE-7M3 av-cam pollingWait_Denali_060 contract).
# IMAGER_THERMISTOR=1 (ADC unit 0 channel 1 reads 696 = 25.0 C on the ILCE-7M3 av-cam C_Imager NTC
#   formula, instead of full scale 1023, which makes GetImagerTemperature return 5).
# DFE_DRAM_MR8=0x1F (with DFE_DDR_READY=1: Denali 0xFC01C084 answers MR8 mode-register reads on both ranks
#   with this byte, others with 0; 0x1F is the ILCE-7M3 av-cam compiled default, an assumption).
# IDT_REG_READBACK=1 (RCRAW/IDT page 0xF3030000: words ruled write-only read back their last written
#   value instead of 0; ILCE-7M3 av-cam reads +0x17C4 at 0x63B3EB4E; an assumption, never-written words read 0).
# NFC_RFDET_IDLE=1 (opt-in NFC RF-detect input P0.6 idle high, no reader field: without it nfc.ko
# sees a phone, starts an NFC transfer no modelled chip answers and BUGs at nfc_event.c:319 at ~34 s).
# HDMI_LWAITSTAT=1 (with HDMI_CEC=1 or PERIPHERALS=1: 0xF292C160 bit 0, hdmi.ko's oLWAITSTAT, reads 1 also
#   with no HDMI sink; an assumption; unplugged, the HDMI TX worker otherwise deadlocks after 21 retries).
# MISCREG=1 (opt-in CXD90045 EFUSE_CHIPID 0xF2915000, MODEREAD 0xF2915010, and ASV 0xF2927000, E0643).
# LINUX_BOOT=1 (opt-in standard ARMv7 Linux ATAGS/DTB boot contract on 1..4 cores with initrd at
# 0x10000000; optional DTB=/path/to/board.dtb passes -dtb "$DTB").
# REAR_CONTROLS=1 (route host keys to emulated rear camera controls).
# SHUTTER_EDGE_IRQ=1 (opt-in latched body shutter edges in the GIC).
# REAR_LCD_DIAGNOSTIC=1 (E0572 device select on the run's qcow2 overlay).
# PP_UNLOCK=1 (opt-in, default off, E9102): redirect the Soft Skin menu node to
# the Picture Profile node with one 4-byte .dynsym st_value write on the run's
# disposable overlay; PP_PARTITION_OFFSET overrides the rootfs partition start.
# SUBMICRO_PAGE (E0527 capture, empty for no micro) or SUBMICRO_FRAMES
# (the verified 384-byte A/C/B extract from that same capture), or
# SUBMICRO_SYNTHETIC=1 (opt-in seed-free powered idle A/C/B synthesis in QEMU).
# SUBMICRO_LENS_POWER=1 (opt-in lens rail status in slot B; no lens protocol).
# SUBMICRO_MEM=1 (opt-in sub-micro memory window: CPU frame 0x41 answered with type 0x40 in the
#   next exchange from zero-filled regions; sony-a6000 / qemu-a7c contract, ILCE-7M3 power-off reads).
# HDMI_PLUGGED=0/1 (opt-in initial HDMI HPD cable state when HDMI_CEC=1 or PERIPHERALS=1).
# IDT_CAM (opt-in original sabin/idt_cam.bin, captured boot profile only).
# SD_IMAGE and SD_SHA256 (opt-in checked raw card; starts ejected).
# SD_SLOT=empty (opt-in removable slot with no card and no block node, so savevm/loadvm keep
#   working; attach the checked card later with `python -m tools.research.qemu_media sd-attach`).
# SD_UHS_U3=1 (opt-in virtual UHS-I U3 / Class 10 / V30 speed-class advertising on mmc0/mmc2).
# MOVIE_60P_CLOCK=1 selects the ILCE-6400 HD 60p clock experiment.
# It requires MOVIE_CODEC_HLE=1 and AUDIO_IO=1 or PERIPHERALS=1.
# MOVIE_4K30_CLOCK=1 also selects the stock ILCE-6400 4K 30p 100M
# timing block. It needs CODEC_LIMITS=1 and includes MOVIE_60P_CLOCK.
# CODEC_LIMITS=1 (with MOVIE_CODEC_HLE=1: opt-in IMOLA codec-limits measurement layer; access
# units follow the requested bit rate, SPS follows the start message, report-only headroom vs
# class B/C references). CODEC_REPORT=PATH appends its JSON report; CODEC_REF_CARD_BPS and
# CODEC_REF_ENCODER_MBPS override the report-only references (B/s, macroblocks/s).
# GOP_FIDELITY=1 (with CODEC_LIMITS=1: opt-in stream structure from the start message: I/P/B
# GOP from M/N/Nd, IDR every Nd, SliceNum slices, flat-12 scaling lists, deblocking and VUI).
# SNAPSHOT_OVERLAY (opt-in qcow2 with saved VM state) and LOADVM (opt-in snapshot tag
# passed to QEMU -loadvm): resume an already-booted machine in < 1 s.
# KERNEL and INITRD (Custom OS tests only): boot this kernel/initrd pair instead of the captured
# ones; the SHA-256 of each override is printed for the receipt. The captured inputs are still
# verified, so the override is one declared file each, not a replacement data dir. With INITRD set
# the cmdline's initrd=0x...,size token is rewritten to the file's real size.
# SERIAL (QEMU -serial backend for ttyAM0; default mon:stdio). The mod tools use a unix socket.
# BACKUP_PICK_NEWER=1 (with a reused PERSIST_EMMC_OVERLAY: preload /setting/Backup.bin or
#   /setting/Backup.bak, whichever backup.ko's own Data_check load rule picks; E0797).
# SETTING_FILES ("HOST_PATH:NAME ..." added to /setting on the run's disposable overlay only;
# host paths must not contain spaces). Mod development stages the guard and request this way.
# RECIPE=ilce_7rm4a (with A6400_PACKAGED_DATA_DIR from qemu_packaged_inputs --body ilce_7rm4a):
#   defaults for every ILCE-7RM4A option above that boot, card, stills, movie and playback need;
#   PCIE_SD0 / PCIE_SD1 put a card image in slot 1 / 2. Variables already set are kept.
# The machine models 4 Cortex-A5 cores by default (E0522); -smp 1 still works.
set -euo pipefail
E="$(cd "$(dirname "$0")" && pwd)"

file_size() {
    stat -Lc '%s' -- "$1" 2>/dev/null || stat -Lf '%z' -- "$1"
}

sha256_of() {
    if command -v sha256sum >/dev/null 2>&1; then
        sha256sum -- "$1" | cut -d' ' -f1
    else
        shasum -a 256 -- "$1" | cut -d' ' -f1
    fi
}

sha256_check() {
    if sha256sum --version 2>/dev/null | grep -q GNU; then
        sha256sum --check --status -
    else
        shasum -a 256 -c -s -
    fi
}

# RECIPE=ilce_7rm4a: every option the ILCE-7RM4A 1.13 package needs for boot, shooting screen,
# card, still capture, movie and playback (E0812-E0827). Each one is only a default: a variable
# that is already set, even to an empty value, is kept.
recipe_default() {
    if [ -z "${!1+x}" ]; then
        printf -v "$1" '%s' "$2"
        export "${1?}"
    fi
}
RECIPE_ARGS=()
case "${RECIPE:-}" in
"") ;;
ilce_7c)
    if [ -z "${A6400_PACKAGED_DATA_DIR:-}" ]; then
        echo 'RECIPE=ilce_7c needs A6400_PACKAGED_DATA_DIR.' >&2
        exit 1
    fi
    RECIPE_MANIFEST="$A6400_PACKAGED_DATA_DIR/manifest.json"
    if [ -f "$RECIPE_MANIFEST" ]; then
        RECIPE_BODY=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("body", ""))'             "$RECIPE_MANIFEST" 2>/dev/null)
        if [ "$RECIPE_BODY" != ilce_7c ] && [ "$RECIPE_BODY" != ilce_7c_203 ]; then
            echo "RECIPE=ilce_7c: $RECIPE_MANIFEST is not an ilce_7c package (got $RECIPE_BODY)." >&2
            exit 1
        fi
        if [ -z "${SUBMICRO_FRAMES:-}" ] && [ -f "$A6400_PACKAGED_DATA_DIR/submicro-frames-powered.bin" ]; then
            recipe_default SUBMICRO_FRAMES_SHA "$(python3 -c 'import json,sys
for o in json.load(open(sys.argv[1])).get("outputs", []):
    if o.get("path") == "submicro-frames-powered.bin":
        print(o.get("sha256", ""))' "$RECIPE_MANIFEST")"
        fi
    fi
    recipe_default MACHINE_NAME sony-a7c
    recipe_default CAMERA_MODEL ilce_7c
    recipe_default SUBMICRO_PAGE ""
    recipe_default ULOGIO ""
    recipe_default SUBMICRO_FRAMES "$A6400_PACKAGED_DATA_DIR/submicro-frames-powered.bin"
    for v in CRCDC_MODEL PCIE_LINKUP DFE_DDR_READY DFE_DDR_LP PCIE_ROOTPORT              REAR_CONTROLS PCIE_CARD_READER; do
        recipe_default "$v" 1
    done
    # Complete the clock switch requested on S1 before the self-timer fires.
    recipe_default DFS_CONTROL 1
    # Latch the two short shutter IRQ pulses until the guest can service them.
    recipe_default SHUTTER_EDGE_IRQ 1
    # Keep sony-a7c's default PCIe card-reader ID (do NOT override to 0x8750+0x8751).
    recipe_default IDT_CAM "$A6400_PACKAGED_DATA_DIR/idt_cam.bin"
    recipe_default AUDIO_INPUT silence
    recipe_default LIVEVIEW_SOURCE bars
    recipe_default EVSEL_LATE_US 500
    for v in STILL_CAPTURE FE_DMAC_POLL ZMA1_STARTUP ZMA1_JPEG_FILL ZMA1_JPEG_DECODE              CLKRST_MODEL CAIF_CAPTURE_SYNC; do
        recipe_default "$v" 1
    done
    RECIPE_ARGS+=(-global cxd90045-campig.iif1-model=on)
    for v in MOVIE_CODEC_HLE CODEC_LIMITS PL330_DMA AUDIO_IO NFC_RFDET_IDLE; do
        recipe_default "$v" 1
    done
    recipe_default EMOUNT_LENS fe50f18
    RECIPE_ARGS+=(-global sd-card.speed-class=10)
    for slot in 0 1; do
        img_var="PCIE_SD$slot"
        img="${!img_var:-}"
        if [ -z "$img" ]; then
            RECIPE_ARGS+=(-drive "if=none,id=pcie-sd$slot")
        else
            fmt=raw
            case "$img" in *.qcow2) fmt=qcow2 ;; esac
            if [ ! -f "$img" ]; then
                echo "$img_var is not a file: $img" >&2
                exit 1
            fi
            RECIPE_ARGS+=(-drive "if=none,id=pcie-sd$slot,file=$img,format=$fmt")
        fi
    done
    ;;
ilce_7m3)
    if [ -z "${A6400_PACKAGED_DATA_DIR:-}" ]; then
        echo 'RECIPE=ilce_7m3 needs A6400_PACKAGED_DATA_DIR (qemu_packaged_inputs --body ilce_7m3).' >&2
        exit 1
    fi
    RECIPE_MANIFEST="$A6400_PACKAGED_DATA_DIR/manifest.json"
    if [ -f "$RECIPE_MANIFEST" ]; then
        RECIPE_BODY=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("body", ""))'             "$RECIPE_MANIFEST" 2>/dev/null)
        if [ "$RECIPE_BODY" != ilce_7m3 ] && [ "$RECIPE_BODY" != ilce_7m3_404 ]; then
            echo "RECIPE=ilce_7m3: $RECIPE_MANIFEST is not an ilce_7m3 package (got $RECIPE_BODY)." >&2
            exit 1
        fi
        if [ -z "${SUBMICRO_FRAMES:-}" ] && [ -f "$A6400_PACKAGED_DATA_DIR/submicro-frames-powered.bin" ]; then
            recipe_default SUBMICRO_FRAMES_SHA "$(python3 -c 'import json,sys
for o in json.load(open(sys.argv[1])).get("outputs", []):
    if o.get("path") == "submicro-frames-powered.bin":
        print(o.get("sha256", ""))' "$RECIPE_MANIFEST")"
        fi
    fi
    recipe_default MACHINE_NAME sony-a7m3
    recipe_default CAMERA_MODEL ilce_7m3
    recipe_default SUBMICRO_PAGE ""
    recipe_default ULOGIO ""
    recipe_default SUBMICRO_FRAMES "$A6400_PACKAGED_DATA_DIR/submicro-frames-powered.bin"
    for v in CRCDC_MODEL PCIE_LINKUP DFE_DDR_READY DFE_DDR_LP PCIE_ROOTPORT              REAR_CONTROLS PCIE_CARD_READER FE_DMAC_POLL IMAGER_THERMISTOR              IDT_REG_READBACK CLKRST_MODEL PL330_DMA AUDIO_IO; do
        recipe_default "$v" 1
    done
    recipe_default IDT_CAM "$A6400_PACKAGED_DATA_DIR/idt_cam.bin"
    recipe_default LIVEVIEW_SOURCE bars
    recipe_default EVSEL_LATE_US 500
    recipe_default EMOUNT_LENS none
    RECIPE_ARGS+=(-global sd-card.speed-class=10)
    for slot in 0 1; do
        img_var="PCIE_SD$slot"
        img="${!img_var:-}"
        if [ -z "$img" ]; then
            RECIPE_ARGS+=(-drive "if=none,id=pcie-sd$slot")
        else
            fmt=raw
            case "$img" in *.qcow2) fmt=qcow2 ;; esac
            if [ ! -f "$img" ]; then
                echo "$img_var is not a file: $img" >&2
                exit 1
            fi
            RECIPE_ARGS+=(-drive "if=none,id=pcie-sd$slot,file=$img,format=$fmt")
        fi
    done
    ;;
ilce_7rm4a)
    if [ -z "${A6400_PACKAGED_DATA_DIR:-}" ]; then
        echo 'RECIPE=ilce_7rm4a needs A6400_PACKAGED_DATA_DIR (qemu_packaged_inputs --body ilce_7rm4a).' >&2
        exit 1
    fi
    RECIPE_MANIFEST="$A6400_PACKAGED_DATA_DIR/manifest.json"
    if [ "$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1])).get("body", ""))' \
            "$RECIPE_MANIFEST" 2>/dev/null)" != ilce_7rm4a ]; then
        echo "RECIPE=ilce_7rm4a: $RECIPE_MANIFEST is not an ilce_7rm4a package." >&2
        exit 1
    fi
    # Boot (E0812): the body's sub-micro frames with slot B powered, and the PCIe root port.
    recipe_default MACHINE_NAME sony-a7rm4a
    recipe_default SUBMICRO_PAGE ""
    recipe_default ULOGIO ""
    recipe_default SUBMICRO_FRAMES "$A6400_PACKAGED_DATA_DIR/submicro-frames-powered.bin"
    if [ "$SUBMICRO_FRAMES" = "$A6400_PACKAGED_DATA_DIR/submicro-frames-powered.bin" ]; then
        recipe_default SUBMICRO_FRAMES_SHA "$(python3 -c 'import json,sys
for o in json.load(open(sys.argv[1]))["outputs"]:
    if o["path"] == "submicro-frames-powered.bin":
        print(o["sha256"])' "$RECIPE_MANIFEST")"
    fi
    for v in CRCDC_MODEL PCIE_LINKUP DFE_DDR_READY DFE_DDR_LP PCIE_ROOTPORT \
             REAR_CONTROLS PCIE_CARD_READER; do
        recipe_default "$v" 1
    done
    # Card reader and live view (E0813, E0816).
    recipe_default PCIE_CARD_READER_DEVICE 0x8750+0x8751
    recipe_default IDT_CAM "$A6400_PACKAGED_DATA_DIR/idt_cam.bin"
    recipe_default LIVEVIEW_SOURCE bars
    recipe_default EVSEL_LATE_US 500
    # Still capture (E0820).
    for v in STILL_CAPTURE FE_DMAC_POLL ZMA1_STARTUP ZMA1_JPEG_FILL ZMA1_JPEG_DECODE \
             CLKRST_MODEL CAIF_CAPTURE_SYNC; do
        recipe_default "$v" 1
    done
    RECIPE_ARGS+=(-global cxd90045-campig.iif1-model=on)
    # Movie (E0825, E0827) and playback (E0823).
    for v in MOVIE_CODEC_HLE CODEC_LIMITS PL330_DMA AUDIO_IO NFC_RFDET_IDLE; do
        recipe_default "$v" 1
    done
    recipe_default EMOUNT_LENS fe50f18
    RECIPE_ARGS+=(-global sd-card.speed-class=10)
    # Card slots 1 and 2: PCIE_SD0 / PCIE_SD1 = an image (qcow2 by extension, else raw), or
    # empty for a slot to fill at run time with QMP blockdev-change-medium.
    for slot in 0 1; do
        img_var="PCIE_SD$slot"
        img="${!img_var:-}"
        if [ -z "$img" ]; then
            RECIPE_ARGS+=(-drive "if=none,id=pcie-sd$slot")
        else
            fmt=raw
            case "$img" in *.qcow2) fmt=qcow2 ;; esac
            if [ ! -f "$img" ]; then
                echo "$img_var is not a file: $img" >&2
                exit 1
            fi
            RECIPE_ARGS+=(-drive "if=none,id=pcie-sd$slot,file=$img,format=$fmt")
        fi
    done
    ;;
*)
    echo "Unknown RECIPE=$RECIPE (known: ilce_7rm4a, ilce_7c, ilce_7m3)." >&2
    exit 1
    ;;
esac

if [ "${ZMA1_JPEG_FILL:-0}" = 1 ] && [ "${ZMA1_STARTUP:-0}" != 1 ]; then
    echo "ZMA1_JPEG_FILL=1 requires ZMA1_STARTUP=1" >&2
    exit 1
fi

# Check the replay fixture before spending time staging firmware and an overlay.
# SUBMICRO_FRAMES_SHA declares a different 384-byte extract, e.g. the one
# tools.research.qemu_packaged_inputs derives from the public updater's WBI.
SUBMICRO_FRAME_SHA=${SUBMICRO_FRAMES_SHA:-6d5026e3932f3f46b47cc44a15008ced099dba46041deafbc1c058e4a0fa85ed}
SUBMICRO_RX=""
if [ "${SUBMICRO_SYNTHETIC:-0}" = 1 ]; then
    if [ -n "${SUBMICRO_FRAMES:-}" ] || [ -n "${SUBMICRO_PAGE:-}" ]; then
        echo "SUBMICRO_SYNTHETIC=1 cannot be combined with SUBMICRO_PAGE or SUBMICRO_FRAMES." >&2
        exit 1
    fi
else
    SUBMICRO_RX="${SUBMICRO_FRAMES:-}"
    if [ -n "$SUBMICRO_RX" ]; then
        if [ -n "${SUBMICRO_PAGE:-}" ]; then
            echo "Choose either SUBMICRO_PAGE or SUBMICRO_FRAMES, not both." >&2
            exit 1
        fi
        SUBMICRO_SHA=$SUBMICRO_FRAME_SHA
        SUBMICRO_SKIP=0
    else
        SUBMICRO_RX="${SUBMICRO_PAGE-$E/../../artifacts/qemu-a6400/e0526/camera-page-0x03443000.bin}"
        SUBMICRO_SHA=14fba4e607b0efdb76ced74e0463355a279146c96bbba0abec89776b8972fb54
        SUBMICRO_SKIP=$((0x3A4))
    fi
fi
if [ -n "$SUBMICRO_RX" ]; then
    if [ ! -f "$SUBMICRO_RX" ] || [ ! -r "$SUBMICRO_RX" ]; then
        printf 'E0527 sub-micro replay fixture is missing or unreadable: %s\n' "$SUBMICRO_RX" >&2
        echo 'Set SUBMICRO_PAGE to the captured page or SUBMICRO_FRAMES to its A/C/B extract.' >&2
        echo 'SUBMICRO_PAGE= skips replay for serial-only diagnostics; it does not boot the powered menu.' >&2
        exit 1
    fi
    if ! printf '%s  %s\n' "$SUBMICRO_SHA" "$SUBMICRO_RX" | sha256_check; then
        printf 'E0527 sub-micro replay SHA-256 mismatch: %s\n' "$SUBMICRO_RX" >&2
        exit 1
    fi
fi

D="$E/data"
PREPARED=0
PACKAGED=0
if [ -n "${A6400_QEMU_DATA_DIR:-}" ]; then
    D="$(cd "$A6400_QEMU_DATA_DIR" && pwd)"
    PREPARED=1
    (cd "$E/../.." && python3 -m tools.research.qemu_boot_inputs verify --report-dir "$D")
elif [ -n "${A6400_PACKAGED_DATA_DIR:-}" ]; then
    D="$(cd "$A6400_PACKAGED_DATA_DIR" && pwd)"
    if [ ! -f "$D/manifest.json" ]; then
        echo "A6400_PACKAGED_DATA_DIR is missing manifest.json: $D" >&2
        exit 1
    fi
    PACKAGED=1
elif [ -f "$D/manifest.json" ]; then
    PACKAGED=1
fi
TOOLCHAIN_JSON=""
for _tj in "$E/../../tools/toolchain.json" "$E/../../../bionz-x-research/tools/toolchain.json" "$E/../../../bionz-x-research-tier1/tools/toolchain.json"; do
    if [ -f "$_tj" ]; then TOOLCHAIN_JSON="$_tj"; break; fi
done
if [ -n "$TOOLCHAIN_JSON" ]; then
    VERSION="$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["qemu"]["version"])' "$TOOLCHAIN_JSON")"
else
    VERSION="${A6400_QEMU_VERSION:-11.1.3}"
fi
Q="${A6400_QEMU_DIR:-$HOME/sony-a6400-qemu-$VERSION}"
R="${RUN_DIR:-$HOME/a6400-runs}"
if [ "$PREPARED" = 1 ]; then
    if [ -n "${AVCAM:-}" ] && [ "$AVCAM" != "$D/av-cam.bin" ]; then
        echo "Prepared inputs do not permit an unverified AVCAM override." >&2
        exit 1
    fi
    AVCAM="$D/av-cam.bin"
    R="${RUN_DIR:-$HOME/a6400-runs/$(date -u +%Y%m%dT%H%M%SZ)-$$}"
    if [ -e "$R" ]; then
        echo "Refusing to overwrite an existing prepared-input run: $R" >&2
        exit 1
    fi
elif [ "$PACKAGED" = 1 ] && [ -f "$D/av-cam.bin" ]; then
    AVCAM="${AVCAM:-$D/av-cam.bin}"
else
    AVCAM="${AVCAM:-$E/../../firmware/extracted_a6400/firmware.tar_unpacked/0700_part_image/dev/nflasha3_unpacked/av-cam.bin}"
fi
AVCAM_PA=0x035C6000
# Custom OS tests (build_full_initrd.py): boot a declared kernel/initrd pair
# instead of the captured ones. Every other prepared input stays verified, and
# the override hashes are printed for the receipt. With INITRD set, the
# cmdline's initrd=0x...,size token is rewritten to the file's real size so the
# kernel does not read past the loaded image.
KERNEL_OVERRIDE="${KERNEL:-}"
INITRD_OVERRIDE="${INITRD:-}"
DTB_OVERRIDE="${DTB:-}"
for f in "$KERNEL_OVERRIDE" "$INITRD_OVERRIDE" "$DTB_OVERRIDE"; do
    if [ -n "$f" ] && [ ! -f "$f" ]; then
        echo "KERNEL/INITRD/DTB override is missing: $f" >&2
        exit 1
    fi
done
if [ -n "$DTB_OVERRIDE" ] && [ "${LINUX_BOOT:-0}" != 1 ]; then
    echo "DTB requires LINUX_BOOT=1" >&2
    exit 1
fi
IDT_BOOT=()
# The pinned sabin/idt_cam.bin of the admitted pair (ILCE-6400 / 6400A / 7M3 share one file).
IDT_SHA=d21e2c0b6b87f49f70ccf451781093037db8093b5a378587ec0029a16dcaef92
if [ -n "${IDT_CAM:-}" ]; then
    AVCAM_OK=0
    if [ "$PREPARED" = 1 ] || [ "$PACKAGED" = 1 ]; then
        if printf '%s  %s\n' \
            dd8f8d0cc74ad4b70100e5728cf8b159b5155e7fb50eaf1147b99c9054740209 "$AVCAM" \
            d7a9ae09d2195c1b5151e60f3ff1344715b619631cfad608d9a5fcf7a876c618 "$D/nflasha3-Image" \
            | sha256_check; then
            AVCAM_OK=1
        elif printf '%s  %s\n' \
            3029a174b393fee9b2624d27737c20bc60e71cbbb33736b2a9363b57184ee03d "$AVCAM" \
            9d51ab60df8246f10cb2afb12fb504d7f148fae437ee404f5b9837cc3b8f85ca "$D/nflasha3-Image" \
            | sha256_check; then
            AVCAM_OK=1
        elif printf '%s  %s\n' \
            90d515cfec8b936f1ba9a69dcac462816b880297752a652474d67c4bba39125e "$AVCAM" \
            12eeec829407595e28265f7d0db3b88c56f63a9f0fdd725c9c53c66a49643707 "$D/nflasha3-Image" \
            | sha256_check; then
            AVCAM_OK=1
        elif printf '%s  %s\n' \
            e1b0f84e8323005a34b43de6dd0083fca712d2c654f0d9716512e0a54631bbe7 "$AVCAM" \
            175df4fc47ddf51c1677cb71066e76552c62cfbe0df1ea5fe752589098a06f4d "$D/nflasha3-Image" \
            | sha256_check; then
            # ILCE-7M3 4.04 packaged av-cam + kernel; its sabin/idt_cam.bin is
            # byte-identical to the ILCE-6400 one (same SHA-256 below).
            AVCAM_OK=1
        elif printf '%s  %s\n' \
            44e0c17bde9477fca8e2b3b6c2b0c93f309491a78134a4ec230dceeecb9c49fa "$AVCAM" \
            8d02896458cd8927d3122d72548852d274c21962f5130faba71361ad10f44905 "$D/nflasha3-Image" \
            | sha256_check || printf '%s  %s\n' \
            0c77df5708ce672306a431ec26f4bce41765598b487402fe32eb887f3169c3b9 "$AVCAM" \
            01d7229106f96142ef28c2096994f1b7b2fb6c93cfb69e6d8629c7426aeee7fe "$D/nflasha3-Image" \
            | sha256_check; then
            # ILCE-7RM4A 1.13 (E0816) and ILCE-7C 2.03 packaged av-cam + kernel share the
            # 176,528-byte sabin/idt_cam.bin digest.
            AVCAM_OK=1
            IDT_SHA=45ffdff1354dd236111572df69b63e902c3d4603e0a04016706de6b163794778
        fi
    fi
    if [ "$AVCAM_OK" != 1 ]; then
        echo 'IDT_CAM requires the verified captured or packaged ILCE-6400 / ILCE-6400A / ILCE-7M3 / ILCE-7RM4A / ILCE-7C kernel and av-cam.' >&2
        exit 1
    fi
    if [ ! -f "$IDT_CAM" ] || [ "$(file_size "$IDT_CAM")" != 176528 ] ||
        ! printf '%s  %s\n' \
        "$IDT_SHA" "$IDT_CAM" \
        | sha256_check; then
        echo 'IDT_CAM is not the original 176528-byte sabin/idt_cam.bin of this body.' >&2
        exit 1
    fi
fi
SD=()
if [ -n "${SD_IMAGE:-}${SD_SHA256:-}" ]; then
    SD_NODE=$(cd "$E/../.." && python3 -m tools.research.qemu_media sd-blockdev \
        --image "${SD_IMAGE:-}" --sha256 "${SD_SHA256:-}" --inputs "$D" --run-dir "$R")
    SD=(-drive if=none,id=a6400-sd -blockdev "$SD_NODE")
elif [ "${SD_SLOT:-}" = empty ]; then
    SD=(-drive if=none,id=a6400-sd)
elif [ -n "${SD_SLOT:-}" ]; then
    echo 'SD_SLOT accepts only "empty" (use SD_IMAGE and SD_SHA256 for a card).' >&2
    exit 1
fi
mkdir -p "$R"

EMMC_OVERLAY="${PERSIST_EMMC_OVERLAY:-$R/emmc-overlay.qcow2}"
OVERLAY_REUSED=0
if [ -n "${PERSIST_EMMC_OVERLAY:-}" ] && [ -f "$PERSIST_EMMC_OVERLAY" ]; then
    OVERLAY_REUSED=1
else
    rm -f "$EMMC_OVERLAY"
    mkdir -p "$(dirname "$EMMC_OVERLAY")"
    "$Q/build/qemu-img" create -q -f qcow2 -F raw -b "$D/emmc.img" "$EMMC_OVERLAY"
fi

# QEMU's option parser splits on ',' and the repo path may contain spaces,
# so stage the preload inputs under $R.
SET_OFF=$((0x1000000)); SET_LEN=$((0x1400000))
if [ "$OVERLAY_REUSED" = 1 ]; then
    # qemu-img dd counts input blocks from the start of the image, skipped blocks included.
    "$Q/build/qemu-img" dd -f qcow2 -O raw bs=1M skip=$((SET_OFF >> 20)) \
        count=$(((SET_OFF + SET_LEN) >> 20)) if="$EMMC_OVERLAY" of="$R/setting-part.img"
    BACKUP_PICK=bin
    if [ "${BACKUP_PICK_NEWER:-0}" = 1 ]; then BACKUP_PICK=newer; fi
    (cd "$E/../.." && python3 -m tools.research.qemu_media extract-setting-backup \
        --part-image "$R/setting-part.img" --out "$R/Backup.bin" --pick "$BACKUP_PICK") \
        | grep -E '"(source|save_count|sha256)"' >&2
else
    tar xOf "$D/setting.tar" ./Backup.bin > "$R/Backup.bin"
fi
cp "$AVCAM" "$R/av-cam.bin"
if [ -n "${AVCAM_VTOTAL_BIAS:-}" ]; then
    mv -- "$R/av-cam.bin" "$R/av-cam.orig.bin"
    if ! (cd "$E/../.." && python3 -m tools.research.avcam_a7m3_vtotal_bias \
        "$R/av-cam.orig.bin" "$R/av-cam.bin" --bias "$AVCAM_VTOTAL_BIAS") > "$R/vtotal-bias.json"; then
        echo 'AVCAM_VTOTAL_BIAS needs the verified ILCE-7M3 4.04 av-cam.' >&2
        exit 1
    fi
    rm -f -- "$R/av-cam.orig.bin"
    echo "AVCAM_VTOTAL_BIAS=$AVCAM_VTOTAL_BIAS applied (receipt $R/vtotal-bias.json)" >&2
fi
if [ -n "${AVCAM_MODE_VMAX:-}" ]; then
    if [ -n "${AVCAM_VTOTAL_BIAS:-}" ]; then
        echo 'AVCAM_MODE_VMAX and AVCAM_VTOTAL_BIAS cannot be combined.' >&2
        exit 1
    fi
    mv -- "$R/av-cam.bin" "$R/av-cam.orig.bin"
    if ! (cd "$E/../.." && python3 -m tools.research.avcam_a7m3_vmax_patch \
        "$R/av-cam.orig.bin" "$R/av-cam.bin" --set "$AVCAM_MODE_VMAX") > "$R/mode-vmax.json"; then
        echo 'AVCAM_MODE_VMAX needs the verified ILCE-7M3 4.04 av-cam.' >&2
        exit 1
    fi
    rm -f -- "$R/av-cam.orig.bin"
    echo "AVCAM_MODE_VMAX=$AVCAM_MODE_VMAX applied (receipt $R/mode-vmax.json)" >&2
fi
if [ -n "${AVCAM_WINDOW_PATCH:-}" ]; then
    if [ -n "${AVCAM_VTOTAL_BIAS:-}${AVCAM_MODE_VMAX:-}" ]; then
        echo 'AVCAM_WINDOW_PATCH cannot be combined with AVCAM_VTOTAL_BIAS or AVCAM_MODE_VMAX.' >&2
        exit 1
    fi
    mv -- "$R/av-cam.bin" "$R/av-cam.orig.bin"
    if ! (cd "$E/../.." && python3 -m tools.research.avcam_a7m3_window_patch \
        "$R/av-cam.orig.bin" "$R/av-cam.bin" --preset "$AVCAM_WINDOW_PATCH") > "$R/window-patch.json"; then
        echo 'AVCAM_WINDOW_PATCH needs the verified ILCE-7M3 4.04 av-cam.' >&2
        exit 1
    fi
    rm -f -- "$R/av-cam.orig.bin"
    echo "AVCAM_WINDOW_PATCH=$AVCAM_WINDOW_PATCH applied (receipt $R/window-patch.json)" >&2
fi
BACKUP_PA=$(printf '0x%08X' "$(od -An -tu4 -N4 "$R/Backup.bin" | tr -d ' ')")
if [ -n "${IDT_CAM:-}" ]; then
    cp -- "$IDT_CAM" "$R/idt_cam.bin"
    if ! printf '%s  %s\n' \
        "$IDT_SHA" "$R/idt_cam.bin" \
        | sha256_check; then
        echo 'IDT_CAM changed during staging.' >&2
        exit 1
    fi
    IDT_BOOT=(-device "loader,file=${R//,/,,}/idt_cam.bin,addr=0x20152000,force-raw=on")
fi

if [ "$PREPARED" = 1 ]; then
    CMD=$(cat "$D/serial-cmdline.txt")
else
    CMD=$(tar xOf "$D/setting.tar" ./kemco.txt | tr '\r\n' '  ' | tr -s ' ' \
          | sed 's/ \*[[:space:]]*$//; s/^kemco //; s/console=ttynull/console=ttyAM0,115200n8 amba2.console=1/')
fi

# Keep the initrd= token consistent with a declared initrd override (or LINUX_BOOT=1 @ 0x10000000).
INITRD_LOAD_PA=0x00700000
if [ "${LINUX_BOOT:-0}" = 1 ]; then
    INITRD_LOAD_PA=0x10000000
fi
if [ -n "$INITRD_OVERRIDE" ]; then
    ISZ=$(file_size "$INITRD_OVERRIDE")
    CMD=$(printf '%s\n' "$CMD" | sed -E "s#initrd=0x[0-9a-fA-F]+,[^ ]+#initrd=${INITRD_LOAD_PA},0x$(printf '%08x' "$ISZ")#")
    if ! printf '%s\n' "$CMD" | grep -q "initrd=${INITRD_LOAD_PA},0x$(printf '%08x' "$ISZ")"; then
        echo "Could not size the initrd= token for the INITRD override." >&2
        exit 1
    fi
elif [ "${LINUX_BOOT:-0}" = 1 ] && [ -f "$D/nflasha3-initrd" ]; then
    ISZ=$(file_size "$D/nflasha3-initrd")
    CMD=$(printf '%s\n' "$CMD" | sed -E "s#initrd=0x[0-9a-fA-F]+,[^ ]+#initrd=${INITRD_LOAD_PA},0x$(printf '%08x' "$ISZ")#")
fi

if [ -n "${SNAPSHOT_OVERLAY:-}" ]; then
    if [ ! -f "$SNAPSHOT_OVERLAY" ] || [ ! -r "$SNAPSHOT_OVERLAY" ]; then
        echo "SNAPSHOT_OVERLAY is missing or unreadable: $SNAPSHOT_OVERLAY" >&2
        exit 1
    fi
    # GNU cp can clone; BSD/macOS cp has no --reflink.
    cp --reflink=auto -- "$SNAPSHOT_OVERLAY" "$EMMC_OVERLAY" 2>/dev/null ||
        cp -- "$SNAPSHOT_OVERLAY" "$EMMC_OVERLAY"
    chmod u+w "$EMMC_OVERLAY"
else
# /setting/ulogio.bin (E0525): without it osal_ulogio.ko fails, nobody serves
# the ulogio queue 0x13A, its message pool fills and every task that logs
# (av-cam task 65, bootin, im.elf THREAD_INFRA*) blocks in vpool_alloc.
# The a6400 package ships no ulogio.bin; the ZV-E10 (same CXD90045 platform)
# copy is used as a stand-in [assumption]; its LOGB/PRTB buffers fall inside
# the a6400 cmdline's wbimem=0x500000@0x03085000.  Set ULOGIO= to skip.
# nflasha2 = user-area 0x00800000 (+8 MiB of eMMC boot partitions in the file).
ULOGIO="${ULOGIO-$E/../../firmware/extracted_zve10_v203_packman/firmware.tar_unpacked/0800_appli/setting/ulogio.bin}"
if [ -n "$ULOGIO" ] || [ -n "${SETTING_FILES:-}" ]; then
    if [ "$OVERLAY_REUSED" != 1 ]; then
        dd if="$D/emmc.img" of="$R/setting-part.img" bs=1M skip=$((SET_OFF >> 20)) \
           count=$((SET_LEN >> 20)) status=none
    fi
    if [ -n "$ULOGIO" ]; then
        python3 "$E/tools/fat_add_file.py" --if-absent "$R/setting-part.img" "$ULOGIO" ulogio.bin >&2
    fi
    for item in ${SETTING_FILES:-}; do
        python3 "$E/tools/fat_add_file.py" "$R/setting-part.img" "${item%%:*}" "${item##*:}" >&2
    done
    # qemu-io splits the -c string on whitespace, including within paths.
    # Use a relative source name so a run directory with spaces works.
    QEMU_IO="$(cd "$Q/build" && pwd)/qemu-io"
    (cd "$R" && "$QEMU_IO" -f qcow2 \
        -c "write -q -s setting-part.img $SET_OFF $SET_LEN" "$EMMC_OVERLAY")
fi

# E0572 is an opt-in firmware diagnostic applied only to the disposable overlay.
if [ "${REAR_LCD_DIAGNOSTIC:-0}" = 1 ]; then
    LCD_OFF=$(python3 "$E/tools/rear_lcd_overlay.py" "$D/emmc.img" "$R/rear-lcd-sector.bin")
    QEMU_IO="$(cd "$Q/build" && pwd)/qemu-io"
    (cd "$R" && "$QEMU_IO" -f qcow2 \
        -c "write -q -s rear-lcd-sector.bin $LCD_OFF 512" "$EMMC_OVERLAY")
fi

# PP_UNLOCK=1 (opt-in, default off, E9102): point the Soft Skin menu node at the
# Picture Profile node by rewriting one .dynsym st_value inside the run's
# disposable overlay. The dump, emmc.img and /setting are never modified; a
# stock run is byte-for-byte unaffected. PP_PARTITION_OFFSET is the rootfs
# partition start in emmc.img (a6100 nflasha15: user area 0x800000 + 0x2d800000).
if [ "${PP_UNLOCK:-0}" = 1 ]; then
    PP_OFFSET_ARGS=(--partition-offset "${PP_PARTITION_OFFSET:-0x2e000000}")
    python3 -m tools.research.a6100_picture_profile unlock-offset \
        --emmc "$D/emmc.img" "${PP_OFFSET_ARGS[@]}" \
        --path /lib/CautionConfig.so --out "$R/pp-unlock.bin" \
        --json "$R/pp-unlock.json" >&2
    PP_OFF=$(python3 -c 'import json,sys; print(json.load(open(sys.argv[1]))["source_offset"])' \
             "$R/pp-unlock.json")
    QEMU_IO="$(cd "$Q/build" && pwd)/qemu-io"
    (cd "$R" && "$QEMU_IO" -f qcow2 \
        -c "write -q -s pp-unlock.bin $PP_OFF 4" "$EMMC_OVERLAY")
fi
fi

# E0527: the board replays the captured micro->CPU slots A/C/B on SIO ch3.
MACHINE="${MACHINE_NAME:-sony-a6400}"
if [ -n "$SUBMICRO_RX" ]; then
    # A retained extract can itself be in RUN_DIR; never overwrite it.
    SUBMICRO_STAGED=$(mktemp "$R/submicro-frames.XXXXXX")
    dd if="$SUBMICRO_RX" bs=1 skip="$SUBMICRO_SKIP" count=384 status=none \
        > "$SUBMICRO_STAGED"
    # Check what will actually be replayed, even if the source changed after preflight.
    printf '%s  %s\n' "$SUBMICRO_FRAME_SHA" "$SUBMICRO_STAGED" | sha256_check >&2
    MACHINE="$MACHINE,submicro-frames=$SUBMICRO_STAGED"
elif [ "${SUBMICRO_SYNTHETIC:-0}" = 1 ]; then
    MACHINE="$MACHINE,submicro-synthetic=on"
fi
if [ -n "${CAMERA_MODEL:-}" ]; then
    MACHINE="$MACHINE,camera-model=$CAMERA_MODEL"
fi
if [ "${PERIPHERALS:-0}" = 1 ]; then
    MACHINE="$MACHINE,peripherals=on"
fi
if [ "${TOUCHSCREEN:-0}" = 1 ]; then
    MACHINE="$MACHINE,touchscreen=on"
fi
if [ "${BCM4339:-0}" = 1 ]; then
    MACHINE="$MACHINE,bcm4339=on"
fi
if [ "${HDMI_CEC:-0}" = 1 ]; then
    MACHINE="$MACHINE,hdmi-cec=on"
fi
if [ -n "${HDMI_PLUGGED:-}" ]; then
    if [ "$HDMI_PLUGGED" = 1 ]; then
        MACHINE="$MACHINE,hdmi-plugged=on"
    elif [ "$HDMI_PLUGGED" = 0 ]; then
        MACHINE="$MACHINE,hdmi-plugged=off"
    else
        echo "HDMI_PLUGGED must be 0 or 1." >&2
        exit 1
    fi
fi
if [ "${AUDIO_IO:-0}" = 1 ]; then
    MACHINE="$MACHINE,audio-io=on"
fi
if [ -n "${AUDIO_INPUT:-}" ]; then
    MACHINE="$MACHINE,audio-input=$AUDIO_INPUT"
fi
if [ "${AUDIO_MIC_PLUGGED:-0}" = 1 ]; then
    MACHINE="$MACHINE,audio-mic-plugged=on"
fi
if [ -n "${EMOUNT_LENS:-}" ]; then
    MACHINE="$MACHINE,emount-lens=$EMOUNT_LENS"
fi
if [ "${SUBMICRO_LENS_POWER:-0}" = 1 ]; then
    MACHINE="$MACHINE,submicro-lens-power=on"
fi
if [ "${SUBMICRO_MEM:-0}" = 1 ]; then
    MACHINE="$MACHINE,submicro-mem=on"
fi
if [ "${SD_UHS_U3:-0}" = 1 ]; then
    MACHINE="$MACHINE,sd-uhs-u3=on"
fi
if [ "${CAMPIG_ENABLE_READBACK:-0}" = 1 ]; then
    MACHINE="$MACHINE,campig-enable-readback=on"
fi
if [ "${SGC1_EVENT_A:-0}" = 1 ]; then
    MACHINE="$MACHINE,sgc1-event-a=on"
fi
# GATE_FORCE_PROBE=1 (declared stimulus cond. PROBE gate-force; off by default).
if [ "${GATE_FORCE_PROBE:-0}" = 1 ]; then
    MACHINE="$MACHINE,gate-force-probe=on"
fi
# ENTRY_FORCE_PROBE=1 (declared stimulus cond. PROBE entry-force; off by default).
if [ "${ENTRY_FORCE_PROBE:-0}" = 1 ]; then
    MACHINE="$MACHINE,entry-force-probe=on"
fi
if [ "${REAR_CONTROLS:-0}" = 1 ]; then
    MACHINE="$MACHINE,rear-controls=on"
fi
if [ "${SHUTTER_EDGE_IRQ:-0}" = 1 ]; then
    MACHINE="$MACHINE,shutter-edge-irq=on"
fi
# HOSTWIN=FILE: developer option, FILE mapped as shared RAM at PA 0x50000000 (16 MiB) for fast
# test-file transfer into a running guest (tools/warm.py, tools/hostwin_get.c); not a hardware model.
if [ -n "${HOSTWIN:-}" ]; then
    MACHINE="$MACHINE,hostwin=$HOSTWIN"
fi
if [ "${USB_VBUS_TEST:-0}" = 1 ]; then
    MACHINE="$MACHINE,usb-vbus-test=on"
fi
if [ "${USB_CID_HIGH:-0}" = 1 ]; then
    MACHINE="$MACHINE,usb-cid-high=on"
fi
if [ "${DWC3_GADGET:-1}" = 0 ]; then
    MACHINE="$MACHINE,dwc3-gadget=off"
fi
if [ "${PL330_DMA:-0}" = 1 ]; then
    MACHINE="$MACHINE,pl330-dma=on"
fi
if [ "${WATCHDOG:-1}" = 0 ]; then
    MACHINE="$MACHINE,watchdog=off"
fi
if [ "${WORK_DMA:-0}" = 1 ]; then
    MACHINE="$MACHINE,work-dma=on"
fi
if [ "${DDRB_CONTROL:-0}" = 1 ]; then
    MACHINE="$MACHINE,ddrb-control=on"
fi
if [ "${DFS_CONTROL:-0}" = 1 ]; then
    MACHINE="$MACHINE,dfs-control=on"
fi
if [ "${LOWMEM_ABORT:-0}" = 1 ]; then
    MACHINE="$MACHINE,lowmem-abort=on"
fi
if [ "${STRICT_BUS_ABORT:-0}" = 1 ]; then
    MACHINE="$MACHINE,strict-bus-abort=on"
fi
if [ "${PL310:-0}" = 1 ]; then
    MACHINE="$MACHINE,pl310=on"
fi
if [ "${CRCDC_MODEL:-0}" = 1 ]; then
    MACHINE="$MACHINE,crcdc-model=on"
fi
if [ "${PCIE_LINKUP:-0}" = 1 ]; then
    MACHINE="$MACHINE,pcie-linkup=on"
fi
if [ "${PCIE_ROOTPORT:-0}" = 1 ]; then
    MACHINE="$MACHINE,pcie-rootport=on"
fi
if [ "${PCIE_CARD_READER:-0}" = 1 ]; then
    MACHINE="$MACHINE,pcie-card-reader=on"
fi
if [ -n "${PCIE_CARD_READER_DEVICE:-}" ]; then
    MACHINE="$MACHINE,pcie-card-reader-device=$PCIE_CARD_READER_DEVICE"
fi
if [ "${FE_DMAC_POLL:-0}" = 1 ]; then
    MACHINE="$MACHINE,fe-dmac-poll=on"
fi
if [ "${DFE_DDR_READY:-0}" = 1 ]; then
    MACHINE="$MACHINE,dfe-ddr-ready=on"
fi
if [ "${DFE_DDR_LP:-0}" = 1 ]; then
    MACHINE="$MACHINE,dfe-ddr-lp=on"
fi
if [ "${IMAGER_THERMISTOR:-0}" = 1 ]; then
    MACHINE="$MACHINE,imager-thermistor=on"
fi
if [ -n "${DFE_DRAM_MR8:-}" ]; then
    MACHINE="$MACHINE,dfe-dram-mr8=$DFE_DRAM_MR8"
fi
if [ "${IDT_REG_READBACK:-0}" = 1 ]; then
    MACHINE="$MACHINE,idt-reg-readback=on"
fi
if [ "${NFC_RFDET_IDLE:-0}" = 1 ]; then
    MACHINE="$MACHINE,nfc-rfdet-idle=on"
fi
if [ "${HDMI_LWAITSTAT:-0}" = 1 ]; then
    MACHINE="$MACHINE,hdmi-lwaitstat=on"
fi
if [ "${MISCREG:-0}" = 1 ]; then
    MACHINE="$MACHINE,miscreg=on"
fi
if [ "${LINUX_BOOT:-0}" = 1 ]; then
    MACHINE="$MACHINE,linux-boot=on"
fi
if [ "${F30A_FILL:-0}" = 1 ]; then
    MACHINE="$MACHINE,f30a-fill=on"
fi
if [ "${CLKRST_MODEL:-0}" = 1 ]; then
    MACHINE="$MACHINE,clkrst-model=on"
fi
if [ "${CAIF_CAPTURE_SYNC:-0}" = 1 ]; then
    MACHINE="$MACHINE,caif-capture-sync=on"
fi
if [ "${CAIF_FRAME_PAD:-1}" = 0 ]; then
    MACHINE="$MACHINE,caif-frame-pad=off"
fi
if [ "${PMIC_RESET:-0}" = 1 ]; then
    MACHINE="$MACHINE,pmic-reset=on"
fi
if [ "${REMOTE_SUSPEND_BYPASS:-0}" = 1 ]; then
    MACHINE="$MACHINE,remote-suspend-bypass=on"
fi
if [ "${STILL_CAPTURE:-0}" = 1 ]; then
    MACHINE="$MACHINE,still-capture=on"
fi
if [ "${DFE_SENSOR:-0}" = 1 ]; then
    MACHINE="$MACHINE,dfe-sensor=on"
fi
if [ "${DFE_PATH_END:-0}" = 1 ]; then
    MACHINE="$MACHINE,dfe-path-end=on"
fi
if [ "${SYSV_COLD:-0}" = 1 ]; then
    MACHINE="$MACHINE,sysv-cold=on"
fi
LIVEVIEW_ARGS=()
if [ -n "${LIVEVIEW_SOURCE:-}" ]; then
    LIVEVIEW_ARGS=(-M "liveview-source=${LIVEVIEW_SOURCE//,/,,}")
fi

# Evsel source order (E0557, opt-in): deliver timing-event source 30 (av-cam
# HS root 0x639242D8) EVSEL_LATE_US microseconds after source 29 (frame start
# 0x63924A38) instead of in the same pulse.  The real phase is unknown
# [assumption]; av-cam only needs 30 after 29 and before the first int_HS slot
# step (~4170 us).  Unset = off (the a5000 single-pulse model).
EVSEL=()
if [ -n "${EVSEL_LATE_US:-}" ]; then
    EVSEL=(-global cxd90014-evsel.late-src=30
           -global cxd90014-evsel.late-us="$EVSEL_LATE_US")
fi

P2S=()
if [ "${P2S_TRACE:-0}" = 1 ]; then
    P2S=(-global cxd90014-p2s.trace-transfers=on)
fi
SA=()
if [ "${ZMA1_STARTUP:-0}" = 1 ]; then
    SA=(-global cxd90014-sa.zma1-startup=on)
fi
if [ "${ZMA1_JPEG_FILL:-0}" = 1 ]; then
    SA+=(-global cxd90014-sa.zma1-jpeg-fill=on)
fi
if [ "${ZMA1_JPEG_DECODE:-0}" = 1 ]; then
    SA+=(-global cxd90014-sa.zma1-jpeg-decode=on)
fi
if [ "${MOVIE_CODEC_HLE:-0}" = 1 ]; then
    MACHINE="$MACHINE,movie-codec-hle=on"
    SA+=(-global cxd90014-sa.movie-codec-hle=on)
fi
if [ "${MOVIE_60P_CLOCK:-0}" = 1 ] || [ "${MOVIE_4K30_CLOCK:-0}" = 1 ]; then
    MACHINE="$MACHINE,movie-60p-clock=on"
fi
if [ "${MOVIE_4K30_CLOCK:-0}" = 1 ]; then
    if [ "${CODEC_LIMITS:-0}" != 1 ]; then
        echo "MOVIE_4K30_CLOCK=1 needs CODEC_LIMITS=1" >&2
        exit 2
    fi
    SA+=(-global cxd90045-imola.movie-4k30-clock=on)
fi
if [ "${CODEC_LIMITS:-0}" = 1 ]; then
    if [ "${MOVIE_CODEC_HLE:-0}" != 1 ]; then
        echo "CODEC_LIMITS=1 needs MOVIE_CODEC_HLE=1" >&2
        exit 2
    fi
    SA+=(-global cxd90045-imola.codec-limits=on)
    if [ -n "${CODEC_REPORT:-}" ]; then
        SA+=(-global "cxd90045-imola.codec-report=$CODEC_REPORT")
    fi
    if [ -n "${CODEC_REF_CARD_BPS:-}" ]; then
        SA+=(-global "cxd90045-imola.ref-card-write-bps=$CODEC_REF_CARD_BPS")
    fi
    if [ -n "${CODEC_REF_ENCODER_MBPS:-}" ]; then
        SA+=(-global "cxd90045-imola.ref-encoder-mbps=$CODEC_REF_ENCODER_MBPS")
    fi
    if [ "${GOP_FIDELITY:-0}" = 1 ]; then
        SA+=(-global cxd90045-imola.gop-fidelity=on)
    fi
elif [ "${GOP_FIDELITY:-0}" = 1 ]; then
    echo "GOP_FIDELITY=1 needs CODEC_LIMITS=1" >&2
    exit 2
elif [ -n "${CODEC_REPORT:-}" ]; then
    echo "CODEC_REPORT needs CODEC_LIMITS=1" >&2
    exit 2
fi

echo "machine: $MACHINE" >&2
echo "Backup.bin -> $BACKUP_PA, av-cam.bin -> $AVCAM_PA, overlay $EMMC_OVERLAY" >&2
KERNEL_PATH="${KERNEL_OVERRIDE:-$D/nflasha3-Image}"
INITRD_PATH="${INITRD_OVERRIDE:-$D/nflasha3-initrd}"
if [ -n "$KERNEL_OVERRIDE" ]; then
    printf 'kernel override: %s %s\n' \
        "$(sha256_of "$KERNEL_PATH")" "$KERNEL_PATH" >&2
fi
if [ -n "$INITRD_OVERRIDE" ]; then
    printf 'initrd override: %s %s (%s bytes)\n' \
        "$(sha256_of "$INITRD_PATH")" "$INITRD_PATH" \
        "$(file_size "$INITRD_PATH")" >&2
fi
LOADVM_ARGS=()
if [ -n "${LOADVM:-}" ]; then
    LOADVM_ARGS=(-loadvm "$LOADVM")
fi
DTB_ARGS=()
if [ -n "$DTB_OVERRIDE" ]; then
    printf 'dtb override: %s %s (%s bytes)\n' \
        "$(sha256_of "$DTB_OVERRIDE")" "$DTB_OVERRIDE" \
        "$(file_size "$DTB_OVERRIDE")" >&2
    DTB_ARGS=(-dtb "$DTB_OVERRIDE")
fi
T=()
if [ "${TIMEOUT:-0}" != 0 ]; then
    if command -v timeout >/dev/null 2>&1; then
        T=(timeout "$TIMEOUT")
    elif command -v gtimeout >/dev/null 2>&1; then
        T=(gtimeout "$TIMEOUT")
    else
        echo "TIMEOUT=$TIMEOUT requested but neither timeout nor gtimeout is installed." >&2
        exit 1
    fi
fi
exec ${T[@]+"${T[@]}"} "$Q/build/qemu-system-arm" -M "$MACHINE" -m 1G -nographic -serial "${SERIAL:-mon:stdio}" \
  -kernel "$KERNEL_PATH" -initrd "$INITRD_PATH" ${DTB_ARGS[@]+"${DTB_ARGS[@]}"} \
  -append "$CMD ${EXTRA:-}" \
  -drive if=sd,format=qcow2,file="$EMMC_OVERLAY" \
  -device loader,file="$R/Backup.bin",addr="$BACKUP_PA",force-raw=on \
  -device loader,file="$R/av-cam.bin",addr="$AVCAM_PA",force-raw=on \
  ${IDT_BOOT[@]+"${IDT_BOOT[@]}"} ${EVSEL[@]+"${EVSEL[@]}"} ${P2S[@]+"${P2S[@]}"} ${SA[@]+"${SA[@]}"} ${LIVEVIEW_ARGS[@]+"${LIVEVIEW_ARGS[@]}"} ${SD[@]+"${SD[@]}"} \
  ${RECIPE_ARGS[@]+"${RECIPE_ARGS[@]}"} ${LOADVM_ARGS[@]+"${LOADVM_ARGS[@]}"} \
  ${QEMU_EXTRA--icount shift=0,sleep=on}
