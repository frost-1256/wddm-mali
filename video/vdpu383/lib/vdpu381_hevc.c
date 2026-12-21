/*
 * vdpu381_hevc.c - DXVA HEVC picture -> RK3588 VDPU381 register file
 *
 * A port of mainline's rkvdec-vdpu381-hevc.c (assemble_hw_pps(),
 * config_registers()) and the HEVC helpers it uses in rkvdec-hevc-common.c
 * (assemble_hw_rps(), translate_scaling_list()) from V4L2 controls to
 * DXVA_PicParams_HEVC and DXVA_Qmatrix_HEVC. Where the two differ in what
 * they carry, as for the VDPU383 (vdpu383_hevc.c):
 *
 * - The SPS's reference picture sets and long-term pictures, and the
 *   vps/sps/pps ids, are not in DXVA. They come from V383_HevcExtra when a
 *   parser has them; without it the pps id is read from the first slice
 *   header and the RPS table is rebuilt from the picture's sets
 *   (v383_hevc_rebuild_rps(); mainline's comment holds here too: the
 *   VDPU381 decodes wrong pictures without the SPS's sets).
 * - DXVA's scaling lists are in coded (up-right diagonal) order, V4L2's in
 *   raster order; they are put in raster order first, then laid out as
 *   mainline does (transpose_and_flatten_matrices()).
 * - DXVA has 15 reference entries; the decoder's sixteenth is the current
 *   picture, not valid, as mainline's unused entries are.
 *
 * Taken from Rockchip MPP instead (mpp/hal/rkdec/h265d/hal_h265d_vdpu34x.c,
 * the VDPU381 HAL; Apache-2.0, nothing copied, these are register values):
 *
 * - register 17 is the picture's slice segment count (mainline writes 1);
 * - register 12 bit 8 (scanlist_addr_valid_en) is set when the scaling
 *   lists are on (mainline leaves it 0; the H.264 path sets it);
 * - the decoder reads align16(stream_len) + 64 bytes, zero past the data.
 *
 * The SPS/PPS record is struct rkvdec_sps_pps_packet (112 bytes, fields in
 * declaration order, least significant bit first, 0xff padding where
 * mainline writes it), written with a bit writer; it is placed at every
 * one of the 64 entries (MPP does the same), so the decoder finds it under
 * whatever pps id the slices carry.
 *
 * Only 4:2:0, 8 bit (Main, NV12 output) or 10 bit (Main 10, NV15 output:
 * v38x_nv15.h turns it into P010), raster.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "vdpu381_hevc.h"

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

/* LSB-first bit writer (GCC's packed bit-field order). */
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

/* ----------------------------------------------------- row buffers */

/* mainline vdpu381_rcb_sizes[]: { multiplier, axis }, registers 133..142 */
#define RCB_COUNT 10
static const unsigned char rcb_mul[RCB_COUNT] = { 6, 1, 1, 3, 6, 3, 22, 6, 11, 67 };
static const unsigned char rcb_by_height[RCB_COUNT] = { 0, 0, 1, 0, 0, 1, 0, 0, 0, 1 };

static unsigned int rcb_one(unsigned int i, unsigned int width, unsigned int height)
{
    return ALIGN_UP(rcb_mul[i] * (rcb_by_height[i] ? height : width), 4096u);
}

unsigned int v381_rcb_size(unsigned int width, unsigned int height)
{
    unsigned int i, total = 0;

    width = ALIGN_UP(width, 64u);
    height = ALIGN_UP(height, 64u);
    for (i = 0; i < RCB_COUNT; i++)
        total += rcb_one(i, width, height);
    return total;
}

void v381_set_rcb(V383_RegFile *rf, unsigned int rcb_dma, unsigned int width, unsigned int height)
{
    unsigned int i, off = 0;

    width = ALIGN_UP(width, 64u);
    height = ALIGN_UP(height, 64u);
    for (i = 0; i < RCB_COUNT; i++) {
        reg_set(rf, 133 + i, rcb_dma + off);
        off += rcb_one(i, width, height);
    }
}

unsigned int v381_hevc_colmv_size(unsigned int width, unsigned int height)
{
    return v381_h264_colmv_size(width, height);
}

/* ------------------------------------------------------ buffer contents */

static unsigned int log2_min_cb(const V383_DXVA_PicParams_HEVC *pp)
{
    return pp->log2_min_luma_coding_block_size_minus3 + 3u;
}

static int ref_valid(const V383_DXVA_PicParams_HEVC *pp, unsigned int i)
{
    return i < 15 && pp->RefPicList[i].bPicEntry != 0xFF && pp->RefPicList[i].bPicEntry != 0x7F;
}

/* mainline assemble_hw_pps(): struct rkvdec_hevc_sps, rkvdec_hevc_pps, the
 * tile sizes and the padding of struct rkvdec_sps_pps_packet. */
void v381_hevc_write_spspps(const V383_DXVA_PicParams_HEVC *pp, unsigned int vps_id, unsigned int sps_id,
                            unsigned int pps_id, unsigned char out[V381_HEVC_SPSPPS_BYTES])
{
    BitPut bp;
    unsigned int cb = log2_min_cb(pp), ctb = cb + pp->log2_diff_max_min_luma_coding_block_size;
    unsigned int width = v383_hevc_width(pp), height = v383_hevc_height(pp);
    unsigned int pcm = V383_HEVC_PCM_ENABLED(pp), tiles = V383_HEVC_TILES_ENABLED(pp);
    unsigned int ctbs_w = DIV_UP(width, 1u << ctb), ctbs_h = DIV_UP(height, 1u << ctb);
    unsigned short colw[20], rowh[22];
    unsigned int i;

    v_zero(out, V381_HEVC_SPSPPS_BYTES);
    bp.buf = out;
    bp.size = V381_HEVC_SPSPPS_BYTES;
    bp.pos = 0;

    /* struct rkvdec_hevc_sps, 128 bits */
    bp_put(&bp, vps_id, 4);
    bp_put(&bp, sps_id, 4);
    bp_put(&bp, V383_HEVC_CHROMA_FORMAT_IDC(pp), 2);
    bp_put(&bp, width, 16);
    bp_put(&bp, height, 16);
    bp_put(&bp, V383_HEVC_BIT_DEPTH_LUMA_MINUS8(pp) + 8, 4);
    bp_put(&bp, V383_HEVC_BIT_DEPTH_CHROMA_MINUS8(pp) + 8, 4);
    bp_put(&bp, V383_HEVC_LOG2_MAX_POC_LSB_MINUS4(pp) + 4, 5);
    bp_put(&bp, pp->log2_diff_max_min_luma_coding_block_size, 2);
    bp_put(&bp, cb, 3);
    bp_put(&bp, pp->log2_min_transform_block_size_minus2 + 2u, 3);
    bp_put(&bp, pp->log2_diff_max_min_transform_block_size, 2);
    bp_put(&bp, pp->max_transform_hierarchy_depth_inter, 3);
    bp_put(&bp, pp->max_transform_hierarchy_depth_intra, 3);
    bp_put(&bp, V383_HEVC_SCALING_LIST_ENABLED(pp), 1);
    bp_put(&bp, V383_HEVC_AMP_ENABLED(pp), 1);
    bp_put(&bp, V383_HEVC_SAO_ENABLED(pp), 1);
    bp_put(&bp, pcm, 1);
    bp_put(&bp, pcm ? V383_HEVC_PCM_BD_LUMA_MINUS1(pp) + 1 : 0, 4);
    bp_put(&bp, pcm ? V383_HEVC_PCM_BD_CHROMA_MINUS1(pp) + 1 : 0, 4);
    bp_put(&bp, V383_HEVC_PCM_LOOP_FILTER_DISABLED(pp), 1);
    bp_put(&bp, V383_HEVC_LOG2_DIFF_MAX_MIN_PCM_CB(pp), 3);
    bp_put(&bp, pcm ? V383_HEVC_LOG2_MIN_PCM_CB_MINUS3(pp) + 3 : 0, 3);
    bp_put(&bp, pp->num_short_term_ref_pic_sets, 7);
    bp_put(&bp, V383_HEVC_LONG_TERM_REFS_PRESENT(pp), 1);
    bp_put(&bp, pp->num_long_term_ref_pics_sps, 6);
    bp_put(&bp, V383_HEVC_SPS_TEMPORAL_MVP(pp), 1);
    bp_put(&bp, V383_HEVC_STRONG_INTRA_SMOOTHING(pp), 1);
    bp_put(&bp, 0, 7);
    bp_put(&bp, pp->sps_max_dec_pic_buffering_minus1, 4);
    bp_put(&bp, 0, 3);
    bp_put(&bp, 0xFF, 8);

    /* struct rkvdec_hevc_pps, 128 bits */
    bp_put(&bp, pps_id, 6);
    bp_put(&bp, sps_id, 4);
    bp_put(&bp, V383_HEVC_DEPENDENT_SLICES(pp), 1);
    bp_put(&bp, V383_HEVC_OUTPUT_FLAG_PRESENT(pp), 1);
    bp_put(&bp, V383_HEVC_NUM_EXTRA_SH_BITS(pp), 13);
    bp_put(&bp, V383_HEVC_SIGN_DATA_HIDING(pp), 1);
    bp_put(&bp, V383_HEVC_CABAC_INIT_PRESENT(pp), 1);
    bp_put(&bp, pp->num_ref_idx_l0_default_active_minus1 + 1u, 4);
    bp_put(&bp, pp->num_ref_idx_l1_default_active_minus1 + 1u, 4);
    bp_put(&bp, (unsigned int)(int)pp->init_qp_minus26, 7);
    bp_put(&bp, V383_HEVC_CONSTRAINED_INTRA_PRED(pp), 1);
    bp_put(&bp, V383_HEVC_TRANSFORM_SKIP(pp), 1);
    bp_put(&bp, V383_HEVC_CU_QP_DELTA(pp), 1);
    bp_put(&bp, ctb - pp->diff_cu_qp_delta_depth, 3);
    bp_put(&bp, (unsigned int)(int)pp->pps_cb_qp_offset, 5);
    bp_put(&bp, (unsigned int)(int)pp->pps_cr_qp_offset, 5);
    bp_put(&bp, V383_HEVC_SLICE_CHROMA_QP_OFFSETS(pp), 1);
    bp_put(&bp, V383_HEVC_WEIGHTED_PRED(pp), 1);
    bp_put(&bp, V383_HEVC_WEIGHTED_BIPRED(pp), 1);
    bp_put(&bp, V383_HEVC_TRANSQUANT_BYPASS(pp), 1);
    bp_put(&bp, tiles, 1);
    bp_put(&bp, V383_HEVC_ENTROPY_CODING_SYNC(pp), 1);
    bp_put(&bp, V383_HEVC_LF_ACROSS_SLICES(pp), 1);
    bp_put(&bp, V383_HEVC_LF_ACROSS_TILES(pp), 1);
    bp_put(&bp, V383_HEVC_DEBLOCKING_OVERRIDE(pp), 1);
    bp_put(&bp, V383_HEVC_DEBLOCKING_DISABLED(pp), 1);
    bp_put(&bp, (unsigned int)(int)pp->pps_beta_offset_div2, 4);
    bp_put(&bp, (unsigned int)(int)pp->pps_tc_offset_div2, 4);
    bp_put(&bp, V383_HEVC_LISTS_MODIFICATION(pp), 1);
    bp_put(&bp, pp->log2_parallel_merge_level_minus2 + 2u, 3);
    bp_put(&bp, V383_HEVC_SH_EXTENSION_PRESENT(pp), 1);
    bp_put(&bp, 0, 3);
    bp_put(&bp, tiles ? pp->num_tile_columns_minus1 + 1u : 0, 5);
    bp_put(&bp, tiles ? pp->num_tile_rows_minus1 + 1u : 0, 5);
    bp_put(&bp, 0, 4);                          /* sps_pps_mode */
    bp_put(&bp, 0x3FFF, 14);
    bp_put(&bp, 0xFFFF, 16);

    /* tiles: CTBs per column and row, minus 1 */
    v_zero(colw, sizeof(colw));
    v_zero(rowh, sizeof(rowh));
    if (tiles) {
        unsigned int nc = pp->num_tile_columns_minus1 + 1u, nr = pp->num_tile_rows_minus1 + 1u;

        if (nc > 20)
            nc = 20;
        if (nr > 22)
            nr = 22;
        if (V383_HEVC_UNIFORM_SPACING(pp)) {
            for (i = 0; i < nc; i++)
                colw[i] = (unsigned short)(((i + 1) * ctbs_w) / nc - (i * ctbs_w) / nc);
            for (i = 0; i < nr; i++)
                rowh[i] = (unsigned short)(((i + 1) * ctbs_h) / nr - (i * ctbs_h) / nr);
        } else {
            unsigned int sum = 0;
            for (i = 0; i + 1 < nc && i < 19; i++) {
                colw[i] = (unsigned short)(pp->column_width_minus1[i] + 1u);
                sum += colw[i];
            }
            colw[i] = (unsigned short)(ctbs_w - sum);
            sum = 0;
            for (i = 0; i + 1 < nr && i < 21; i++) {
                rowh[i] = (unsigned short)(pp->row_height_minus1[i] + 1u);
                sum += rowh[i];
            }
            rowh[i] = (unsigned short)(ctbs_h - sum);
        }
    } else {
        colw[0] = (unsigned short)ctbs_w;
        rowh[0] = (unsigned short)ctbs_h;
    }
    for (i = 0; i < 20; i++)
        bp_put(&bp, colw[i] ? colw[i] - 1u : 0, 12);
    for (i = 0; i < 22; i++)
        bp_put(&bp, rowh[i] ? rowh[i] - 1u : 0, 12);

    /* zeroes[3], zeroes_bits 6, padding_bits 2 (3), padding (0xffffffff) */
    bp_put(&bp, 0, 32);
    bp_put(&bp, 0, 32);
    bp_put(&bp, 0, 32);
    bp_put(&bp, 0, 6);
    bp_put(&bp, 3, 2);
    bp_put(&bp, 0xFFFFFFFFu, 32);
}

/* 6.5.3, up-right diagonal scan: position k of a blk x blk block. */
static void diag_scan(unsigned int blk, unsigned char *xs, unsigned char *ys)
{
    unsigned int i = 0;
    int x = 0, y = 0;

    while (i < blk * blk) {
        while (y >= 0) {
            if (x < (int)blk && y < (int)blk) {
                xs[i] = (unsigned char)x;
                ys[i] = (unsigned char)y;
                i++;
            }
            y--;
            x++;
        }
        y = x;
        x = 0;
    }
}

/* One raster matrix of n x n, transposed (transpose_and_flatten_matrices()). */
static void put_transposed(unsigned char *out, const unsigned char *raster, unsigned int n)
{
    unsigned int r, c;

    for (r = 0; r < n; r++)
        for (c = 0; c < n; c++)
            out[c * n + r] = raster[r * n + c];
}

/* mainline translate_scaling_list(): struct scaling_factor. */
void v381_hevc_write_scaling(const V383_DXVA_Qmatrix_HEVC *qm, unsigned char out[V381_HEVC_SCALING_BYTES])
{
    unsigned char r4[6][16], r8[6][64], r16[6][64], r32[2][64];
    unsigned char x4[16], y4[16], x8[64], y8[64];
    unsigned int list, i, off;

    diag_scan(4, x4, y4);
    diag_scan(8, x8, y8);
    for (list = 0; list < 6; list++) {
        for (i = 0; i < 16; i++)
            r4[list][4 * y4[i] + x4[i]] = qm->ucScalingLists0[list][i];
        for (i = 0; i < 64; i++) {
            r8[list][8 * y8[i] + x8[i]] = qm->ucScalingLists1[list][i];
            r16[list][8 * y8[i] + x8[i]] = qm->ucScalingLists2[list][i];
            if (list < 2)
                r32[list][8 * y8[i] + x8[i]] = qm->ucScalingLists3[list][i];
        }
    }

    v_zero(out, V381_HEVC_SCALING_BYTES);
    /* scalingfactor0[1248]: 4x4, 8x8, 16x16 lists, then the two 32x32
     * lists each followed by 128 bytes of zeros, all transposed */
    off = 0;
    for (list = 0; list < 6; list++, off += 16)
        put_transposed(out + off, r4[list], 4);
    for (list = 0; list < 6; list++, off += 64)
        put_transposed(out + off, r8[list], 8);
    for (list = 0; list < 6; list++, off += 64)
        put_transposed(out + off, r16[list], 8);
    put_transposed(out + off, r32[0], 8);
    off += 64 + 128;
    put_transposed(out + off, r32[1], 8);
    off += 64 + 128;
    /* scalingfactor1[96]: the 4x4 lists as they are */
    for (list = 0; list < 6; list++, off += 16)
        v_copy(out + off, r4[list], 16);
    /* scalingdc[12]: 16x16 DCs, then the 32x32 DCs at 0 and 3 of six */
    for (i = 0; i < 6; i++)
        out[off + i] = qm->ucScalingListDCCoefSizeID2[i];
    out[off + 6] = qm->ucScalingListDCCoefSizeID3[0];
    out[off + 9] = qm->ucScalingListDCCoefSizeID3[1];
}

/* Slice segment NAL units (types 0..31) in the buffer. */
static unsigned int count_slices(const unsigned char *s, unsigned int len)
{
    unsigned int i, n = 0;

    for (i = 0; i + 3 < len; i++)
        if (s[i] == 0 && s[i + 1] == 0 && s[i + 2] == 1) {
            if (((s[i + 3] >> 1) & 0x3F) < 32)
                n++;
            i += 2;
        }
    return n ? n : 1;
}

/* ------------------------------------------------------------- build */

int v381_hevc_build(const V383_HevcInput *in, V383_RegFile *rf)
{
    const V383_DXVA_PicParams_HEVC *pp = in->pp;
    const V383_HevcRpsTable *table;
    V383_HevcRpsTable *scratch = in->rebuild_scratch;
    unsigned char spspps[V381_HEVC_SPSPPS_BYTES];
    unsigned int width, height, pixels, cur, i, vps_id = 0, sps_id = 0, pps_id, scaling, timeout, valid = 0;
    int rc;

    if (!pp || !in->aux_cpu || !in->surfaces || !rf || !in->stream_cpu)
        return V383_E_INVALID;
    /* Main and Main 10 (mainline rkvdec_hevc_validate_sps(): 8 or 10 bit,
     * luma and chroma alike) */
    if (V383_HEVC_CHROMA_FORMAT_IDC(pp) != 1 || V383_HEVC_SEPARATE_COLOUR_PLANE(pp) ||
        V383_HEVC_BIT_DEPTH_LUMA_MINUS8(pp) != V383_HEVC_BIT_DEPTH_CHROMA_MINUS8(pp) ||
        (V383_HEVC_BIT_DEPTH_LUMA_MINUS8(pp) != 0 && V383_HEVC_BIT_DEPTH_LUMA_MINUS8(pp) != 2))
        return V383_E_UNSUPPORTED;
    cur = V383_PIC_INDEX(pp->CurrPic);
    if (cur >= in->num_surfaces)
        return V383_E_INVALID;
    for (i = 0; i < 15; i++)
        if (ref_valid(pp, i) && V383_PIC_INDEX(pp->RefPicList[i]) >= in->num_surfaces)
            return V383_E_INVALID;
    if ((in->hor_stride & 15) || (in->ver_stride & 7))
        return V383_E_INVALID;
    scaling = V383_HEVC_SCALING_LIST_ENABLED(pp);
    if (scaling && !in->qm)
        return V383_E_INVALID;

    width = v383_hevc_width(pp);
    height = v383_hevc_height(pp);
    if (!width || !height || width > 65472 || height > 65472)  /* the record's 16-bit fields */
        return V383_E_UNSUPPORTED;
    /* 10 bit: the decoder writes NV15 (4 samples in 5 bytes), so a row
     * takes width * 10 / 8 bytes (mainline's NV15 decoded format) */
    if ((unsigned long long)in->hor_stride * 8 <
        (unsigned long long)width * (8 + V383_HEVC_BIT_DEPTH_LUMA_MINUS8(pp)))
        return V383_E_INVALID;

    if (in->extra && in->extra->valid) {
        table = &in->extra->rps;
        vps_id = in->extra->vps_id;
        sps_id = in->extra->sps_id;
        pps_id = in->extra->pps_id;
    } else {
        int id = v383_hevc_parse_pps_id(pp, in->stream_cpu, in->stream_len);
        if (id < 0 || id > 63)
            return V383_E_STREAM;
        pps_id = (unsigned int)id;
        if (!scratch)
            return V383_E_INVALID;
        rc = v383_hevc_rebuild_rps(pp, in->stream_cpu, in->stream_len, scratch);
        if (rc)
            return rc;
        table = scratch;
    }
    if (pps_id > 63)
        return V383_E_INVALID;

    /* ---- auxiliary buffer */
    v_zero(in->aux_cpu, V381_HEVC_AUX_CABAC_OFF);
    v381_hevc_write_spspps(pp, vps_id, sps_id, pps_id, spspps);
    for (i = 0; i < 64; i++)
        v_copy(in->aux_cpu + V381_HEVC_AUX_PPS_OFF + i * V381_HEVC_SPSPPS_BYTES, spspps, V381_HEVC_SPSPPS_BYTES);
    v383_hevc_write_rps_table(table, in->aux_cpu + V381_HEVC_AUX_RPS_OFF);
    if (scaling)
        v381_hevc_write_scaling(in->qm, in->aux_cpu + V381_HEVC_AUX_SCALING_OFF);
    v_copy(in->aux_cpu + V381_HEVC_AUX_CABAC_OFF, v383_hevc_cabac_table, V383_HEVC_CABAC_BYTES);

    /* ---- registers (mainline config_registers()) */
    v_zero(rf, sizeof(*rf));

    reg_set(rf, 9, 0);                                  /* dec_mode: VDPU381_MODE_HEVC */
    reg_set(rf, 11, (1u << 1) | (1u << 5) | (1u << 6) | (1u << 24));
                                                        /* dec_clkgate_e, dec_timeout_e, buf_empty_en, pix_range_det_e */
    reg_set(rf, 12, scaling ? (1u << 8) : 0);           /* scanlist_addr_valid_en (MPP) */
    reg_set(rf, 13, V383_HEVC_IDR(pp) ? (1u << 24) : 0);    /* cur_pic_is_idr */
    reg_set(rf, 16, v383_hevc_stream_read_len(in->stream_len));
    reg_set(rf, 17, count_slices(in->stream_cpu, in->stream_len));
    reg_set(rf, 18, in->hor_stride / 16);
    reg_set(rf, 19, in->hor_stride / 16);
    reg_set(rf, 20, (in->hor_stride * in->ver_stride) / 16);
    /* inter, filterd, strmd, mcp, dec_ctrl, intra, mc, transd, sram, cru
     * auto gating and reg_cfg_gating_en; busifd off */
    reg_set(rf, 26, 0x0Fu | (0x0Fu << 8) | (3u << 16) | (1u << 31));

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

    reg_set(rf, 65, (unsigned int)pp->CurrPicOrderCntVal);

    /* the decoded picture buffer: DXVA's 15 entries, the 16th the current
     * picture (mainline: entries past num_active_dpb_entries) */
    for (i = 0; i < 16; i++) {
        unsigned int used = ref_valid(pp, i);
        const V383_Surface *r = &in->surfaces[used ? V383_PIC_INDEX(pp->RefPicList[i]) : cur];

        reg_set(rf, 164 + i, r->dma);
        reg_set(rf, 181 + i, r->colmv_dma);
        reg_set(rf, 67 + i, used ? (unsigned int)pp->PicOrderCntValList[i] : 0);
        if (used)
            valid |= 1u << (i + 4 * (i / 4));           /* hevc_ref_valid_i: 4 per byte */
    }
    reg_set(rf, 99, valid);
    reg_set(rf, 103, 0xFFFF);                           /* ref_pic_layer_same_with_cur */

    reg_set(rf, 128, in->stream_dma);                   /* rlc_base */
    reg_set(rf, 129, in->stream_dma);                   /* rlcwrite_base */
    reg_set(rf, 130, in->surfaces[cur].dma);            /* decout_base */
    reg_set(rf, 131, in->surfaces[cur].colmv_dma);      /* colmv_cur_base */
    reg_set(rf, 132, in->surfaces[cur].dma);            /* error_ref_base */
    v381_set_rcb(rf, in->rcb_dma, width, height);

    reg_set(rf, 161, in->aux_dma + V381_HEVC_AUX_PPS_OFF);
    reg_set(rf, 163, in->aux_dma + V381_HEVC_AUX_RPS_OFF);
    reg_set(rf, 180, in->aux_dma + V381_HEVC_AUX_SCALING_OFF);
    reg_set(rf, 197, in->aux_dma + V381_HEVC_AUX_CABAC_OFF);

    /* what rkvdec_write_regs() writes: the five blocks, whole */
    mask_range(rf, 8, 32);
    mask_range(rf, 64, 112);
    mask_range(rf, 128, 142);
    mask_range(rf, 160, 197);
    mask_range(rf, 200, 204);
    return V383_OK;
}
