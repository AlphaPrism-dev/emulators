/*
 * Sony CXD90045 IMOLA H.264/HEVC Video Codec Subsystem (HLE)
 *
 * Opt-in model (enabled only when movie-codec-hle=on) for:
 *   - 0xF4000000..0xF4006FFF: IMOLA Host<->VCD mailbox, reset, and IRQ
 *     controller (GIC SPI 26 = INTID 58, av-cam IRQ table 0x645045d8).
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
};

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
    uint8_t rbsp[12288];
    size_t byte_pos;
    uint32_t cur;
    int bits_in_cur;
} ImolaBs;

static void bs_init(ImolaBs *bs)
{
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
            if (bs->byte_pos < sizeof(bs->rbsp)) {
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
    ImolaBs bs;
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
        bool is_idr = (s->enc_frame_idx % 30u) == 0u;
        g_autofree uint8_t *au = g_malloc(16384);
        size_t nonvcl_len = 0;
        size_t au_len = imola_build_h264_au(au, 16384, s->enc_frame_idx,
                                            is_idr, &nonvcl_len);
        size_t vcl_len = (au_len > nonvcl_len) ? (au_len - nonvcl_len) : 0;

        if (s->enc_es_size < 32768u ||
            (uint64_t)s->enc_es_wp + 32768ULL > s->enc_es_size) {
            s->enc_es_wp = 0;
        }
        uint32_t nonvcl_wp = s->enc_es_wp;
        if (nonvcl_len > 0 &&
            (uint64_t)nonvcl_wp + nonvcl_len <= s->enc_es_size &&
            imola_ram_ok(s->enc_es_bus_base, (uint64_t)nonvcl_wp + nonvcl_len)) {
            address_space_write(&address_space_memory,
                                s->enc_es_bus_base + nonvcl_wp,
                                MEMTXATTRS_UNSPECIFIED, au, nonvcl_len);
        }
        s->enc_es_wp += (uint32_t)((nonvcl_len + 63u) & ~63u);

        uint32_t vcl_wp = s->enc_es_wp;
        if (vcl_len > 0 &&
            (uint64_t)vcl_wp + vcl_len <= s->enc_es_size &&
            imola_ram_ok(s->enc_es_bus_base, (uint64_t)vcl_wp + vcl_len)) {
            address_space_write(&address_space_memory,
                                s->enc_es_bus_base + vcl_wp,
                                MEMTXATTRS_UNSPECIFIED, au + nonvcl_len,
                                vcl_len);
        }
        s->enc_es_wp += (uint32_t)((vcl_len + 63u) & ~63u);

        uint64_t pts90k = 90000ULL + (uint64_t)s->enc_frame_idx * 1501ULL;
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
}

static void cxd90045_imola_realize(DeviceState *dev, Error **errp)
{
    CxdImolaState *s = CXD90045_IMOLA(dev);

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
    }
};

static void cxd90045_imola_class_init(ObjectClass *oc, const void *data)
{
    DeviceClass *dc = DEVICE_CLASS(oc);

    dc->realize = cxd90045_imola_realize;
    dc->unrealize = cxd90045_imola_unrealize;
    dc->vmsd = &vmstate_cxd90045_imola;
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
