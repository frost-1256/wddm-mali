/*
 * vdpu381_h264.c - DXVA H.264 picture -> RK3588 VDPU381 register file
 *
 * A port of mainline's rkvdec-vdpu381-h264.c (config_registers(),
 * assemble_hw_pps()) from V4L2 controls to DXVA_PicParams_H264. Where the
 * two differ in what they carry:
 *
 * - pic_height_in_map_units: DXVA has FrameHeightInMbs, which is the map
 *   unit height times (2 - frame_mbs_only_flag).
 * - mb_adaptive_frame_field_flag: DXVA has MbaffFrameFlag, the same for
 *   the frame pictures this library accepts.
 * - qpprime_y_zero_transform_bypass_flag is not in DXVA: 0 (MPP writes 0
 *   too). seq_parameter_set_id, profile_idc and constraint_set3_flag come
 *   from V383_H264Extra or its defaults, as for the VDPU383.
 * - cur_pic_is_idr: DXVA has no IDR flag; the first NAL unit's type is read.
 * - The scaling lists: DXVA's are in zig-zag order, V4L2's (which mainline
 *   copies as they are) in raster order; the 8x8 lists DXVA lacks (4:4:4
 *   chroma) are 0.
 *
 * The SPS/PPS record is mainline's packed struct rkvdec_sps_pps (48 bytes,
 * fields in declaration order, least significant bit first), written with
 * a bit writer so that the layout does not depend on the compiler's
 * bit-field rules. The decoder finds it at pps_id * 48 in a 256-entry
 * table; it is written there and at entry 0.
 *
 * Only frame pictures, 4:2:0, 8 bit, raster NV12 output, as for the VDPU383.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "vdpu381_h264.h"

#define ALIGN_UP(x, a)  (((x) + (a) - 1) & ~((a) - 1))
#define DIV_UP(x, d)    (((x) + (d) - 1) / (d))

static void v_zero(void *p, unsigned int n)
{
    unsigned char *b = (unsigned char *)p;
    while (n--)
        *b++ = 0;
}

static void v_copy(void *d, const void *s, unsigned int n)
{
    unsigned char *db = (unsigned char *)d;
    const unsigned char *sb = (const unsigned char *)s;
    while (n--)
        *db++ = *sb++;
}

/* LSB-first bit writer (GCC's packed bit-field order, rkvdec_set_bw_field()). */
typedef struct BitPut {
    unsigned char *buf;
    unsigned int   size;
    unsigned int   pos;
} BitPut;

static void bp_put(BitPut *bp, unsigned int value, unsigned int bits)
{
    unsigned int i;

    for (i = 0; i < bits; i++, bp->pos++) {
        if ((bp->pos >> 3) >= bp->size)
            return;
        if ((value >> i) & 1)
            bp->buf[bp->pos >> 3] = (unsigned char)(bp->buf[bp->pos >> 3] | (1u << (bp->pos & 7)));
    }
}

static void reg_set(V383_RegFile *rf, unsigned int r, unsigned int v)
{
    rf->regs[r] = v;
    rf->write_mask[r / 32] |= 1u << (r % 32);
}

static void mask_range(V383_RegFile *rf, unsigned int first, unsigned int last)
{
    unsigned int r;

    for (r = first; r <= last; r++)
        rf->write_mask[r / 32] |= 1u << (r % 32);
}

/* ------------------------------------------------------------- sizes */

/* mainline vdpu381_rcb_sizes[]: { multiplier, axis } */
#define RCB_COUNT 10
static const unsigned char rcb_mul[RCB_COUNT] = { 6, 1, 1, 3, 6, 3, 22, 6, 11, 67 };
static const unsigned char rcb_by_height[RCB_COUNT] = { 0, 0, 1, 0, 0, 1, 0, 0, 0, 1 };

static unsigned int rcb_one(unsigned int i, unsigned int width, unsigned int height)
{
    return ALIGN_UP(rcb_mul[i] * (rcb_by_height[i] ? height : width), 4096u);
}

unsigned int v381_h264_rcb_size(unsigned int width, unsigned int height)
{
    unsigned int i, total = 0;

    width = ALIGN_UP(width, 16u);
    height = ALIGN_UP(height, 16u);
    for (i = 0; i < RCB_COUNT; i++)
        total += rcb_one(i, width, height);
    return total;
}

unsigned int v381_h264_colmv_size(unsigned int width, unsigned int height)
{
    return 128u * DIV_UP(width, 16u) * DIV_UP(height, 16u);
}

int v381_h264_stream_is_idr(const unsigned char *s, unsigned int len)
{
    unsigned int i;

    for (i = 0; i + 3 < len; i++)
        if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1)
            return (s[i + 3] & 0x1F) == 5;
    return 0;
}

/* ------------------------------------------------------ buffer contents */

/* mainline assemble_hw_pps(): struct rkvdec_sps then struct rkvdec_pps. */
static void build_spspps(const V383_DXVA_PicParams_H264 *pp, unsigned int pps_id, unsigned int sps_id,
                         unsigned int profile_idc, unsigned int cs3, unsigned int scaling,
                         unsigned int scaling_dma, unsigned char out[V381_H264_SPSPPS_BYTES])
{
    BitPut bp;
    unsigned int frame_mbs_only = V383_PP_GET(pp, V383_PP_FRAME_MBS_ONLY, 1);
    unsigned int map_units = (pp->wFrameHeightInMbsMinus1 + 1u) / (2u - frame_mbs_only);
    unsigned int lt = 0, i;

    v_zero(out, V381_H264_SPSPPS_BYTES);
    bp.buf = out;
    bp.size = V381_H264_SPSPPS_BYTES;
    bp.pos = 0;

    /* struct rkvdec_sps: 80 bits, then reserved[11] (to 32 bytes) */
    bp_put(&bp, sps_id, 4);
    bp_put(&bp, profile_idc, 8);
    bp_put(&bp, cs3, 1);
    bp_put(&bp, V383_PP_GET(pp, V383_PP_CHROMA_FORMAT_IDC, 2), 2);
    bp_put(&bp, pp->bit_depth_luma_minus8, 3);
    bp_put(&bp, pp->bit_depth_chroma_minus8, 3);
    bp_put(&bp, 0, 1);                          /* qpprime_y_zero_transform_bypass_flag */
    bp_put(&bp, pp->log2_max_frame_num_minus4, 4);
    bp_put(&bp, pp->num_ref_frames, 5);
    bp_put(&bp, pp->pic_order_cnt_type, 2);
    bp_put(&bp, pp->log2_max_pic_order_cnt_lsb_minus4, 4);
    bp_put(&bp, pp->delta_pic_order_always_zero_flag, 1);
    bp_put(&bp, pp->wFrameWidthInMbsMinus1 + 1u, 12);
    bp_put(&bp, map_units, 12);
    bp_put(&bp, frame_mbs_only, 1);
    bp_put(&bp, V383_PP_GET(pp, V383_PP_MBAFF_FRAME_FLAG, 1), 1);
    bp_put(&bp, pp->direct_8x8_inference_flag, 1);
    bp_put(&bp, 1, 1);                          /* mvc_extension_enable: mainline sets 1 */
    bp_put(&bp, 1, 2);                          /* num_views: mainline sets 1 */

    /* struct rkvdec_pps at byte 32 */
    bp.pos = 32 * 8;
    bp_put(&bp, pps_id, 8);
    bp_put(&bp, sps_id, 5);
    bp_put(&bp, pp->entropy_coding_mode_flag, 1);
    bp_put(&bp, pp->pic_order_present_flag, 1);
    bp_put(&bp, pp->num_ref_idx_l0_active_minus1, 5);
    bp_put(&bp, pp->num_ref_idx_l1_active_minus1, 5);
    bp_put(&bp, V383_PP_GET(pp, V383_PP_WEIGHTED_PRED, 1), 1);
    bp_put(&bp, V383_PP_GET(pp, V383_PP_WEIGHTED_BIPRED_IDC, 2), 2);
    bp_put(&bp, (unsigned int)(int)pp->pic_init_qp_minus26, 7);
    bp_put(&bp, (unsigned int)(int)pp->pic_init_qs_minus26, 6);
    bp_put(&bp, (unsigned int)(int)pp->chroma_qp_index_offset, 5);
    bp_put(&bp, pp->deblocking_filter_control_present_flag, 1);
    bp_put(&bp, V383_PP_GET(pp, V383_PP_CONSTRAINED_INTRA_PRED, 1), 1);
    bp_put(&bp, pp->redundant_pic_cnt_present_flag, 1);
    bp_put(&bp, V383_PP_GET(pp, V383_PP_TRANSFORM_8X8, 1), 1);
    bp_put(&bp, (unsigned int)(int)pp->second_chroma_qp_index_offset, 5);
    bp_put(&bp, scaling, 1);
    bp_put(&bp, scaling_dma, 32);               /* "to be on the safe side": always the list's address */
    for (i = 0; i < 16; i++)
        if (!V383_PIC_UNUSED(pp->RefFrameList[i]) && V383_PIC_FLAG(pp->RefFrameList[i]))
            lt |= 1u << i;
    bp_put(&bp, lt, 16);
}

static const unsigned char zz4[16] = { 0, 1, 4, 8, 5, 2, 3, 6, 9, 12, 13, 10, 7, 11, 14, 15 };
static const unsigned char zz8[64] = {
     0,  1,  8, 16,  9,  2,  3, 10, 17, 24, 32, 25, 18, 11,  4,  5,
    12, 19, 26, 33, 40, 48, 41, 34, 27, 20, 13,  6,  7, 14, 21, 28,
    35, 42, 49, 56, 57, 50, 43, 36, 29, 22, 15, 23, 30, 37, 44, 51,
    58, 59, 52, 45, 38, 31, 39, 46, 53, 60, 61, 54, 47, 55, 62, 63
};

/* struct rkvdec_h264_scaling_list: 4x4[6][16], 8x8[6][64], raster order. */
static void build_scanlist(const V383_DXVA_Qmatrix_H264 *qm, unsigned char *out)
{
    unsigned int i, j;

    v_zero(out, 6 * 16 + 6 * 64 + 128);
    for (i = 0; i < 6; i++)
        for (j = 0; j < 16; j++)
            out[i * 16 + zz4[j]] = qm->bScalingLists4x4[i][j];
    for (i = 0; i < 2; i++)
        for (j = 0; j < 64; j++)
            out[6 * 16 + i * 64 + zz8[j]] = qm->bScalingLists8x8[i][j];
}

/* ------------------------------------------------------------- build */

int v381_h264_build(const V383_H264Input *in, V383_RegFile *rf)
{
    const V383_DXVA_PicParams_H264 *pp = in->pp;
    V383_H264RefLists lists;
    unsigned char spspps[V381_H264_SPSPPS_BYTES];
    unsigned int width, height, pixels, i, off, cur, timeout;
    unsigned int pps_id, sps_id, profile_idc, cs3, scaling;
    const V383_Surface *s;

    if (!pp || !in->aux_cpu || !in->surfaces || !rf)
        return V383_E_INVALID;
    if (V383_PP_GET(pp, V383_PP_FIELD_PIC_FLAG, 1))
        return V383_E_UNSUPPORTED;
    if (V383_PP_GET(pp, V383_PP_CHROMA_FORMAT_IDC, 2) != 1 ||
        pp->bit_depth_luma_minus8 || pp->bit_depth_chroma_minus8)
        return V383_E_UNSUPPORTED;
    if (pp->num_slice_groups_minus1)
        return V383_E_UNSUPPORTED;
    cur = V383_PIC_INDEX(pp->CurrPic);
    if (cur >= in->num_surfaces)
        return V383_E_INVALID;
    for (i = 0; i < 16; i++)
        if (!V383_PIC_UNUSED(pp->RefFrameList[i]) &&
            V383_PIC_INDEX(pp->RefFrameList[i]) >= in->num_surfaces)
            return V383_E_INVALID;
    if ((in->hor_stride & 15) || (in->ver_stride & 15))
        return V383_E_INVALID;

    width  = 16 * (pp->wFrameWidthInMbsMinus1 + 1u);
    height = 16 * (pp->wFrameHeightInMbsMinus1 + 1u);

    pps_id = in->pps_id;
    if (pps_id == V383_PPS_ID_FROM_STREAM) {
        int id = in->stream_cpu ? v383_h264_parse_pps_id(in->stream_cpu, in->stream_len) : -1;
        if (id < 0)
            return V383_E_STREAM;
        pps_id = (unsigned int)id;
    }
    if (pps_id > 255)
        return V383_E_INVALID;

    scaling = (in->qm && in->scaling_matrix_present) ? 1 : 0;
    if (in->extra && in->extra->valid) {
        profile_idc = in->extra->profile_idc;
        sps_id = in->extra->seq_parameter_set_id;
        cs3 = in->extra->constraint_set3_flag;
    } else {
        profile_idc = v383_h264_default_profile(pp, scaling);
        sps_id = 0;
        cs3 = 0;
    }

    /* ---- auxiliary buffer */
    v383_h264_build_reflists(pp, &lists);
    v_copy(in->aux_cpu + V381_H264_AUX_CABAC_OFF, v383_h264_cabac_table, sizeof(v383_h264_cabac_table));
    v383_h264_pack_rps(pp, &lists, in->aux_cpu + V381_H264_AUX_RPS_OFF, 128);
    if (scaling)
        build_scanlist(in->qm, in->aux_cpu + V381_H264_AUX_SCALING_OFF);
    build_spspps(pp, pps_id, sps_id, profile_idc, cs3, scaling, in->aux_dma + V381_H264_AUX_SCALING_OFF,
                 spspps);
    v_copy(in->aux_cpu + V381_H264_AUX_PPS_OFF, spspps, V381_H264_SPSPPS_BYTES);
    if (pps_id)
        v_copy(in->aux_cpu + V381_H264_AUX_PPS_OFF + pps_id * V381_H264_SPSPPS_BYTES, spspps,
               V381_H264_SPSPPS_BYTES);

    /* ---- registers (mainline config_registers()) */
    v_zero(rf, sizeof(*rf));

    reg_set(rf, 9, 1);                                  /* dec_mode: VDPU381_MODE_H264 */
    reg_set(rf, 11, (1u << 1) | (1u << 5) | (1u << 6) | (1u << 24));
                                                        /* dec_clkgate_e, dec_timeout_e, buf_empty_en, pix_range_det_e */
    reg_set(rf, 12, 1u << 8);                           /* scanlist_addr_valid_en */
    reg_set(rf, 13, in->stream_cpu && v381_h264_stream_is_idr(in->stream_cpu, in->stream_len) ?
                    (1u << 24) : 0);                    /* cur_pic_is_idr */
    reg_set(rf, 16, in->stream_len);
    reg_set(rf, 17, 0x3FFF);                            /* MAX_SLICE_NUMBER */
    reg_set(rf, 18, in->hor_stride / 16);
    reg_set(rf, 19, in->hor_stride / 16);
    reg_set(rf, 20, (in->hor_stride * in->ver_stride) / 16);
    reg_set(rf, 26, 0xFEF);                             /* every block gating but busifd */

    pixels = width * height;
    if (pixels < 1920u * 1088u)
        timeout = 0xEFFFFF;                             /* RKVDEC_TIMEOUT_1080p */
    else if (pixels < 4096u * 2304u)
        timeout = 0x2CFFFFF;
    else if (pixels < 7680u * 4320u)
        timeout = 0x4FFFFFF;
    else
        timeout = 0xFFFFFFFF;
    reg_set(rf, 32, timeout);
    rf->core_timeout = timeout;

    reg_set(rf, 65, (unsigned int)pp->CurrFieldOrderCnt[0]);
    reg_set(rf, 66, (unsigned int)pp->CurrFieldOrderCnt[1]);

    s = &in->surfaces[cur];
    for (i = 0; i < 16; i++) {
        unsigned int used = !V383_PIC_UNUSED(pp->RefFrameList[i]);
        const V383_Surface *r = used ? &in->surfaces[V383_PIC_INDEX(pp->RefFrameList[i])] : s;
        unsigned int info;

        /* an unused entry is the current picture (mainline) */
        reg_set(rf, 164 + i, r->dma);
        reg_set(rf, 181 + i, r->colmv_dma);

        /* ref_info: ref_field 0 (frames), top used, bottom used, colmv use */
        info = (((pp->UsedForReferenceFlags >> (2 * i)) & 1u) << 1) |
               (((pp->UsedForReferenceFlags >> (2 * i + 1)) & 1u) << 2) |
               (used << 3);
        rf->regs[99 + i / 4] |= info << (8 * (i % 4));

        reg_set(rf, 67 + 2 * i, (unsigned int)pp->FieldOrderCntList[i][0]);
        reg_set(rf, 68 + 2 * i, (unsigned int)pp->FieldOrderCntList[i][1]);
    }

    reg_set(rf, 128, in->stream_dma);                   /* rlc_base */
    reg_set(rf, 129, in->stream_dma);                   /* rlcwrite_base */
    reg_set(rf, 130, s->dma);                           /* decout_base */
    reg_set(rf, 131, s->colmv_dma);                     /* colmv_cur_base */
    reg_set(rf, 132, s->dma);                           /* error_ref_base */
    off = 0;
    for (i = 0; i < RCB_COUNT; i++) {
        reg_set(rf, 133 + i, in->rcb_dma + off);
        off += rcb_one(i, ALIGN_UP(width, 16u), ALIGN_UP(height, 16u));
    }

    reg_set(rf, 161, in->aux_dma + V381_H264_AUX_PPS_OFF);
    reg_set(rf, 163, in->aux_dma + V381_H264_AUX_RPS_OFF);
    reg_set(rf, 180, in->aux_dma + V381_H264_AUX_SCALING_OFF);
    reg_set(rf, 197, in->aux_dma + V381_H264_AUX_CABAC_OFF);

    /* what rkvdec_write_regs() writes: the five blocks, whole */
    mask_range(rf, 8, 32);
    mask_range(rf, 64, 112);
    mask_range(rf, 128, 142);
    mask_range(rf, 160, 197);
    mask_range(rf, 200, 204);
    return V383_OK;
}
