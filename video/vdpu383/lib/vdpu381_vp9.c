/*
 * vdpu381_vp9.c - DXVA VP9 frame -> RK3588 VDPU381 register file
 *
 * The compressed header reader (bool_*, update_prob(), read_header()) is a
 * port of Rockchip MPP's mpp/codec/dec/vp9/vp9d_codec.c (vp9d_reader_*,
 * vp9d_diff_update_prob()) and vp9d_parser.c (read_compressed_header()),
 * commit 9b56348, from the parser's context to DXVA_PicParams_VP9:
 *
 *   Copyright (c) 2015 Rockchip Electronics Co., Ltd.
 *   SPDX-License-Identifier: Apache-2.0 OR MIT (used here under MIT)
 *
 * Only what the decoder is given is kept: per probability the update flag
 * and the coded value, tx_mode and reference_select. The reader never
 * reads past the compressed header (it reads zeros there; MPP's reads on
 * into the tile data, which a header that fits never reaches).
 *
 * The register values and the delta record's layout are those of MPP's
 * VDPU381 HAL, mpp/hal/rkdec/vp9d/hal_vp9d_vdpu34x.c and
 * hal_vp9d_com.c hal_vp9d_prob_flag_delta() (Apache-2.0 only): written
 * fresh from their field lists, nothing copied.
 *
 * Differences from MPP, all deliberate and the same as vdpu383_vp9.c's
 * (that builder passed the VP9 test vectors on the RK3576 with them):
 * frame contexts follow the specification's setup_past_independence()
 * (V381_VP9_OPT_MPP_INTRA_RESET for MPP's: every intra frame resets all
 * four); a frame that keeps no context writes the adapted one to a scratch
 * table (V381_VP9_OPT_MPP_UPDATE_BUF for MPP's); two co-located MV buffers
 * used in turn; a reference that is not a surface is the current picture;
 * the previous segment map is cleared before an intra or error resilient
 * frame and after a size change. Register 78 (last tile size) is MPP's,
 * the frame's length less the compressed header: the exact last tile
 * length (mainline's rk3399 driver, V381_VP9_OPT_EXACT_LASTTILE) left
 * frames of a few bytes (vp90-2-02-size-08x08) failing on the board;
 * register 132 (error reference) is the current picture (MPP: 0); the
 * timeout is mainline's by picture size (MPP: 0x3ffff).
 *
 * Profile 0 (8 bit, NV12 output) and profile 2 (10 bit, NV15 output:
 * v38x_nv15.h turns it into P010), 4:2:0, raster.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "vdpu381_vp9.h"

#define ALIGN_UP(x, a)  (((x) + (a) - 1) & ~((a) - 1))
#define DIV_UP(x, d)    (((x) + (d) - 1) / (d))

/* vdpu381_hevc.c */
unsigned int v381_rcb_size(unsigned int width, unsigned int height);
void v381_set_rcb(V383_RegFile *rf, unsigned int rcb_dma, unsigned int width, unsigned int height);

static void v_zero(void *p, unsigned int n)
{
    unsigned char *b = (unsigned char *)p;
    while (n--)
        *b++ = 0;
}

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
        if (i < 32 && ((value >> i) & 1))
            bp->buf[bp->pos >> 3] = (unsigned char)(bp->buf[bp->pos >> 3] | (1u << (bp->pos & 7)));
    }
}

static void bp_align(BitPut *bp, unsigned int bits)
{
    bp->pos = ALIGN_UP(bp->pos, bits);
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

static unsigned int is_intra(const V383_DXVA_PicParams_VP9 *pp)
{
    return !V383_VP9_FRAME_TYPE(pp) || V383_VP9_INTRA_ONLY(pp);
}

/* ------------------------------------------------------------- sizes */

unsigned int v381_vp9_stream_read_len(unsigned int stream_len)
{
    return ALIGN_UP(stream_len, 16u) + 0x80;
}

/* MPP vdpu34x_get_colmv_size(w, h, 64, 16, 8, compress 1): 64-pixel
 * segments of 64 x 16 bytes and a header of one byte per segment, rows of
 * the header 16 aligned. */
unsigned int v381_vp9_colmv_size(unsigned int width, unsigned int height)
{
    unsigned int cw = ALIGN_UP(width, 64u) / 64, ch = ALIGN_UP(height, 64u) / 64;

    return ALIGN_UP(ALIGN_UP(cw, 16u) * ch + cw * ch * 64 * 16, 4096u);
}

/* --------------------------------------------- compressed header reader */

typedef struct BoolDec {
    const unsigned char *buf, *end;
    unsigned int value;
    int          bits_left;
    unsigned int range;
} BoolDec;

static const unsigned char norm_shift[256] = {
    8, 7, 6, 6, 5, 5, 5, 5, 4, 4, 4, 4, 4, 4, 4, 4,
    3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3, 3,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2, 2,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
    1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1, 1,
};

static unsigned int bool_byte(BoolDec *d)
{
    return d->buf < d->end ? *d->buf++ : (d->buf++, 0u);
}

static void bool_init(BoolDec *d, const unsigned char *buf, unsigned int size)
{
    unsigned int b0, b1, b2;

    d->buf = buf;
    d->end = buf + size;
    d->range = 255;
    d->bits_left = -16;
    b0 = bool_byte(d);
    b1 = bool_byte(d);
    b2 = bool_byte(d);
    d->value = (b0 << 16) | (b1 << 8) | b2;
}

static unsigned int bool_read(BoolDec *d, unsigned int prob)
{
    unsigned int shift = d->range < 128 ? norm_shift[d->range] : 0;
    unsigned int val = d->value, low, low_shift;
    int bits = d->bits_left;

    d->range <<= shift;
    val <<= shift;
    bits += (int)shift;
    if (bits >= 0 && d->buf < d->end) {
        unsigned int hi = bool_byte(d);
        unsigned int lo = bool_byte(d);
        val |= ((hi << 8) | lo) << bits;
        bits -= 16;
    }
    d->bits_left = bits;

    low = 1 + (((d->range - 1) * prob) >> 8);
    low_shift = low << 16;
    if (val >= low_shift) {
        d->range -= low;
        d->value = val - low_shift;
        return 1;
    }
    d->range = low;
    d->value = val;
    return 0;
}

static unsigned int bool_bits(BoolDec *d, unsigned int n)
{
    unsigned int v = 0;

    while (n--)
        v = (v << 1) | bool_read(d, 128);
    return v;
}

/* diff_update_prob()'s coded value (MPP vp9d_diff_update_prob(): the
 * decoder applies inv_remap_prob() itself). */
static unsigned int update_value(BoolDec *d)
{
    unsigned int delp;

    if (!bool_read(d, 128)) {
        delp = bool_bits(d, 4);
    } else if (!bool_read(d, 128)) {
        delp = bool_bits(d, 4) + 16;
    } else if (!bool_read(d, 128)) {
        delp = bool_bits(d, 5) + 32;
    } else {
        delp = bool_bits(d, 7);
        if (delp < 65)
            delp += 64;
        else
            delp = (delp << 1) - 1 + bool_read(d, 128);
    }
    return delp & 0xFF;
}

/* One probability: the update flag (prob 252) and its value. */
static void update_prob(BoolDec *d, unsigned char *flag, unsigned char *delta)
{
    if (bool_read(d, 252)) {
        *flag = 1;
        *delta = (unsigned char)update_value(d);
    }
}

/* A motion vector probability: the update flag and the new value. */
static void update_mv_prob(BoolDec *d, unsigned char *flag, unsigned char *delta)
{
    if (bool_read(d, 252)) {
        *flag = 1;
        *delta = (unsigned char)((bool_bits(d, 7) << 1) | 1);
    }
}

int v381_vp9_read_compressed_header(const V383_DXVA_PicParams_VP9 *pp, const unsigned char *stream,
                                    unsigned int stream_len, V381_Vp9CompHdr *h)
{
    unsigned int uh = pp->uncompressed_header_size_byte_aligned, size = pp->first_partition_size;
    unsigned int intra = is_intra(pp), i, j, k, l, m, n, max_tx;
    unsigned int lossless = !pp->base_qindex && !pp->y_dc_delta_q && !pp->uv_dc_delta_q && !pp->uv_ac_delta_q;
    V383_Vp9Probs *f = &h->flag, *v = &h->delta;
    BoolDec d;

    v_zero(h, sizeof(*h));
    if (!size || uh > stream_len || size > stream_len - uh)
        return V383_E_STREAM;
    bool_init(&d, stream + uh, size);
    if (bool_read(&d, 128))                         /* marker bit */
        return V383_E_STREAM;

    /* tx_mode, tx probabilities */
    if (lossless) {
        h->tx_mode = 0;                             /* ONLY_4X4 */
    } else {
        h->tx_mode = (unsigned char)bool_bits(&d, 2);
        if (h->tx_mode == 3)
            h->tx_mode = (unsigned char)(h->tx_mode + bool_read(&d, 128));
        if (h->tx_mode == 4) {                      /* TX_MODE_SELECT */
            for (i = 0; i < 2; i++)
                update_prob(&d, &f->tx8[i][0], &v->tx8[i][0]);
            for (i = 0; i < 2; i++)
                for (j = 0; j < 2; j++)
                    update_prob(&d, &f->tx16[i][j], &v->tx16[i][j]);
            for (i = 0; i < 2; i++)
                for (j = 0; j < 3; j++)
                    update_prob(&d, &f->tx32[i][j], &v->tx32[i][j]);
        }
    }

    /* coefficient probabilities, up to the largest transform size */
    max_tx = h->tx_mode == 4 ? 3 : h->tx_mode;
    for (i = 0; i <= max_tx; i++) {
        if (!bool_read(&d, 128))
            continue;
        for (j = 0; j < 2; j++)
            for (k = 0; k < 2; k++)
                for (l = 0; l < 6; l++)
                    for (m = 0; m < 6; m++) {
                        if (l == 0 && m >= 3)       /* band 0 has 3 contexts */
                            break;
                        for (n = 0; n < 3; n++)
                            update_prob(&d, &f->coef[i][j][k][l][m][n], &v->coef[i][j][k][l][m][n]);
                    }
    }

    for (i = 0; i < 3; i++)
        update_prob(&d, &f->skip[i], &v->skip[i]);

    if (!intra) {
        unsigned int comp;

        for (i = 0; i < 7; i++)
            for (j = 0; j < 3; j++)
                update_prob(&d, &f->inter_mode[i][j], &v->inter_mode[i][j]);
        if (pp->interp_filter == V383_VP9_SWITCHABLE)
            for (i = 0; i < 4; i++)
                for (j = 0; j < 2; j++)
                    update_prob(&d, &f->interp_filter[i][j], &v->interp_filter[i][j]);
        for (i = 0; i < 4; i++)
            update_prob(&d, &f->is_inter[i], &v->is_inter[i]);

        comp = pp->ref_frame_sign_bias[1] != pp->ref_frame_sign_bias[2] ||
               pp->ref_frame_sign_bias[1] != pp->ref_frame_sign_bias[3];
        if (comp) {
            h->reference_mode = (unsigned char)bool_read(&d, 128);
            if (h->reference_mode)
                h->reference_mode = (unsigned char)(h->reference_mode + bool_read(&d, 128));
            if (h->reference_mode == 2)
                for (i = 0; i < 5; i++)
                    update_prob(&d, &f->comp_mode[i], &v->comp_mode[i]);
        } else {
            h->reference_mode = 0;
        }
        if (h->reference_mode != 1)
            for (i = 0; i < 5; i++) {
                update_prob(&d, &f->single_ref[i][0], &v->single_ref[i][0]);
                update_prob(&d, &f->single_ref[i][1], &v->single_ref[i][1]);
            }
        if (h->reference_mode != 0)
            for (i = 0; i < 5; i++)
                update_prob(&d, &f->comp_ref[i], &v->comp_ref[i]);

        for (i = 0; i < 4; i++)
            for (j = 0; j < 9; j++)
                update_prob(&d, &f->y_mode[i][j], &v->y_mode[i][j]);
        for (i = 0; i < 16; i++)
            for (j = 0; j < 3; j++)
                update_prob(&d, &f->partition[i][j], &v->partition[i][j]);

        for (i = 0; i < 3; i++)
            update_mv_prob(&d, &f->mv.joint[i], &v->mv.joint[i]);
        for (i = 0; i < 2; i++) {
            update_mv_prob(&d, &f->mv.sign[i], &v->mv.sign[i]);
            for (j = 0; j < 10; j++)
                update_mv_prob(&d, &f->mv.classes[i][j], &v->mv.classes[i][j]);
            update_mv_prob(&d, &f->mv.class0_bit[i], &v->mv.class0_bit[i]);
            for (j = 0; j < 10; j++)
                update_mv_prob(&d, &f->mv.bits[i][j], &v->mv.bits[i][j]);
        }
        for (i = 0; i < 2; i++) {
            for (j = 0; j < 2; j++)
                for (k = 0; k < 3; k++)
                    update_mv_prob(&d, &f->mv.class0_fr[i][j][k], &v->mv.class0_fr[i][j][k]);
            for (j = 0; j < 3; j++)
                update_mv_prob(&d, &f->mv.fr[i][j], &v->mv.fr[i][j]);
        }
        if (V383_VP9_ALLOW_HP_MV(pp))
            for (i = 0; i < 2; i++) {
                update_mv_prob(&d, &f->mv.class0_hp[i], &v->mv.class0_hp[i]);
                update_mv_prob(&d, &f->mv.hp[i], &v->mv.hp[i]);
            }
    }
    return V383_OK;
}

/* ----------------------------------------------------- the delta record */

/* The 4 x 2 coefficient tables of one reference type (intra 0, inter 1),
 * 108 values each (6 bands x 6 contexts x 3, band 0's contexts 3..5
 * unused) in four pieces of 27; a flag piece is 27 bits and 5 of zeros
 * (four to a line), a value piece 27 bytes and 5 of zeros (two lines). */
static void put_coef(BitPut *bp, const V383_Vp9Probs *p, unsigned int ref, unsigned int width)
{
    unsigned int tx, pl, k, m;

    for (tx = 0; tx < 4; tx++)
        for (pl = 0; pl < 2; pl++) {
            const unsigned char *c = &p->coef[tx][pl][ref][0][0][0];

            for (k = 0; k < 4; k++) {
                for (m = 0; m < 27; m++)
                    bp_put(bp, c[27 * k + m], width);
                bp_put(bp, 0, 5 * width);
            }
        }
}

/*
 * The flag/delta record (register 160), 128-bit lines, LSB first.
 *
 * Intra frame (key frame or intra-only):
 *   flags: 48 partition and 10 segmentation bits (0), skip 3, tx32 6,
 *     tx16 4, tx8 2, is_inter 4 (0), 3 zero bits; coefficient flags, intra
 *     then inter; to a line.
 *   values: the key-frame partition probabilities, segmentation pred 3 and
 *     tree 7 (the frame's), skip 3, tx32 6, tx16 4, tx8 2, is_inter 4; to a
 *     line; intra coefficient values; per above mode the key-frame y mode
 *     probabilities (90 in pieces of 27, each piece but the last a line)
 *     and 23 bytes of the key-frame uv mode table (flat over the first four
 *     modes, zero after), to a line; inter coefficient values.
 * Inter frame:
 *   flags: partition 48, segmentation 10 (0), skip 3, tx32 6, tx16 4, tx8 2,
 *     is_inter 4, 3 zero bits; y_mode 36, comp_mode 5, comp_ref 5,
 *     single_ref 10, inter_mode 21, interp_filter 8, 11 zero bits;
 *     coefficient flags, intra then inter; uv_mode in three groups of 27
 *     bits and 5 zeros, then 9 bits and 23 zeros (no update in VP9: 0);
 *     motion vectors joint 3, sign 2, classes 20, class0 2, bits 20,
 *     class0_fr 12, fr 6, class0_hp 2, hp 2, 11 zero bits; 128 zero bits.
 *   values: the same fields as bytes, segmentation pred and tree the
 *     frame's; 3 zero bytes after is_inter, 11 after interp_filter; uv_mode
 *     values 0 with 5 zero bytes after each group of 27 and 23 bytes of
 *     0xff after the last 9; the motion vector values then 27 zero bytes.
 */
void v381_vp9_write_delta(const V383_DXVA_PicParams_VP9 *pp, const V381_Vp9CompHdr *h, unsigned char *out)
{
    const V383_Vp9Probs *f = &h->flag, *v = &h->delta;
    const unsigned char *kuv = &v383_vp9_kf_uv_mode_prob[0][0];
    BitPut bp;
    unsigned int i, j, k, m, width, intra = is_intra(pp);

    v_zero(out, V381_VP9_DELTA_BYTES);
    bp.buf = out;
    bp.size = V381_VP9_DELTA_BYTES;
    bp.pos = 0;

    /* width 1: the flags; width 8: the values */
    for (width = 1; width <= 8; width += 7) {
        const V383_Vp9Probs *p = width == 1 ? f : v;

        /* superblock and transform info */
        for (i = 0; i < 16; i++)
            for (j = 0; j < 3; j++)
                bp_put(&bp, width == 1 ? (intra ? 0 : f->partition[i][j]) :
                            (intra ? v383_vp9_kf_partition_probs[i][j] : v->partition[i][j]), width);
        for (i = 0; i < 3; i++)
            bp_put(&bp, width == 1 ? 0 : pp->stVP9Segments.pred_probs[i], width);
        for (i = 0; i < 7; i++)
            bp_put(&bp, width == 1 ? 0 : pp->stVP9Segments.tree_probs[i], width);
        for (i = 0; i < 3; i++)
            bp_put(&bp, p->skip[i], width);
        for (i = 0; i < 2; i++)
            for (j = 0; j < 3; j++)
                bp_put(&bp, p->tx32[i][j], width);
        for (i = 0; i < 2; i++)
            for (j = 0; j < 2; j++)
                bp_put(&bp, p->tx16[i][j], width);
        for (i = 0; i < 2; i++)
            bp_put(&bp, p->tx8[i][0], width);
        for (i = 0; i < 4; i++)
            bp_put(&bp, intra && width == 1 ? 0 : p->is_inter[i], width);

        if (intra) {
            if (width == 1) {
                bp_put(&bp, 0, 3);
                put_coef(&bp, p, 0, 1);
                put_coef(&bp, p, 1, 1);
                bp_align(&bp, 128);
            } else {
                bp_align(&bp, 128);
                put_coef(&bp, p, 0, 8);
                for (i = 0; i < 10; i++) {
                    unsigned int count = 0;

                    for (j = 0; j < 10; j++)
                        for (k = 0; k < 9; k++) {
                            bp_put(&bp, v383_vp9_kf_y_mode_prob[i][j][k], 8);
                            if (++count == 27) {
                                count = 0;
                                bp_align(&bp, 128);
                            }
                        }
                    for (m = 0; m < 23; m++)
                        bp_put(&bp, (i < 4 && i * 23 + m < 90) ? kuv[i * 23 + m] : 0, 8);
                    bp_align(&bp, 128);
                }
                put_coef(&bp, p, 1, 8);
            }
            continue;
        }

        bp_put(&bp, 0, 3 * width);
        for (i = 0; i < 4; i++)
            for (j = 0; j < 9; j++)
                bp_put(&bp, p->y_mode[i][j], width);
        for (i = 0; i < 5; i++)
            bp_put(&bp, p->comp_mode[i], width);
        for (i = 0; i < 5; i++)
            bp_put(&bp, p->comp_ref[i], width);
        for (i = 0; i < 5; i++)
            for (j = 0; j < 2; j++)
                bp_put(&bp, p->single_ref[i][j], width);
        for (i = 0; i < 7; i++)
            for (j = 0; j < 3; j++)
                bp_put(&bp, p->inter_mode[i][j], width);
        for (i = 0; i < 4; i++)
            for (j = 0; j < 2; j++)
                bp_put(&bp, p->interp_filter[i][j], width);
        bp_put(&bp, 0, 11 * width);

        put_coef(&bp, p, 0, width);
        put_coef(&bp, p, 1, width);

        /* uv_mode: never updated in VP9 */
        bp_put(&bp, 0, 27 * width);
        bp_put(&bp, 0, 5 * width);
        bp_put(&bp, 0, 27 * width);
        bp_put(&bp, 0, 5 * width);
        bp_put(&bp, 0, 27 * width);
        bp_put(&bp, 0, 5 * width);
        bp_put(&bp, 0, 9 * width);
        for (i = 0; i < 23; i++)
            bp_put(&bp, width == 1 ? 0 : 0xFF, width);

        for (i = 0; i < 3; i++)
            bp_put(&bp, p->mv.joint[i], width);
        for (i = 0; i < 2; i++)
            bp_put(&bp, p->mv.sign[i], width);
        for (i = 0; i < 2; i++)
            for (j = 0; j < 10; j++)
                bp_put(&bp, p->mv.classes[i][j], width);
        for (i = 0; i < 2; i++)
            bp_put(&bp, p->mv.class0_bit[i], width);
        for (i = 0; i < 2; i++)
            for (j = 0; j < 10; j++)
                bp_put(&bp, p->mv.bits[i][j], width);
        for (i = 0; i < 2; i++)
            for (j = 0; j < 2; j++)
                for (k = 0; k < 3; k++)
                    bp_put(&bp, p->mv.class0_fr[i][j][k], width);
        for (i = 0; i < 2; i++)
            for (j = 0; j < 3; j++)
                bp_put(&bp, p->mv.fr[i][j], width);
        for (i = 0; i < 2; i++)
            bp_put(&bp, p->mv.class0_hp[i], width);
        for (i = 0; i < 2; i++)
            bp_put(&bp, p->mv.hp[i], width);
        if (width == 1) {
            bp_put(&bp, 0, 11);
            bp_put(&bp, 0, 128);
        } else {
            bp_put(&bp, 0, 27 * 8);
        }
    }
    bp_align(&bp, 128);
}

/* ------------------------------------------------------------- state */

void v381_vp9_reset(V381_Vp9State *s)
{
    v_zero(s, sizeof(*s));
    s->segid_flag = 1;              /* MPP hw_ctx->last_segid_flag = 1 */
}

/* ref_frame_map[] slot holding frame_refs[i]'s surface, or -1. */
static int ref_slot(const V383_DXVA_PicParams_VP9 *pp, unsigned int i)
{
    unsigned int s;

    if (V383_VP9_NO_SURFACE(pp->frame_refs[i]))
        return -1;
    for (s = 0; s < 8; s++)
        if (!V383_VP9_NO_SURFACE(pp->ref_frame_map[s]) &&
            V383_PIC_INDEX(pp->ref_frame_map[s]) == V383_PIC_INDEX(pp->frame_refs[i]))
            return (int)s;
    return -1;
}

/* ------------------------------------------------------------- build */

int v381_vp9_build(const V381_Vp9Input *in, V383_RegFile *rf)
{
    const V383_DXVA_PicParams_VP9 *pp = in->pp;
    V381_Vp9State *s = in->state;
    V381_Vp9CompHdr *h;
    unsigned int cur, i, ctx, intra, err, refresh, last_prob, valid_ctx, uh, update_map;
    unsigned int y_size, colmv_cur, colmv_prev, poc, pixels, timeout, ref[3], has_ref[3];
    unsigned int last_map, cur_map, v;
    int rc;

    if (!pp || !s || !in->aux_cpu || !in->surfaces || !rf || !in->stream_cpu)
        return V383_E_INVALID;
    /* profile 0 (8 bit) and profile 2 (10 bit), 4:2:0 (profiles 1 and 3
     * are 4:2:2/4:4:0/4:4:4); 12 bit is not decoded */
    if ((pp->profile != 0 && pp->profile != 2) || pp->BitDepthMinus8Luma != pp->BitDepthMinus8Chroma ||
        (pp->BitDepthMinus8Luma != 0 && pp->BitDepthMinus8Luma != 2) ||
        (pp->profile == 0 && pp->BitDepthMinus8Luma))
        return V383_E_UNSUPPORTED;
    if ((unsigned long long)in->hor_stride * 8 < (unsigned long long)pp->width * (8 + pp->BitDepthMinus8Luma))
        return V383_E_INVALID;
    if (!pp->width || !pp->height || pp->width > 8192 || pp->height > 8192)
        return V383_E_INVALID;
    if (DIV_UP(pp->width, 64u) * DIV_UP(pp->height, 64u) * 32 > V381_VP9_SEGID_BYTES)
        return V383_E_UNSUPPORTED;
    if ((pp->width < V381_VP9_MIN_SIZE || pp->height < V381_VP9_MIN_SIZE) &&
        !(in->options & V381_VP9_OPT_ALLOW_TINY))
        return V383_E_UNSUPPORTED;
    if (pp->log2_tile_cols > 6 || pp->log2_tile_rows > 2)
        return V383_E_INVALID;
    cur = V383_PIC_INDEX(pp->CurrPic);
    if (cur >= in->num_surfaces || cur >= 128)
        return V383_E_INVALID;
    if ((in->hor_stride & 15) || (in->ver_stride & 7))
        return V383_E_INVALID;
    uh = pp->uncompressed_header_size_byte_aligned;
    if (!uh || uh >= in->stream_len)
        return V383_E_STREAM;

    h = &s->hdr;
    rc = v381_vp9_read_compressed_header(pp, in->stream_cpu, in->stream_len, h);
    if (rc)
        return rc;

    intra = is_intra(pp);
    err = V383_VP9_ERROR_RESILIENT(pp);
    ctx = V383_VP9_FRAME_CTX_IDX(pp);
    refresh = err ? 0 : V383_VP9_REFRESH_CTX(pp);
    for (i = 0; i < 3; i++) {
        has_ref[i] = !intra && !V383_VP9_NO_SURFACE(pp->frame_refs[i]) &&
                     V383_PIC_INDEX(pp->frame_refs[i]) < in->num_surfaces;
        ref[i] = has_ref[i] ? V383_PIC_INDEX(pp->frame_refs[i]) : cur;
    }

    /* MPP's frame numbers: 1.. 0xffff, then 1 again */
    poc = s->poc + 1 > 0xFFFF ? 1 : s->poc + 1;
    s->poc = poc;

    /* ---- auxiliary buffer */
    if (!s->tables_written) {
        v383_vp9_write_probs(&v383_vp9_default_probs, in->aux_cpu + V381_VP9_AUX_DEFPROB_OFF);
        s->tables_written = 1;
    }
    v381_vp9_write_delta(pp, h, in->aux_cpu + V381_VP9_AUX_DELTA_OFF);

    /* frame contexts: setup_past_independence(), as vdpu383_vp9.c */
    if (intra || err) {
        unsigned int reset = V383_VP9_RESET_CTX(pp);

        if (!V383_VP9_FRAME_TYPE(pp) || err || reset == 3 || (in->options & V381_VP9_OPT_MPP_INTRA_RESET)) {
            for (i = 0; i < 4; i++)
                s->ctx_valid[i] = 0;
        } else if (reset == 2) {
            s->ctx_valid[ctx] = 0;
        }
        ctx = 0;
    }
    valid_ctx = s->ctx_valid[ctx];
    last_prob = valid_ctx ? V381_VP9_AUX_CTX_OFF(ctx) : V381_VP9_AUX_DEFPROB_OFF;
    if (valid_ctx && V383_VP9_FRAME_TYPE(pp) && V383_VP9_INTRA_ONLY(pp) && !err &&
        (in->options & V381_VP9_OPT_INTRA_DEFAULT_COEF)) {
        /* context 0, with skip and tx (bytes 58..72) and the coefficient
         * probabilities (176..2223) of the default table (the layout of
         * v383_vp9_write_probs()) */
        unsigned char *hy = in->aux_cpu + V381_VP9_AUX_HYBRID_OFF;
        const unsigned char *c0 = in->aux_cpu + V381_VP9_AUX_CTX_OFF(0);
        const unsigned char *df = in->aux_cpu + V381_VP9_AUX_DEFPROB_OFF;

        for (i = 0; i < V381_VP9_DELTA_BYTES; i++)
            hy[i] = ((i >= 58 && i <= 72) || (i >= 176 && i <= 2223)) ? df[i] : c0[i];
        last_prob = V381_VP9_AUX_HYBRID_OFF;
    }

    /* segment maps: register 168 the previous one, 169 the one this frame
     * writes (MPP's swap); the previous one cleared where the
     * specification has no previous map (vdpu383_vp9.c, trac3849) */
    last_map = s->segid_flag ? 1u : 0u;
    cur_map = !last_map;
    if ((intra || err || pp->width != s->last_width || pp->height != s->last_height) &&
        !(s->segid_zero & (1u << last_map))) {
        unsigned int *mp = (unsigned int *)(in->aux_cpu + V381_VP9_AUX_SEGID_OFF(last_map));
        unsigned int n = V381_VP9_SEGID_BYTES / 4;

        while (n--)
            *mp++ = 0;
        s->segid_zero |= (unsigned char)(1u << last_map);
    }
    s->segid_zero &= (unsigned char)~(1u << cur_map);
    update_map = (V383_VP9_SEG_ENABLED(pp) && V383_VP9_SEG_UPDATE_MAP(pp)) || pp->width != s->last_width ||
                 pp->height != s->last_height || intra || err;

    /* ---- registers */
    v_zero(rf, sizeof(*rf));

    reg_set(rf, 9, 2);                                  /* dec_mode: VP9 */
    reg_set(rf, 11, (1u << 1) | (1u << 5) | (1u << 6) | (1u << 24));
                                                        /* dec_clkgate_e, dec_timeout_e, buf_empty_en, pix_range_det_e */
    reg_set(rf, 12, ((in->options & V381_VP9_OPT_COLMV_RAW) ? 0 : (1u << 1)) | (1u << 7));
                                                        /* colmv_compress_en, wait_reset_en */
    reg_set(rf, 13, 1u | (!V383_VP9_FRAME_TYPE(pp) ? (1u << 24) : 0));
                                                        /* timeout_mode, cur_pic_is_idr */
    reg_set(rf, 16, v381_vp9_stream_read_len(in->stream_len));
    y_size = in->hor_stride * in->ver_stride;
    reg_set(rf, 18, in->hor_stride >> 4);
    reg_set(rf, 19, in->hor_stride >> 4);
    reg_set(rf, 20, y_size >> 4);
    reg_set(rf, 26, 0xFFFEFu | (1u << 31));            /* MPP's RK3588 block gating, reg_cfg_gating_en */
    reg_set(rf, 28, (ctx + 1) | (valid_ctx ? (ctx + 1) << 4 : 0));  /* wr / rd prob idx */

    pixels = pp->width * pp->height;
    if (pixels < 1920u * 1088u)
        timeout = 0xEFFFFF;
    else if (pixels < 4096u * 2304u)
        timeout = 0x2CFFFFF;
    else if (pixels < 7680u * 4320u)
        timeout = 0x4FFFFFF;
    else
        timeout = 0xFFFFFFFF;
    reg_set(rf, 32, timeout);
    rf->core_timeout = timeout;

    /* 64: compressed header offset 0 (the decoder reads the headers) */
    reg_set(rf, 64, 0);
    reg_set(rf, 65, poc);

    /* the previous frame's segmentation features */
    for (i = 0; i < 8; i++) {
        unsigned int fm = s->last_feature_mask[i];

        v = ((fm & 1) << 1) | (((unsigned int)s->last_feature_data[i][0] & 0x1FF) << 2) |
            (((fm >> 1) & 1) << 11) | (((unsigned int)s->last_feature_data[i][1] & 0x7F) << 12) |
            (((fm >> 2) & 1) << 19) | (((unsigned int)s->last_feature_data[i][2] & 3) << 20) |
            (((fm >> 3) & 1) << 22);
        if (i == 0)
            v |= s->last_abs_delta;
        reg_set(rf, 67 + i, v);
    }

    /* an intra frame: no previous segmentation, "previous frame intra" */
    if (intra) {
        s->last_seg_enabled = 0;
        v = 0;
    } else {
        v = ((unsigned int)s->last_mode_deltas[0] & 0x7F) | (((unsigned int)s->last_mode_deltas[1] & 0x7F) << 7);
    }
    v |= (update_map << 15) | ((unsigned int)s->last_seg_enabled << 16) | ((unsigned int)s->last_show_frame << 17) |
         ((intra ? 1u : s->last_intra_only) << 18) |
         ((pp->width == s->last_width && pp->height == s->last_height) << 19);
    reg_set(rf, 75, v);
    reg_set(rf, 76, h->tx_mode | ((unsigned int)h->reference_mode << 3));
    reg_set(rf, 78, (in->options & V381_VP9_OPT_EXACT_LASTTILE) ? in->stream_len - uh - pp->first_partition_size :
                    in->stream_len - pp->first_partition_size);

    for (i = 0; i < 3; i++) {
        int sl = ref_slot(pp, i);
        unsigned int rw = pp->width, rh = pp->height;

        if (!has_ref[i])
            continue;
        if (sl >= 0 && pp->ref_frame_coded_width[sl] && pp->ref_frame_coded_height[sl]) {
            rw = pp->ref_frame_coded_width[sl];
            rh = pp->ref_frame_coded_height[sl];
        }
        reg_set(rf, 79 + 2 * i, in->hor_stride >> 4);   /* luma, chroma strides */
        reg_set(rf, 80 + 2 * i, in->hor_stride >> 4);
        reg_set(rf, 85 + i, y_size >> 4);
        reg_set(rf, 106 + 2 * i, rw);
        reg_set(rf, 107 + 2 * i, rh);
        reg_set(rf, 88 + 2 * i, (rw << 14) / pp->width);    /* motion vector scale, Q14 */
        reg_set(rf, 89 + 2 * i, (rh << 14) / pp->height);
        reg_set(rf, 95 + i, s->surface_poc[ref[i] & 127]);
    }
    if (!intra) {
        v = 0;
        for (i = 0; i < 4; i++)
            v |= ((unsigned int)s->last_ref_deltas[i] & 0x7F) << (7 * i);
        reg_set(rf, 94, v);
    }
    reg_set(rf, 98, s->col_ref_poc ? s->col_ref_poc : poc);
    if (V383_VP9_SHOW_FRAME(pp))
        s->col_ref_poc = poc;
    reg_set(rf, 99, valid_ctx ? s->prob_ref_poc[ctx] : 0);
    reg_set(rf, 100, update_map ? 0 : s->segid_ref_poc);

    /* probability update control */
    v = (1u << 20) |                                    /* prob_update_en */
        ((!err && !V383_VP9_PARALLEL_MODE(pp)) << 21) | /* refresh_en: backward adaptation */
        (refresh << 22) |                               /* prob_save_en */
        (intra << 23) |
        ((!intra && h->tx_mode == 4) << 24) |           /* txfmmode_rfsh_en */
        (1u << 25) | (1u << 26) | (1u << 27) |          /* ref_mode, single_ref, comp_ref rfsh */
        ((!intra && pp->interp_filter == V383_VP9_SWITCHABLE) << 28) |
        (V383_VP9_ALLOW_HP_MV(pp) << 29) |
        ((unsigned int)s->last_intra_only << 30);       /* last_key_frame_flag */
    reg_set(rf, 103, v);

    reg_set(rf, 128, in->stream_dma);
    reg_set(rf, 129, in->stream_dma);
    reg_set(rf, 130, in->surfaces[cur].dma);
    colmv_cur = s->frames ? !s->colmv_last : 0;
    colmv_prev = s->frames ? s->colmv_last : colmv_cur;
    if (in->options & V381_VP9_OPT_SURFACE_COLMV) {
        /* hal_vp9d_vdpu34x.c: pre_mv moves to the previous frame's only
         * when this frame may use it; the first frame reads its own */
        unsigned int mine = in->surfaces[cur].colmv_dma;

        if (!intra && !err && s->last_show_frame && s->mv_base)
            s->pre_mv = s->mv_base;
        if (!s->pre_mv)
            s->pre_mv = mine;
        reg_set(rf, 131, mine);
        reg_set(rf, 170, s->pre_mv);
        for (i = 0; i < 3; i++)
            reg_set(rf, 181 + i, has_ref[i] ? in->surfaces[ref[i]].colmv_dma : mine);
        s->mv_base = mine;
    } else {
        reg_set(rf, 131, in->colmv_dma[colmv_cur]);
        reg_set(rf, 170, in->colmv_dma[colmv_prev]);
        for (i = 0; i < 3; i++)
            reg_set(rf, 181 + i, in->colmv_dma[colmv_prev]);
    }
    if (in->options & V381_VP9_OPT_CLEAR_COUNTS)
        v_zero(in->aux_cpu + V381_VP9_AUX_COUNT_OFF, V381_VP9_COUNT_BYTES);
    reg_set(rf, 132, in->surfaces[cur].dma);
    v381_set_rcb(rf, in->rcb_dma, pp->width, pp->height);

    reg_set(rf, 160, in->aux_dma + V381_VP9_AUX_DELTA_OFF);
    reg_set(rf, 162, in->aux_dma + last_prob);
    for (i = 0; i < 3; i++) {
        reg_set(rf, 164 + i, in->surfaces[ref[i]].dma);
    }
    reg_set(rf, 167, in->aux_dma + V381_VP9_AUX_COUNT_OFF);
    reg_set(rf, 168, in->aux_dma + V381_VP9_AUX_SEGID_OFF(last_map));
    reg_set(rf, 169, in->aux_dma + V381_VP9_AUX_SEGID_OFF(cur_map));
    reg_set(rf, 172, in->aux_dma + ((refresh || (in->options & V381_VP9_OPT_MPP_UPDATE_BUF)) ?
                                    V381_VP9_AUX_CTX_OFF(ctx) : V381_VP9_AUX_SCRATCH_OFF));

    /* what MPP writes: the common, parameter and address blocks, whole */
    mask_range(rf, 8, 32);
    mask_range(rf, 64, 112);
    mask_range(rf, 128, 142);
    mask_range(rf, 160, 197);

    /* ---- what the next frame needs to know of this one (MPP ls_info) */
    if (!valid_ctx) {
        if (refresh)
            s->ctx_valid[ctx] = 1;
        s->prob_ref_poc[ctx] = poc;
    }
    if (!V383_VP9_PARALLEL_MODE(pp))
        s->prob_ref_poc[ctx] = poc;
    if (update_map) {
        s->segid_ref_poc = poc;
        s->segid_flag = !s->segid_flag;
    }
    s->colmv_last = (unsigned char)colmv_cur;
    s->surface_poc[cur & 127] = poc;
    s->last_abs_delta = (unsigned char)V383_VP9_SEG_ABS_DELTA(pp);
    for (i = 0; i < 4; i++)
        s->last_ref_deltas[i] = pp->ref_deltas[i];
    for (i = 0; i < 2; i++)
        s->last_mode_deltas[i] = pp->mode_deltas[i];
    for (i = 0; i < 8; i++) {
        s->last_feature_mask[i] = pp->stVP9Segments.feature_mask[i];
        s->last_feature_data[i][0] = pp->stVP9Segments.feature_data[i][0];
        s->last_feature_data[i][1] = pp->stVP9Segments.feature_data[i][1];
        s->last_feature_data[i][2] = pp->stVP9Segments.feature_data[i][2];
    }
    if (!s->last_seg_enabled)
        s->last_seg_enabled = (unsigned char)V383_VP9_SEG_ENABLED(pp);
    s->last_show_frame = (unsigned char)V383_VP9_SHOW_FRAME(pp);
    s->last_width = pp->width;
    s->last_height = pp->height;
    s->last_intra_only = (unsigned char)intra;
    if (s->frames < 255)
        s->frames++;
    return V383_OK;
}
