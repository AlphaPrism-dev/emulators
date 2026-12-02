/*
 * Sony CXD90045 IMOLA H.264/HEVC Video Codec Subsystem (HLE)
 *
 * Opt-in model (enabled only when movie-codec-hle=on) for:
 *   - 0xF4000000..0xF4006FFF: IMOLA Host<->VCD mailbox, reset, and IRQ
 *     controller (GIC SPI 26 = INTID 58, av-cam IRQ table 0x645045d8).
 *
 * Opt-in codec-limits layer (codec-limits=on, default off; the default HLE
 * output is unchanged).  It is a measurement layer, not a gate:
 *   - decodes the encoder start parameters av-cam sends with ENC_START
 *     (op 0x1E): w1 block +0x0C/+0x10 = width/height; w2 block = av-cam's
 *     AVC start message from +0x88 (M +0x0C, N +0x10, Nd +0x12, slices
 *     +0x15, profile +0x17, level +0x18, target/peak/CPB +0x24/+0x28/+0x2C
 *     as (value << 8 | scale), NumUnitsInTick +0x36, TimeScale +0x38);
 *   - writes access units whose size follows the requested target bit rate
 *     (H.264 filler-data NAL padding), with an SPS that carries the
 *     requested size, profile, level and frame rate, IDR every N pictures,
 *     and one user-data SEI recording the received parameters;
 *   - reports, per recording, the requested load and its headroom against
 *     reference values.  Class B (external standards: H.264 Annex A
 *     Table A-1, SD speed classes) and class C (estimates) references are
 *     report-only: they never refuse, stop or alter a recording.
 *   - codec-report=PATH appends one JSON object per event to PATH.
 *
 * Copyright (c) 2026
 * SPDX-License-Identifier: GPL-2.0-or-later
 */

#include "qemu/osdep.h"
#include "system/address-spaces.h"
#include "hw/core/irq.h"
#include "hw/core/qdev-properties.h"
#include "hw/core/sysbus.h"
#include "migration/vmstate.h"
#include "qemu/log.h"
#include "qemu/timer.h"
#include "qapi/error.h"

#define TYPE_CXD90045_IMOLA "cxd90045-imola"
OBJECT_DECLARE_SIMPLE_TYPE(CxdImolaState, CXD90045_IMOLA)

#define IMOLA_HOST_SIZE  0x7000u
#define IMOLA_CORES      4u
#define IMOLA_RES_QSIZE  64u

typedef struct ImolaResItem {
    uint8_t pkt[64];
    uint32_t ring_pa;
} ImolaResItem;

struct CxdImolaState {
    SysBusDevice parent_obj;
    MemoryRegion host_iomem;
    qemu_irq irq;
    QEMUTimer *boot_timer;
    QEMUTimer *res_timer;

    uint32_t vcd_rst;       /* +0x0080 (1 = held in reset, 0 = running) */
    uint32_t vcd_cpu_ofs;   /* +0x0088 */
    uint32_t vcd_cfg84;     /* +0x0084 */
    uint32_t packet_ofs;    /* +0x0090 */
    uint32_t boot_param[2]; /* +0x5000, +0x5004 */

    uint32_t mbox_doorbell[IMOLA_CORES]; /* +0x4000..+0x400c */
    uint32_t mbox_res_ack[IMOLA_CORES];  /* +0x4010..+0x401c */
    uint32_t mbox_cmd_ack[IMOLA_CORES];  /* +0x4020..+0x402c */
    uint32_t mbox_vcd2host[IMOLA_CORES]; /* +0x4030..+0x403c */

    uint32_t irq_status;    /* +0x4200 / +0x4208 */
    uint32_t irq_mask;      /* +0x4204 */
    uint32_t reg4104;       /* +0x4104 */

    uint8_t next_ch_id;
    uint32_t cmd_count;
    uint32_t enc_es_bus_base;
    uint32_t enc_es_size;
    uint32_t enc_es_wp;
    uint32_t enc_frame_idx;
    uint8_t enc_ch_id;
    uint8_t enc_seq_id;
    uint32_t res_write_idx[IMOLA_CORES];
    ImolaResItem res_q[IMOLA_CORES * IMOLA_RES_QSIZE];
    uint8_t res_q_head[IMOLA_CORES];
    uint8_t res_q_tail[IMOLA_CORES];
    uint8_t res_q_count[IMOLA_CORES];
    bool res_inflight[IMOLA_CORES];

    /* codec-limits layer (opt-in) */
    bool codec_limits;
    char *report_path;
    uint64_t ref_card_write_bps; /* class B: SD card sustained write, B/s */
    uint32_t ref_encoder_mbps;   /* class B: reference macroblocks/s */
    uint32_t ref_stock_mbps;     /* class C: largest stock-row load, MB/s */
    FILE *report;

    uint32_t cl_max_w, cl_max_h;      /* CreateCh w0 */
    uint32_t cl_w, cl_h;              /* ENC_START w1 +0x0C/+0x10 */
    uint32_t cl_nuit, cl_timescale;   /* ENC_START w2 +0x36/+0x38 */
    uint32_t cl_target, cl_peak, cl_cpb; /* bit/s, bit/s, bit */
    uint16_t cl_n, cl_nd;
    uint8_t cl_m, cl_slices, cl_entropy, cl_profile, cl_level;
    uint8_t cl_chroma, cl_depth;
    bool cl_valid;
    uint32_t cl_frames, cl_idr, cl_wraps, cl_au_max;
    uint32_t cl_dropped; /* report-only, reset at ENC_START; not in vmstate */
    uint64_t cl_es_bytes;
    int64_t cl_t_first, cl_t_last;
    uint32_t cl_idr_count;
};

/* H.264 (ITU-T Rec. H.264) Annex A, Table A-1 level limits. */
typedef struct ImolaLevel {
    uint8_t level_idc;
    uint32_t max_mbps;   /* macroblocks/s */
    uint32_t max_fs;     /* macroblocks/frame */
    uint32_t max_br;     /* units of cpbBrVclFactor bit/s */
    uint32_t max_cpb;    /* units of cpbBrVclFactor bit */
} ImolaLevel;

static const ImolaLevel imola_levels[] = {
    { 10,     1485,     99,     64,    175 },
    { 11,     3000,    396,    192,    500 },
    { 12,     6000,    396,    384,   1000 },
    { 13,    11880,    396,    768,   2000 },
    { 20,    11880,    396,   2000,   2000 },
    { 21,    19800,    792,   4000,   4000 },
    { 22,    20250,   1620,   4000,   4000 },
    { 30,    40500,   1620,  10000,  10000 },
    { 31,   108000,   3600,  14000,  14000 },
    { 32,   216000,   5120,  20000,  20000 },
    { 40,   245760,   8192,  20000,  25000 },
    { 41,   245760,   8192,  50000,  62500 },
    { 42,   522240,   8704,  50000,  62500 },
    { 50,   589824,  22080, 135000, 135000 },
    { 51,   983040,  36864, 240000, 240000 },
    { 52,  2073600,  36864, 240000, 240000 },
    { 60,  4177920, 139264, 240000, 240000 },
    { 61,  8355840, 139264, 480000, 480000 },
    { 62, 16711680, 139264, 800000, 800000 },
};

static const ImolaLevel *imola_level_find(uint8_t level_idc)
{
    for (size_t i = 0; i < ARRAY_SIZE(imola_levels); i++) {
        if (imola_levels[i].level_idc == level_idc) {
            return &imola_levels[i];
        }
    }
    return NULL;
}

/* Table A-2 cpbBrNalFactor: High 1500, High 10 3600, High 4:2:2/4:4:4 4800, else 1200. */
static uint32_t imola_nal_factor(uint8_t profile_idc)
{
    switch (profile_idc) {
    case 100:
        return 1500u;
    case 110:
        return 3600u;
    case 122: case 244: case 44:
        return 4800u;
    default:
        return 1200u;
    }
}

static uint32_t imola_to_pa(uint32_t addr)
{
    /* Convert uncached AHB alias 0xA0000000..0xBFFFFFFF to RAM1 PA 0x80000000.. */
    if (addr >= 0xA0000000u && addr < 0xC0000000u) {
        return addr - 0x20000000u;
    }
    return addr;
}

static bool imola_ram_ok(uint32_t pa, size_t len)
{
    if (len == 0) {
        return false;
    }
    if (pa >= 0x80000000u && (uint64_t)pa + len <= 0xBF800000ULL) {
        return true;
    }
    if (pa >= 0x01000000u && (uint64_t)pa + len <= 0x40000000ULL) {
        return true;
    }
    return false;
}

static void imola_update_irq(CxdImolaState *s)
{
    bool active = (s->irq_status & s->irq_mask) != 0;
    qemu_set_irq(s->irq, active);
}

static void imola_res_tick(void *opaque)
{
    CxdImolaState *s = opaque;

    for (unsigned core = 0; core < IMOLA_CORES; core++) {
        if (s->res_inflight[core] || s->res_q_count[core] == 0) {
            continue;
        }
        size_t qslot = core * IMOLA_RES_QSIZE + s->res_q_head[core];
        ImolaResItem item = s->res_q[qslot];
        s->res_q_head[core] = (s->res_q_head[core] + 1u) % IMOLA_RES_QSIZE;
        s->res_q_count[core]--;
        s->res_inflight[core] = true;

        uint32_t idx = s->res_write_idx[core] & 0xFFu;
        s->res_write_idx[core] = (idx + 1u) & 0xFFu;
        uint32_t slot_pa = item.ring_pa + idx * 64u;
        if (item.ring_pa && imola_ram_ok(item.ring_pa, ((uint64_t)idx + 1u) * 64u)) {
            address_space_write(&address_space_memory, slot_pa,
                                MEMTXATTRS_UNSPECIFIED, item.pkt, 64u);
        }
        s->mbox_vcd2host[core] = 0x20000000u | idx;
        s->irq_status |= (0x10u << core);
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.imola: res_done core=%u idx=%u type=0x%02x slot=0x%08x\n",
                      core, idx, item.pkt[2], slot_pa);
    }
    imola_update_irq(s);
}

static void imola_queue_res(CxdImolaState *s, unsigned core, uint32_t res_ring_pa,
                            const uint8_t pkt[64])
{
    if (s->res_q_count[core] >= IMOLA_RES_QSIZE) {
        qemu_log_mask(LOG_GUEST_ERROR,
                      "cxd90045.imola: result queue full for core=%u, dropping op=0x%02x\n",
                      core, pkt[1]);
        return;
    }
    uint8_t tail = s->res_q_tail[core];
    size_t qslot = core * IMOLA_RES_QSIZE + tail;
    memcpy(s->res_q[qslot].pkt, pkt, 64u);
    s->res_q[qslot].ring_pa = res_ring_pa;
    s->res_q_tail[core] = (tail + 1u) % IMOLA_RES_QSIZE;
    s->res_q_count[core]++;
    if (!s->res_inflight[core]) {
        timer_mod(s->res_timer,
                  qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 200 * SCALE_US);
    }
}

static void imola_boot_tick(void *opaque)
{
    CxdImolaState *s = opaque;

    memset(s->res_write_idx, 0, sizeof(s->res_write_idx));
    s->mbox_vcd2host[0] = 0x80000000u; /* bit 31: [IMLINT]BOOTED */
    s->irq_status |= 0x10u;            /* slot[0] mask */
    qemu_log_mask(LOG_UNIMP,
                  "cxd90045.imola: boot_done IRQ58 (status=0x%08x mask=0x%08x)\n",
                  s->irq_status, s->irq_mask);
    imola_update_irq(s);
}

typedef struct ImolaBs {
    uint8_t *rbsp;
    size_t cap;
    size_t byte_pos;
    uint32_t cur;
    int bits_in_cur;
    uint8_t inline_buf[12288];
} ImolaBs;

static void bs_init(ImolaBs *bs)
{
    if (!bs->rbsp) {
        bs->rbsp = bs->inline_buf;
        bs->cap = sizeof(bs->inline_buf);
    }
    bs->byte_pos = 0;
    bs->cur = 0;
    bs->bits_in_cur = 0;
}

static void bs_put_bits(ImolaBs *bs, uint32_t val, int n)
{
    for (int i = n - 1; i >= 0; i--) {
        bs->cur = (bs->cur << 1) | ((val >> i) & 1u);
        bs->bits_in_cur++;
        if (bs->bits_in_cur == 8) {
            if (bs->byte_pos < bs->cap) {
                bs->rbsp[bs->byte_pos++] = (uint8_t)bs->cur;
            }
            bs->cur = 0;
            bs->bits_in_cur = 0;
        }
    }
}

static void bs_put_ue(ImolaBs *bs, uint32_t v)
{
    uint32_t code = v + 1u;
    int bits = 0;
    for (uint32_t t = code; t > 0; t >>= 1) {
        bits++;
    }
    if (bits > 1) {
        bs_put_bits(bs, 0, bits - 1);
    }
    bs_put_bits(bs, code, bits);
}

static void bs_put_se(ImolaBs *bs, int32_t v)
{
    uint32_t mapped = (v <= 0) ? (uint32_t)(-2 * v) : (uint32_t)(2 * v - 1);
    bs_put_ue(bs, mapped);
}

static void bs_rbsp_trailing(ImolaBs *bs)
{
    bs_put_bits(bs, 1, 1);
    if (bs->bits_in_cur > 0) {
        bs_put_bits(bs, 0, 8 - bs->bits_in_cur);
    }
}

static size_t bs_emit_nal(uint8_t *dst, size_t cap, size_t pos,
                          uint8_t nal_hdr, const ImolaBs *bs)
{
    if (pos + 5u > cap) {
        return pos;
    }
    size_t len_pos = pos;
    pos += 4u;
    dst[pos++] = nal_hdr;

    int zeros = 0;
    for (size_t i = 0; i < bs->byte_pos; i++) {
        uint8_t b = bs->rbsp[i];
        if (zeros == 2 && b <= 0x03) {
            if (pos >= cap) {
                break;
            }
            dst[pos++] = 0x03;
            zeros = 0;
        }
        if (pos >= cap) {
            break;
        }
        dst[pos++] = b;
        zeros = (b == 0x00) ? (zeros + 1) : 0;
    }
    stl_be_p(dst + len_pos, (uint32_t)(pos - (len_pos + 4u)));
    return pos;
}

static size_t imola_build_h264_au(uint8_t *buf, size_t cap,
                                  uint32_t frame_idx, bool is_idr,
                                  size_t *nonvcl_len_out)
{
    ImolaBs bs = { 0 };
    size_t pos = 0;

    if (is_idr) {
        /* SPS NAL: 1920x1080 High@L4.2 59.94fps */
        bs_init(&bs);
        bs_put_bits(&bs, 100, 8); /* profile_idc = High */
        bs_put_bits(&bs, 0, 8);   /* constraint_set flags + reserved */
        bs_put_bits(&bs, 42, 8);  /* level_idc = 4.2 */
        bs_put_ue(&bs, 0);        /* seq_parameter_set_id */
        bs_put_ue(&bs, 1);        /* chroma_format_idc = 4:2:0 */
        bs_put_ue(&bs, 0);        /* bit_depth_luma_minus8 */
        bs_put_ue(&bs, 0);        /* bit_depth_chroma_minus8 */
        bs_put_bits(&bs, 0, 1);   /* qpprime_y_zero_transform_bypass_flag */
        bs_put_bits(&bs, 0, 1);   /* seq_scaling_matrix_present_flag */
        bs_put_ue(&bs, 0);        /* log2_max_frame_num_minus4 (max=16) */
        bs_put_ue(&bs, 2);        /* pic_order_cnt_type = 2 */
        bs_put_ue(&bs, 1);        /* max_num_ref_frames */
        bs_put_bits(&bs, 0, 1);   /* gaps_in_frame_num_value_allowed_flag */
        bs_put_ue(&bs, 119);      /* pic_width_in_mbs_minus1 (1920) */
        bs_put_ue(&bs, 67);       /* pic_height_in_map_units_minus1 (1088) */
        bs_put_bits(&bs, 1, 1);   /* frame_mbs_only_flag */
        bs_put_bits(&bs, 1, 1);   /* direct_8x8_inference_flag */
        bs_put_bits(&bs, 1, 1);   /* frame_cropping_flag */
        bs_put_ue(&bs, 0);        /* crop_left */
        bs_put_ue(&bs, 0);        /* crop_right */
        bs_put_ue(&bs, 0);        /* crop_top */
        bs_put_ue(&bs, 4);        /* crop_bottom (1088 - 8 = 1080) */
        bs_put_bits(&bs, 1, 1);   /* vui_parameters_present_flag */
        bs_put_bits(&bs, 0, 1);   /* aspect_ratio_info_present_flag */
        bs_put_bits(&bs, 0, 1);   /* overscan_info_present_flag */
        bs_put_bits(&bs, 0, 1);   /* video_signal_type_present_flag */
        bs_put_bits(&bs, 0, 1);   /* chroma_loc_info_present_flag */
        bs_put_bits(&bs, 1, 1);   /* timing_info_present_flag */
        bs_put_bits(&bs, 1001, 32);
        bs_put_bits(&bs, 120000, 32);
        bs_put_bits(&bs, 1, 1);   /* fixed_frame_rate_flag */
        bs_put_bits(&bs, 0, 1);   /* nal_hrd_parameters_present_flag */
        bs_put_bits(&bs, 0, 1);   /* vcl_hrd_parameters_present_flag */
        bs_put_bits(&bs, 0, 1);   /* pic_struct_present_flag */
        bs_put_bits(&bs, 0, 1);   /* bitstream_restriction_flag */
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x67, &bs);

        /* PPS NAL (CAVLC) */
        bs_init(&bs);
        bs_put_ue(&bs, 0);      /* pic_parameter_set_id */
        bs_put_ue(&bs, 0);      /* seq_parameter_set_id */
        bs_put_bits(&bs, 0, 1); /* entropy_coding_mode_flag = CAVLC */
        bs_put_bits(&bs, 0, 1); /* bottom_field_pic_order_in_frame_present_flag */
        bs_put_ue(&bs, 0);      /* num_slice_groups_minus1 */
        bs_put_ue(&bs, 0);      /* num_ref_idx_l0_default_active_minus1 */
        bs_put_ue(&bs, 0);      /* num_ref_idx_l1_default_active_minus1 */
        bs_put_bits(&bs, 0, 1); /* weighted_pred_flag */
        bs_put_bits(&bs, 0, 2); /* weighted_bipred_idc */
        bs_put_se(&bs, 0);      /* pic_init_qp_minus26 */
        bs_put_se(&bs, 0);      /* pic_init_qs_minus26 */
        bs_put_se(&bs, 0);      /* chroma_qp_index_offset */
        bs_put_bits(&bs, 1, 1); /* deblocking_filter_control_present_flag */
        bs_put_bits(&bs, 0, 1); /* constrained_intra_pred_flag */
        bs_put_bits(&bs, 0, 1); /* redundant_pic_cnt_present_flag */
        bs_put_bits(&bs, 0, 1); /* transform_8x8_mode_flag */
        bs_put_bits(&bs, 0, 1); /* pic_scaling_matrix_present_flag */
        bs_put_se(&bs, 0);      /* second_chroma_qp_index_offset */
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x68, &bs);

        /* IDR slice NAL (8160 I_16x16_2_0_0 MBs with zero residual) */
        if (nonvcl_len_out) {
            *nonvcl_len_out = pos;
        }
        bs_init(&bs);
        bs_put_ue(&bs, 0);                              /* first_mb_in_slice */
        bs_put_ue(&bs, 7);                              /* slice_type = I (all I) */
        bs_put_ue(&bs, 0);                              /* pps_id */
        bs_put_bits(&bs, 0, 4);                         /* frame_num */
        bs_put_ue(&bs, (frame_idx / 30u) & 15u);        /* idr_pic_id */
        bs_put_bits(&bs, 0, 1);                         /* no_output_of_prior_pics */
        bs_put_bits(&bs, 0, 1);                         /* long_term_reference */
        bs_put_se(&bs, 0);                              /* slice_qp_delta */
        bs_put_ue(&bs, 0);                              /* disable_deblocking_filter */
        bs_put_se(&bs, 0);                              /* slice_alpha_c0_offset_div2 */
        bs_put_se(&bs, 0);                              /* slice_beta_offset_div2 */
        for (int mb = 0; mb < 8160; mb++) {
            bs_put_bits(&bs, 0x27, 8);
        }
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x65, &bs);
    } else {
        /* AUD NAL */
        bs_init(&bs);
        bs_put_bits(&bs, 1u, 3); /* primary_pic_type: 1=P/I */
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x09, &bs);

        /* P slice NAL (all 8160 MBs skipped) */
        if (nonvcl_len_out) {
            *nonvcl_len_out = pos;
        }
        bs_init(&bs);
        bs_put_ue(&bs, 0);                          /* first_mb_in_slice */
        bs_put_ue(&bs, 5);                          /* slice_type = P (all P) */
        bs_put_ue(&bs, 0);                          /* pps_id */
        bs_put_bits(&bs, (frame_idx % 30u) & 15u, 4); /* frame_num */
        bs_put_bits(&bs, 0, 1);                     /* num_ref_idx_active_override */
        bs_put_bits(&bs, 0, 1);                     /* ref_pic_list_modification_l0 */
        bs_put_bits(&bs, 0, 1);                     /* adaptive_ref_pic_marking */
        bs_put_se(&bs, 0);                          /* slice_qp_delta */
        bs_put_ue(&bs, 0);                          /* disable_deblocking_filter */
        bs_put_se(&bs, 0);                          /* slice_alpha_c0_offset_div2 */
        bs_put_se(&bs, 0);                          /* slice_beta_offset_div2 */
        bs_put_ue(&bs, 8160);                       /* mb_skip_run */
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x41, &bs);
    }
    return pos;
}

/* ---------------- codec-limits layer (opt-in, codec-limits=on) ---------------- */

/*
 * av-cam rate word: bits[31:8] = value_minus1, bits[7:0] = scale; value =
 * (value_minus1 + 1) << (shift_base + scale), like H.264 HRD bit_rate_scale /
 * cpb_size_scale.  Those scales are 4-bit fields, so a scale above 15 is not a
 * rate and decodes as 0 (invalid; a zero target makes the start block invalid).
 * With scale <= 15 the shift is at most 21 and the 25-bit value fits in 64 bits
 * before the saturation to UINT32_MAX.  tools/research/qemu_codec_report.py
 * decode_rate() applies the same rule (shared RATE_BOUNDARY_VECTORS).
 */
#define CL_RATE_SCALE_MAX 15u

/* Defaults of the report-only references (device properties ref-*). */
#define CL_REF_CARD_BPS_DEFAULT     30000000ULL /* B: SD UHS-3 / V30 minimum write */
#define CL_REF_ENCODER_MBPS_DEFAULT 983040u     /* B: H.264 Level 5.1 MaxMBPS */
#define CL_REF_STOCK_MBPS_DEFAULT   978222u     /* C: stock 1080p119.88 request */

static uint32_t cl_rate(const uint8_t *p, unsigned shift_base)
{
    uint32_t w = ldl_le_p(p);
    uint32_t scale = w & 0xFFu;
    if (scale > CL_RATE_SCALE_MAX) {
        return 0;
    }
    uint64_t v = ((uint64_t)(w >> 8) + 1u) << (shift_base + scale);
    return v > UINT32_MAX ? UINT32_MAX : (uint32_t)v;
}

static void cl_report(CxdImolaState *s, const char *json)
{
    qemu_log_mask(LOG_UNIMP, "cxd90045.imola.limits: %s\n", json);
    if (s->report) {
        fprintf(s->report, "%s\n", json);
        fflush(s->report);
    }
}

static double cl_fps(const CxdImolaState *s)
{
    if (!s->cl_nuit || !s->cl_timescale) {
        return 0.0;
    }
    return (double)s->cl_timescale / (2.0 * (double)s->cl_nuit);
}

static uint32_t cl_mb_per_frame(const CxdImolaState *s)
{
    return ((s->cl_w + 15u) / 16u) * ((s->cl_h + 15u) / 16u);
}

/* Bytes per access unit: requested target bit rate / frame rate (class C). */
static size_t cl_au_bytes(const CxdImolaState *s)
{
    double fps = cl_fps(s);
    if (fps <= 0.0 || !s->cl_target) {
        return 0;
    }
    size_t au = (size_t)((double)s->cl_target / 8.0 / fps + 0.5);
    size_t cap = s->enc_es_size / 4u; /* emulator memory-safety bound */
    return (cap && au > cap) ? cap : au;
}

static void cl_ref(GString *g, bool *first, const char *name, const char *cls,
                   const char *source, const char *unit, double requested,
                   double limit)
{
    if (limit <= 0.0) {
        return;
    }
    g_string_append_printf(g,
        "%s{\"name\":\"%s\",\"class\":\"%s\",\"source\":\"%s\",\"unit\":\"%s\","
        "\"requested\":%.0f,\"reference\":%.0f,\"load_pct\":%.2f,"
        "\"headroom_pct\":%.2f,\"exceeds\":%s}",
        *first ? "" : ",", name, cls, source, unit, requested, limit,
        100.0 * requested / limit, 100.0 * (limit - requested) / limit,
        requested > limit ? "true" : "false");
    *first = false;
}

static void cl_decode_start(CxdImolaState *s, const uint8_t cmd[64])
{
    uint32_t w1 = imola_to_pa(ldl_le_p(cmd + 12));
    uint32_t w2 = imola_to_pa(ldl_le_p(cmd + 16));
    uint8_t b1[0x20], b2[0x40];

    s->cl_valid = false;
    if (!imola_ram_ok(w1, sizeof(b1)) || !imola_ram_ok(w2, sizeof(b2))) {
        cl_report(s, "{\"ev\":\"enc_start\",\"error\":\"param blocks out of RAM\"}");
        return;
    }
    address_space_read(&address_space_memory, w1, MEMTXATTRS_UNSPECIFIED, b1, sizeof(b1));
    address_space_read(&address_space_memory, w2, MEMTXATTRS_UNSPECIFIED, b2, sizeof(b2));
    s->cl_w = ldl_le_p(b1 + 0x0C);
    s->cl_h = ldl_le_p(b1 + 0x10);
    s->cl_m = b2[0x0C];
    s->cl_n = lduw_le_p(b2 + 0x10);
    s->cl_nd = lduw_le_p(b2 + 0x12);
    s->cl_slices = b2[0x15];
    s->cl_entropy = b2[0x16];
    s->cl_profile = b2[0x17];
    s->cl_level = b2[0x18];
    s->cl_chroma = b2[0x19];
    s->cl_depth = b2[0x1A];
    s->cl_target = cl_rate(b2 + 0x24, 6);
    s->cl_peak = cl_rate(b2 + 0x28, 6);
    s->cl_cpb = cl_rate(b2 + 0x2C, 4);
    s->cl_nuit = lduw_le_p(b2 + 0x36);
    s->cl_timescale = ldl_le_p(b2 + 0x38);
    /*
     * The SPS this layer writes is 4:2:0 with frame_mbs_only, so its cropping
     * unit is 2 pixels: an odd width or height would come out one pixel larger.
     * Such a start block is reported valid=false and the layer stays off for it
     * (default HLE output), instead of writing a stream of another size.
     */
    s->cl_valid = s->cl_w >= 16u && s->cl_h >= 16u && s->cl_w <= 8192u &&
                  s->cl_h <= 8192u && !(s->cl_w & 1u) && !(s->cl_h & 1u) &&
                  cl_fps(s) > 0.0 && s->cl_target != 0;
    s->cl_frames = 0;
    s->cl_idr = 0;
    s->cl_wraps = 0;
    s->cl_dropped = 0;
    s->cl_au_max = 0;
    s->cl_es_bytes = 0;
    s->cl_t_first = 0;
    s->cl_t_last = 0;

    double fps = cl_fps(s);
    uint32_t mbf = cl_mb_per_frame(s);
    double mbps = mbf * fps;
    g_autoptr(GString) g = g_string_new(NULL);
    g_string_append_printf(g,
        "{\"ev\":\"enc_start\",\"valid\":%s,\"width\":%u,\"height\":%u,"
        "\"num_units_in_tick\":%u,\"time_scale\":%u,\"fps\":%.4f,"
        "\"M\":%u,\"N\":%u,\"Nd\":%u,\"slices\":%u,\"entropy\":%u,"
        "\"profile_idc\":%u,\"level_idc\":%u,\"chroma\":%u,\"depth\":%u,"
        "\"target_bps\":%u,\"peak_bps\":%u,\"cpb_bits\":%u,"
        "\"mb_per_frame\":%u,\"mb_per_s\":%.0f,\"au_bytes\":%zu,"
        "\"es_base\":%u,\"es_size\":%u,\"max_w\":%u,\"max_h\":%u,"
        "\"w2_hex\":\"",
        s->cl_valid ? "true" : "false", s->cl_w, s->cl_h, s->cl_nuit,
        s->cl_timescale, fps, s->cl_m, s->cl_n, s->cl_nd, s->cl_slices,
        s->cl_entropy, s->cl_profile, s->cl_level, s->cl_chroma, s->cl_depth,
        s->cl_target, s->cl_peak, s->cl_cpb, mbf, mbps, cl_au_bytes(s),
        s->enc_es_bus_base, s->enc_es_size, s->cl_max_w, s->cl_max_h);
    for (size_t i = 0; i < sizeof(b2); i++) {
        g_string_append_printf(g, "%02x", b2[i]);
    }
    g_string_append(g, "\",\"refs\":[");

    bool first = true;
    const ImolaLevel *lv = imola_level_find(s->cl_level);
    uint32_t nalf = imola_nal_factor(s->cl_profile);
    const char *a1 = "ITU-T H.264 Annex A Table A-1 (declared level)";
    if (lv) {
        cl_ref(g, &first, "declared_level_max_mbps", "B", a1, "MB/s", mbps, lv->max_mbps);
        cl_ref(g, &first, "declared_level_max_fs", "B", a1, "MB", mbf, lv->max_fs);
        cl_ref(g, &first, "declared_level_max_nal_br", "B", a1, "bit/s",
               s->cl_peak, (double)lv->max_br * nalf);
        cl_ref(g, &first, "declared_level_max_nal_cpb", "B", a1, "bit",
               s->cl_cpb, (double)lv->max_cpb * nalf);
    }
    /*
     * A reference the operator changed with -global (CODEC_REF_*) is no longer
     * the standard or estimate it stands for: it is reported as class
     * "operator" with an "operator-set" source.
     */
    bool enc_set = s->ref_encoder_mbps != CL_REF_ENCODER_MBPS_DEFAULT;
    bool stock_set = s->ref_stock_mbps != CL_REF_STOCK_MBPS_DEFAULT;
    bool card_set = s->ref_card_write_bps != CL_REF_CARD_BPS_DEFAULT;
    cl_ref(g, &first, "encoder_reference_mbps", enc_set ? "operator" : "B",
           enc_set ? "ref-encoder-mbps (operator-set value)"
                   : "ref-encoder-mbps (default H.264 L5.1 MaxMBPS 983040)",
           "MB/s", mbps, s->ref_encoder_mbps);
    cl_ref(g, &first, "stock_max_row_mbps", stock_set ? "operator" : "C",
           stock_set ? "ref-stock-mbps (operator-set value)"
                     : "ref-stock-mbps (default 978222 macroblocks/s = the stock 1080p119.88 row request; not a measured capacity)",
           "MB/s", mbps, s->ref_stock_mbps);
    /* card load = video peak + LPCM 48 kHz 16-bit stereo (192000 B/s, E0786 audio ring) */
    const char *card_src = card_set ? "ref-card-write-bps (operator-set value)"
        : "ref-card-write-bps (default 30 MB/s = SD UHS Speed Class 3 / V30 minimum sustained write)";
    cl_ref(g, &first, "card_write_peak", card_set ? "operator" : "B", card_src,
           "B/s", s->cl_peak / 8.0 + 192000.0, (double)s->ref_card_write_bps);
    cl_ref(g, &first, "card_write_target", card_set ? "operator" : "B", card_src,
           "B/s", s->cl_target / 8.0 + 192000.0, (double)s->ref_card_write_bps);
    /* class A: av-cam's own ES ring (CreateCh w9), in seconds of stream at peak */
    g_string_append_printf(g, "],\"es_ring_s_at_peak\":%.3f}",
                           s->cl_peak ? (double)s->enc_es_size * 8.0 / s->cl_peak : 0.0);
    cl_report(s, g->str);
}

static void cl_report_stop(CxdImolaState *s, const char *why)
{
    if (!s->cl_frames) {
        s->cl_valid = false;
        return;
    }
    double fps = cl_fps(s);
    double stream_s = fps > 0.0 ? s->cl_frames / fps : 0.0;
    double virt_s = (s->cl_frames > 1) ? (s->cl_t_last - s->cl_t_first) / 1e9 : 0.0;
    double virt_fps = (s->cl_frames > 1 && virt_s > 0.0) ? (s->cl_frames - 1) / virt_s : 0.0;
    g_autoptr(GString) g = g_string_new(NULL);
    g_string_append_printf(g,
        "{\"ev\":\"enc_stop\",\"why\":\"%s\",\"frames\":%u,\"idr\":%u,"
        "\"es_bytes\":%" PRIu64 ",\"au_max\":%u,\"es_wraps\":%u,\"au_dropped\":%u,"
        "\"stream_s\":%.4f,\"stream_bps\":%.0f,\"target_bps\":%u,"
        "\"virtual_s\":%.4f,\"virtual_fps\":%.3f,\"declared_fps\":%.3f,"
        "\"feed_ratio\":%.4f}",
        why, s->cl_frames, s->cl_idr, s->cl_es_bytes, s->cl_au_max, s->cl_wraps,
        s->cl_dropped,
        stream_s, stream_s > 0.0 ? s->cl_es_bytes * 8.0 / stream_s : 0.0,
        s->cl_target, virt_s, virt_fps, fps, fps > 0.0 ? virt_fps / fps : 0.0);
    cl_report(s, g->str);
    s->cl_valid = false;
    s->cl_frames = 0;
}

static bool cl_high_syntax(uint8_t profile_idc)
{
    switch (profile_idc) {
    case 100: case 110: case 122: case 244: case 44: case 83: case 86:
    case 118: case 128: case 138: case 139: case 134: case 135:
        return true;
    default:
        return false;
    }
}

/*
 * Build one AU for the requested stream: [SPS PPS] (IDR only) | [SEI] I slice
 * (zero residual) or P slice (all skipped) | filler data up to au_target.
 */
static size_t cl_build_au(CxdImolaState *s, uint8_t *buf, size_t cap,
                          uint32_t pic_in_gop, bool is_idr, size_t au_target,
                          size_t *nonvcl_len_out)
{
    uint32_t wmb = (s->cl_w + 15u) / 16u, hmb = (s->cl_h + 15u) / 16u;
    uint32_t mbs = wmb * hmb;
    ImolaBs bs = { 0 };
    g_autofree uint8_t *rb = g_malloc(mbs + 4096u);
    size_t pos = 0;

    bs.rbsp = rb;
    bs.cap = mbs + 4096u;
    if (is_idr) {
        bs_init(&bs);
        bs_put_bits(&bs, s->cl_profile, 8);
        bs_put_bits(&bs, 0, 8);
        bs_put_bits(&bs, s->cl_level, 8);
        bs_put_ue(&bs, 0);
        if (cl_high_syntax(s->cl_profile)) {
            bs_put_ue(&bs, 1);        /* chroma_format_idc 4:2:0 (HLE output) */
            bs_put_ue(&bs, 0);
            bs_put_ue(&bs, 0);
            bs_put_bits(&bs, 0, 1);
            bs_put_bits(&bs, 0, 1);
        }
        bs_put_ue(&bs, 0);            /* log2_max_frame_num_minus4 */
        bs_put_ue(&bs, 2);            /* pic_order_cnt_type */
        bs_put_ue(&bs, 1);            /* max_num_ref_frames */
        bs_put_bits(&bs, 0, 1);
        bs_put_ue(&bs, wmb - 1u);
        bs_put_ue(&bs, hmb - 1u);
        bs_put_bits(&bs, 1, 1);       /* frame_mbs_only_flag */
        bs_put_bits(&bs, 1, 1);
        uint32_t cr = (wmb * 16u - s->cl_w) / 2u, cb = (hmb * 16u - s->cl_h) / 2u;
        bs_put_bits(&bs, (cr || cb) ? 1u : 0u, 1);
        if (cr || cb) {
            bs_put_ue(&bs, 0);
            bs_put_ue(&bs, cr);
            bs_put_ue(&bs, 0);
            bs_put_ue(&bs, cb);
        }
        bs_put_bits(&bs, 1, 1);       /* vui_parameters_present_flag */
        bs_put_bits(&bs, 0, 4);
        bs_put_bits(&bs, 1, 1);       /* timing_info_present_flag */
        bs_put_bits(&bs, s->cl_nuit, 32);
        bs_put_bits(&bs, s->cl_timescale, 32);
        bs_put_bits(&bs, 1, 1);
        bs_put_bits(&bs, 0, 4);
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x67, &bs);

        bs_init(&bs);
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, 0);
        bs_put_bits(&bs, 0, 1);       /* CAVLC */
        bs_put_bits(&bs, 0, 1);
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, 0);
        bs_put_bits(&bs, 0, 1);
        bs_put_bits(&bs, 0, 2);
        bs_put_se(&bs, 0);
        bs_put_se(&bs, 0);
        bs_put_se(&bs, 0);
        bs_put_bits(&bs, 1, 1);
        bs_put_bits(&bs, 0, 1);
        bs_put_bits(&bs, 0, 1);
        if (cl_high_syntax(s->cl_profile)) {
            bs_put_bits(&bs, 0, 1);
            bs_put_bits(&bs, 0, 1);
            bs_put_se(&bs, 0);
        }
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x68, &bs);
    } else {
        bs_init(&bs);
        bs_put_bits(&bs, 1u, 3);
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x09, &bs);
    }
    if (nonvcl_len_out) {
        *nonvcl_len_out = pos;
    }

    if (is_idr) {
        /* SEI user_data_unregistered: the parameters this HLE received */
        char txt[256];
        int n = snprintf(txt, sizeof(txt),
            "qemu-imola-hle codec-limits %ux%u ts=%u/%u M=%u N=%u Nd=%u "
            "profile=%u level=%u slices=%u target=%u peak=%u cpb=%u",
            s->cl_w, s->cl_h, s->cl_timescale, s->cl_nuit, s->cl_m, s->cl_n,
            s->cl_nd, s->cl_profile, s->cl_level, s->cl_slices, s->cl_target,
            s->cl_peak, s->cl_cpb);
        static const uint8_t uuid[16] = {
            0x51, 0x45, 0x4d, 0x55, 0x2d, 0x49, 0x4d, 0x4f,
            0x4c, 0x41, 0x2d, 0x48, 0x4c, 0x45, 0x00, 0x01,
        };
        uint32_t psize = 16u + (uint32_t)n;
        bs_init(&bs);
        bs_put_bits(&bs, 5, 8);       /* payloadType user_data_unregistered */
        while (psize >= 255u) {
            bs_put_bits(&bs, 255, 8);
            psize -= 255u;
        }
        bs_put_bits(&bs, psize, 8);
        for (int i = 0; i < 16; i++) {
            bs_put_bits(&bs, uuid[i], 8);
        }
        for (int i = 0; i < n; i++) {
            bs_put_bits(&bs, (uint8_t)txt[i], 8);
        }
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x06, &bs);

        bs_init(&bs);
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, 7);
        bs_put_ue(&bs, 0);
        bs_put_bits(&bs, 0, 4);
        bs_put_ue(&bs, s->cl_idr_count & 15u);
        bs_put_bits(&bs, 0, 1);
        bs_put_bits(&bs, 0, 1);
        bs_put_se(&bs, 0);
        bs_put_ue(&bs, 0);
        bs_put_se(&bs, 0);
        bs_put_se(&bs, 0);
        for (uint32_t mb = 0; mb < mbs; mb++) {
            bs_put_bits(&bs, 0x27, 8);
        }
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x65, &bs);
    } else {
        bs_init(&bs);
        bs_put_ue(&bs, 0);
        bs_put_ue(&bs, 5);
        bs_put_ue(&bs, 0);
        bs_put_bits(&bs, pic_in_gop & 15u, 4);
        bs_put_bits(&bs, 0, 1);
        bs_put_bits(&bs, 0, 1);
        bs_put_bits(&bs, 0, 1);
        bs_put_se(&bs, 0);
        bs_put_ue(&bs, 0);
        bs_put_se(&bs, 0);
        bs_put_se(&bs, 0);
        bs_put_ue(&bs, mbs);
        bs_rbsp_trailing(&bs);
        pos = bs_emit_nal(buf, cap, pos, 0x41, &bs);
    }

    /* filler_data_rbsp (nal_unit_type 12): 4-byte length + header + 0xFF.. + 0x80 */
    if (au_target > pos + 6u && au_target <= cap) {
        size_t k = au_target - pos - 6u;
        stl_be_p(buf + pos, (uint32_t)(k + 2u));
        buf[pos + 4] = 0x0C;
        memset(buf + pos + 5, 0xFF, k);
        buf[pos + 5 + k] = 0x80;
        pos += k + 6u;
    }
    return pos;
}

static void imola_handle_doorbell(CxdImolaState *s, unsigned core, uint32_t val)
{
    s->mbox_doorbell[core] = val;
    if ((val & 0x80000000u) == 0) {
        return;
    }

    uint32_t pkt_base = imola_to_pa(s->packet_ofs);
    uint8_t cmd[64] = {0};
    uint32_t cmd_slot_pa = 0;
    uint32_t res_slot_pa = 0;

    if (s->packet_ofs && imola_ram_ok(pkt_base, 0x100u)) {
        uint32_t hdr_pa = pkt_base + 0xC0u;
        uint8_t hdr[0x40];
        address_space_read(&address_space_memory, hdr_pa,
                           MEMTXATTRS_UNSPECIFIED, hdr, sizeof(hdr));
        cmd_slot_pa = imola_to_pa(ldl_le_p(hdr + 0x18 + core * 8));
        res_slot_pa = imola_to_pa(ldl_le_p(hdr + 0x1C + core * 8));
        if (imola_ram_ok(cmd_slot_pa, sizeof(cmd))) {
            address_space_read(&address_space_memory, cmd_slot_pa,
                               MEMTXATTRS_UNSPECIFIED, cmd, sizeof(cmd));
        }
    }

    uint8_t op = cmd[1];
    s->cmd_count++;
    qemu_log_mask(LOG_UNIMP,
                  "cxd90045.imola: cmd #%u core=%u op=0x%02x "
                  "pkt=[%02x %02x %02x %02x %02x %02x %02x %02x] "
                  "w0=0x%08x w1=0x%08x w2=0x%08x w3=0x%08x "
                  "w4=0x%08x w5=0x%08x w6=0x%08x w7=0x%08x "
                  "w8=0x%08x w9=0x%08x\n",
                  s->cmd_count, core, op,
                  cmd[0], cmd[1], cmd[2], cmd[3],
                  cmd[4], cmd[5], cmd[6], cmd[7],
                  ldl_le_p(cmd + 8), ldl_le_p(cmd + 12),
                  ldl_le_p(cmd + 16), ldl_le_p(cmd + 20),
                  ldl_le_p(cmd + 24), ldl_le_p(cmd + 28),
                  ldl_le_p(cmd + 32), ldl_le_p(cmd + 36),
                  ldl_le_p(cmd + 40), ldl_le_p(cmd + 44));

    if (op == 0x0Fu) {
        /* ImolaCreateCh: bits[23:16] = channel id (non-zero), low16 = 0 (OK) */
        uint8_t ch = s->next_ch_id;
        s->next_ch_id = (ch >= 15u) ? 1u : (ch + 1u);
        s->enc_es_bus_base = ldl_le_p(cmd + 40);     /* w8: ES buffer RAM1 PA */
        s->enc_es_size = ldl_le_p(cmd + 44);         /* w9: ES buffer size */
        s->enc_es_wp = 0;
        s->enc_frame_idx = 0;
        s->mbox_cmd_ack[core] = ((uint32_t)ch << 16);
        if (s->codec_limits) {
            uint32_t w0 = ldl_le_p(cmd + 8);
            char js[200];
            s->cl_max_w = w0 & 0xFFFFu;
            s->cl_max_h = w0 >> 16;
            snprintf(js, sizeof(js),
                     "{\"ev\":\"create_ch\",\"ch\":%u,\"max_w\":%u,\"max_h\":%u,"
                     "\"es_base\":%u,\"es_size\":%u}",
                     ch, s->cl_max_w, s->cl_max_h, s->enc_es_bus_base, s->enc_es_size);
            cl_report(s, js);
        }
    } else {
        /* low16 = 0 (OK), upper16 != 0 so polling loop exits */
        s->mbox_cmd_ack[core] = 0x00010000u;
    }

    if (op == 0x0Du) {
        uint8_t res[64] = {0};
        res[0] = (uint8_t)core;
        res[1] = op;
        res[2] = 0x0Eu; /* IMOLA_INIT_DONE */
        res[3] = cmd[3];
        imola_queue_res(s, core, res_slot_pa, res);
    } else if (op == 0x1Eu) {
        uint8_t res[64] = {0};
        s->enc_ch_id = cmd[4];
        s->enc_seq_id = cmd[5];
        s->enc_es_wp = 0;
        s->enc_frame_idx = 0;
        if (s->codec_limits) {
            if (s->cl_frames) {
                cl_report_stop(s, "restart");
            }
            s->cl_idr_count = 0;
            cl_decode_start(s, cmd);
        }
        res[0] = (uint8_t)core;
        res[1] = s->enc_ch_id;
        res[2] = 0x00u; /* IMOLA_ENC_START_DONE */
        res[8] = s->enc_seq_id;
        imola_queue_res(s, core, res_slot_pa, res);
    } else if (op == 0x1Fu) {
        uint8_t ch_id = cmd[4];
        uint8_t seq_id = cmd[5];
        uint16_t pic_id = lduw_le_p(cmd + 6);
        uint32_t aug_bus = ldl_le_p(cmd + 36);     /* w7: NonVCL */
        uint32_t aug_vcl_bus = ldl_le_p(cmd + 40); /* w8: VCL */
        bool is_final = (cmd[8] != 0u || cmd[9] != 0u);
        s->enc_seq_id = seq_id;
        bool cl = s->codec_limits && s->cl_valid;
        uint32_t gop = (cl && s->cl_n) ? s->cl_n : 30u;
        bool is_idr = (s->enc_frame_idx % gop) == 0u;
        size_t au_cap = 16384, au_target = 0;
        if (cl) {
            uint32_t mbs = cl_mb_per_frame(s);
            au_target = cl_au_bytes(s);
            au_cap = MAX((size_t)mbs + 8192u, au_target + 64u);
        }
        g_autofree uint8_t *au = g_malloc(au_cap);
        size_t nonvcl_len = 0;
        size_t au_len = cl ?
            cl_build_au(s, au, au_cap, s->enc_frame_idx % gop, is_idr,
                        au_target, &nonvcl_len) :
            imola_build_h264_au(au, 16384, s->enc_frame_idx, is_idr, &nonvcl_len);
        size_t vcl_len = (au_len > nonvcl_len) ? (au_len - nonvcl_len) : 0;
        uint64_t need = MAX(32768ULL, (uint64_t)((nonvcl_len + 63u) & ~63u) +
                                      ((vcl_len + 63u) & ~63u));

        if (s->enc_es_size < need ||
            (uint64_t)s->enc_es_wp + need > s->enc_es_size) {
            if (cl && s->enc_es_wp) {
                s->cl_wraps++;
            }
            s->enc_es_wp = 0;
        }
        /*
         * The AU goes into the ring only as a whole: NonVCL at the write
         * pointer, VCL at the next 64-byte boundary.  An AU whose footprint
         * does not fit the ring (or whose write fails) is not written, its
         * completion advertises 0 bytes for the part that was not written, the
         * write pointer stays, and the codec-limits report counts it as
         * au_dropped (an "au_dropped" event per picture) instead of adding it
         * to es_bytes.  Only bytes present in guest RAM are ever published.
         */
        uint32_t nonvcl_wp = s->enc_es_wp;
        uint32_t vcl_wp = nonvcl_wp + (uint32_t)((nonvcl_len + 63u) & ~63u);
        bool fits = (uint64_t)vcl_wp + vcl_len <= s->enc_es_size &&
                    imola_ram_ok(s->enc_es_bus_base, (uint64_t)vcl_wp + vcl_len);
        bool nonvcl_ok = fits && nonvcl_len > 0 &&
            address_space_write(&address_space_memory,
                                s->enc_es_bus_base + nonvcl_wp,
                                MEMTXATTRS_UNSPECIFIED, au, nonvcl_len) == MEMTX_OK;
        bool vcl_ok = fits && vcl_len > 0 &&
            address_space_write(&address_space_memory,
                                s->enc_es_bus_base + vcl_wp,
                                MEMTXATTRS_UNSPECIFIED, au + nonvcl_len,
                                vcl_len) == MEMTX_OK;
        bool au_written = (nonvcl_ok || !nonvcl_len) && (vcl_ok || !vcl_len);
        if (!nonvcl_ok) {
            nonvcl_len = 0;
        }
        if (!vcl_ok) {
            vcl_len = 0;
        }
        if (au_written) {
            s->enc_es_wp = vcl_wp + (uint32_t)((vcl_len + 63u) & ~63u);
        }
        size_t au_out = nonvcl_len + vcl_len;

        uint64_t pts90k = 90000ULL + (uint64_t)s->enc_frame_idx * 1501ULL;
        if (cl) {
            pts90k = 90000ULL + (uint64_t)s->enc_frame_idx * 180000ULL *
                                s->cl_nuit / s->cl_timescale;
            int64_t now = qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL);
            if (!s->cl_frames) {
                s->cl_t_first = now;
            }
            s->cl_t_last = now;
            s->cl_frames++;
            s->cl_idr += is_idr ? 1u : 0u;
            s->cl_idr_count += is_idr ? 1u : 0u;
            s->cl_es_bytes += au_out;
            s->cl_au_max = MAX(s->cl_au_max, (uint32_t)au_out);
            if (!au_written) {
                char js[160];
                s->cl_dropped++;
                snprintf(js, sizeof(js),
                         "{\"ev\":\"au_dropped\",\"picture\":%u,\"au_bytes\":%zu,"
                         "\"published_bytes\":%zu,\"es_size\":%u}",
                         s->enc_frame_idx, au_len, au_out, s->enc_es_size);
                cl_report(s, js);
            }
        }
        bool first_idr = (s->enc_frame_idx == 0u);
        uint16_t nonvcl_flags = 0x0080u |
                                (first_idr ? 0x0003u : (is_idr ? 0x0001u : 0x0000u));
        uint16_t vcl_flags = (is_idr ? 0x0001u : ((2u << 3) | 0x0004u)) |
                             (is_final ? 0x0040u : 0x0000u);
        uint8_t aug_nonvcl[64] = {0};
        stl_le_p(aug_nonvcl + 0x00, nonvcl_wp);
        stl_le_p(aug_nonvcl + 0x04, (uint32_t)nonvcl_len);
        stl_le_p(aug_nonvcl + 0x08, (uint32_t)(pts90k >> 32));
        stl_le_p(aug_nonvcl + 0x0c, (uint32_t)pts90k);
        stl_le_p(aug_nonvcl + 0x10, (uint32_t)(pts90k >> 32));
        stl_le_p(aug_nonvcl + 0x14, (uint32_t)pts90k);
        aug_nonvcl[0x28] = 0u;               /* sps_id = 0 */
        aug_nonvcl[0x29] = is_idr ? 1u : 0u; /* sps_count */
        aug_nonvcl[0x2c] = 0u;               /* pps_id = 0 */
        aug_nonvcl[0x2d] = is_idr ? 1u : 0u; /* pps_count */
        stw_le_p(aug_nonvcl + 0x30, nonvcl_flags);

        uint8_t aug_vcl[64] = {0};
        stl_le_p(aug_vcl + 0x00, vcl_wp);
        stl_le_p(aug_vcl + 0x04, (uint32_t)vcl_len);
        stl_le_p(aug_vcl + 0x08, (uint32_t)(pts90k >> 32));
        stl_le_p(aug_vcl + 0x0c, (uint32_t)pts90k);
        stl_le_p(aug_vcl + 0x10, (uint32_t)(pts90k >> 32));
        stl_le_p(aug_vcl + 0x14, (uint32_t)pts90k);
        aug_vcl[0x28] = is_idr ? 0u : 1u;
        stw_le_p(aug_vcl + 0x30, vcl_flags);

        uint32_t aug_pa = imola_to_pa(aug_bus);
        if (aug_bus && imola_ram_ok(aug_pa, 64)) {
            address_space_write(&address_space_memory, aug_pa,
                                MEMTXATTRS_UNSPECIFIED, aug_nonvcl,
                                sizeof(aug_nonvcl));
        }
        uint32_t aug_vcl_pa = imola_to_pa(aug_vcl_bus);
        if (aug_vcl_bus && imola_ram_ok(aug_vcl_pa, 64)) {
            address_space_write(&address_space_memory, aug_vcl_pa,
                                MEMTXATTRS_UNSPECIFIED, aug_vcl,
                                sizeof(aug_vcl));
        }

        uint8_t res_fmc[64] = {0};
        res_fmc[0] = (uint8_t)core;
        res_fmc[1] = ch_id;
        res_fmc[2] = 0x01u; /* IMOLA_FMCRX_DONE */
        res_fmc[8] = seq_id;
        stw_le_p(res_fmc + 10, pic_id);
        imola_queue_res(s, core, res_slot_pa, res_fmc);

        uint8_t res_bso[64] = {0};
        res_bso[0] = (uint8_t)core;
        res_bso[1] = ch_id;
        res_bso[2] = 0x02u; /* IMOLA_ENC_BSO_DONE */
        res_bso[8] = seq_id;
        stw_le_p(res_bso + 10, pic_id);
        stl_le_p(res_bso + 16, aug_bus);
        stl_le_p(res_bso + 20, aug_vcl_bus);
        stl_le_p(res_bso + 28, s->enc_frame_idx);
        imola_queue_res(s, core, res_slot_pa, res_bso);

        if (is_final && s->codec_limits) {
            cl_report_stop(s, "final_picture");
        }
        if (is_final) {
            uint8_t res_stop[64] = {0};
            res_stop[0] = (uint8_t)core;
            res_stop[1] = ch_id;
            res_stop[2] = 0x03u; /* IMOLA_ENC_STOP_DONE */
            res_stop[8] = seq_id;
            imola_queue_res(s, core, res_slot_pa, res_stop);
        }

        s->enc_frame_idx++;
    } else if (op == 0x21u) {
        uint8_t res[64] = {0};
        if (s->codec_limits) {
            cl_report_stop(s, "enc_stop_cmd");
        }
        res[0] = (uint8_t)core;
        res[1] = cmd[4];
        res[2] = 0x03u; /* IMOLA_ENC_STOP_DONE */
        res[8] = cmd[5];
        imola_queue_res(s, core, res_slot_pa, res);
    }
}

static uint64_t imola_host_read(void *opaque, hwaddr off, unsigned size)
{
    CxdImolaState *s = opaque;
    uint32_t v = 0;

    if (off == 0x0080) {
        v = s->vcd_rst;
    } else if (off == 0x0084) {
        v = s->vcd_cfg84;
    } else if (off == 0x0088) {
        v = s->vcd_cpu_ofs;
    } else if (off == 0x0090) {
        v = s->packet_ofs;
    } else if (off >= 0x4000 && off < 0x4010) {
        v = s->mbox_doorbell[(off - 0x4000) >> 2];
    } else if (off >= 0x4010 && off < 0x4020) {
        v = s->mbox_res_ack[(off - 0x4010) >> 2];
    } else if (off >= 0x4020 && off < 0x4030) {
        v = s->mbox_cmd_ack[(off - 0x4020) >> 2];
    } else if (off >= 0x4030 && off < 0x4040) {
        unsigned core = (off - 0x4030) >> 2;
        v = s->mbox_vcd2host[core];
        if (s->irq_status & (0x10u << core)) {
            s->irq_status &= ~(0x10u << core);
            imola_update_irq(s);
        }
    } else if (off == 0x4104) {
        v = s->reg4104;
    } else if (off == 0x4200) {
        v = s->irq_status & s->irq_mask;
    } else if (off == 0x4204) {
        v = s->irq_mask;
    } else if (off == 0x4208) {
        v = s->irq_status;
    } else if (off == 0x5000) {
        v = s->boot_param[0];
    } else if (off == 0x5004) {
        v = s->boot_param[1];
    } else {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.imola: unmodelled rd +0x%04" HWADDR_PRIx " (%u)\n",
                      off, size);
    }
    return v;
}

static void imola_host_write(void *opaque, hwaddr off, uint64_t val, unsigned size)
{
    CxdImolaState *s = opaque;
    uint32_t v = (uint32_t)val;

    if (off == 0x0080) {
        s->vcd_rst = v;
        if (v == 0) {
            timer_mod(s->boot_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 500 * SCALE_US);
        } else {
            timer_del(s->boot_timer);
            timer_del(s->res_timer);
            memset(s->mbox_doorbell, 0, sizeof(s->mbox_doorbell));
            memset(s->mbox_res_ack, 0, sizeof(s->mbox_res_ack));
            memset(s->mbox_cmd_ack, 0, sizeof(s->mbox_cmd_ack));
            memset(s->mbox_vcd2host, 0, sizeof(s->mbox_vcd2host));
            s->irq_status = 0;
            memset(s->res_write_idx, 0, sizeof(s->res_write_idx));
            memset(s->res_q_head, 0, sizeof(s->res_q_head));
            memset(s->res_q_tail, 0, sizeof(s->res_q_tail));
            memset(s->res_q_count, 0, sizeof(s->res_q_count));
            memset(s->res_inflight, 0, sizeof(s->res_inflight));
            imola_update_irq(s);
        }
    } else if (off == 0x0084) {
        s->vcd_cfg84 = v;
    } else if (off == 0x0088) {
        s->vcd_cpu_ofs = v;
    } else if (off == 0x0090) {
        s->packet_ofs = v;
    } else if (off >= 0x4000 && off < 0x4010) {
        imola_handle_doorbell(s, (off - 0x4000) >> 2, v);
    } else if (off >= 0x4010 && off < 0x4020) {
        unsigned core = (off - 0x4010) >> 2;
        s->mbox_res_ack[core] = v;
        s->res_inflight[core] = false;
        if (s->res_q_count[core] > 0) {
            timer_mod(s->res_timer,
                      qemu_clock_get_ns(QEMU_CLOCK_VIRTUAL) + 100 * SCALE_US);
        }
    } else if (off >= 0x4020 && off < 0x4030) {
        s->mbox_cmd_ack[(off - 0x4020) >> 2] = v;
    } else if (off >= 0x4030 && off < 0x4040) {
        unsigned core = (off - 0x4030) >> 2;
        s->mbox_vcd2host[core] = v;
        if (v == 0) {
            s->irq_status &= ~(0x10u << core);
            imola_update_irq(s);
        }
    } else if (off == 0x4104) {
        s->reg4104 = v;
    } else if (off == 0x4204) {
        s->irq_mask = v;
        imola_update_irq(s);
    } else if (off == 0x5000) {
        s->boot_param[0] = v;
    } else if (off == 0x5004) {
        s->boot_param[1] = v;
    } else {
        qemu_log_mask(LOG_UNIMP,
                      "cxd90045.imola: unmodelled wr +0x%04" HWADDR_PRIx " (%u) = 0x%08x\n",
                      off, size, v);
    }
    (void)size;
}

static const MemoryRegionOps imola_host_ops = {
    .read = imola_host_read,
    .write = imola_host_write,
    .endianness = DEVICE_LITTLE_ENDIAN,
    .valid.min_access_size = 1,
    .valid.max_access_size = 4,
    .impl.min_access_size = 4,
    .impl.max_access_size = 4,
};

static void cxd90045_imola_reset(DeviceState *dev)
{
    CxdImolaState *s = CXD90045_IMOLA(dev);

    timer_del(s->boot_timer);
    timer_del(s->res_timer);
    qemu_set_irq(s->irq, 0);
    s->vcd_rst = 1;
    s->vcd_cpu_ofs = 0;
    s->vcd_cfg84 = 0;
    s->packet_ofs = 0;
    s->boot_param[0] = 0;
    s->boot_param[1] = 0;
    memset(s->mbox_doorbell, 0, sizeof(s->mbox_doorbell));
    memset(s->mbox_res_ack, 0, sizeof(s->mbox_res_ack));
    memset(s->mbox_cmd_ack, 0, sizeof(s->mbox_cmd_ack));
    memset(s->mbox_vcd2host, 0, sizeof(s->mbox_vcd2host));
    s->irq_status = 0;
    s->irq_mask = 0;
    s->reg4104 = 0;
    s->next_ch_id = 1;
    s->cmd_count = 0;
    s->enc_es_bus_base = 0;
    s->enc_es_size = 0;
    s->enc_es_wp = 0;
    s->enc_frame_idx = 0;
    s->enc_ch_id = 0;
    s->enc_seq_id = 0;
    memset(s->res_write_idx, 0, sizeof(s->res_write_idx));
    memset(s->res_q, 0, sizeof(s->res_q));
    memset(s->res_q_head, 0, sizeof(s->res_q_head));
    memset(s->res_q_tail, 0, sizeof(s->res_q_tail));
    memset(s->res_q_count, 0, sizeof(s->res_q_count));
    memset(s->res_inflight, 0, sizeof(s->res_inflight));
    s->cl_max_w = s->cl_max_h = 0;
    s->cl_valid = false;
    s->cl_frames = 0;
    s->cl_idr = 0;
    s->cl_idr_count = 0;
    s->cl_es_bytes = 0;
}

static void cxd90045_imola_realize(DeviceState *dev, Error **errp)
{
    CxdImolaState *s = CXD90045_IMOLA(dev);

    if (s->report_path && *s->report_path) {
        if (!s->codec_limits) {
            error_setg(errp, "cxd90045-imola: codec-report needs codec-limits=on");
            return;
        }
        s->report = fopen(s->report_path, "a");
        if (!s->report) {
            error_setg_errno(errp, errno, "cxd90045-imola: cannot open codec-report %s",
                             s->report_path);
            return;
        }
    }

    sysbus_init_irq(SYS_BUS_DEVICE(dev), &s->irq);
    memory_region_init_io(&s->host_iomem, OBJECT(dev), &imola_host_ops, s,
                          "cxd90045.imola-host", IMOLA_HOST_SIZE);
    sysbus_init_mmio(SYS_BUS_DEVICE(dev), &s->host_iomem);
    s->boot_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, imola_boot_tick, s);
    s->res_timer = timer_new_ns(QEMU_CLOCK_VIRTUAL, imola_res_tick, s);
    (void)errp;
}

static void cxd90045_imola_unrealize(DeviceState *dev)
{
    CxdImolaState *s = CXD90045_IMOLA(dev);

    timer_free(s->boot_timer);
    timer_free(s->res_timer);
    if (s->report) {
        cl_report_stop(s, "unrealize");
        fclose(s->report);
        s->report = NULL;
    }
}

static const VMStateDescription vmstate_imola_res_item = {
    .name = "cxd90045-imola-res-item",
    .version_id = 1,
    .minimum_version_id = 1,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT8_ARRAY(pkt, ImolaResItem, 64),
        VMSTATE_UINT32(ring_pa, ImolaResItem),
        VMSTATE_END_OF_LIST()
    }
};

static int cxd90045_imola_post_load(void *opaque, int version_id)
{
    CxdImolaState *s = opaque;

    (void)version_id;
    for (unsigned core = 0; core < IMOLA_CORES; core++) {
        if (s->res_q_head[core] >= IMOLA_RES_QSIZE ||
            s->res_q_tail[core] >= IMOLA_RES_QSIZE ||
            s->res_q_count[core] > IMOLA_RES_QSIZE) {
            return -EINVAL;
        }
    }
    return 0;
}

static bool cxd90045_imola_cl_needed(void *opaque)
{
    CxdImolaState *s = opaque;
    return s->codec_limits;
}

static const VMStateDescription vmstate_cxd90045_imola_cl = {
    .name = "cxd90045-imola/codec-limits",
    .version_id = 1,
    .minimum_version_id = 1,
    .needed = cxd90045_imola_cl_needed,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(cl_max_w, CxdImolaState),
        VMSTATE_UINT32(cl_max_h, CxdImolaState),
        VMSTATE_UINT32(cl_w, CxdImolaState),
        VMSTATE_UINT32(cl_h, CxdImolaState),
        VMSTATE_UINT32(cl_nuit, CxdImolaState),
        VMSTATE_UINT32(cl_timescale, CxdImolaState),
        VMSTATE_UINT32(cl_target, CxdImolaState),
        VMSTATE_UINT32(cl_peak, CxdImolaState),
        VMSTATE_UINT32(cl_cpb, CxdImolaState),
        VMSTATE_UINT16(cl_n, CxdImolaState),
        VMSTATE_UINT16(cl_nd, CxdImolaState),
        VMSTATE_UINT8(cl_m, CxdImolaState),
        VMSTATE_UINT8(cl_slices, CxdImolaState),
        VMSTATE_UINT8(cl_entropy, CxdImolaState),
        VMSTATE_UINT8(cl_profile, CxdImolaState),
        VMSTATE_UINT8(cl_level, CxdImolaState),
        VMSTATE_UINT8(cl_chroma, CxdImolaState),
        VMSTATE_UINT8(cl_depth, CxdImolaState),
        VMSTATE_BOOL(cl_valid, CxdImolaState),
        VMSTATE_UINT32(cl_frames, CxdImolaState),
        VMSTATE_UINT32(cl_idr, CxdImolaState),
        VMSTATE_UINT32(cl_wraps, CxdImolaState),
        VMSTATE_UINT32(cl_au_max, CxdImolaState),
        VMSTATE_UINT64(cl_es_bytes, CxdImolaState),
        VMSTATE_INT64(cl_t_first, CxdImolaState),
        VMSTATE_INT64(cl_t_last, CxdImolaState),
        VMSTATE_UINT32(cl_idr_count, CxdImolaState),
        VMSTATE_END_OF_LIST()
    }
};

static const VMStateDescription vmstate_cxd90045_imola = {
    .name = "cxd90045-imola",
    .version_id = 1,
    .minimum_version_id = 1,
    .post_load = cxd90045_imola_post_load,
    .fields = (const VMStateField[]) {
        VMSTATE_UINT32(vcd_rst, CxdImolaState),
        VMSTATE_UINT32(vcd_cpu_ofs, CxdImolaState),
        VMSTATE_UINT32(vcd_cfg84, CxdImolaState),
        VMSTATE_UINT32(packet_ofs, CxdImolaState),
        VMSTATE_UINT32_ARRAY(boot_param, CxdImolaState, 2),
        VMSTATE_UINT32_ARRAY(mbox_doorbell, CxdImolaState, IMOLA_CORES),
        VMSTATE_UINT32_ARRAY(mbox_res_ack, CxdImolaState, IMOLA_CORES),
        VMSTATE_UINT32_ARRAY(mbox_cmd_ack, CxdImolaState, IMOLA_CORES),
        VMSTATE_UINT32_ARRAY(mbox_vcd2host, CxdImolaState, IMOLA_CORES),
        VMSTATE_UINT32(irq_status, CxdImolaState),
        VMSTATE_UINT32(irq_mask, CxdImolaState),
        VMSTATE_UINT32(reg4104, CxdImolaState),
        VMSTATE_UINT8(next_ch_id, CxdImolaState),
        VMSTATE_UINT32(cmd_count, CxdImolaState),
        VMSTATE_UINT32(enc_es_bus_base, CxdImolaState),
        VMSTATE_UINT32(enc_es_size, CxdImolaState),
        VMSTATE_UINT32(enc_es_wp, CxdImolaState),
        VMSTATE_UINT32(enc_frame_idx, CxdImolaState),
        VMSTATE_UINT8(enc_ch_id, CxdImolaState),
        VMSTATE_UINT8(enc_seq_id, CxdImolaState),
        VMSTATE_UINT32_ARRAY(res_write_idx, CxdImolaState, IMOLA_CORES),
        VMSTATE_STRUCT_ARRAY(res_q, CxdImolaState,
                             IMOLA_CORES * IMOLA_RES_QSIZE, 1,
                             vmstate_imola_res_item, ImolaResItem),
        VMSTATE_UINT8_ARRAY(res_q_head, CxdImolaState, IMOLA_CORES),
        VMSTATE_UINT8_ARRAY(res_q_tail, CxdImolaState, IMOLA_CORES),
        VMSTATE_UINT8_ARRAY(res_q_count, CxdImolaState, IMOLA_CORES),
        VMSTATE_BOOL_ARRAY(res_inflight, CxdImolaState, IMOLA_CORES),
        VMSTATE_TIMER_PTR(boot_timer, CxdImolaState),
        VMSTATE_TIMER_PTR(res_timer, CxdImolaState),
        VMSTATE_END_OF_LIST()
    },
    .subsections = (const VMStateDescription * const []) {
        &vmstate_cxd90045_imola_cl,
        NULL
    }
};

static const Property cxd90045_imola_properties[] = {
    DEFINE_PROP_BOOL("codec-limits", CxdImolaState, codec_limits, false),
    DEFINE_PROP_STRING("codec-report", CxdImolaState, report_path),
    /* class B, report only: SD UHS Speed Class 3 / V30 minimum write (SD spec) */
    DEFINE_PROP_UINT64("ref-card-write-bps", CxdImolaState, ref_card_write_bps,
                       CL_REF_CARD_BPS_DEFAULT),
    /* class B, report only: H.264 Annex A Table A-1 Level 5.1 MaxMBPS */
    DEFINE_PROP_UINT32("ref-encoder-mbps", CxdImolaState, ref_encoder_mbps,
                       CL_REF_ENCODER_MBPS_DEFAULT),
    /* class C, report only: stock 1920x1080 119.88p row (8160 MB x 119.88) */
    DEFINE_PROP_UINT32("ref-stock-mbps", CxdImolaState, ref_stock_mbps,
                       CL_REF_STOCK_MBPS_DEFAULT),
};

static void cxd90045_imola_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = cxd90045_imola_realize;
    dc->unrealize = cxd90045_imola_unrealize;
    dc->vmsd = &vmstate_cxd90045_imola;
    device_class_set_props(dc, cxd90045_imola_properties);
    device_class_set_legacy_reset(dc, cxd90045_imola_reset);
    (void)data;
}

static const TypeInfo cxd90045_imola_info = {
    .name = TYPE_CXD90045_IMOLA,
    .parent = TYPE_SYS_BUS_DEVICE,
    .instance_size = sizeof(CxdImolaState),
    .class_init = cxd90045_imola_class_init,
};

static void cxd90045_imola_register_types(void)
{
    type_register_static(&cxd90045_imola_info);
}

type_init(cxd90045_imola_register_types)
