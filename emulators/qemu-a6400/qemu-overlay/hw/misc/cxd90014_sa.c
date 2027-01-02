/* SPDX-License-Identifier: GPL-2.0-or-later */
/*
 * Adapted for sony-a6400 from Oein/a5000-emulator hw/misc/cxd90014_sa.c
 * (GPL-2.0, Park SungHyun).  The a6400 av-cam.bin contains the same four
 * core ID strings and the same base addresses.  Trace points are stderr
 * lines for the first few starts.
 */

/*
 * CXD90014 SA DSP core, "null SA" model (a5000, fw 1.10).
 *
 * Spec: docs/RE_SA_DSP.md §5 (context: RE_LIVEVIEW_REQUEST.md §3-§4,
 * RE_SD_MEDIA_SERVICE.md §3.3 / §7.2).  Addresses below are av-cam.bin
 * VAs (load address 0x43541000).
 *
 * Four instances, one per core (av-cam accessors 43923E74..43924660):
 *   core 0  0xF34A0000  IRQ A/B/C = GIC 51 / 52 / 53  ID "ZMA0V1.0SA5_V1.0"
 *   core 1  0xF34B0000  IRQ A/B/C = GIC 54 / 55 / 56  ID "ZMA1V1.0SA5_V1.0"
 *   core 2  0xF34C0000  IRQ A/B/C = GIC 61 / 62 / 63  ID "SA0_V1.0SA5_V1.0"
 *   core 3  0xF35C0000  IRQ A/B/C = GIC 64 / 65 / 66  ID "SA1_V1.0SA5_V1.0"
 * Region size 0x1000 (hypothesis: the highest offset av-cam uses is +0x22C).
 * The clock/reset block 0xF3400000 stays on the catch-all register file and
 * does not gate this model (RE_SA_DSP §5.1, [?] which register gates).
 *
 * Registers (per core):
 *   +0x000         RW latch, bit0 = run enable (43923E74)
 *   +0x004         RW latch, bit0 = GO (43923EE0).  Writing bit0 = 1 while
 *                  +0x000 bit0 = 1 starts a "function" (below).  Bit0 reads
 *                  1 while running and 0 after completion (hypothesis: the
 *                  read site 43923EAC was not traced; 0 after completion is
 *                  the safe choice, RE_SA_DSP §5.2)
 *   +0x008 +0x00C  RW latches (+0x008 = 0x80000000 for DRAM programs,
 *   +0x01C +0x030  43923F18; +0x030 = program entry PA, 43924070)
 *   +0x084 +0x088  read 0 (only printed with the result, 439240A0/D4)
 *   +0x0F0..+0x0FF read-only 16-byte core ID, compared at task-44 init
 *                  (4391B334); 4 little-endian words of the ASCII string
 *   +0x100/140/200 source A/B/C status byte: read 0 (ISR 4391A4C4 copies it
 *                  into the event)
 *   +0x104/144/204 source A/B/C interrupt factor (byte).  Write = clear the
 *                  written bits (W1C): the ISR writes back the value it read,
 *                  the arm step 43925FB4 writes 0xFF.  The 0xFF must not read
 *                  back, or the 0x41 result carries int_fact 0xFF and ZIT
 *                  rejects it (RE_SA_DSP §5.2 pitfall)
 *   +0x108/148/208 source A/B/C factor enable mask (byte), RW latch.  Arming
 *                  writes 0xFF, the ISR writes 0 (43924214)
 *   +0x110..+0x11C, +0x150..+0x15C, +0x210..+0x21C
 *                  host->SA mailboxes A/B/C, RW latches (43924284)
 *   +0x120..+0x12C, +0x160..+0x16C, +0x220..+0x22C
 *                  SA->host mailboxes A/B/C: read 0 (copied into the 0x41
 *                  result by 43AC864E, only printed on error)
 *   anything else  RW latch + LOG_UNIMP
 * IRQ line X = (factor_X & mask_X & 0xFF) != 0, level (RE_SA_DSP §1.3).
 *
 * Start behaviour (HLE, AI_WORKFLOW §1.5: the SA program ISA is unknown):
 * a GO write logs the entry PA, +0x008 and the source-A host->SA mailbox
 * (trace event cxd_sa_start plus a LOG_UNIMP line, so later SA clients can
 * be identified), then arms a one-shot timer.  The completion cannot happen
 * inside the MMIO write: the ISR posts to SA manager task 44, which is the
 * task doing the write.  On expiry factor A |= 0x01 ("finished": int_fact 1,
 * SDF WrapSaCalcBase 436532D0, ZIT 4398EA3C) and GO bit0 clears.  +0x000 is
 * left as written (hypothesis, RE_SA_DSP §5.3 [?]).  Sources B and C are
 * wired but never raised. Every result message is built by av-cam
 * (4391D3BC). The opt-in a6400 ZMA1 startup handshake recognizes one
 * original boot program. Its separate JPEG fill operation only initializes
 * the requested output surface and reports through the existing SA IRQ.
 *
 * Open questions (RE_SA_DSP §7): real run time (the 100 us default is a
 * placeholder), semantics of +0x004 read-back, +0x008/+0x00C/+0x01C,
 * +0x084/+0x088 and the status bytes; which clients use sources B/C.
 */

#include "qemu/osdep.h"
#include "hw/misc/cxd90045_cam.h"
#include "hw/misc/cxd90045_movie_clock.h"
#include "hw/misc/cxd90045_peripherals.h"
#include "hw/core/sysbus.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "migration/vmstate.h"
#include "hw/misc/cxd90045_jpeg.h"
#include "qapi/error.h"
#include "qemu/rcu.h"
#include "qemu/timer.h"
#include "qemu/log.h"
#include "qemu/error-report.h"
#include "qemu/module.h"
#include "system/address-spaces.h"
#include "qom/object.h"

#define TYPE_CXD_SA "cxd90014-sa"
OBJECT_DECLARE_SIMPLE_TYPE(CxdSaState, CXD_SA)

#define SA_SIZE     0x1000
#define SA_NSRC     3               /* sources A, B, C */
#define SA_IDLEN    16

#define SA_RUN      0x000
#define SA_GO       0x004
#define SA_PROG     0x008
#define SA_SEND_A   0x00C
#define SA_ENTRY    0x030
#define SA_ID       0x0F0
#define SA_MBOX_A   0x110
#define SA_MBOX_B   0x150
#define SA_MBOX_C   0x210
#define SA_ZMA1_BOOT_FACTOR  0x80
#define SA_ZMA_DECODE_CMD    0x00001100
#define SA_ZMA1_FILL_CMD     0x00001300
#define SA_ZMA_ENCODE_CMD    0x00001400
#define SA_ZMA_ENCODE2_CMD   0x00001600
#define SA_ZMA_TANZ_READY_CMD 0x00001800
#define SA_ZMA_TANZ_ENC_CMD  0x00001900
#define SA_ZMA_TANZ_SORT_CMD 0x00001A00
#define SA_ZMA_ESTIMATE_CMD  0x00001B00
#define SA_ZMA1_FILL_BYTES   0x180
#define SA_ZMA_TANZ_SORT_BYTES 0x200
/*
 * Full-frame tanz_sort output bound.  ILCE-7RM4A stills are 9504x6336
 * (198 tanzaku strips: 64 + 196 x 48 + 32 px), above the 8192 bound kept
 * for single encode/decode ops; baseline JPEG allows up to 65535.
 */
#define SA_TANZ_SORT_MAX_DIM 16384u
#define SA_ZMA1_STARTUP_CODE_BYTES 2692
#define SA_ZMA0_STARTUP_CODE_SHA256 \
    "83a3e61b07c48dc5ea132352da8763a742fded71a60eceedc735f02b3c0986c9"
#define SA_ZMA1_STARTUP_CODE_SHA256 \
    "46a92d9fc1c715a13477f9792c623ca633598b6595978ad761551570e31eaff4"

/* per-source register block: A = +0x100, B = +0x140, C = +0x200 */
static const hwaddr sa_src_base[SA_NSRC] = { 0x100, 0x140, 0x200 };

struct CxdSaState {
    SysBusDevice parent_obj;
    MemoryRegion mr;
    QEMUTimer *done;
    QEMUTimer *done_b;
    QEMUTimer *done_c;
    QEMUTimer *znr_timer;
    uint32_t znr_share;
    uint8_t znr_bank;
    qemu_irq irq[SA_NSRC];

    uint32_t r[SA_SIZE / 4];        /* latches */
    uint32_t mbox_out_a[4];         /* SA->host mailbox A (+0x120..+0x12C) */
    uint8_t factor[SA_NSRC];
    uint8_t mask[SA_NSRC];
    uint8_t completion_factor;
    bool running;
    bool running_b;
    bool running_c;
    bool zma1_ready;
    uint32_t pending_op;            /* 0x1100, 0x1300, 0x1B00, or movie op */
    uint32_t fill_desc;
    uint32_t pending_op_b;
    uint32_t fill_desc_b;
    uint32_t pending_op_c;
    uint32_t fill_desc_c;
    uint32_t starts;
    uint32_t venc_es_pa;
    uint32_t venc_es_size;
    uint32_t venc_es_wp;
    uint32_t venc_frames;
    DeviceState *movie_clock;
    DeviceState *movie_audio;
    QEMUTimer *aud_enc_timer;
    bool movie_60p_clock;
    int64_t aud_due_ns; /* Derived from aud_enc_timer after load. */
    bool aud_enc_active;
    bool aud_lpcm_be;
    uint64_t aud_stop_sample;
    bool aud_stop_pending;
    uint8_t aud_stop_ticks;
    uint32_t aud_shm_pa;
    uint32_t aud_pcm_base;
    uint32_t aud_pcm_size;
    uint32_t aud_pcm_rp;
    uint32_t aud_es_base;
    uint32_t aud_es_size;
    uint32_t aud_es_wp;
    uint32_t aud_aaug_base;
    uint32_t aud_aaug_size;
    uint32_t aud_aaug_wp;
    uint32_t aud_rep_idx;
    uint64_t aud_pts_48k;
    bool tanz_valid;
    uint32_t tanz_src_yc_pa;
    uint32_t tanz_width;
    uint32_t tanz_total_width;
    uint32_t tanz_height;
    uint32_t tanz_pitch_px;
    bool tanz_is_420;
    uint16_t tanz_dri;
    uint8_t tanz_q_luma[64];
    uint8_t tanz_q_chroma[64];

    /* properties */
    uint32_t index;
    uint64_t base;                  /* log only */
    char *core_id;
    uint32_t delay_us;
    bool zma1_startup;
    bool zma1_jpeg_fill;
    bool zma1_jpeg_decode;
    bool movie_codec_hle;
    bool zoom_nr_release;
    bool zoom_nr_interior_start;
    uint8_t id[SA_IDLEN];
};

#define R(o) (s->r[(o) / 4])

static void sa_update(CxdSaState *s)
{
    for (int i = 0; i < SA_NSRC; i++) {
        qemu_set_irq(s->irq[i], (s->factor[i] & s->mask[i]) != 0);
    }
}

/* Classify a word offset: source index and register within it, or -1. */
static int sa_src_reg(hwaddr w, hwaddr *reg)
{
    for (int i = 0; i < SA_NSRC; i++) {
        if (w >= sa_src_base[i] && w < sa_src_base[i] + 0x30) {
            *reg = w - sa_src_base[i];
            return i;
        }
    }
    return -1;
}

static bool sa_ram_range(hwaddr addr, hwaddr len, bool write)
{
    hwaddr translated, span = len;
    MemoryRegion *mr;

    RCU_READ_LOCK_GUARD();
    mr = address_space_translate(&address_space_memory, addr, &translated,
                                 &span, write, MEMTXATTRS_UNSPECIFIED);
    return span >= len && memory_region_is_ram(mr) &&
           !memory_region_is_rom(mr) && !memory_region_is_ram_device(mr);
}

/*
 * ILCE-6400 v2.00 SA1. The host writes the loader table at 0x63a7d24e
 * and 0x63a7d27c. The field at +0x30 is a payload address, 512 bytes
 * past the original Zoom NR container. Match the complete three files,
 * including the header selected by 0x63a71cc8, before accepting a job.
 * The release-only model uses no PCM data and never posts an interrupt.
 */
#define SA_ZNR_TABLE       0x23fe8180u
#define SA_ZNR_STARTUP     0x23fea000u
#define SA_ZNR_PRESET_LEN  0x4000u
#define SA_ZNR_SHARE_LEN   0x200u
#define SA_ZNR_RING_LEN    0x10e000u
#define SA_ZNR_POLL_NS     (NANOSECONDS_PER_SECOND / 60) /* timing hypothesis */

static bool sa_znr_match(hwaddr pa, size_t size, const char *sha256)
{
    g_autofree uint8_t *data = NULL;
    g_autofree char *hash = NULL;

    if (!sa_ram_range(pa, size, false)) {
        return false;
    }
    data = g_malloc(size);
    if (address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           data, size) != MEMTX_OK) {
        return false;
    }
    hash = g_compute_checksum_for_data(G_CHECKSUM_SHA256, data, size);
    return g_str_equal(hash, sha256);
}

static bool sa_znr_programs(void)
{
    /* sa_zima_startup_minna1, sa_integenc and sa_zoom_nr respectively. */
    return sa_znr_match(SA_ZNR_TABLE, 64,
        "1a28d3ef91bc76c03f57bdf5b690bce00c110a95ebb6b5af0d2b9d40b0451a93") &&
        sa_znr_match(SA_ZNR_STARTUP, 3204,
        "05799cab8f2c231d267bfb8bfa4d46da0146f5b4363bf9caeb48da0ba512601c") &&
        sa_znr_match(0xfe000000, 380804,
        "be96d41105adf2e6eec8fcb61c0e6422e55ba634b1514918f0e5552bb36a6f67") &&
        sa_znr_match(0xfe2cb680, 94212,
        "0fb1cba28f5b84e366ebf8fefa7bf9e6991cad71f0db290042c9b8b3fd61b735");
}

static bool sa_znr_live(CxdSaState *s)
{
    return s->zoom_nr_release && s->movie_codec_hle && s->index == 3 &&
           R(SA_RUN) == 1 && R(SA_GO) == 1 && R(SA_PROG) == 0x80000000 &&
           R(SA_ENTRY) == SA_ZNR_STARTUP + 0x200 &&
           R(SA_MBOX_B) == SA_ZNR_TABLE && R(SA_MBOX_A) == s->znr_share;
}

/*
 * E1300032. The ARM start copies a single driver position to all four
 * entries. A later update can move the selected producer independently.
 * The additional case requires the original ring, bank zero and the
 * unused producer still one measured 3200-byte step beyond that position.
 */
static bool sa_znr_positions(CxdSaState *s, const uint8_t *data,
                             uint32_t base, uint32_t second)
{
    uint32_t origin = ldl_le_p(data + 0x1d8);
    uint32_t offset = origin - base;

    if (ldl_le_p(data + 0x1dc) != origin ||
        ldl_le_p(data + 0x1f0) != origin ||
        ldl_le_p(data + 0x1f4) != origin) {
        return false;
    }
    if (origin == base) {
        return true;
    }
    return s->zoom_nr_interior_start && !s->znr_bank &&
           s->znr_share == 0x3e978400 && base == 0x3e842400 &&
           !(offset & 3) && offset < SA_ZNR_RING_LEN &&
           second == base + (offset + 3200) % SA_ZNR_RING_LEN;
}

static bool sa_znr_request(CxdSaState *s, const uint8_t *data)
{
    uint32_t preset = ldl_le_p(data + 4);
    uint32_t base = ldl_le_p(data + 0x1d0);
    uint32_t first = ldl_le_p(data + 0x1e0);
    uint32_t second = ldl_le_p(data + 0x1e4);

    /* Only the observed mode-9 layout with an initially empty second ring. */
    if (ldl_le_p(data) != 9 || ldl_le_p(data + 0x1c4) != 9 ||
        ldl_le_p(data + 0x1c8) != 1 ||
        ldl_le_p(data + 0x1cc) != s->znr_bank ||
        ldl_le_p(data + 0x1fc) ||
        preset != s->znr_share - SA_ZNR_PRESET_LEN ||
        base < 0x04000000 || (base & 3) ||
        (uint64_t)base + SA_ZNR_RING_LEN > preset ||
        ldl_le_p(data + 0x1d4) != SA_ZNR_RING_LEN ||
        !sa_znr_positions(s, data, base, second) ||
        ldl_le_p(data + 0x1e8) != base ||
        ldl_le_p(data + 0x1ec) != SA_ZNR_RING_LEN ||
        ((first | second) & 3) || first < base || second < base ||
        first - base >= SA_ZNR_RING_LEN || second - base >= SA_ZNR_RING_LEN ||
        !sa_ram_range(base, SA_ZNR_RING_LEN, false)) {
        return false;
    }

    /* The selected SYSV value is the sole populated word in this interval. */
    for (unsigned off = 8; off < 0x1c4; off += 4) {
        if (ldl_le_p(data + off) != (off == 0x194 ? 5 : 0)) {
            return false;
        }
    }
    return sa_znr_match(preset, SA_ZNR_PRESET_LEN,
        "7c0863a9acb35523c9574763096e140d8f1ecea3180cf9ce02ba81c3c79de913") &&
        sa_znr_programs();
}

static bool sa_znr_store(CxdSaState *s, unsigned offset, uint32_t value)
{
    uint8_t word[4];

    stl_le_p(word, value);
    return address_space_write(&address_space_memory, s->znr_share + offset,
                               MEMTXATTRS_UNSPECIFIED, word, sizeof(word)) ==
           MEMTX_OK;
}

static void sa_znr_cancel(CxdSaState *s)
{
    timer_del(s->znr_timer);
    s->znr_share = 0;
    s->znr_bank = 0;
}

static void sa_znr_tick(void *opaque)
{
    CxdSaState *s = opaque;
    uint8_t data[SA_ZNR_SHARE_LEN];

    if (!sa_znr_live(s) || s->znr_bank > 1 ||
        s->znr_share < 0x04000000 + SA_ZNR_PRESET_LEN ||
        s->znr_share > 0x40000000 - sizeof(data) || (s->znr_share & 3) ||
        !sa_ram_range(s->znr_share, sizeof(data), false) ||
        address_space_read(&address_space_memory, s->znr_share,
                           MEMTXATTRS_UNSPECIFIED, data,
                           sizeof(data)) != MEMTX_OK) {
        sa_znr_cancel(s);
        return;
    }
    if (ldl_le_p(data + 0x1f8) == 2) {
        /*
         * Terminal controller iteration only. The stock program selects the
         * next bank (0x5de00bf2), consumes the request (0x5de00c22) and
         * publishes 3 last (0x5de00c6a). Its peer handles 1, 3, 2 without
         * reading the PCM ring for this preset. Fail closed on other inputs.
         */
        if (!sa_znr_request(s, data) ||
            !sa_ram_range(s->znr_share, sizeof(data), true) ||
            !sa_znr_store(s, 0x1cc, s->znr_bank ^ 1) ||
            !sa_znr_store(s, 0x1c8, 0) || !sa_znr_store(s, 0x1f8, 3)) {
            qemu_log_mask(LOG_UNIMP, "cxd90014-sa3: unsupported Zoom NR "
                          "release at 0x%08x\n", s->znr_share);
            sa_znr_cancel(s);
            return;
        }
        qemu_log_mask(LOG_UNIMP, "cxd90014-sa3: Zoom NR release at 0x%08x "
                      "bank %u\n", s->znr_share, s->znr_bank);
        s->znr_bank ^= 1;
    }
    timer_mod(s->znr_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              SA_ZNR_POLL_NS);
}

static void sa_znr_start(CxdSaState *s)
{
    sa_znr_cancel(s);
    s->znr_share = R(SA_MBOX_A);
    if (!sa_znr_live(s) || s->mask[0] != SA_ZMA1_BOOT_FACTOR ||
        s->mask[2] != SA_ZMA1_BOOT_FACTOR || !sa_znr_programs()) {
        s->znr_share = 0;
        return;
    }
    timer_mod(s->znr_timer, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              SA_ZNR_POLL_NS);
}

/*
 * E0650 / F01 DGI op 0x13: 4:2:2 output fill. Supports both full-buffer
 * fills (width == pitch, dst == ext_base) and 2D sub-rectangle fills (width <=
 * pitch, dst >= ext_base inside [ext_base, ext_base + ext_len)).  +0x68 is the
 * colour, one UYVY pixel pair written across the rectangle: the ILCE-6400 live
 * view sends neutral 0x00800080 (E0650), the ILCE-7RM4A 1.13 movie thumbnail
 * video-range black 0x10801080 over 1280 x 720 (E0825).
 */
static bool sa_jpeg_fill(uint32_t pa)
{
    uint8_t d[SA_ZMA1_FILL_BYTES];
    uint32_t width, height, pitch, dst, report, color;
    uint32_t num_ext, ext_w0, ext_base, ext_len;
    hwaddr map_len, result_len = sizeof(uint32_t);
    uint8_t *buf, *result;

    if ((pa & 0x7f) || pa < 0x04000000 || pa > 0x40000000 - sizeof(d) ||
        !sa_ram_range(pa, sizeof(d), false) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           d, sizeof(d)) != MEMTX_OK) {
        return false;
    }

    width = ldl_le_p(d + 0x18);
    height = ldl_le_p(d + 0x1c);
    pitch = ldl_le_p(d + 0x20);
    dst = ldl_le_p(d + 0x44);
    report = ldl_le_p(d + 0x5c);
    color = ldl_le_p(d + 0x68);
    num_ext = ldl_le_p(d + 0x110);
    ext_w0 = ldl_le_p(d + 0x120);
    ext_base = ldl_le_p(d + 0x124);
    ext_len = ext_w0 & 0x0FFFFF80u;

    if (!width || (width & 1u) || width > pitch || pitch > 4096 ||
        !height || height > 2160 ||
        num_ext != 1 || !(ext_w0 & 1u) || (ext_w0 & 0xF000007Eu) != 0 ||
        !ext_len || ext_base != ldl_le_p(d + 0x118)) {
        return false;
    }
    if ((dst & 3u) || dst < ext_base || ext_base < 0x04000000u ||
        (uint64_t)ext_base + ext_len > 0x40000000ULL) {
        return false;
    }
    uint64_t dst_off = dst - ext_base;
    uint64_t row_bytes = 2ULL * width;
    uint64_t pitch_bytes = 2ULL * pitch;
    if (dst_off + pitch_bytes * (height - 1u) + row_bytes > ext_len) {
        return false;
    }

    for (size_t i = 0; i < sizeof(d); i += sizeof(uint32_t)) {
        switch (i) {
        case 0x18:
        case 0x1c:
        case 0x20:
        case 0x44:
        case 0x5c:
        case 0x68:
        case 0x110:
        case 0x118:
        case 0x120:
        case 0x124:
            break;
        default:
            if (ldl_le_p(d + i) != 0) {
                return false;
            }
            break;
        }
    }
    if ((report & 0x7f) || report < pa + sizeof(d) ||
        report > 0x40000000u - 8 ||
        !sa_ram_range(ext_base, ext_len, true) ||
        !sa_ram_range(report + 4, sizeof(uint32_t), true)) {
        return false;
    }

    map_len = ext_len;
    buf = address_space_map(&address_space_memory, ext_base, &map_len, true,
                            MEMTXATTRS_UNSPECIFIED);
    if (!buf) {
        return false;
    }
    if (map_len != ext_len) {
        address_space_unmap(&address_space_memory, buf, map_len, true, 0);
        return false;
    }

    result = address_space_map(&address_space_memory, report + 4, &result_len,
                               true, MEMTXATTRS_UNSPECIFIED);
    if (!result || result_len != sizeof(uint32_t)) {
        if (result) {
            address_space_unmap(&address_space_memory, result, result_len,
                                true, 0);
        }
        address_space_unmap(&address_space_memory, buf, map_len, true, 0);
        return false;
    }

    for (uint32_t y = 0; y < height; y++) {
        uint8_t *row = buf + dst_off + (size_t)y * pitch_bytes;
        for (size_t x = 0; x < row_bytes; x += sizeof(uint32_t)) {
            stl_le_p(row + x, color);
        }
    }
    address_space_unmap(&address_space_memory, buf, map_len, true, ext_len);
    /* The original fill consumer accepts result word +4 equal to 1 or 2. */
    stl_le_p(result, 1);
    address_space_unmap(&address_space_memory, result, result_len, true,
                        result_len);
    return true;
}

/*
 * DGI op 0x11 (0x00001100): authentic JPEG decode from guest DRAM.
 * Supports both standalone full-JPEG descriptors (d+0x34 starts with FF D8,
 * d+0x18 = dst_w in pixels) and real av-cam ZMA1 hardware descriptors
 * (d+0x34 + (d+0x04 & 0x7F) = raw ECS after SOS, d+0x18 = dst_w in 16-px
 * units, d+0x80/d+0xC0 = BE-in-u32 QTables), writing 1 to report_pa + 4.
 */
static bool sa_jpeg_decode(uint32_t pa)
{
    uint8_t d[SA_ZMA1_FILL_BYTES];

    if ((pa & 0x7f) || pa < 0x04000000 || pa > 0x40000000 - sizeof(d) ||
        !sa_ram_range(pa, sizeof(d), false) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           d, sizeof(d)) != MEMTX_OK) {
        return false;
    }

    uint32_t src_jpeg_pa = ldl_le_p(d + 0x34);
    uint32_t src_jpeg_len = ldl_le_p(d + 0x38) & 0x3FFFFFFFu;
    uint32_t dst_yc_pa = ldl_le_p(d + 0x44);
    uint32_t report_pa = ldl_le_p(d + 0x5c);
    uint32_t crop_en = ldl_le_p(d + 0x24) & 1u;
    uint32_t crop_xy = ldl_le_p(d + 0x28);
    uint32_t crop_wh = ldl_le_p(d + 0x2c);

    if (!src_jpeg_len || src_jpeg_len > (32u << 20) ||
        src_jpeg_pa < 0x04000000u ||
        (uint64_t)src_jpeg_pa + src_jpeg_len > 0x40000000ULL ||
        !sa_ram_range(src_jpeg_pa, src_jpeg_len, false)) {
        return false;
    }

    uint32_t ecs_off = ldl_le_p(d + 0x04) & 0x7Fu;
    uint8_t head[2] = { 0, 0 };
    if (src_jpeg_len >= 2 &&
        address_space_read(&address_space_memory, src_jpeg_pa,
                           MEMTXATTRS_UNSPECIFIED, head, 2) != MEMTX_OK) {
        return false;
    }
    bool full_jpeg = (ecs_off == 0 && head[0] == 0xFF && head[1] == 0xD8);

    uint32_t dst_w = ldl_le_p(d + 0x18) & 0xFFFFu;
    if (!full_jpeg) {
        dst_w *= 16u;
    }
    uint32_t dst_h = ldl_le_p(d + 0x1c) & 0xFFFFu;
    uint32_t dst_pitch_px = ldl_le_p(d + 0x20) & 0xFFFFu;

    if (!dst_w || (dst_w & 1u) || dst_w > 8192 || !dst_h || dst_h > 8192 ||
        dst_pitch_px < dst_w || dst_pitch_px > 16384) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90014-sa: jpeg_decode bad dims full=%d w=%u h=%u pitch=%u\n",
                      full_jpeg, dst_w, dst_h, dst_pitch_px);
        return false;
    }
    uint32_t dst_stride = 2u * dst_pitch_px;
    size_t dst_bytes = (size_t)dst_stride * dst_h;
    if (dst_yc_pa < 0x04000000u ||
        (uint64_t)dst_yc_pa + dst_bytes > 0x40000000ULL ||
        report_pa < 0x04000000u || report_pa > 0x40000000u - 16u ||
        !sa_ram_range(dst_yc_pa, dst_bytes, true) ||
        !sa_ram_range(report_pa, 12, true)) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90014-sa: jpeg_decode bad dst=0x%08x bytes=0x%zx rpt=0x%08x\n",
                      dst_yc_pa, dst_bytes, report_pa);
        return false;
    }

    g_autofree uint8_t *jpeg_buf = g_malloc(src_jpeg_len);
    g_autofree uint8_t *uyvy_buf = g_malloc(dst_bytes);
    for (size_t i = 0; i + 4 <= dst_bytes; i += 4) {
        uyvy_buf[i + 0] = 0x80;
        uyvy_buf[i + 1] = 0x10;
        uyvy_buf[i + 2] = 0x80;
        uyvy_buf[i + 3] = 0x10;
    }
    if (address_space_read(&address_space_memory, src_jpeg_pa,
                           MEMTXATTRS_UNSPECIFIED, jpeg_buf,
                           src_jpeg_len) != MEMTX_OK) {
        return false;
    }

    Cxd90045JpegCrop crop = {
        .enabled = crop_en != 0,
        .x = (uint16_t)(crop_xy & 0xFFFFu),
        .y = (uint16_t)(crop_xy >> 16),
        .w = (uint16_t)(crop_wh & 0xFFFFu),
        .h = (uint16_t)(crop_wh >> 16),
    };

    bool ok;
    if (full_jpeg) {
        ok = cxd90045_jpeg_decode_to_uyvy(jpeg_buf, src_jpeg_len, uyvy_buf,
                                          dst_w, dst_h, dst_stride, &crop);
    } else {
        if (src_jpeg_len <= ecs_off) {
            return false;
        }
        bool is_420 = (ldl_le_p(d + 0x00) & 0x100u) != 0;
        uint16_t dri = (uint16_t)(ldl_le_p(d + 0x0c) & 0xFFFFu);
        uint32_t scale = (ldl_le_p(d + 0x30) >> 17) & 3u;
        uint32_t src_w = dst_w << scale;
        uint32_t src_h = dst_h << scale;

        /* If Read Extent 0 precedes src_jpeg_pa, recover exact SOF0 dimensions. */
        uint32_t ext0_pa = ldl_le_p(d + 0x124);
        if (ext0_pa >= 0x04000000u && ext0_pa < src_jpeg_pa &&
            src_jpeg_pa - ext0_pa <= 0x10000u &&
            sa_ram_range(ext0_pa, src_jpeg_pa - ext0_pa, false)) {
            size_t hlen = src_jpeg_pa - ext0_pa;
            g_autofree uint8_t *hdr = g_malloc(hlen);
            if (address_space_read(&address_space_memory, ext0_pa,
                                   MEMTXATTRS_UNSPECIFIED, hdr,
                                   hlen) == MEMTX_OK &&
                hlen >= 2 && hdr[0] == 0xFF && hdr[1] == 0xD8) {
                size_t pos = 2;
                while (pos + 2 <= hlen) {
                    if (hdr[pos] != 0xFF) {
                        pos++;
                        continue;
                    }
                    while (pos < hlen && hdr[pos] == 0xFF) {
                        pos++;
                    }
                    if (pos >= hlen) {
                        break;
                    }
                    uint8_t m = hdr[pos++];
                    if (m == 0xD9 || m == 0xDA) {
                        break;
                    }
                    if (m == 0xD8 || m == 0x01 || (m >= 0xD0 && m <= 0xD7)) {
                        continue;
                    }
                    if (pos + 2 > hlen) {
                        break;
                    }
                    uint16_t slen = ((uint16_t)hdr[pos] << 8) | hdr[pos + 1];
                    if (slen < 2 || pos + slen > hlen) {
                        break;
                    }
                    if (m == 0xC0 && slen >= 7) {
                        uint16_t sh = ((uint16_t)hdr[pos + 3] << 8) | hdr[pos + 4];
                        uint16_t sw = ((uint16_t)hdr[pos + 5] << 8) | hdr[pos + 6];
                        if (sw > 0 && sh > 0 && sw <= 8192 && sh <= 8192) {
                            src_w = sw;
                            src_h = sh;
                        }
                        break;
                    }
                    pos += slen;
                }
            }
        }

        uint8_t q_luma[64], q_chroma[64];
        for (unsigned w = 0; w < 16; w++) {
            uint32_t wl = ldl_le_p(d + 0x80 + 4 * w);
            uint32_t wc = ldl_le_p(d + 0xC0 + 4 * w);
            q_luma[4 * w + 0] = (wl >> 24) & 0xFFu;
            q_luma[4 * w + 1] = (wl >> 16) & 0xFFu;
            q_luma[4 * w + 2] = (wl >> 8) & 0xFFu;
            q_luma[4 * w + 3] = wl & 0xFFu;
            q_chroma[4 * w + 0] = (wc >> 24) & 0xFFu;
            q_chroma[4 * w + 1] = (wc >> 16) & 0xFFu;
            q_chroma[4 * w + 2] = (wc >> 8) & 0xFFu;
            q_chroma[4 * w + 3] = wc & 0xFFu;
        }

        ok = cxd90045_jpeg_decode_ecs_to_uyvy(
            jpeg_buf + ecs_off, src_jpeg_len - ecs_off, src_w, src_h, is_420,
            dri, q_luma, q_chroma, uyvy_buf, dst_w, dst_h, dst_stride, &crop);
    }

    if (!ok) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90014-sa: jpeg_decode codec failed full=%d src=0x%08x len=0x%x "
                      "ecs_off=%u w=%u h=%u ext0=0x%08x\n",
                      full_jpeg, src_jpeg_pa, src_jpeg_len, ecs_off,
                      dst_w, dst_h, ldl_le_p(d + 0x124));
        return false;
    }

    if (address_space_write(&address_space_memory, dst_yc_pa,
                            MEMTXATTRS_UNSPECIFIED, uyvy_buf,
                            dst_bytes) != MEMTX_OK) {
        return false;
    }

    uint8_t rpt[12];
    stl_le_p(rpt + 0, 0);
    stl_le_p(rpt + 4, 1);
    stl_le_p(rpt + 8, src_jpeg_len);
    address_space_write(&address_space_memory, report_pa,
                        MEMTXATTRS_UNSPECIFIED, rpt, sizeof(rpt));
    return true;
}

static void sa_fill_smpte_uyvy(uint8_t *buf, uint32_t width, uint32_t height,
                               uint32_t stride)
{
    static const uint8_t bars[8][4] = {
        { 0x80, 0xEB, 0x80, 0xEB }, /* White */
        { 0x10, 0xD2, 0x92, 0xD2 }, /* Yellow */
        { 0xA6, 0xAA, 0x10, 0xAA }, /* Cyan */
        { 0x36, 0x91, 0x22, 0x91 }, /* Green */
        { 0xCA, 0x6A, 0xDE, 0x6A }, /* Magenta */
        { 0x5A, 0x51, 0xF0, 0x51 }, /* Red */
        { 0xF0, 0x29, 0x6E, 0x29 }, /* Blue */
        { 0x80, 0x10, 0x80, 0x10 }, /* Black */
    };
    g_autofree uint8_t *row = g_malloc(stride);
    memset(row, 0, stride);
    for (uint32_t x = 0; x + 1 < width; x += 2) {
        unsigned b = (unsigned)((uint64_t)x * 8u / width);
        if (b > 7u) {
            b = 7u;
        }
        row[2 * x + 0] = bars[b][0];
        row[2 * x + 1] = bars[b][1];
        row[2 * x + 2] = bars[b][2];
        row[2 * x + 3] = bars[b][3];
    }
    for (uint32_t y = 0; y < height; y++) {
        memcpy(buf + (size_t)y * stride, row, stride);
    }
}

static void sa_extract_qtables(const uint8_t *d, uint8_t q_luma[64],
                               uint8_t q_chroma[64])
{
    for (unsigned w = 0; w < 16; w++) {
        uint32_t wl = ldl_le_p(d + 0x80 + 4 * w);
        uint32_t wc = ldl_le_p(d + 0xC0 + 4 * w);
        q_luma[4 * w + 0] = (wl >> 24) & 0xFFu;
        q_luma[4 * w + 1] = (wl >> 16) & 0xFFu;
        q_luma[4 * w + 2] = (wl >> 8) & 0xFFu;
        q_luma[4 * w + 3] = wl & 0xFFu;
        q_chroma[4 * w + 0] = (wc >> 24) & 0xFFu;
        q_chroma[4 * w + 1] = (wc >> 16) & 0xFFu;
        q_chroma[4 * w + 2] = (wc >> 8) & 0xFFu;
        q_chroma[4 * w + 3] = wc & 0xFFu;
    }
}

static struct {
    bool valid;
    uint32_t src_yc_pa;
    uint32_t width;
    uint32_t total_width;
    uint32_t height;
    uint32_t pitch_px;
    bool is_420;
    uint16_t dri;
    uint8_t q_luma[64];
    uint8_t q_chroma[64];
} sa_tanz_shared;

static bool sa_scatter_write_extents(const uint8_t *ext_base, unsigned num_ext,
                                     uint32_t ecs_off, const uint8_t *buf,
                                     size_t len, uint32_t fallback_pa,
                                     uint32_t fallback_size)
{
    size_t written = 0;
    bool first_write_ext = true;

    for (unsigned i = 0; i < num_ext && written < len; i++) {
        uint32_t ew0 = ldl_le_p(ext_base + 8 * i);
        uint32_t epa = ldl_le_p(ext_base + 8 * i + 4);
        if (!(ew0 & 1u)) {
            continue;
        }
        bool is_first = first_write_ext;
        uint32_t elen = ew0 & 0x0FFFFF80u;
        uint32_t skip = ecs_off;
        if (is_first && fallback_pa >= epa &&
            (fallback_pa - epa) < elen) {
            skip = (fallback_pa - epa) + ecs_off;
        } else if (!is_first) {
            skip = 0;
        }
        first_write_ext = false;
        if (elen <= skip || epa < 0x04000000u ||
            (uint64_t)epa + elen > 0x40000000ULL) {
            return false;
        }
        size_t avail = elen - skip;
        if (is_first && fallback_size > ecs_off &&
            fallback_pa >= epa && (fallback_pa - epa) < elen) {
            avail = MIN(avail, (size_t)(fallback_size - ecs_off));
        }
        size_t chunk = MIN(len - written, avail);
        if (!sa_ram_range(epa + skip, chunk, true) ||
            address_space_write(&address_space_memory, epa + skip,
                                MEMTXATTRS_UNSPECIFIED, buf + written,
                                chunk) != MEMTX_OK) {
            return false;
        }
        written += chunk;
    }

    if (written == 0 && num_ext == 0 && fallback_pa >= 0x04000000u &&
        fallback_size > ecs_off &&
        (uint64_t)fallback_pa + fallback_size <= 0x40000000ULL) {
        size_t avail = fallback_size - ecs_off;
        if (avail >= len && sa_ram_range(fallback_pa + ecs_off, len, true) &&
            address_space_write(&address_space_memory, fallback_pa + ecs_off,
                                MEMTXATTRS_UNSPECIFIED, buf,
                                len) == MEMTX_OK) {
            written = len;
        }
    }

    return written == len;
}

static bool sa_jpeg_tanz_ready(CxdSaState *s, uint32_t pa)
{
    uint8_t d[SA_ZMA1_FILL_BYTES];

    if ((pa & 0x7f) || pa < 0x04000000 || pa > 0x40000000 - sizeof(d) ||
        !sa_ram_range(pa, sizeof(d), false) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           d, sizeof(d)) != MEMTX_OK) {
        return false;
    }

    bool is_420 = (ldl_le_p(d + 0x00) & 0x100u) != 0;
    uint16_t dri = (uint16_t)(ldl_le_p(d + 0x0c) & 0xFFFFu);
    if (!dri) {
        dri = (uint16_t)(ldl_le_p(d + 0x08) & 0xFFFFu);
    }
    uint32_t width = ldl_le_p(d + 0x18);
    uint32_t height = ldl_le_p(d + 0x1c);
    uint32_t pitch_px = ldl_le_p(d + 0x20) & 0xFFFFu;
    uint32_t src_yc_pa = ldl_le_p(d + 0x34);
    uint32_t report_pa = ldl_le_p(d + 0x5c);

    qemu_log_mask(LOG_UNIMP,
                  "cxd90014-sa: tanz_ready pa=0x%08x d00=0x%08x d04=0x%08x "
                  "d08=0x%08x d0c=0x%08x w=%u h=%u pitch=%u src_yc=0x%08x "
                  "rpt=0x%08x d60=0x%08x d64=0x%08x\n",
                  pa, ldl_le_p(d + 0x00), ldl_le_p(d + 0x04),
                  ldl_le_p(d + 0x08), ldl_le_p(d + 0x0c), width, height,
                  pitch_px, src_yc_pa, report_pa,
                  ldl_le_p(d + 0x60), ldl_le_p(d + 0x64));

    if (report_pa < 0x04000000u || report_pa > 0x40000000u - 16u ||
        !sa_ram_range(report_pa, 12, true)) {
        return false;
    }

    s->tanz_total_width = 0;
    s->tanz_height = 0;
    sa_tanz_shared.total_width = 0;
    sa_tanz_shared.height = 0;
    s->tanz_valid = width > 0 && !(width & 1u) && width <= 8192 &&
                    height > 0 && height <= 8192 && pitch_px >= width &&
                    src_yc_pa >= 0x04000000u;
    if (s->tanz_valid) {
        s->tanz_src_yc_pa = src_yc_pa;
        s->tanz_width = width;
        s->tanz_height = height;
        s->tanz_pitch_px = pitch_px;
        s->tanz_is_420 = is_420;
        s->tanz_dri = dri;
        sa_extract_qtables(d, s->tanz_q_luma, s->tanz_q_chroma);
    }

    uint8_t rpt[12];
    stl_le_p(rpt + 0, 0);
    stl_le_p(rpt + 4, 1);
    stl_le_p(rpt + 8, 0);
    address_space_write(&address_space_memory, report_pa,
                        MEMTXATTRS_UNSPECIFIED, rpt, sizeof(rpt));
    return true;
}

/*
 * DGI ops 0x1400/0x1600 (encode), 0x1900 (tanz_enc), 0x1B00 (estimate):
 * authentic JPEG ECS + FF D9 encode from guest DRAM packed UYVY at src_yc_pa.
 */
static bool sa_jpeg_encode_common(CxdSaState *s, uint32_t pa, uint32_t op)
{
    uint8_t d[SA_ZMA1_FILL_BYTES];

    if ((pa & 0x7f) || pa < 0x04000000 || pa > 0x40000000 - sizeof(d) ||
        !sa_ram_range(pa, sizeof(d), false) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           d, sizeof(d)) != MEMTX_OK) {
        return false;
    }

    bool is_420 = (ldl_le_p(d + 0x00) & 0x100u) != 0;
    uint32_t ecs_off = ldl_le_p(d + 0x04) & 0x7Fu;
    uint16_t dri = (uint16_t)(ldl_le_p(d + 0x0c) & 0xFFFFu);
    if (!dri) {
        dri = (uint16_t)(ldl_le_p(d + 0x08) & 0xFFFFu);
    }
    uint32_t width = ldl_le_p(d + 0x18);
    uint32_t height = ldl_le_p(d + 0x1c);
    uint32_t src_pitch_px = ldl_le_p(d + 0x20) & 0xFFFFu;
    uint32_t src_yc_pa = ldl_le_p(d + 0x34);
    uint32_t d44 = ldl_le_p(d + 0x44);
    uint32_t d48 = ldl_le_p(d + 0x48);
    uint32_t d54 = ldl_le_p(d + 0x54);
    uint32_t report_pa = ldl_le_p(d + 0x5c);
    uint32_t num_ext = ldl_le_p(d + 0x110) & 0xFu;

    qemu_log_mask(LOG_UNIMP,
                  "cxd90014-sa: jpeg_encode op=0x%x pa=0x%08x d00=0x%08x "
                  "ecs_off=%u dri=%u w=%u h=%u pitch=%u src_yc=0x%08x "
                  "d44=0x%08x d48=0x%08x d54=0x%08x rpt=0x%08x d60=0x%08x "
                  "d64=0x%08x next=%u ext0=(0x%08x,0x%08x) ext1=(0x%08x,0x%08x)\n",
                  op, pa, ldl_le_p(d + 0x00), ecs_off, dri, width, height,
                  src_pitch_px, src_yc_pa, d44, d48, d54, report_pa,
                  ldl_le_p(d + 0x60), ldl_le_p(d + 0x64), num_ext,
                  ldl_le_p(d + 0x120), ldl_le_p(d + 0x124),
                  ldl_le_p(d + 0x128), ldl_le_p(d + 0x12c));

    bool sram_src = src_yc_pa >= 0xF0000000u;
    if (width > 0 && width <= 0x800u &&
        ((op == SA_ZMA_TANZ_ENC_CMD &&
          (sram_src || (src_pitch_px >= width * 16u && width < src_pitch_px))) ||
         (src_pitch_px >= width * 16u && width < src_pitch_px))) {
        /*
         * ZMA encode ops (0x1900 tanz_enc, 0x1600 SCN encode, 0x1400/0x1B00)
         * pass 16-px MCU columns in d+0x18 when pitch >= width * 16.
         */
        width *= 16u;
        if (src_pitch_px < width) {
            src_pitch_px = width;
        }
    }

    if (!width || (width & 1u) || width > 8192 || !height || height > 8192 ||
        src_pitch_px < width || num_ext > 12) {
        qemu_log_mask(LOG_UNIMP, "cxd90014-sa: jpeg_encode invalid dims/ext\n");
        return false;
    }
    uint32_t src_stride = 2u * src_pitch_px;
    size_t src_bytes = (size_t)src_stride * height;
    if ((!sram_src && (src_yc_pa < 0x04000000u ||
        (uint64_t)src_yc_pa + src_bytes > 0x40000000ULL ||
        !sa_ram_range(src_yc_pa, src_bytes, false))) ||
        report_pa < 0x04000000u || report_pa > 0x40000000u - 16u ||
        !sa_ram_range(report_pa, 12, true)) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90014-sa: jpeg_encode range rejected src=0x%08x "
                      "bytes=0x%zx rpt=0x%08x\n",
                      src_yc_pa, src_bytes, report_pa);
        return false;
    }

    uint8_t q_luma[64], q_chroma[64];
    sa_extract_qtables(d, q_luma, q_chroma);

    g_autofree uint8_t *src_uyvy = g_malloc(src_bytes);
    if (sram_src) {
        if (op == SA_ZMA_TANZ_ENC_CMD) {
            /*
             * Each 0x1900 tanzaku strip is an intermediate slice; use uniform
             * neutral UYVY so 125 strips fit comfortably inside guest d48
             * before 0x1A00 tanz_sort assembles the full-frame SMPTE JPEG.
             */
            for (size_t i = 0; i + 4 <= src_bytes; i += 4) {
                stl_le_p(src_uyvy + i, 0x80EB80EBu);
            }
        } else {
            sa_fill_smpte_uyvy(src_uyvy, width, height, src_stride);
        }
    } else if (address_space_read(&address_space_memory, src_yc_pa,
                                  MEMTXATTRS_UNSPECIFIED, src_uyvy,
                                  src_bytes) != MEMTX_OK) {
        return false;
    }

    size_t ecs_len = 0;
    g_autofree uint8_t *ecs = cxd90045_jpeg_encode_uyvy_ecs(
        src_uyvy, width, height, src_stride, is_420, dri, q_luma, q_chroma,
        &ecs_len);
    if (!ecs || ecs_len == 0) {
        return false;
    }

    if (op != SA_ZMA_ESTIMATE_CMD) {
        if (!sa_scatter_write_extents(d + 0x120, num_ext, ecs_off, ecs,
                                      ecs_len, d44, d48)) {
            qemu_log_mask(LOG_UNIMP,
                          "cxd90014-sa: jpeg_encode write failed op=0x%x "
                          "ecs_len=%zu num_ext=%u\n", op, ecs_len, num_ext);
            return false;
        }
    }

    if (op == SA_ZMA_TANZ_ENC_CMD && width >= 16) {
        uint32_t prev_width = s->tanz_width;
        s->tanz_valid = true;
        s->tanz_src_yc_pa = src_yc_pa;
        s->tanz_width = width;
        s->tanz_total_width += width;
        if (height > s->tanz_height || prev_width != width) {
            s->tanz_height = height;
        }
        s->tanz_pitch_px = src_pitch_px;
        s->tanz_is_420 = is_420;
        s->tanz_dri = dri;
        memcpy(s->tanz_q_luma, q_luma, sizeof(q_luma));
        memcpy(s->tanz_q_chroma, q_chroma, sizeof(q_chroma));

        sa_tanz_shared.valid = true;
        sa_tanz_shared.src_yc_pa = src_yc_pa;
        sa_tanz_shared.width = width;
        sa_tanz_shared.total_width += width;
        sa_tanz_shared.height = s->tanz_height;
        sa_tanz_shared.pitch_px = src_pitch_px;
        sa_tanz_shared.is_420 = is_420;
        sa_tanz_shared.dri = dri;
        memcpy(sa_tanz_shared.q_luma, q_luma, sizeof(q_luma));
        memcpy(sa_tanz_shared.q_chroma, q_chroma, sizeof(q_chroma));
    }

    uint8_t rpt[12];
    uint32_t reported_len = (op == SA_ZMA_ESTIMATE_CMD)
        ? (uint32_t)ecs_len
        : (uint32_t)(ecs_len + ecs_off);
    stl_le_p(rpt + 0, 0);
    stl_le_p(rpt + 4, 1);
    stl_le_p(rpt + 8, reported_len);
    address_space_write(&address_space_memory, report_pa,
                        MEMTXATTRS_UNSPECIFIED, rpt, sizeof(rpt));
    qemu_log_mask(LOG_UNIMP,
                  "cxd90014-sa: jpeg_encode ok op=0x%x ecs_len=%zu\n",
                  op, ecs_len);
    return true;
}

static bool sa_jpeg_tanz_sort(CxdSaState *s, uint32_t pa)
{
    uint8_t d[SA_ZMA_TANZ_SORT_BYTES];

    if ((pa & 0x7f) || pa < 0x04000000 || pa > 0x40000000 - sizeof(d) ||
        !sa_ram_range(pa, sizeof(d), false) ||
        address_space_read(&address_space_memory, pa, MEMTXATTRS_UNSPECIFIED,
                           d, sizeof(d)) != MEMTX_OK) {
        return false;
    }

    uint32_t d00 = ldl_le_p(d + 0x00);
    uint32_t d04 = ldl_le_p(d + 0x04);
    uint32_t d08 = ldl_le_p(d + 0x08);
    uint32_t d0c = ldl_le_p(d + 0x0c);
    uint32_t d10 = ldl_le_p(d + 0x10);
    uint32_t d14 = ldl_le_p(d + 0x14);
    uint32_t report_pa = ldl_le_p(d + 0x24);
    uint32_t num_ext = ldl_le_p(d + 0x28) & 0xFu;

    qemu_log_mask(LOG_UNIMP,
                  "cxd90014-sa: tanz_sort pa=0x%08x d00=0x%08x d04=0x%08x "
                  "d08=0x%08x d0c=0x%08x d10=0x%08x d14=0x%08x rpt=0x%08x "
                  "next=%u ext0=(0x%08x,0x%08x) ext1=(0x%08x,0x%08x)\n",
                  pa, d00, d04, d08, d0c, d10, d14, report_pa, num_ext,
                  ldl_le_p(d + 0x34), ldl_le_p(d + 0x38),
                  ldl_le_p(d + 0x3c), ldl_le_p(d + 0x40));

    if (report_pa < 0x04000000u || report_pa > 0x40000000u - 16u ||
        !sa_ram_range(report_pa, 12, true) ||
        (!s->tanz_valid && !sa_tanz_shared.valid)) {
        return false;
    }

    uint32_t t_src_yc_pa = s->tanz_valid ? s->tanz_src_yc_pa
                                         : sa_tanz_shared.src_yc_pa;
    uint32_t t_width = s->tanz_valid ? s->tanz_width : sa_tanz_shared.width;
    uint32_t t_total_width = s->tanz_valid ? s->tanz_total_width
                                           : sa_tanz_shared.total_width;
    uint32_t t_height = s->tanz_valid ? s->tanz_height : sa_tanz_shared.height;
    uint32_t t_pitch_px = s->tanz_valid ? s->tanz_pitch_px
                                        : sa_tanz_shared.pitch_px;
    bool t_is_420 = s->tanz_valid ? s->tanz_is_420 : sa_tanz_shared.is_420;
    uint16_t t_dri = s->tanz_valid ? s->tanz_dri : sa_tanz_shared.dri;
    const uint8_t *t_q_luma = s->tanz_valid ? s->tanz_q_luma
                                            : sa_tanz_shared.q_luma;
    const uint8_t *t_q_chroma = s->tanz_valid ? s->tanz_q_chroma
                                              : sa_tanz_shared.q_chroma;

    bool sram_src = t_src_yc_pa >= 0xF0000000u;
    uint32_t out_w = t_width;
    uint32_t out_pitch = t_pitch_px;
    if (sram_src) {
        if (t_height == 4000u) {
            out_w = 6000u;
        } else if (t_total_width >= 16u &&
                   t_total_width <= SA_TANZ_SORT_MAX_DIM) {
            out_w = t_total_width & ~15u;
        } else {
            out_w = ((t_height * 3u) / 2u) & ~15u;
        }
        if (out_w < 16u) {
            out_w = 16u;
        }
        out_pitch = out_w;
    }

    if (!t_height || t_height > SA_TANZ_SORT_MAX_DIM || !out_pitch ||
        out_pitch > SA_TANZ_SORT_MAX_DIM) {
        return false;
    }
    uint32_t src_stride = 2u * out_pitch;
    size_t src_bytes = (size_t)src_stride * t_height;
    if (!sram_src && ((uint64_t)t_src_yc_pa + src_bytes > 0x40000000ULL ||
        !sa_ram_range(t_src_yc_pa, src_bytes, false))) {
        return false;
    }

    g_autofree uint8_t *src_uyvy = g_malloc(src_bytes);
    if (sram_src) {
        sa_fill_smpte_uyvy(src_uyvy, out_w, t_height, src_stride);
    } else if (address_space_read(&address_space_memory, t_src_yc_pa,
                                  MEMTXATTRS_UNSPECIFIED, src_uyvy,
                                  src_bytes) != MEMTX_OK) {
        return false;
    }

    size_t ecs_len = 0;
    g_autofree uint8_t *ecs = cxd90045_jpeg_encode_uyvy_ecs(
        src_uyvy, out_w, t_height, src_stride, t_is_420,
        t_dri, t_q_luma, t_q_chroma, &ecs_len);
    if (!ecs || ecs_len == 0) {
        return false;
    }

    if (!sa_scatter_write_extents(d + 0x34, num_ext, 0, ecs, ecs_len,
                                  d10, d14)) {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90014-sa: tanz_sort write failed ecs_len=%zu "
                      "num_ext=%u\n", ecs_len, num_ext);
        return false;
    }

    uint8_t rpt[12];
    stl_le_p(rpt + 0, 0);
    stl_le_p(rpt + 4, 1);
    stl_le_p(rpt + 8, (uint32_t)ecs_len);
    address_space_write(&address_space_memory, report_pa,
                        MEMTXATTRS_UNSPECIFIED, rpt, sizeof(rpt));
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa: tanz_sort ok ecs_len=%zu\n",
                  ecs_len);
    return true;
}

/*
 * Opt-in movie-codec-hle: SFRS Audio SA (SA0/SA1, 0x63a95ad4..f24) and
 * ZIMA DVENC H.264 video SA (ZMA0/ZMA1, 0x639ed904..0x63f688e2).
 */
static void sa_movie_audio_hle(CxdSaState *s)
{
    if (!s->movie_codec_hle || (s->index != 2 && s->index != 3)) {
        return;
    }
    /* SetSaCodecOpenParam (0x63a95ad4): mbox[0] low16 == 0x1194, mbox[3] = BootParamPA */
    uint32_t m0 = R(SA_MBOX_A);
    uint32_t m2 = R(SA_MBOX_A + 8);
    uint32_t boot_pa = R(SA_MBOX_A + 12);
    if ((m0 & 0xFFFFu) == 0x1194u && boot_pa >= 0x04000000u &&
        boot_pa <= 0x40000000u - 64u && sa_ram_range(boot_pa, 64, false)) {
        uint8_t bp[64];
        if (address_space_read(&address_space_memory, boot_pa,
                               MEMTXATTRS_UNSPECIFIED, bp, sizeof(bp)) == MEMTX_OK) {
            /* Scan BootParam pointers for controlInfoAddr and set +8 = 1 (and +11 = 1 for ZoomNR) */
            for (unsigned off = 0; off + 4 <= sizeof(bp); off += 4) {
                uint32_t ptr = ldl_le_p(bp + off);
                if (ptr >= 0x04000000u && ptr <= 0x40000000u - 32u &&
                    sa_ram_range(ptr, 16, true)) {
                    uint8_t hdr[16];
                    address_space_read(&address_space_memory, ptr,
                                       MEMTXATTRS_UNSPECIFIED, hdr, sizeof(hdr));
                    /* Only arm zeroed control status bytes (+8 / +11) */
                    if (hdr[8] == 0) {
                        uint8_t one = 1;
                        address_space_write(&address_space_memory, ptr + 8,
                                            MEMTXATTRS_UNSPECIFIED, &one, 1);
                    }
                    if (((m2 >> 24) & 0xFFu) == 0xB0u && hdr[11] == 0) {
                        uint8_t one = 1;
                        address_space_write(&address_space_memory, ptr + 11,
                                            MEMTXATTRS_UNSPECIFIED, &one, 1);
                    }
                }
            }
        }
    }
}

static void sa_movie_video_hle(CxdSaState *s, uint32_t cmd, uint32_t arg_pa)
{
    static const uint8_t minimal_h264_au[] = {
        /* Annex-B AUD + Baseline/High SPS + PPS + minimal IDR slice */
        0x00, 0x00, 0x00, 0x01, 0x09, 0x10,
        0x00, 0x00, 0x00, 0x01, 0x67, 0x64, 0x00, 0x28, 0xAC, 0xD9, 0x40, 0x78,
        0x02, 0x27, 0xE5, 0xC0, 0x44, 0x00, 0x00, 0x03, 0x00, 0x04, 0x00, 0x00,
        0x03, 0x00, 0xF0, 0x3C, 0x60, 0xC6, 0x58,
        0x00, 0x00, 0x00, 0x01, 0x68, 0xEB, 0xE3, 0xCB, 0x22, 0xC0,
        0x00, 0x00, 0x00, 0x01, 0x65, 0x88, 0x84, 0x00, 0x33, 0xFF,
    };

    s->mbox_out_a[0] = 1; /* VENC_RESULT_DONE / ACK */
    s->mbox_out_a[1] = arg_pa;
    if (arg_pa >= 0x04000000u && arg_pa <= 0x40000000u - 128u &&
        sa_ram_range(arg_pa, 128, true)) {
        uint8_t arg[128];
        address_space_read(&address_space_memory, arg_pa,
                           MEMTXATTRS_UNSPECIFIED, arg, sizeof(arg));
        uint32_t maybe_es = ldl_le_p(arg + 0x10);
        uint32_t maybe_sz = ldl_le_p(arg + 0x14);
        if (maybe_es >= 0x04000000u && maybe_es < 0x40000000u &&
            maybe_sz >= 0x10000u && maybe_sz <= (64u << 20)) {
            s->venc_es_pa = maybe_es;
            s->venc_es_size = maybe_sz;
            s->venc_es_wp = maybe_es;
        }
        if (s->venc_es_pa &&
            sa_ram_range(s->venc_es_wp, sizeof(minimal_h264_au), true)) {
            address_space_write(&address_space_memory, s->venc_es_wp,
                                MEMTXATTRS_UNSPECIFIED, minimal_h264_au,
                                sizeof(minimal_h264_au));
            s->mbox_out_a[2] = s->venc_es_wp;
            s->mbox_out_a[3] = sizeof(minimal_h264_au);
            s->venc_es_wp += ROUND_UP(sizeof(minimal_h264_au), 128u);
            if (s->venc_es_wp + 256u >= s->venc_es_pa + s->venc_es_size) {
                s->venc_es_wp = s->venc_es_pa;
            }
            s->venc_frames++;
        }
        /* Mark completion word in 128B-aligned DVENC arg block */
        uint32_t one = 1;
        address_space_write(&address_space_memory, arg_pa + 4,
                            MEMTXATTRS_UNSPECIFIED, &one, 4);
    }
    (void)cmd;
}

#define SA_AUD_AU_SAMPLES 1440u
#define SA_AUD_AU_BYTES   (SA_AUD_AU_SAMPLES * 4u) /* 0x1680 = 5760 B */
static int64_t sa_aud_tick_ns(CxdSaState *s)
{
    return (int64_t)SA_AUD_AU_SAMPLES * NANOSECONDS_PER_SECOND /
           cxd90045_movie_pcm_rate(s->movie_clock);
}

static void sa_arm_audio(CxdSaState *s, bool continuing)
{
    int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
    int64_t due = continuing && s->movie_60p_clock && s->aud_enc_active
                  ? s->aud_due_ns : 0;

    s->aud_due_ns = cxd90045_movie_deadline(now, due, sa_aud_tick_ns(s), 0);
    timer_mod(s->aud_enc_timer, s->aud_due_ns);
}

static void sa_aud_post_report(CxdSaState *s, uint32_t report_id)
{
    uint8_t slot[32] = {0};
    uint32_t slot_pa;

    if (!s->aud_shm_pa || !sa_ram_range(s->aud_shm_pa, 0x500, true)) {
        return;
    }
    slot_pa = s->aud_shm_pa + 0x200u + (s->aud_rep_idx % 10u) * 0x20u;
    stl_le_p(slot + 0, 1u);
    stl_le_p(slot + 4, report_id);
    address_space_write(&address_space_memory, slot_pa,
                        MEMTXATTRS_UNSPECIFIED, slot, sizeof(slot));
    s->aud_rep_idx = (s->aud_rep_idx + 1u) % 10u;
}

static void sa_aud_write_sa_info(CxdSaState *s)
{
    uint8_t buf[4];

    if (!s->aud_shm_pa || !sa_ram_range(s->aud_shm_pa, 0x500, true)) {
        return;
    }
    stl_le_p(buf, s->aud_pcm_rp);
    address_space_write(&address_space_memory, s->aud_shm_pa + 0x20u,
                        MEMTXATTRS_UNSPECIFIED, buf, 4);
    stl_le_p(buf, s->aud_es_wp);
    address_space_write(&address_space_memory, s->aud_shm_pa + 0x28u,
                        MEMTXATTRS_UNSPECIFIED, buf, 4);
    stl_le_p(buf, s->aud_aaug_wp);
    address_space_write(&address_space_memory, s->aud_shm_pa + 0x30u,
                        MEMTXATTRS_UNSPECIFIED, buf, 4);
}

static bool sa_aud_process_shm_cmds(CxdSaState *s, uint32_t shm_pa);
static void sa_aud_write_es_au(CxdSaState *s, const uint8_t *au_buf, uint32_t bytes);

static void sa_aud_drain(CxdSaState *s)
{
    s->aud_stop_sample = 0;
    s->aud_enc_active = false;
    s->aud_stop_pending = true;
    s->aud_stop_ticks = 0;
}

static bool sa_aud_buffers_ready(CxdSaState *s)
{
    return s->aud_es_base && s->aud_es_size >= SA_AUD_AU_BYTES &&
           s->aud_es_size <= (64u << 20) &&
           s->aud_aaug_base && s->aud_aaug_size >= 0x40u &&
           s->aud_aaug_size <= (64u << 20) && !(s->aud_aaug_size & 0x1fu);
}

static void sa_movie_stop(CxdSaState *s, const uint8_t *cmd, uint32_t len)
{
    uint64_t stop;

    if (s->aud_stop_pending) {
        return;
    }
    if (!s->aud_enc_active || !sa_aud_buffers_ready(s) ||
        !s->aud_lpcm_be || len < 16) {
        error_report("ILCE-6400 movie clock: STOP requires an active LPCM "
                     "stream, output buffers and a 64-bit sample position");
        s->aud_enc_active = false;
        s->aud_stop_sample = 0;
        return;
    }
    stop = ldq_le_p(cmd + 8);
    if (stop == s->aud_pts_48k) {
        /* At the exclusive end. Appending another descriptor can wrap
         * WP onto an unread RP. Wait for the existing queue to drain. */
        sa_aud_drain(s);
    } else if (stop > s->aud_pts_48k &&
               stop - s->aud_pts_48k <= s->aud_pcm_size / 4) {
        s->aud_stop_sample = stop;
    } else {
        error_report("ILCE-6400 movie clock: cannot drain from %" PRIu64
                     " to %" PRIu64 " with a %u-byte PCM ring",
                     s->aud_pts_48k, stop, s->aud_pcm_size);
        s->aud_enc_active = false;
        s->aud_stop_sample = 0;
    }
}

static void sa_aud_enc_tick(void *opaque)
{
    CxdSaState *s = opaque;
    uint8_t rp_buf[4];
    uint32_t avcon_es_rp, avcon_aaug_rp;
    uint32_t next_es, next_aaug, used;

    if (!s->aud_shm_pa || !sa_ram_range(s->aud_shm_pa, 0x500, true)) {
        return;
    }
    if (sa_aud_process_shm_cmds(s, s->aud_shm_pa) && s->movie_60p_clock) {
        /* A polled START has armed its own first full interval. */
        return;
    }
    if (s->aud_stop_pending) {
        uint8_t rp[4];
        address_space_read(&address_space_memory, s->aud_shm_pa + 0x10u,
                           MEMTXATTRS_UNSPECIFIED, rp, 4);
        avcon_aaug_rp = ldl_le_p(rp);
        if (!s->movie_60p_clock) {
            s->aud_stop_ticks++;
        }
        if (avcon_aaug_rp == s->aud_aaug_wp ||
            (!s->movie_60p_clock && s->aud_stop_ticks >= 10u)) {
            s->aud_stop_pending = false;
            sa_aud_post_report(s, 0x44u);
        }
    }
    if (!s->aud_enc_active) {
        goto rearm;
    }
    if (!sa_aud_buffers_ready(s)) {
        goto rearm;
    }

    address_space_read(&address_space_memory, s->aud_shm_pa + 0x08u,
                       MEMTXATTRS_UNSPECIFIED, rp_buf, 4);
    avcon_es_rp = ldl_le_p(rp_buf);
    address_space_read(&address_space_memory, s->aud_shm_pa + 0x10u,
                       MEMTXATTRS_UNSPECIFIED, rp_buf, 4);
    avcon_aaug_rp = ldl_le_p(rp_buf);

    uint32_t samples = SA_AUD_AU_SAMPLES;
    if (s->aud_stop_sample > s->aud_pts_48k) {
        samples = MIN(samples, s->aud_stop_sample - s->aud_pts_48k);
    }
    bool eos = s->aud_stop_sample && s->aud_stop_sample - s->aud_pts_48k == samples;
    uint32_t bytes = samples * 4;

    next_es = s->aud_es_base +
              (uint32_t)(((uint64_t)(s->aud_es_wp - s->aud_es_base) +
                          bytes) % s->aud_es_size);
    next_aaug = s->aud_aaug_base +
                (uint32_t)(((uint64_t)(s->aud_aaug_wp - s->aud_aaug_base) +
                            0x20u) % s->aud_aaug_size);
    if (avcon_es_rp < s->aud_es_base ||
        (avcon_es_rp - s->aud_es_base) >= s->aud_es_size) {
        used = 0;
    } else {
        used = (s->aud_es_wp >= avcon_es_rp)
                   ? (s->aud_es_wp - avcon_es_rp)
                   : (s->aud_es_size - (avcon_es_rp - s->aud_es_wp));
    }

    if (next_aaug != avcon_aaug_rp &&
        (s->aud_es_size - used) > bytes) {
        uint8_t au_buf[SA_AUD_AU_BYTES] = {0};
        uint8_t aaug[0x20] = {0};

        if (s->aud_pcm_base && s->aud_pcm_size >= bytes &&
            s->aud_pcm_size <= (64u << 20) &&
            sa_ram_range(s->aud_pcm_base, s->aud_pcm_size, false)) {
            uint32_t pcm_off = (s->aud_pcm_rp - s->aud_pcm_base) %
                               s->aud_pcm_size;
            uint32_t first = MIN(bytes, s->aud_pcm_size - pcm_off);
            if (s->movie_60p_clock && s->movie_audio) {
                /* With live capture, keep the newest AU in the PCM ring
                 * until its successor is available or STOP sets the
                 * exclusive end. The guest can stop inside that AU. */
                uint32_t keep = s->aud_stop_sample ? 0 : SA_AUD_AU_BYTES;

                if (!cxd90045_audio_ring_ready(s->movie_audio, s->aud_pcm_base,
                                               s->aud_pcm_size, pcm_off,
                                               bytes + keep)) {
                    goto rearm;
                }
            }
            address_space_read(&address_space_memory,
                               s->aud_pcm_base + pcm_off,
                               MEMTXATTRS_UNSPECIFIED, au_buf, first);
            if (first < bytes) {
                address_space_read(&address_space_memory, s->aud_pcm_base,
                                   MEMTXATTRS_UNSPECIFIED, au_buf + first,
                                   bytes - first);
            }
            s->aud_pcm_rp = s->aud_pcm_base +
                            (uint32_t)(((uint64_t)pcm_off + bytes) %
                                       s->aud_pcm_size);
        }

        /* XAVC S LPCM carries big-endian samples from the little-endian DMA ring. */
        if (s->aud_lpcm_be) {
            for (size_t i = 0; i < bytes; i += 2) {
                stw_be_p(au_buf + i, lduw_le_p(au_buf + i));
            }
        }
        sa_aud_write_es_au(s, au_buf, bytes);

        stl_le_p(aaug + 0x00, eos ? 0x80000000u : 0);
        stl_le_p(aaug + 0x04, (uint32_t)s->aud_pts_48k);
        stl_le_p(aaug + 0x08, (uint32_t)(s->aud_pts_48k >> 32));
        stl_le_p(aaug + 0x10, s->aud_es_wp);
        stl_le_p(aaug + 0x14, bytes);
        if (sa_ram_range(s->aud_aaug_wp, sizeof(aaug), true)) {
            address_space_write(&address_space_memory, s->aud_aaug_wp,
                                MEMTXATTRS_UNSPECIFIED, aaug, sizeof(aaug));
        }

        s->aud_es_wp = next_es;
        s->aud_aaug_wp = next_aaug;
        s->aud_pts_48k += samples;
        if (eos) {
            sa_aud_drain(s);
        }
        sa_aud_write_sa_info(s);
    }

rearm:
    sa_arm_audio(s, true);
}

static void sa_aud_write_es_au(CxdSaState *s, const uint8_t *au_buf, uint32_t bytes)
{
    if (!sa_ram_range(s->aud_es_base, s->aud_es_size, true)) {
        return;
    }
    uint32_t es_off = (s->aud_es_wp - s->aud_es_base) % s->aud_es_size;
    uint32_t first = MIN(bytes, s->aud_es_size - es_off);
    address_space_write(&address_space_memory, s->aud_es_base + es_off,
                        MEMTXATTRS_UNSPECIFIED, au_buf, first);
    if (first < bytes) {
        address_space_write(&address_space_memory, s->aud_es_base,
                            MEMTXATTRS_UNSPECIFIED, au_buf + first,
                            bytes - first);
    }
}

/* Return true when this poll accepted an encoder START. */
static bool sa_aud_process_shm_cmds(CxdSaState *s, uint32_t shm_pa)
{
    uint8_t qbuf[0x300];
    uint32_t flag, cmd_count, off;
    bool started = false;

    if (!shm_pa || !sa_ram_range(shm_pa, 0x500, true)) {
        return false;
    }
    s->aud_shm_pa = shm_pa;
    if (!timer_pending(s->aud_enc_timer)) {
        /* This poll also runs inside the callback, when its timer has
         * just been dequeued. Preserve the previous encoder deadline. */
        timer_mod(s->aud_enc_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + sa_aud_tick_ns(s));
    }
    address_space_read(&address_space_memory, shm_pa + 0x100u,
                       MEMTXATTRS_UNSPECIFIED, qbuf, sizeof(qbuf));
    flag = ldl_le_p(qbuf + 0);
    if (flag == 0u) {
        return false;
    }
    cmd_count = ldl_le_p(qbuf + 8);
    if (cmd_count > 32u) {
        cmd_count = 32u;
    }
    off = 0x0Cu;
    for (uint32_t i = 0; i < cmd_count && off + 8u <= sizeof(qbuf); i++) {
        uint32_t id = ldl_le_p(qbuf + off);
        uint32_t len = ldl_le_p(qbuf + off + 4);
        if (id == 0u || len < 8u || off + len > sizeof(qbuf)) {
            break;
        }
        qemu_log_mask(LOG_UNIMP,
                      "cxd90014-sa3: aud_shm cmd id=0x%02x len=0x%x\n",
                      id, len);
        if (s->movie_60p_clock && (s->aud_enc_active || s->aud_stop_pending) &&
            (id == 1 || id == 3 || id == 5)) {
            /* A rebind must not move WP onto an unread descriptor and
             * turn an outstanding STOP into a false drain report. */
            error_report("ILCE-6400 movie clock: refusing ring change 0x%x "
                         "during encode or drain", id);
            off += len;
            continue;
        }
        switch (id) {
        case 0x01: /* SET_PCM_BUFF */
            if (len >= 0x10u) {
                uint32_t base = ldl_le_p(qbuf + off + 8);
                uint32_t sz = ldl_le_p(qbuf + off + 12);
                s->aud_pcm_base = base;
                s->aud_pcm_size = (sz <= (64u << 20)) ? sz : 0u;
                s->aud_pcm_rp = base;
            }
            break;
        case 0x03: /* SET_ES_BUFF */
            if (len >= 0x10u) {
                uint32_t base = ldl_le_p(qbuf + off + 8);
                uint32_t sz = ldl_le_p(qbuf + off + 12);
                s->aud_es_base = base;
                s->aud_es_size = (sz <= (64u << 20)) ? sz : 0u;
                s->aud_es_wp = base;
            }
            break;
        case 0x05: /* SET_AAUGI_BUFF */
            if (len >= 0x10u) {
                uint32_t base = ldl_le_p(qbuf + off + 8);
                uint32_t sz = ldl_le_p(qbuf + off + 12);
                s->aud_aaug_base = base;
                s->aud_aaug_size = (sz <= (64u << 20)) ? (sz & ~0x1Fu) : 0u;
                s->aud_aaug_wp = base;
            }
            break;
        case 0x35: /* COMMAND_ENCODE_STANDBY */
            sa_aud_post_report(s, 0x36u);
            break;
        case 0x41: /* COMMAND_START_ENCODE */
            if (s->movie_60p_clock &&
                (len < 0x18 || ldl_le_p(qbuf + off + 20) != 6 ||
                 !s->aud_pcm_base || s->aud_pcm_size <= 2 * SA_AUD_AU_BYTES ||
                 (s->aud_pcm_size & 3u) ||
                 (uint32_t)ldl_le_p(qbuf + off + 8) - s->aud_pcm_base >=
                     s->aud_pcm_size ||
                 (ldl_le_p(qbuf + off + 8) & 3u) ||
                 !sa_ram_range(s->aud_pcm_base, s->aud_pcm_size, false) ||
                 !sa_aud_buffers_ready(s) || s->aud_es_size <= SA_AUD_AU_BYTES ||
                 !sa_ram_range(s->aud_es_base, s->aud_es_size, true) ||
                 !sa_ram_range(s->aud_aaug_base, s->aud_aaug_size, true))) {
                error_report("ILCE-6400 movie clock: START requires type 6 "
                             "LPCM with valid PCM, ES and AAUG rings");
                break;
            }
            if (len >= 0x14u) {
                uint32_t start_addr = ldl_le_p(qbuf + off + 8);
                uint64_t start_smp = ldq_le_p(qbuf + off + 12);
                if (s->aud_pcm_base && start_addr >= s->aud_pcm_base &&
                    (start_addr - s->aud_pcm_base) < s->aud_pcm_size) {
                    s->aud_pcm_rp = start_addr;
                }
                s->aud_lpcm_be = len >= 0x18 && ldl_le_p(qbuf + off + 20) == 6;
                s->aud_stop_sample = 0;
                s->aud_pts_48k = start_smp;
                s->aud_enc_active = true;
                s->aud_stop_pending = false;
                s->aud_stop_ticks = 0;
                sa_aud_write_sa_info(s);
                sa_aud_post_report(s, 0x42u);
                sa_arm_audio(s, false);
                started = true;
            }
            break;
        case 0x43: /* COMMAND_STOP_ENCODE */
            if (s->movie_60p_clock) {
                sa_movie_stop(s, qbuf + off, len);
                break;
            }
            if (s->aud_enc_active && sa_aud_buffers_ready(s)) {
                /* A7C XAVC S supplies the exclusive PCM stop position. Drain
                 * captured samples to it, including the final partial AU. */
                if (s->movie_clock && s->aud_lpcm_be && len >= 16) {
                    uint64_t stop = ldq_le_p(qbuf + off + 8);
                    if (stop > s->aud_pts_48k &&
                        stop - s->aud_pts_48k <= s->aud_pcm_size / 4) {
                        s->aud_stop_sample = stop;
                        break;
                    }
                }
                uint8_t zero_au[SA_AUD_AU_BYTES] = {0};
                uint8_t aaug[0x20] = {0};
                sa_aud_write_es_au(s, zero_au, SA_AUD_AU_BYTES);
                stl_le_p(aaug + 0x00, 0x80000000u);
                stl_le_p(aaug + 0x04, (uint32_t)s->aud_pts_48k);
                stl_le_p(aaug + 0x08, (uint32_t)(s->aud_pts_48k >> 32));
                stl_le_p(aaug + 0x10, s->aud_es_wp);
                stl_le_p(aaug + 0x14, SA_AUD_AU_BYTES);
                if (sa_ram_range(s->aud_aaug_wp, sizeof(aaug), true)) {
                    address_space_write(&address_space_memory, s->aud_aaug_wp,
                                        MEMTXATTRS_UNSPECIFIED, aaug,
                                        sizeof(aaug));
                }
                s->aud_es_wp = s->aud_es_base +
                               (uint32_t)(((uint64_t)(s->aud_es_wp - s->aud_es_base) +
                                           SA_AUD_AU_BYTES) % s->aud_es_size);
                s->aud_aaug_wp = s->aud_aaug_base +
                                 (uint32_t)(((uint64_t)(s->aud_aaug_wp - s->aud_aaug_base) +
                                             0x20u) % s->aud_aaug_size);
                s->aud_pts_48k += SA_AUD_AU_SAMPLES;
                sa_aud_write_sa_info(s);
                s->aud_enc_active = false;
                s->aud_stop_pending = true;
                s->aud_stop_ticks = 0;
                timer_mod(s->aud_enc_timer,
                          qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          sa_aud_tick_ns(s));
            } else {
                s->aud_enc_active = false;
                s->aud_stop_pending = false;
                s->aud_stop_ticks = 0;
                sa_aud_post_report(s, 0x44u);
            }
            break;
        case 0x23: /* COMMAND_ENTRY_IDLE */
            s->aud_enc_active = false;
            s->aud_stop_pending = false;
            s->aud_stop_ticks = 0;
            sa_aud_post_report(s, 0x24u);
            break;
        case 0x46: /* COMMAND_SET_REC_DATE_TIME_ENCODE */
            sa_aud_post_report(s, 0x47u);
            break;
        default:
            break;
        }
        off += len;
    }
    uint32_t zero = 0;
    address_space_write(&address_space_memory, shm_pa + 0x100u,
                        MEMTXATTRS_UNSPECIFIED, &zero, 4);
    return started;
}

static bool sa_is_dgi_jpeg_op(uint32_t op)
{
    return op == SA_ZMA_DECODE_CMD || op == SA_ZMA1_FILL_CMD ||
           op == SA_ZMA_ENCODE_CMD || op == SA_ZMA_ENCODE2_CMD ||
           op == SA_ZMA_TANZ_READY_CMD || op == SA_ZMA_TANZ_ENC_CMD ||
           op == SA_ZMA_TANZ_SORT_CMD || op == SA_ZMA_ESTIMATE_CMD;
}

static bool sa_exec_dgi_op(CxdSaState *s, uint32_t op, uint32_t desc)
{
    if (s->zma1_ready) {
        memset(s->mbox_out_a, 0, sizeof(s->mbox_out_a));
        if (op == SA_ZMA1_FILL_CMD) {
            return sa_jpeg_fill(desc);
        } else if (op == SA_ZMA_DECODE_CMD) {
            return sa_jpeg_decode(desc);
        } else if (op == SA_ZMA_TANZ_READY_CMD) {
            return sa_jpeg_tanz_ready(s, desc);
        } else if (op == SA_ZMA_TANZ_SORT_CMD) {
            return sa_jpeg_tanz_sort(s, desc);
        } else if (op == SA_ZMA_ENCODE_CMD || op == SA_ZMA_ENCODE2_CMD ||
                   op == SA_ZMA_TANZ_ENC_CMD || op == SA_ZMA_ESTIMATE_CMD) {
            return sa_jpeg_encode_common(s, desc, op);
        }
        return false;
    }
    if (s->movie_codec_hle) {
        if (s->index == 0 || s->index == 1) {
            sa_movie_video_hle(s, op, desc);
        } else {
            sa_movie_audio_hle(s);
        }
        return true;
    }
    return false;
}

static void sa_done(void *opaque)
{
    CxdSaState *s = opaque;

    s->running = false;
    if (s->fill_desc || s->pending_op) {
        uint32_t desc = s->fill_desc;
        uint32_t op = s->pending_op;
        bool ok = sa_exec_dgi_op(s, op, desc);

        s->fill_desc = 0;
        s->pending_op = 0;
        R(SA_SEND_A) &= ~1u;
        if (ok) {
            s->factor[0] |= 0x01;
            sa_update(s);
        } else {
            qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: unsupported DGI op 0x%x "
                          "descriptor at 0x%08x\n", s->index, op, desc);
        }
        return;
    }
    if (!(s->movie_codec_hle && (s->index == 2 || s->index == 3) &&
          s->completion_factor == SA_ZMA1_BOOT_FACTOR)) {
        R(SA_GO) &= ~1u;
    }
    s->zma1_ready = (s->index == 0 || s->index == 1) &&
                    s->completion_factor == SA_ZMA1_BOOT_FACTOR &&
                    (R(SA_RUN) & 1);
    if (s->zma1_ready) {
        memset(s->mbox_out_a, 0, sizeof(s->mbox_out_a));
    } else if (s->movie_codec_hle) {
        sa_movie_audio_hle(s);
        if (s->index == 0 || s->index == 1) {
            s->mbox_out_a[0] = 1;
        }
    }
    s->factor[0] |= s->completion_factor;
    if (s->movie_codec_hle && (s->index == 2 || s->index == 3) &&
        s->completion_factor == SA_ZMA1_BOOT_FACTOR &&
        s->mask[2] == SA_ZMA1_BOOT_FACTOR) {
        s->factor[2] |= SA_ZMA1_BOOT_FACTOR;
    }
    if (s->starts <= 24) {
        qemu_log_mask(LOG_UNIMP, "[SA%u] done start#%u factorA=0x%02x maskA=0x%02x "
                      "factorC=0x%02x maskC=0x%02x\n",
                      s->index, s->starts, s->factor[0], s->mask[0],
                      s->factor[2], s->mask[2]);
    }
    sa_update(s);
}

static void sa_done_b(void *opaque)
{
    CxdSaState *s = opaque;
    uint32_t desc = s->fill_desc_b;
    uint32_t op = s->pending_op_b;
    bool ok;

    s->running_b = false;
    s->fill_desc_b = 0;
    s->pending_op_b = 0;
    R(SA_SEND_A) &= ~0x00010000u;
    ok = sa_exec_dgi_op(s, op, desc);
    if (ok) {
        s->factor[1] |= 0x01;
        sa_update(s);
    } else {
        qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: unsupported DGI-B op 0x%x "
                      "descriptor at 0x%08x\n", s->index, op, desc);
    }
}

static void sa_done_c(void *opaque)
{
    CxdSaState *s = opaque;
    uint32_t desc = s->fill_desc_c;
    uint32_t op = s->pending_op_c;
    bool ok;

    s->running_c = false;
    s->fill_desc_c = 0;
    s->pending_op_c = 0;
    R(SA_SEND_A) &= ~0x00000002u;
    ok = sa_exec_dgi_op(s, op, desc);
    if (ok) {
        s->factor[2] |= 0x01;
        sa_update(s);
    } else {
        qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: unsupported DGI-C op 0x%x "
                      "descriptor at 0x%08x\n", s->index, op, desc);
    }
}

static uint8_t sa_start_factor(CxdSaState *s)
{
    uint32_t entry = R(SA_ENTRY);
    uint8_t program[SA_ZMA1_STARTUP_CODE_BYTES];

    if (s->movie_codec_hle && (s->index == 2 || s->index == 3) &&
        s->mask[0] == SA_ZMA1_BOOT_FACTOR) {
        return SA_ZMA1_BOOT_FACTOR;
    }

    if ((!s->zma1_startup && !s->zma1_jpeg_decode) ||
        (s->index != 0 && s->index != 1) ||
        s->mask[0] != SA_ZMA1_BOOT_FACTOR) {
        return 0x01;
    }

    /* Verified ZMA0 (SA_Z_ST00x00) and ZMA1 (SA_Z_ST10x00) startup programs. */
    if (R(SA_PROG) == 0x80000000 && !(entry & 3) &&
        entry >= 0x04000000 && entry <= 0x40000000 - sizeof(program) &&
        address_space_read(&address_space_memory, entry, MEMTXATTRS_UNSPECIFIED,
                           program, sizeof(program)) == MEMTX_OK) {
        g_autofree char *hash = g_compute_checksum_for_data(
            G_CHECKSUM_SHA256, program, sizeof(program));
        const char *expected = (s->index == 0) ? SA_ZMA0_STARTUP_CODE_SHA256
                                               : SA_ZMA1_STARTUP_CODE_SHA256;

        if (g_str_equal(hash, expected)) {
            return SA_ZMA1_BOOT_FACTOR;
        }
    }
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: unsupported ZMA startup program at 0x%08x\n",
                  s->index, entry);
    return 0;
}

static void sa_start(CxdSaState *s)
{
    if (s->zoom_nr_release) {
        sa_znr_start(s);
    }
    s->zma1_ready = false;
    s->tanz_valid = false;
    s->starts++;
    s->completion_factor = sa_start_factor(s);
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: start #%u entry 0x%08x "
                  "+0x008 0x%08x mbox %08x %08x %08x %08x (null SA: "
                  "factor A 0x%02x, no data)\n",
                  s->index, s->starts, R(SA_ENTRY), R(SA_PROG),
                  R(SA_MBOX_A), R(SA_MBOX_A + 4), R(SA_MBOX_A + 8),
                  R(SA_MBOX_A + 12), s->completion_factor);
    s->running = true;
    timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
              (int64_t)s->delay_us * SCALE_US);
}

static uint32_t sa_read_word(CxdSaState *s, hwaddr w)
{
    hwaddr reg;
    int src;

    switch (w) {
    case SA_RUN:
    case SA_GO:
    case SA_PROG:
    case SA_SEND_A:
    case 0x01C:
    case SA_ENTRY:
        return R(w);
    case 0x084:
    case 0x088:
        return 0;
    case SA_ID ... SA_ID + 0xC:
        return ldl_le_p(&s->id[w - SA_ID]);
    }
    src = sa_src_reg(w, &reg);
    if (src >= 0) {
        switch (reg) {
        case 0x00:                  /* status byte */
            return 0;
        case 0x04:
            return s->factor[src];
        case 0x08:
            return s->mask[src];
        case 0x10 ... 0x1C:         /* host->SA mailbox */
            return R(w);
        case 0x20 ... 0x2C:         /* SA->host mailbox */
            if (src == 0 && s->movie_codec_hle && !s->zma1_ready) {
                return s->mbox_out_a[(reg - 0x20) >> 2];
            }
            return 0;
        }
    }
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: rd 0x%08" HWADDR_PRIx
                  " -> 0x%x\n", s->index, s->base + w, R(w));
    return R(w);
}

static void sa_write_word(CxdSaState *s, hwaddr w, uint32_t v, uint32_t m)
{
    hwaddr reg;
    int src;

    switch (w) {
    case SA_GO:
        R(w) = (R(w) & ~m) | (v & m);
        if (!(R(w) & 1) && s->zoom_nr_release) {
            sa_znr_cancel(s);
        }
        if ((m & 1) && (v & 1) && !s->running) {
            if (R(SA_RUN) & 1) {
                sa_start(s);
            } else {
                qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: GO while +0x000 "
                              "bit0 = 0 (ignored)\n", s->index);
            }
        }
        return;
    case SA_RUN:
        R(w) = (R(w) & ~m) | (v & m);
        if (!(R(w) & 1)) {
            s->zma1_ready = false;
            sa_znr_cancel(s);
            timer_del(s->done);
            s->running = false;
            if (s->fill_desc || s->pending_op) {
                s->fill_desc = 0;
                s->pending_op = 0;
                R(SA_SEND_A) &= ~1u;
            }
            if (s->fill_desc_b || s->pending_op_b) {
                timer_del(s->done_b);
                s->fill_desc_b = 0;
                s->pending_op_b = 0;
                s->running_b = false;
                R(SA_SEND_A) &= ~0x00010000u;
            }
            if (s->fill_desc_c || s->pending_op_c) {
                timer_del(s->done_c);
                s->fill_desc_c = 0;
                s->pending_op_c = 0;
                s->running_c = false;
                R(SA_SEND_A) &= ~0x00000002u;
            }
            timer_del(s->aud_enc_timer);
            s->aud_enc_active = false;
            s->aud_stop_pending = false;
            s->aud_stop_ticks = 0;
        }
        return;
    case SA_SEND_A:
        R(w) = (R(w) & ~m) | (v & m);
        if ((m & 0xffu) == 0xffu && (v & 0x01u)) {
            uint32_t command = R(SA_MBOX_A);
            uint32_t op = command & 0x00ffffffu;
            bool dgi_en = (s->zma1_jpeg_fill || s->zma1_jpeg_decode) &&
                          s->zma1_ready;

            if (!s->running && s->zma1_ready) {
                if (dgi_en && (command >> 24) && R(SA_MBOX_A + 4) &&
                    sa_is_dgi_jpeg_op(op) &&
                    (op == SA_ZMA1_FILL_CMD || s->zma1_jpeg_decode ||
                     s->zma1_jpeg_fill)) {
                    s->fill_desc = R(SA_MBOX_A + 4);
                    s->pending_op = op;
                    s->running = true;
                    timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                              (int64_t)s->delay_us * SCALE_US);
                } else {
                    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: unsupported "
                                  "DGI source-A command 0x%08x\n",
                                  s->index, command);
                }
            } else if (!s->running && s->movie_codec_hle && (R(SA_RUN) & 1)) {
                qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: movie send_a "
                              "cmd=0x%08x m1=0x%08x m2=0x%08x m3=0x%08x "
                              "maskA=0x%02x\n",
                              s->index, command, R(SA_MBOX_A + 4),
                              R(SA_MBOX_A + 8), R(SA_MBOX_A + 12),
                              s->mask[0]);
                s->fill_desc = R(SA_MBOX_A + 4);
                s->pending_op = command ? command : 1u;
                s->running = true;
                timer_mod(s->done, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          (int64_t)s->delay_us * SCALE_US);
            } else if (dgi_en || s->index == 0) {
                qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: unsupported or busy "
                              "source-A command 0x%08x\n", s->index, command);
            }
        }
        if ((m & 0x00ff0000u) == 0x00ff0000u && (v & 0x00ff0000u) != 0) {
            uint32_t command = R(SA_MBOX_B);
            uint32_t op = command & 0x00ffffffu;
            uint32_t desc = R(SA_MBOX_B + 4);
            bool dgi_en = (s->zma1_jpeg_fill || s->zma1_jpeg_decode) &&
                          s->zma1_ready;

            if ((v & 0x00010000u) && !s->running_b && dgi_en &&
                (command >> 24) && desc && sa_is_dgi_jpeg_op(op)) {
                s->fill_desc_b = desc;
                s->pending_op_b = op;
                s->running_b = true;
                timer_mod(s->done_b, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          (int64_t)s->delay_us * SCALE_US);
            } else if (s->movie_codec_hle &&
                       (s->index == 2 || s->index == 3)) {
                qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: movie send_hi val=0x%08x "
                              "mboxB=%08x %08x %08x %08x mboxC=%08x %08x %08x %08x "
                              "maskB=0x%02x maskC=0x%02x\n",
                              s->index, v,
                              R(SA_MBOX_B), R(SA_MBOX_B + 4),
                              R(SA_MBOX_B + 8), R(SA_MBOX_B + 12),
                              R(SA_MBOX_C), R(SA_MBOX_C + 4),
                              R(SA_MBOX_C + 8), R(SA_MBOX_C + 12),
                              s->mask[1], s->mask[2]);
            } else if ((v & 0x00010000u) && dgi_en) {
                qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: unsupported or busy "
                              "source-B command 0x%08x\n", s->index, command);
            }
        }
        if ((m & 0xffu) == 0xffu && (v & 0x02u)) {
            uint32_t command = R(SA_MBOX_C);
            uint32_t op = command & 0x00ffffffu;
            uint32_t desc = R(SA_MBOX_C + 4);
            bool dgi_en = (s->zma1_jpeg_fill || s->zma1_jpeg_decode) &&
                          s->zma1_ready;

            if (!s->running_c && dgi_en && (command >> 24) && desc &&
                sa_is_dgi_jpeg_op(op)) {
                s->fill_desc_c = desc;
                s->pending_op_c = op;
                s->running_c = true;
                timer_mod(s->done_c, qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) +
                          (int64_t)s->delay_us * SCALE_US);
            } else if (s->movie_codec_hle &&
                       (s->index == 2 || s->index == 3)) {
                if (s->index == 3 && command >= 0x04000000u &&
                    command < 0x40000000u) {
                    sa_aud_process_shm_cmds(s, command);
                    R(SA_SEND_A) &= ~0x00000002u;
                } else {
                    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: movie send_c "
                                  "cmd=0x%08x m1=0x%08x m2=0x%08x m3=0x%08x "
                                  "maskC=0x%02x\n",
                                  s->index, command, R(SA_MBOX_C + 4),
                                  R(SA_MBOX_C + 8), R(SA_MBOX_C + 12),
                                  s->mask[2]);
                }
            } else if (dgi_en) {
                qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: unsupported or busy "
                              "source-C command 0x%08x\n", s->index, command);
            }
        }
        return;
    case SA_PROG:
    case 0x01C:
    case SA_ENTRY:
        R(w) = (R(w) & ~m) | (v & m);
        return;
    }
    src = sa_src_reg(w, &reg);
    if (src >= 0) {
        switch (reg) {
        case 0x04:                  /* factor: W1C of the low byte */
            s->factor[src] &= ~(v & m & 0xFF);
            sa_update(s);
            return;
        case 0x08:
            s->mask[src] = (s->mask[src] & ~(m & 0xFF)) | (v & m & 0xFF);
            sa_update(s);
            return;
        case 0x10 ... 0x1C:
            R(w) = (R(w) & ~m) | (v & m);
            return;
        }
    }
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: wr 0x%08" HWADDR_PRIx
                  " = 0x%x (mask 0x%x)\n", s->index, s->base + w, v, m);
    R(w) = (R(w) & ~m) | (v & m);
}

static void sa_log_acc(CxdSaState *s, const char *rw, hwaddr off, uint32_t v)
{
    qemu_log_mask(LOG_UNIMP, "cxd90014-sa%u: %s +0x%03" HWADDR_PRIx " = 0x%08x\n",
                  s->index, rw, off, v);
}

static uint64_t sa_read(void *opaque, hwaddr off, unsigned size)
{
    CxdSaState *s = opaque;
    unsigned sh = (off & 3) * 8;
    uint32_t v = sa_read_word(s, off & ~3);
    uint32_t out = size == 4 ? v : (v >> sh) & ((1u << (size * 8)) - 1);

    sa_log_acc(s, "rd", off, out);
    return out;
}

static void sa_write(void *opaque, hwaddr off, uint64_t v, unsigned size)
{
    CxdSaState *s = opaque;
    unsigned sh = (off & 3) * 8;
    uint32_t m = size == 4 ? 0xFFFFFFFFu : ((1u << (size * 8)) - 1) << sh;

    sa_log_acc(s, "wr", off, (uint32_t)v);
    sa_write_word(s, off & ~3, (uint32_t)v << sh, m);
}

static const MemoryRegionOps sa_ops = {
    .read = sa_read, .write = sa_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid = { .min_access_size = 1, .max_access_size = 4 },
    .impl = { .min_access_size = 1, .max_access_size = 4 },
};

static void sa_reset(DeviceState *dev)
{
    CxdSaState *s = CXD_SA(dev);

    timer_del(s->done);
    timer_del(s->done_b);
    timer_del(s->done_c);
    timer_del(s->aud_enc_timer);
    sa_znr_cancel(s);
    memset(s->r, 0, sizeof(s->r));
    memset(s->mbox_out_a, 0, sizeof(s->mbox_out_a));
    memset(s->factor, 0, sizeof(s->factor));
    memset(s->mask, 0, sizeof(s->mask));
    s->running = false;
    s->running_b = false;
    s->running_c = false;
    s->zma1_ready = false;
    s->tanz_valid = false;
    s->tanz_width = 0;
    s->tanz_height = 0;
    s->tanz_total_width = 0;
    memset(&sa_tanz_shared, 0, sizeof(sa_tanz_shared));
    s->pending_op = 0;
    s->fill_desc = 0;
    s->pending_op_b = 0;
    s->fill_desc_b = 0;
    s->pending_op_c = 0;
    s->fill_desc_c = 0;
    s->venc_es_pa = 0;
    s->venc_es_size = 0;
    s->venc_es_wp = 0;
    s->venc_frames = 0;
    s->aud_enc_active = false;
    s->aud_due_ns = 0;
    s->aud_stop_pending = false;
    s->aud_stop_ticks = 0;
    s->aud_shm_pa = 0;
    s->aud_pcm_base = 0;
    s->aud_pcm_size = 0;
    s->aud_pcm_rp = 0;
    s->aud_es_base = 0;
    s->aud_es_size = 0;
    s->aud_es_wp = 0;
    s->aud_aaug_base = 0;
    s->aud_aaug_size = 0;
    s->aud_aaug_wp = 0;
    s->aud_rep_idx = 0;
    s->aud_pts_48k = 0;
    s->aud_stop_sample = 0;
    s->aud_lpcm_be = false;
    sa_update(s);
}

static void sa_unrealize(DeviceState *dev)
{
    CxdSaState *s = CXD_SA(dev);

    timer_free(s->done);
    s->done = NULL;
    timer_free(s->done_b);
    s->done_b = NULL;
    timer_free(s->done_c);
    s->done_c = NULL;
    timer_free(s->aud_enc_timer);
    s->aud_enc_timer = NULL;
    timer_free(s->znr_timer);
    s->znr_timer = NULL;
}

static void sa_realize(DeviceState *dev, Error **errp)
{
    CxdSaState *s = CXD_SA(dev);

    if (s->zoom_nr_interior_start &&
        (!s->zoom_nr_release || !s->movie_codec_hle)) {
        error_setg(errp, "cxd90014-sa: zoom-nr-interior-start needs "
                   "zoom-nr-release=on and movie-codec-hle=on");
        return;
    }
    if (!s->core_id || strlen(s->core_id) != SA_IDLEN) {
        error_setg(errp, "cxd90014-sa: core-id must be %d characters",
                   SA_IDLEN);
        return;
    }
    memcpy(s->id, s->core_id, SA_IDLEN);
}

static void sa_init(Object *obj)
{
    CxdSaState *s = CXD_SA(obj);

    memory_region_init_io(&s->mr, obj, &sa_ops, s, "cxd90014-sa", SA_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(obj), &s->mr);
    for (int i = 0; i < SA_NSRC; i++) {
        sysbus_init_irq(SYS_BUS_DEVICE(obj), &s->irq[i]);
    }
    s->done = timer_new_ns(QEMU_CLOCK_VIRTUAL, sa_done, s);
    s->done_b = timer_new_ns(QEMU_CLOCK_VIRTUAL, sa_done_b, s);
    s->done_c = timer_new_ns(QEMU_CLOCK_VIRTUAL, sa_done_c, s);
    s->aud_enc_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sa_aud_enc_tick, s);
    s->znr_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, sa_znr_tick, s);
}

static const Property sa_props[] = {
    DEFINE_PROP_LINK("movie-clock", CxdSaState, movie_clock,
                     "cxd90045-imola", DeviceState *),
    DEFINE_PROP_LINK("movie-audio", CxdSaState, movie_audio,
                     "cxd90045-audio", DeviceState *),
    DEFINE_PROP_BOOL("movie-60p-clock", CxdSaState, movie_60p_clock, false),
    DEFINE_PROP_UINT32("index", CxdSaState, index, 0),
    DEFINE_PROP_UINT64("base", CxdSaState, base, 0),    /* log only */
    DEFINE_PROP_STRING("core-id", CxdSaState, core_id),
    /* hypothesis: real SA run time unknown (RE_SA_DSP §7 q1) */
    DEFINE_PROP_UINT32("delay-us", CxdSaState, delay_us, 100),
    DEFINE_PROP_BOOL("zma1-startup", CxdSaState, zma1_startup, false),
    DEFINE_PROP_BOOL("zma1-jpeg-fill", CxdSaState, zma1_jpeg_fill, false),
    DEFINE_PROP_BOOL("zma1-jpeg-decode", CxdSaState, zma1_jpeg_decode, false),
    DEFINE_PROP_BOOL("movie-codec-hle", CxdSaState, movie_codec_hle, false),
    DEFINE_PROP_BOOL("zoom-nr-release", CxdSaState, zoom_nr_release, false),
    DEFINE_PROP_BOOL("zoom-nr-interior-start", CxdSaState,
                     zoom_nr_interior_start, false),
};

static bool sa_src_b_needed(void *opaque)
{
    CxdSaState *s = opaque;

    return s->running_b || s->pending_op_b || s->fill_desc_b;
}

static const VMStateDescription vmstate_cxd_sa_src_b = {
    .name = "cxd90014-sa/src-b",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sa_src_b_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(running_b, CxdSaState),
        VMSTATE_UINT32(pending_op_b, CxdSaState),
        VMSTATE_UINT32(fill_desc_b, CxdSaState),
        VMSTATE_TIMER_PTR(done_b, CxdSaState),
        VMSTATE_END_OF_LIST()
    }
};

static bool sa_src_c_needed(void *opaque)
{
    CxdSaState *s = opaque;

    return s->running_c || s->pending_op_c || s->fill_desc_c;
}

static const VMStateDescription vmstate_cxd_sa_src_c = {
    .name = "cxd90014-sa/src-c",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sa_src_c_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(running_c, CxdSaState),
        VMSTATE_UINT32(pending_op_c, CxdSaState),
        VMSTATE_UINT32(fill_desc_c, CxdSaState),
        VMSTATE_TIMER_PTR(done_c, CxdSaState),
        VMSTATE_END_OF_LIST()
    }
};

static bool sa_aud_enc_needed(void *opaque)
{
    CxdSaState *s = opaque;

    return s->aud_enc_active || s->aud_stop_pending || s->aud_shm_pa != 0;
}

static int sa_aud_post_load(void *opaque, int version_id)
{
    CxdSaState *s = opaque;

    s->aud_due_ns = timer_pending(s->aud_enc_timer)
                    ? timer_expire_time_ns(s->aud_enc_timer) : 0;
    return 0;
}

static const VMStateDescription vmstate_cxd_sa_aud_enc = {
    .name = "cxd90014-sa/aud-enc",
    .version_id = 2,
    .minimum_version_id = 1,
    .needed = sa_aud_enc_needed,
    .post_load = sa_aud_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_BOOL(aud_enc_active, CxdSaState),
        VMSTATE_BOOL(aud_stop_pending, CxdSaState),
        VMSTATE_UINT8(aud_stop_ticks, CxdSaState),
        VMSTATE_UINT32(aud_shm_pa, CxdSaState),
        VMSTATE_UINT32(aud_pcm_base, CxdSaState),
        VMSTATE_UINT32(aud_pcm_size, CxdSaState),
        VMSTATE_UINT32(aud_pcm_rp, CxdSaState),
        VMSTATE_UINT32(aud_es_base, CxdSaState),
        VMSTATE_UINT32(aud_es_size, CxdSaState),
        VMSTATE_UINT32(aud_es_wp, CxdSaState),
        VMSTATE_UINT32(aud_aaug_base, CxdSaState),
        VMSTATE_UINT32(aud_aaug_size, CxdSaState),
        VMSTATE_UINT32(aud_aaug_wp, CxdSaState),
        VMSTATE_UINT32(aud_rep_idx, CxdSaState),
        VMSTATE_UINT64(aud_pts_48k, CxdSaState),
        VMSTATE_TIMER_PTR(aud_enc_timer, CxdSaState),
        VMSTATE_BOOL_V(aud_lpcm_be, CxdSaState, 2),
        VMSTATE_UINT64_V(aud_stop_sample, CxdSaState, 2),
        VMSTATE_END_OF_LIST()
    }
};

static bool sa_znr_needed(void *opaque)
{
    CxdSaState *s = opaque;

    return timer_pending(s->znr_timer);
}

static int sa_znr_post_load(void *opaque, int version_id)
{
    CxdSaState *s = opaque;

    if (!sa_znr_live(s) || s->znr_bank > 1 || !timer_pending(s->znr_timer)) {
        sa_znr_cancel(s);
        return -EINVAL;
    }
    return 0;
}

static const VMStateDescription vmstate_cxd_sa_znr = {
    .name = "cxd90014-sa/zoom-nr-release",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = sa_znr_needed,
    .post_load = sa_znr_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(znr_share, CxdSaState),
        VMSTATE_UINT8(znr_bank, CxdSaState),
        VMSTATE_TIMER_PTR(znr_timer, CxdSaState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_cxd_sa = {
    .name = "cxd90014-sa",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32_ARRAY(r, CxdSaState, SA_SIZE / 4),
        VMSTATE_UINT8_ARRAY(factor, CxdSaState, SA_NSRC),
        VMSTATE_UINT8_ARRAY(mask, CxdSaState, SA_NSRC),
        VMSTATE_UINT8(completion_factor, CxdSaState),
        VMSTATE_BOOL(running, CxdSaState),
        VMSTATE_BOOL(zma1_ready, CxdSaState),
        VMSTATE_UINT32(fill_desc, CxdSaState),
        VMSTATE_UINT32(starts, CxdSaState),
        VMSTATE_TIMER_PTR(done, CxdSaState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxd_sa_src_b,
        &vmstate_cxd_sa_src_c,
        &vmstate_cxd_sa_aud_enc,
        &vmstate_cxd_sa_znr,
        NULL
    }
};

static void sa_class_init(ObjectClass *klass, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(klass);

    dc->realize = sa_realize;
    dc->unrealize = sa_unrealize;
    dc->vmsd = &vmstate_cxd_sa;
    device_class_set_legacy_reset(dc, sa_reset);
    device_class_set_props(dc, sa_props);
}

static const TypeInfo sa_info = {
    .name = TYPE_CXD_SA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CxdSaState),
    .instance_init = sa_init,
    .class_init = sa_class_init,
};

static void sa_register(void)
{
    type_register_static(&sa_info);
}
type_init(sa_register)
