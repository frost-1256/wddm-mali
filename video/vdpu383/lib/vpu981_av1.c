/*
 * vpu981_av1.c - DXVA AV1 picture -> register file of the RK3588's AV1
 * decoder (VPU981)
 *
 * Ported from mainline Linux (GPL-2.0-only):
 *
 *   drivers/media/platform/verisilicon/rockchip_vpu981_hw_av1_dec.c
 *       Copyright (c) 2023, Collabora, Benjamin Gaignard
 *       every rockchip_vpu981_av1_dec_set_*() function, the run setup and
 *       rockchip_vpu981_postproc_enable(), in that order and with their
 *       quirks (the swapped ver/hor scale names, "> 0" where a reference
 *       index is looked up, segment feature values clamped after abs(),
 *       the stale register fields a frame does not write)
 *   rockchip_av1_filmgrain.c (GPL-2.0-only OR Apache-2.0)
 *       the grain blocks (v981_luma_grain(), v981_chroma_grain())
 *   rockchip_av1_entropymode.c (BSD-2-Clause, AOM tables) -> vpu981_av1_cdf.c
 *   hantro.h / hantro_hw.h: hantro_reg_write() is a read-modify-write of
 *       the hardware register, so V981_Av1State keeps the register file as
 *       the decoder was left (a field not written keeps its old value, as
 *       on the hardware); hantro_av1_mv_size()
 *
 * Where DXVA takes the place of the V4L2 controls:
 *
 * - reference_frame_ts[] / frame_refs[]: a reference is the surface
 *   RefFrameMapTextureIndex[frame_refs[i].Index] (Index is the slot, the
 *   trap the VDPU383 builder fell into once); what mainline remembers per
 *   frame_refs entry (sizes, frame type, order hint, its OrderHints[]) is
 *   kept per surface (V383_Av1State, the VDPU383 builder's).
 * - cdfs_last[slot]: kept per surface. A frame's refreshed slots all name
 *   its surface in later frames' RefFrameMapTextureIndex, and mainline
 *   stores the same CDFs in every refreshed slot, so the two are the same
 *   thing; refresh_frame_flags is not needed. Where mainline falls back to
 *   frame_refs[0] for a missing reference, the first valid surface is used.
 * - skip_mode_frame[]: derived (v383_av1_derive(), spec 5.9.22).
 * - tile_size_bytes: from the gaps between consecutive tiles' data.
 * - cdef secondary strengths: DXVA has the coded value (0..3), V4L2 the
 *   spec's (3 -> 4), which mainline maps back to 3: the coded value.
 * - restoration unit sizes: DXVA log2_restoration_unit_size - 5.
 * - film grain: DXVA's fields are the coded ones mainline gets (plus_128
 *   coefficients, raw multipliers and offsets).
 * - The CAPTURE format (dst_fmt) is V981_Av1Input.pic_width/pic_height and
 *   out_stride; NV12 for 8 bit, P010 for 10 bit.
 * - The buffers mainline allocates per context are at fixed offsets in one
 *   auxiliary buffer (V981_AUX_*); the column buffers are laid out for the
 *   frame at hand, as mainline sizes them.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#include "vpu981_av1.h"
#include "vpu981_av1_cdf.h"
#include "vpu981_av1_regs.h"

#define ALIGN_UP(x, a)  (((x) + (a) - 1) & ~((a) - 1))
#define DIV_UP(x, d)    (((x) + (d) - 1) / (d))

#define AV1_DEC_MODE                17
#define GLOBAL_MODEL_SIZE           2048
#define AV1_TILE_INFO_SIZE          (V981_AV1_MAX_TILES * 16)
#define AV1_REF_SCALE_SHIFT         14
#define MAX_FRAME_DISTANCE          31
#define AV1_PRIMARY_REF_NONE        7
#define SUPERRES_SCALE_DENOMINATOR_MIN 9
#define SCALE_NUMERATOR             8
#define RS_SUBPEL_BITS              6
#define RS_SCALE_SUBPEL_BITS        14
#define RS_SCALE_SUBPEL_MASK        ((1 << RS_SCALE_SUBPEL_BITS) - 1)
#define RS_SCALE_EXTRA_BITS         (RS_SCALE_SUBPEL_BITS - RS_SUBPEL_BITS)
#define DIV_LUT_PREC_BITS           14
#define DIV_LUT_BITS                8
#define DIV_LUT_NUM                 (1 << DIV_LUT_BITS)
#define WARP_PARAM_REDUCE_BITS      6
#define WARPEDMODEL_PREC_BITS       16

/* V4L2 names of the reference frames (LAST = 1 .. ALTREF = 7) and segment
 * features, as mainline uses them */
#define REF_LAST        1
#define REF_LAST2       2
#define REF_LAST3       3
#define REF_GOLDEN      4
#define REF_BWDREF      5
#define REF_ALTREF2     6
#define REF_ALTREF      7
#define LST_BUF_IDX     0
#define LST2_BUF_IDX    1
#define GLD_BUF_IDX     3
#define BWD_BUF_IDX     4
#define ALT2_BUF_IDX    5
#define ALT_BUF_IDX     6
#define SEG_LVL_ALT_Q       0
#define SEG_LVL_ALT_LF_Y_V  1
#define SEG_LVL_ALT_LF_Y_H  2
#define SEG_LVL_ALT_LF_U    3
#define SEG_LVL_ALT_LF_V    4
#define SEG_LVL_REF_FRAME   5
#define SEG_LVL_REF_SKIP    6
#define SEG_LVL_REF_GLOBALMV 7
#define SEG_LVL_MAX         8

/* rockchip_vpu981_av1_get_hardware_tx_mode() */
#define ROCKCHIP_AV1_TX_MODE_ONLY_4X4   0
#define ROCKCHIP_AV1_TX_MODE_32x32      3
#define ROCKCHIP_AV1_TX_MODE_SELECT     4

/* struct rockchip_av1_film_grain, in the auxiliary buffer */
#define FG_SCALING_LUT_Y    0
#define FG_SCALING_LUT_CB   256
#define FG_SCALING_LUT_CR   512
#define FG_LUMA_BLOCK       768         /* s16 [4096] */
#define FG_CHROMA_BLOCK     (768 + 8192) /* s16 [2048] */
#define FG_BYTES            (768 + 8192 + 4096)

typedef char v981_check_cdfs[(sizeof(struct av1cdfs) == V981_AV1_CDFS_BYTES &&
                              sizeof(struct mvcdfs) == V981_AV1_MVCDFS_BYTES) ? 1 : -1];
typedef char v981_check_aux[(V981_AUX_FILM_GRAIN + ALIGN_UP(FG_BYTES, 2048) <= V981_AUX_PROB_TBL &&
                             V981_AUX_PROB_TBL + ALIGN_UP(V981_AV1_CDFS_BYTES, 2048) <= V981_AUX_PROB_TBL_OUT &&
                             V981_AUX_PROB_TBL_OUT + ALIGN_UP(V981_AV1_CDFS_BYTES, 2048) <= V981_AUX_COLS) ? 1 : -1];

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

static int v_abs(int v)
{
    return v < 0 ? -v : v;
}

static int v_clamp(int v, int lo, int hi)
{
    return v < lo ? lo : v > hi ? hi : v;
}

static void put_s32(unsigned char *p, int v)
{
    unsigned int u = (unsigned int)v;

    p[0] = (unsigned char)u;
    p[1] = (unsigned char)(u >> 8);
    p[2] = (unsigned char)(u >> 16);
    p[3] = (unsigned char)(u >> 24);
}

static void put_s16(unsigned char *p, int v)
{
    unsigned int u = (unsigned int)v;

    p[0] = (unsigned char)u;
    p[1] = (unsigned char)(u >> 8);
}

/* --------------------------------------------------------- the context */

/* One frame's build: mainline's ctx, ctrls and hantro_dev in one place. */
typedef struct Ctx {
    const V981_Av1Input *in;
    const V383_DXVA_PicParams_AV1 *pp;
    V981_Av1State *s;
    V383_Av1Hdr h;              /* v383_av1_derive(): slots, skip refs, coded width */
    unsigned int *regs;         /* the state's register file */
    unsigned int written[V383_MASK_WORDS];
    unsigned int bit_depth;
    unsigned int cur;           /* the current surface */
    unsigned int width, height; /* frame_width_minus_1 + 1, frame_height_minus_1 + 1 */
    unsigned int cols, rows;
    unsigned int tile_size_bytes;
    unsigned int er;            /* error_resilient_mode (V981_Av1Input.error_resilient) */
    int tile_of[V981_AV1_MAX_TILES];    /* tile id -> index into in->tiles */
} Ctx;

static void mark(Ctx *c, unsigned int r)
{
    c->written[r / 32] |= 1u << (r % 32);
}

/* hantro_reg_write(): the field (b, s, m) of register b */
static void v981_wr(Ctx *c, unsigned int b, unsigned int s, unsigned int m, unsigned int val)
{
    unsigned int i = (b == 394) ? V981_REG_SLOT_394 : b;
    unsigned int v = c->regs[i];

    v &= ~(m << s);
    v |= (val & m) << s;
    c->regs[i] = v;
    mark(c, i);
}

/* hantro_write_addr() */
static void v981_addr(Ctx *c, unsigned int r, unsigned int dma)
{
    c->regs[r] = dma;
    mark(c, r);
}

#define WR(c, field, val)   v981_wr((c), field, (unsigned int)(val))

static unsigned int frame_type(const Ctx *c)
{
    return V383_AV1_FRAME_TYPE(c->pp);
}

static int is_intra(unsigned int type)
{
    return type == V383_AV1_KEY_FRAME || type == V383_AV1_INTRA_ONLY_FRAME;
}

/* ----------------------------------------------------- buffer geometry */

/*
 * The decoder's own picture is 4x4 tiled; a row of its luma (and of its
 * interleaved chroma) takes the row's bits rounded up to 128, as MPP
 * sizes it (mpp/hal/vpu/av1d/hal_av1d_vdpu.c, vdpu_av1d_setup_tile_bufs():
 * out_w = MPP_ALIGN(dxva->max_width * dxva->bitdepth, 16 * 8) / 8;
 * luma_size = out_w * out_h; the chroma at luma_size). Mainline
 * (rockchip_vpu981_av1_dec_luma_size()) takes width * bit_depth / 8
 * unrounded: the same for 8 bit and for widths where width * 10 is a
 * multiple of 128, too small otherwise. Board 2026-12-21: 10-bit 352x288
 * (440 bytes a row, the decoder writes 448) mismatched on every frame,
 * 320x240 (400 bytes, already aligned) matched.
 */
unsigned int v981_av1_ref_row_bytes(unsigned int pic_width, unsigned int bit_depth)
{
    return ALIGN_UP(pic_width * bit_depth, 128u) / 8;
}

static unsigned int luma_size(const V981_Av1Input *in, unsigned int bd)
{
    return v981_av1_ref_row_bytes(in->pic_width, bd) * in->pic_height;
}

static unsigned int chroma_size(const V981_Av1Input *in, unsigned int bd)
{
    return ALIGN_UP(luma_size(in, bd) * 3 / 2, 64u);
}

static unsigned int mv_size(unsigned int w, unsigned int h)
{
    unsigned int sbs = DIV_UP(w, 64u) * DIV_UP(h, 64u);

    return ALIGN_UP(sbs * 384, 16u) * 2 + 512;
}

unsigned int v981_av1_ref_size(unsigned int pic_width, unsigned int pic_height, unsigned int bit_depth)
{
    unsigned int l = v981_av1_ref_row_bytes(pic_width, bit_depth) * pic_height;

    return ALIGN_UP(ALIGN_UP(l * 3 / 2, 64u) + mv_size(pic_width, pic_height), 4096u);
}

unsigned int v981_av1_out_size(unsigned int out_stride, unsigned int pic_height)
{
    return ALIGN_UP(out_stride * pic_height * 3 / 2, 4096u);
}

/* rockchip_vpu981_av1_dec_tiles_reallocate()'s sizes */
static unsigned int cols_size(unsigned int frame_height, unsigned int bd, unsigned int tile_cols)
{
    unsigned int height = ALIGN_UP(frame_height, 64u);
    unsigned int height_in_sb = height / 64;
    unsigned int stripe_num = ((height + 8) + 63) / 64;
    unsigned int n = 0;

    n += ALIGN_UP(height * 12 * bd / 8, 128u) * tile_cols;
    n += ALIGN_UP(height * 2 * 16 / 4, 128u) * tile_cols;
    n += ALIGN_UP(height_in_sb * 44 * bd * 16 / 8, 128u) * tile_cols;
    n += ALIGN_UP(height_in_sb * (3040 + 1280), 128u) * tile_cols;
    n += ALIGN_UP(stripe_num * 1536 * bd / 8, 128u) * tile_cols;
    return n;
}

unsigned int v981_av1_aux_size(unsigned int width, unsigned int height, unsigned int bit_depth)
{
    unsigned int cols = DIV_UP(width, 64u);

    if (cols > 64)
        cols = 64;
    if (bit_depth < 8)
        bit_depth = 8;
    return ALIGN_UP(V981_AUX_COLS + cols_size(height, bit_depth, cols), 4096u);
}

unsigned int v981_av1_tile_size_bytes(const V383_DXVA_Tile_AV1 *tiles, unsigned int num_tiles)
{
    /* Inside a tile group the gap before every tile but the first is its
     * size field (TileSizeBytes); between two tile groups it is an OBU
     * header and more. The gap seen most often wins, the larger on a tie;
     * none at all (a host that packs the tiles, or one tile per group):
     * 0, and the caller's default. */
    unsigned int i, n[5] = { 0, 0, 0, 0, 0 }, best = 0;

    for (i = 0; i + 1 < num_tiles; i++) {
        unsigned int end = tiles[i].DataOffset + tiles[i].DataSize;
        unsigned int gap;

        if (tiles[i + 1].DataOffset < end)
            continue;
        gap = tiles[i + 1].DataOffset - end;
        if (gap >= 1 && gap <= 4)
            n[gap]++;
    }
    for (i = 1; i <= 4; i++)
        if (n[i] && n[i] >= n[best])
            best = i;
    return best;
}

/* -------------------------------------------------------- references */

/* rockchip_vpu981_get_frame_index(): the surface of reference ref (0 =
 * LAST), or -1 */
static int frame_index(const Ctx *c, int ref)
{
    unsigned int slot, sf;

    if (ref < 0 || ref >= 7)
        return -1;
    slot = c->pp->frame_refs[ref].Index;
    if (slot >= 8)
        return -1;
    sf = c->pp->RefFrameMapTextureIndex[slot];
    if (sf >= c->in->num_surfaces || sf >= V383_AV1_MAX_SURFACES || sf == c->cur || !c->s->v383.surf[sf].valid)
        return -1;
    return (int)sf;
}

static int order_hint_of(const Ctx *c, int ref)
{
    int idx = frame_index(c, ref);

    return idx >= 0 ? c->s->v383.surf[idx].order_hint : 0;
}

/* frame_refs[idx].order_hints[name], name LAST..ALTREF */
static int ref_hints_of(const Ctx *c, int idx, int name)
{
    return c->s->v383.surf[idx].ref_hints[name - 1];
}

static int mi_cols_of(const Ctx *c, int idx)
{
    return (int)DIV_UP(c->s->v383.surf[idx].width, 8u);
}

static int mi_rows_of(const Ctx *c, int idx)
{
    return (int)DIV_UP(c->s->v383.surf[idx].height, 8u);
}

/* mainline's frame_refs[0] where a reference is missing */
static int any_surface(const Ctx *c)
{
    unsigned int i;

    for (i = 0; i < c->in->num_surfaces && i < V383_AV1_MAX_SURFACES; i++)
        if (i != c->cur && c->s->v383.surf[i].valid)
            return (int)i;
    return (int)c->cur;
}

/* --------------------------------------------------- global motion */

static const short div_lut[DIV_LUT_NUM + 1] = {
    16384, 16320, 16257, 16194, 16132, 16070, 16009, 15948, 15888, 15828, 15768,
    15709, 15650, 15592, 15534, 15477, 15420, 15364, 15308, 15252, 15197, 15142,
    15087, 15033, 14980, 14926, 14873, 14821, 14769, 14717, 14665, 14614, 14564,
    14513, 14463, 14413, 14364, 14315, 14266, 14218, 14170, 14122, 14075, 14028,
    13981, 13935, 13888, 13843, 13797, 13752, 13707, 13662, 13618, 13574, 13530,
    13487, 13443, 13400, 13358, 13315, 13273, 13231, 13190, 13148, 13107, 13066,
    13026, 12985, 12945, 12906, 12866, 12827, 12788, 12749, 12710, 12672, 12633,
    12596, 12558, 12520, 12483, 12446, 12409, 12373, 12336, 12300, 12264, 12228,
    12193, 12157, 12122, 12087, 12053, 12018, 11984, 11950, 11916, 11882, 11848,
    11815, 11782, 11749, 11716, 11683, 11651, 11619, 11586, 11555, 11523, 11491,
    11460, 11429, 11398, 11367, 11336, 11305, 11275, 11245, 11215, 11185, 11155,
    11125, 11096, 11067, 11038, 11009, 10980, 10951, 10923, 10894, 10866, 10838,
    10810, 10782, 10755, 10727, 10700, 10673, 10645, 10618, 10592, 10565, 10538,
    10512, 10486, 10460, 10434, 10408, 10382, 10356, 10331, 10305, 10280, 10255,
    10230, 10205, 10180, 10156, 10131, 10107, 10082, 10058, 10034, 10010, 9986,
    9963,  9939,  9916,  9892,  9869,  9846,  9823,  9800,  9777,  9754,  9732,
    9709,  9687,  9664,  9642,  9620,  9598,  9576,  9554,  9533,  9511,  9489,
    9468,  9447,  9425,  9404,  9383,  9362,  9341,  9321,  9300,  9279,  9259,
    9239,  9218,  9198,  9178,  9158,  9138,  9118,  9098,  9079,  9059,  9039,
    9020,  9001,  8981,  8962,  8943,  8924,  8905,  8886,  8867,  8849,  8830,
    8812,  8793,  8775,  8756,  8738,  8720,  8702,  8684,  8666,  8648,  8630,
    8613,  8595,  8577,  8560,  8542,  8525,  8508,  8490,  8473,  8456,  8439,
    8422,  8405,  8389,  8372,  8355,  8339,  8322,  8306,  8289,  8273,  8257,
    8240,  8224,  8208,  8192,
};

/* AV1_DIV_ROUND_UP_POW2 / _SIGNED */
static long long round_pow2(long long v, int n)
{
    return (v + ((1LL << n) >> 1)) >> n;
}

static long long round_pow2_signed(long long v, int n)
{
    return v < 0 ? -round_pow2(-v, n) : round_pow2(v, n);
}

static int get_msb(unsigned int n)
{
    int k = 0;

    if (n == 0)
        return 0;
    while (n >>= 1)
        k++;
    return k;
}

static short resolve_divisor_32(unsigned int d, short *shift)
{
    int f;
    unsigned long long e;

    *shift = (short)get_msb(d);
    e = d - ((unsigned int)1 << *shift);
    if (*shift > DIV_LUT_BITS)
        f = (int)round_pow2((long long)e, *shift - DIV_LUT_BITS);
    else
        f = (int)(e << (DIV_LUT_BITS - *shift));
    if (f > DIV_LUT_NUM)
        return -1;
    *shift = (short)(*shift + DIV_LUT_PREC_BITS);
    return div_lut[f];
}

static void get_shear_params(const int *mat, long long *alpha, long long *beta, long long *gamma,
                             long long *delta)
{
    short shift;
    short y;
    long long gv, dv;

    if (mat[2] <= 0)
        return;

    *alpha = v_clamp(mat[2] - (1 << WARPEDMODEL_PREC_BITS), -32768, 32767);
    *beta = v_clamp(mat[3], -32768, 32767);

    y = (short)(resolve_divisor_32((unsigned int)v_abs(mat[2]), &shift) * (mat[2] < 0 ? -1 : 1));

    gv = ((long long)mat[4] * (1 << WARPEDMODEL_PREC_BITS)) * y;

    *gamma = v_clamp((int)round_pow2_signed(gv, shift), -32768, 32767);

    dv = ((long long)mat[3] * mat[4]) * y;
    *delta = v_clamp(mat[5] - (int)round_pow2_signed(dv, shift) - (1 << WARPEDMODEL_PREC_BITS), -32768, 32767);

    *alpha = round_pow2_signed(*alpha, WARP_PARAM_REDUCE_BITS) * (1 << WARP_PARAM_REDUCE_BITS);
    *beta = round_pow2_signed(*beta, WARP_PARAM_REDUCE_BITS) * (1 << WARP_PARAM_REDUCE_BITS);
    *gamma = round_pow2_signed(*gamma, WARP_PARAM_REDUCE_BITS) * (1 << WARP_PARAM_REDUCE_BITS);
    *delta = round_pow2_signed(*delta, WARP_PARAM_REDUCE_BITS) * (1 << WARP_PARAM_REDUCE_BITS);
}

/* rockchip_vpu981_av1_dec_set_global_model(). DXVA's frame_refs[i].wmmat
 * and wmtype are gm_params and GmType of reference LAST + i. */
static void set_global_model(Ctx *c)
{
    unsigned char *dst = c->in->aux_cpu + V981_AUX_GLOBAL_MODEL;
    int ref_frame, i;

    v_zero(dst, GLOBAL_MODEL_SIZE);
    for (ref_frame = 0; ref_frame < 7; ++ref_frame) {
        const int *p = c->pp->frame_refs[ref_frame].wmmat;
        long long alpha = 0, beta = 0, gamma = 0, delta = 0;

        for (i = 0; i < 6; ++i) {
            if (i == 2)
                put_s32(dst, p[3]);
            else if (i == 3)
                put_s32(dst, p[2]);
            else
                put_s32(dst, p[i]);
            dst += 4;
        }

        if (V383_AV1_WM_TYPE(c->pp->frame_refs[ref_frame]) <= 3)     /* <= AFFINE */
            get_shear_params(p, &alpha, &beta, &gamma, &delta);

        put_s16(dst, (int)alpha);
        dst += 2;
        put_s16(dst, (int)beta);
        dst += 2;
        put_s16(dst, (int)gamma);
        dst += 2;
        put_s16(dst, (int)delta);
        dst += 2;
    }

    v981_addr(c, AV1_GLOBAL_MODEL, c->in->aux_dma + V981_AUX_GLOBAL_MODEL);
}

/* ------------------------------------------------------------- tiles */

static int tile_log2(int target)
{
    int k;

    for (k = 0; (1 << k) < target; k++)
        ;
    return k;
}

/* rockchip_vpu981_av1_dec_set_tile_info(); group_entry[tile_id] is the
 * DXVA tile at row tile_id / cols, column tile_id % cols */
static void set_tile_info(Ctx *c)
{
    int cols = (int)c->cols, rows = (int)c->rows;
    int context_update_y = 0, context_update_x = 0, context_update_tile_id = 0;
    unsigned char *dst = c->in->aux_cpu + V981_AUX_TILE_INFO;
    unsigned char *dst_end = dst + AV1_TILE_INFO_SIZE;
    unsigned int base = c->in->tiles[c->tile_of[0]].DataOffset;
    int tile0, tile1;

    if (cols) {
        context_update_y = c->pp->tiles.context_update_id / cols;
        context_update_x = c->pp->tiles.context_update_id % cols;
        context_update_tile_id = context_update_x * rows + context_update_y;
    }

    v_zero(dst, AV1_TILE_INFO_SIZE);

    for (tile0 = 0; tile0 < cols; tile0++) {
        for (tile1 = 0; tile1 < rows; tile1++) {
            const V383_DXVA_Tile_AV1 *t = &c->in->tiles[c->tile_of[tile1 * cols + tile0]];
            unsigned int start, end;
            unsigned int y0 = c->pp->tiles.heights[tile1];
            unsigned int x0 = c->pp->tiles.widths[tile0];

            if (dst + 16 > dst_end)
                break;

            /* tile size in SB units (width,height) */
            *dst++ = (unsigned char)x0;
            *dst++ = 0;
            *dst++ = 0;
            *dst++ = 0;
            *dst++ = (unsigned char)y0;
            *dst++ = 0;
            *dst++ = 0;
            *dst++ = 0;

            /* tile start position */
            start = t->DataOffset - base;
            *dst++ = (unsigned char)(start & 255);
            *dst++ = (unsigned char)((start >> 8) & 255);
            *dst++ = (unsigned char)((start >> 16) & 255);
            *dst++ = (unsigned char)((start >> 24) & 255);

            /* number of bytes in tile data */
            end = start + t->DataSize;
            *dst++ = (unsigned char)(end & 255);
            *dst++ = (unsigned char)((end >> 8) & 255);
            *dst++ = (unsigned char)((end >> 16) & 255);
            *dst++ = (unsigned char)((end >> 24) & 255);
        }
        if (dst + 16 > dst_end)
            break;
    }

    WR(c, av1_multicore_expect_context_update, !!(context_update_x == 0));
    WR(c, av1_tile_enable, !!((cols > 1) || (rows > 1)));
    WR(c, av1_num_tile_cols_8k, cols);
    WR(c, av1_num_tile_rows_8k, rows);
    WR(c, av1_context_update_tile_id, context_update_tile_id);
    WR(c, av1_tile_transpose, 1);
    if (tile_log2(cols) || tile_log2(rows))
        WR(c, av1_dec_tile_size_mag, c->tile_size_bytes - 1);
    else
        WR(c, av1_dec_tile_size_mag, 3);

    v981_addr(c, AV1_TILE_BASE, c->in->aux_dma + V981_AUX_TILE_INFO);
}

/* ----------------------------------------------------- reference frames */

static int get_dist(const Ctx *c, int a, int b)
{
    int bits = (int)c->pp->order_hint_bits - 1;
    int diff, m;

    if (!c->pp->order_hint_bits)
        return 0;

    diff = a - b;
    m = 1 << bits;
    diff = (diff & (m - 1)) - (diff & m);

    return diff;
}

static void set_frame_sign_bias(Ctx *c)
{
    int i;

    if (!c->pp->order_hint_bits || is_intra(frame_type(c))) {
        for (i = 0; i < 8; i++)
            c->s->sign_bias[i] = 0;
        return;
    }
    /* Identify the nearest forward and backward references. */
    for (i = 0; i < 7; i++) {
        if (frame_index(c, i) >= 0) {
            int rel_off = get_dist(c, order_hint_of(c, i), c->pp->order_hint);

            c->s->sign_bias[i + 1] = (rel_off <= 0) ? 0 : 1;
        }
    }
}

static int set_ref(Ctx *c, int ref, int idx, int width, int height)
{
    int cur_width = (int)c->width;
    int cur_height = (int)c->height;
    int scale_width = ((width << AV1_REF_SCALE_SHIFT) + cur_width / 2) / cur_width;
    int scale_height = ((height << AV1_REF_SCALE_SHIFT) + cur_height / 2) / cur_height;
    unsigned int luma_addr, chroma_addr, mv_addr;

    switch (ref) {
    case 0:
        WR(c, av1_ref0_height, height);
        WR(c, av1_ref0_width, width);
        WR(c, av1_ref0_ver_scale, scale_width);
        WR(c, av1_ref0_hor_scale, scale_height);
        break;
    case 1:
        WR(c, av1_ref1_height, height);
        WR(c, av1_ref1_width, width);
        WR(c, av1_ref1_ver_scale, scale_width);
        WR(c, av1_ref1_hor_scale, scale_height);
        break;
    case 2:
        WR(c, av1_ref2_height, height);
        WR(c, av1_ref2_width, width);
        WR(c, av1_ref2_ver_scale, scale_width);
        WR(c, av1_ref2_hor_scale, scale_height);
        break;
    case 3:
        WR(c, av1_ref3_height, height);
        WR(c, av1_ref3_width, width);
        WR(c, av1_ref3_ver_scale, scale_width);
        WR(c, av1_ref3_hor_scale, scale_height);
        break;
    case 4:
        WR(c, av1_ref4_height, height);
        WR(c, av1_ref4_width, width);
        WR(c, av1_ref4_ver_scale, scale_width);
        WR(c, av1_ref4_hor_scale, scale_height);
        break;
    case 5:
        WR(c, av1_ref5_height, height);
        WR(c, av1_ref5_width, width);
        WR(c, av1_ref5_ver_scale, scale_width);
        WR(c, av1_ref5_hor_scale, scale_height);
        break;
    case 6:
        WR(c, av1_ref6_height, height);
        WR(c, av1_ref6_width, width);
        WR(c, av1_ref6_ver_scale, scale_width);
        WR(c, av1_ref6_hor_scale, scale_height);
        break;
    default:
        break;
    }

    luma_addr = c->in->surfaces[idx].ref_dma;
    chroma_addr = luma_addr + luma_size(c->in, c->bit_depth);
    mv_addr = luma_addr + chroma_size(c->in, c->bit_depth);

    v981_addr(c, AV1_REFERENCE_Y(ref), luma_addr);
    v981_addr(c, AV1_REFERENCE_CB(ref), chroma_addr);
    v981_addr(c, AV1_REFERENCE_MV(ref), mv_addr);

    return (scale_width != (1 << AV1_REF_SCALE_SHIFT)) || (scale_height != (1 << AV1_REF_SCALE_SHIFT));
}

static void set_sign_bias(Ctx *c, int ref, int val)
{
    switch (ref) {
    case 0: WR(c, av1_ref0_sign_bias, val); break;
    case 1: WR(c, av1_ref1_sign_bias, val); break;
    case 2: WR(c, av1_ref2_sign_bias, val); break;
    case 3: WR(c, av1_ref3_sign_bias, val); break;
    case 4: WR(c, av1_ref4_sign_bias, val); break;
    case 5: WR(c, av1_ref5_sign_bias, val); break;
    case 6: WR(c, av1_ref6_sign_bias, val); break;
    default: break;
    }
}

/* ------------------------------------------------------- segmentation */

static void set_segmentation(Ctx *c)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    int segval[8][SEG_LVL_MAX];
    unsigned int segsign = 0, preskip_segid = 0, last_active_seg = 0, i, j;
    unsigned int enabled = V383_AV1_SEG_ENABLED(pp);

    v_zero(segval, sizeof(segval));

    if (enabled && pp->primary_ref_frame < 7) {
        int idx = frame_index(c, pp->primary_ref_frame);

        if (idx >= 0) {
            unsigned int mv_addr = c->in->surfaces[idx].ref_dma + chroma_size(c->in, c->bit_depth);

            v981_addr(c, AV1_SEGMENTATION, mv_addr);
            WR(c, av1_use_temporal3_mvs, 1);
        }
    }

    WR(c, av1_segment_temp_upd_e, V383_AV1_SEG_TEMPORAL(pp));
    WR(c, av1_segment_upd_e, V383_AV1_SEG_UPDATE_MAP(pp));
    WR(c, av1_segment_e, enabled);

    WR(c, av1_error_resilient, c->er);

    if (is_intra(frame_type(c)) || c->er)
        WR(c, av1_use_temporal3_mvs, 0);

    if (enabled) {
        int s;

        for (s = 0; s < 8; s++) {
            unsigned int fe = pp->segmentation.feature_mask[s];
            const short *fd = pp->segmentation.feature_data[s];

            if (fe & (1u << SEG_LVL_ALT_Q)) {
                segval[s][SEG_LVL_ALT_Q] = v_clamp(v_abs(fd[SEG_LVL_ALT_Q]), 0, 255);
                segsign |= (unsigned int)(fd[SEG_LVL_ALT_Q] < 0) << s;
            }

            if (fe & (1u << SEG_LVL_ALT_LF_Y_V))
                segval[s][SEG_LVL_ALT_LF_Y_V] = v_clamp(v_abs(fd[SEG_LVL_ALT_LF_Y_V]), -63, 63);

            if (fe & (1u << SEG_LVL_ALT_LF_Y_H))
                segval[s][SEG_LVL_ALT_LF_Y_H] = v_clamp(v_abs(fd[SEG_LVL_ALT_LF_Y_H]), -63, 63);

            if (fe & (1u << SEG_LVL_ALT_LF_U))
                segval[s][SEG_LVL_ALT_LF_U] = v_clamp(v_abs(fd[SEG_LVL_ALT_LF_U]), -63, 63);

            if (fe & (1u << SEG_LVL_ALT_LF_V))
                segval[s][SEG_LVL_ALT_LF_V] = v_clamp(v_abs(fd[SEG_LVL_ALT_LF_V]), -63, 63);

            if (frame_type(c) && (fe & (1u << SEG_LVL_REF_FRAME)))
                segval[s][SEG_LVL_REF_FRAME]++;

            if (fe & (1u << SEG_LVL_REF_SKIP))
                segval[s][SEG_LVL_REF_SKIP] = 1;

            if (fe & (1u << SEG_LVL_REF_GLOBALMV))
                segval[s][SEG_LVL_REF_GLOBALMV] = 1;
        }
    }

    for (i = 0; i < 8; i++) {
        for (j = 0; j < SEG_LVL_MAX; j++) {
            if (pp->segmentation.feature_mask[i] & (1u << j)) {
                preskip_segid |= (j >= SEG_LVL_REF_FRAME);
                last_active_seg = last_active_seg > i ? last_active_seg : i;
            }
        }
    }

    WR(c, av1_last_active_seg, last_active_seg);
    WR(c, av1_preskip_segid, preskip_segid);

    WR(c, av1_seg_quant_sign, segsign);

    /* QP, filter level, ref frame and skip for every segment */
    WR(c, av1_quant_seg0, segval[0][SEG_LVL_ALT_Q]);
    WR(c, av1_filt_level_delta0_seg0, segval[0][SEG_LVL_ALT_LF_Y_V]);
    WR(c, av1_filt_level_delta1_seg0, segval[0][SEG_LVL_ALT_LF_Y_H]);
    WR(c, av1_filt_level_delta2_seg0, segval[0][SEG_LVL_ALT_LF_U]);
    WR(c, av1_filt_level_delta3_seg0, segval[0][SEG_LVL_ALT_LF_V]);
    WR(c, av1_refpic_seg0, segval[0][SEG_LVL_REF_FRAME]);
    WR(c, av1_skip_seg0, segval[0][SEG_LVL_REF_SKIP]);
    WR(c, av1_global_mv_seg0, segval[0][SEG_LVL_REF_GLOBALMV]);

    WR(c, av1_quant_seg1, segval[1][SEG_LVL_ALT_Q]);
    WR(c, av1_filt_level_delta0_seg1, segval[1][SEG_LVL_ALT_LF_Y_V]);
    WR(c, av1_filt_level_delta1_seg1, segval[1][SEG_LVL_ALT_LF_Y_H]);
    WR(c, av1_filt_level_delta2_seg1, segval[1][SEG_LVL_ALT_LF_U]);
    WR(c, av1_filt_level_delta3_seg1, segval[1][SEG_LVL_ALT_LF_V]);
    WR(c, av1_refpic_seg1, segval[1][SEG_LVL_REF_FRAME]);
    WR(c, av1_skip_seg1, segval[1][SEG_LVL_REF_SKIP]);
    WR(c, av1_global_mv_seg1, segval[1][SEG_LVL_REF_GLOBALMV]);

    WR(c, av1_quant_seg2, segval[2][SEG_LVL_ALT_Q]);
    WR(c, av1_filt_level_delta0_seg2, segval[2][SEG_LVL_ALT_LF_Y_V]);
    WR(c, av1_filt_level_delta1_seg2, segval[2][SEG_LVL_ALT_LF_Y_H]);
    WR(c, av1_filt_level_delta2_seg2, segval[2][SEG_LVL_ALT_LF_U]);
    WR(c, av1_filt_level_delta3_seg2, segval[2][SEG_LVL_ALT_LF_V]);
    WR(c, av1_refpic_seg2, segval[2][SEG_LVL_REF_FRAME]);
    WR(c, av1_skip_seg2, segval[2][SEG_LVL_REF_SKIP]);
    WR(c, av1_global_mv_seg2, segval[2][SEG_LVL_REF_GLOBALMV]);

    WR(c, av1_quant_seg3, segval[3][SEG_LVL_ALT_Q]);
    WR(c, av1_filt_level_delta0_seg3, segval[3][SEG_LVL_ALT_LF_Y_V]);
    WR(c, av1_filt_level_delta1_seg3, segval[3][SEG_LVL_ALT_LF_Y_H]);
    WR(c, av1_filt_level_delta2_seg3, segval[3][SEG_LVL_ALT_LF_U]);
    WR(c, av1_filt_level_delta3_seg3, segval[3][SEG_LVL_ALT_LF_V]);
    WR(c, av1_refpic_seg3, segval[3][SEG_LVL_REF_FRAME]);
    WR(c, av1_skip_seg3, segval[3][SEG_LVL_REF_SKIP]);
    WR(c, av1_global_mv_seg3, segval[3][SEG_LVL_REF_GLOBALMV]);

    WR(c, av1_quant_seg4, segval[4][SEG_LVL_ALT_Q]);
    WR(c, av1_filt_level_delta0_seg4, segval[4][SEG_LVL_ALT_LF_Y_V]);
    WR(c, av1_filt_level_delta1_seg4, segval[4][SEG_LVL_ALT_LF_Y_H]);
    WR(c, av1_filt_level_delta2_seg4, segval[4][SEG_LVL_ALT_LF_U]);
    WR(c, av1_filt_level_delta3_seg4, segval[4][SEG_LVL_ALT_LF_V]);
    WR(c, av1_refpic_seg4, segval[4][SEG_LVL_REF_FRAME]);
    WR(c, av1_skip_seg4, segval[4][SEG_LVL_REF_SKIP]);
    WR(c, av1_global_mv_seg4, segval[4][SEG_LVL_REF_GLOBALMV]);

    WR(c, av1_quant_seg5, segval[5][SEG_LVL_ALT_Q]);
    WR(c, av1_filt_level_delta0_seg5, segval[5][SEG_LVL_ALT_LF_Y_V]);
    WR(c, av1_filt_level_delta1_seg5, segval[5][SEG_LVL_ALT_LF_Y_H]);
    WR(c, av1_filt_level_delta2_seg5, segval[5][SEG_LVL_ALT_LF_U]);
    WR(c, av1_filt_level_delta3_seg5, segval[5][SEG_LVL_ALT_LF_V]);
    WR(c, av1_refpic_seg5, segval[5][SEG_LVL_REF_FRAME]);
    WR(c, av1_skip_seg5, segval[5][SEG_LVL_REF_SKIP]);
    WR(c, av1_global_mv_seg5, segval[5][SEG_LVL_REF_GLOBALMV]);

    WR(c, av1_quant_seg6, segval[6][SEG_LVL_ALT_Q]);
    WR(c, av1_filt_level_delta0_seg6, segval[6][SEG_LVL_ALT_LF_Y_V]);
    WR(c, av1_filt_level_delta1_seg6, segval[6][SEG_LVL_ALT_LF_Y_H]);
    WR(c, av1_filt_level_delta2_seg6, segval[6][SEG_LVL_ALT_LF_U]);
    WR(c, av1_filt_level_delta3_seg6, segval[6][SEG_LVL_ALT_LF_V]);
    WR(c, av1_refpic_seg6, segval[6][SEG_LVL_REF_FRAME]);
    WR(c, av1_skip_seg6, segval[6][SEG_LVL_REF_SKIP]);
    WR(c, av1_global_mv_seg6, segval[6][SEG_LVL_REF_GLOBALMV]);

    WR(c, av1_quant_seg7, segval[7][SEG_LVL_ALT_Q]);
    WR(c, av1_filt_level_delta0_seg7, segval[7][SEG_LVL_ALT_LF_Y_V]);
    WR(c, av1_filt_level_delta1_seg7, segval[7][SEG_LVL_ALT_LF_Y_H]);
    WR(c, av1_filt_level_delta2_seg7, segval[7][SEG_LVL_ALT_LF_U]);
    WR(c, av1_filt_level_delta3_seg7, segval[7][SEG_LVL_ALT_LF_V]);
    WR(c, av1_refpic_seg7, segval[7][SEG_LVL_REF_FRAME]);
    WR(c, av1_skip_seg7, segval[7][SEG_LVL_REF_SKIP]);
    WR(c, av1_global_mv_seg7, segval[7][SEG_LVL_REF_GLOBALMV]);
}

/* -------------------------------------------------------- loop filter */

static int is_lossless(const Ctx *c)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    int i;

    for (i = 0; i < 8; i++) {
        int qindex = pp->quantization.base_qindex;

        if (pp->segmentation.feature_mask[i] & (1u << SEG_LVL_ALT_Q))
            qindex += pp->segmentation.feature_data[i][SEG_LVL_ALT_Q];
        qindex = v_clamp(qindex, 0, 255);

        if (qindex || pp->quantization.y_dc_delta_q || pp->quantization.u_dc_delta_q ||
            pp->quantization.u_ac_delta_q || pp->quantization.v_dc_delta_q || pp->quantization.v_ac_delta_q)
            return 0;
    }
    return 1;
}

static void set_loopfilter(Ctx *c, unsigned int db_data_col, unsigned int db_ctrl_col)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    unsigned int l0 = pp->loop_filter.filter_level[0], l1 = pp->loop_filter.filter_level[1];
    int filtering_dis = (l0 == 0) && (l1 == 0);

    WR(c, av1_filtering_dis, filtering_dis);
    WR(c, av1_filt_level_base_gt32, l0 > 32);
    WR(c, av1_filt_sharpness, pp->loop_filter.sharpness_level);

    WR(c, av1_filt_level0, l0);
    WR(c, av1_filt_level1, l1);
    WR(c, av1_filt_level2, pp->loop_filter.filter_level_u);
    WR(c, av1_filt_level3, pp->loop_filter.filter_level_v);

    if (V383_AV1_LF_DELTA_ENABLED(pp) && !is_lossless(c) && !V383_AV1_INTRABC(pp)) {
        WR(c, av1_filt_ref_adj_0, pp->loop_filter.ref_deltas[0]);
        WR(c, av1_filt_ref_adj_1, pp->loop_filter.ref_deltas[1]);
        WR(c, av1_filt_ref_adj_2, pp->loop_filter.ref_deltas[2]);
        WR(c, av1_filt_ref_adj_3, pp->loop_filter.ref_deltas[3]);
        WR(c, av1_filt_ref_adj_4, pp->loop_filter.ref_deltas[4]);
        WR(c, av1_filt_ref_adj_5, pp->loop_filter.ref_deltas[5]);
        WR(c, av1_filt_ref_adj_6, pp->loop_filter.ref_deltas[6]);
        WR(c, av1_filt_ref_adj_7, pp->loop_filter.ref_deltas[7]);
        WR(c, av1_filt_mb_adj_0, pp->loop_filter.mode_deltas[0]);
        WR(c, av1_filt_mb_adj_1, pp->loop_filter.mode_deltas[1]);
    } else {
        WR(c, av1_filt_ref_adj_0, 0);
        WR(c, av1_filt_ref_adj_1, 0);
        WR(c, av1_filt_ref_adj_2, 0);
        WR(c, av1_filt_ref_adj_3, 0);
        WR(c, av1_filt_ref_adj_4, 0);
        WR(c, av1_filt_ref_adj_5, 0);
        WR(c, av1_filt_ref_adj_6, 0);
        WR(c, av1_filt_ref_adj_7, 0);
        WR(c, av1_filt_mb_adj_0, 0);
        WR(c, av1_filt_mb_adj_1, 0);
    }

    v981_addr(c, AV1_DB_DATA_COL, db_data_col);
    v981_addr(c, AV1_DB_CTRL_COL, db_ctrl_col);
}

/* --------------------------------------------------------------- CDFs */

/*
 * rockchip_vpu981_av1_dec_update_prob(), when the decode is done: the
 * frame's surface gets the decoder's adapted CDFs; after an intra frame
 * the MV part keeps what the frame started with and the adapted MV CDFs
 * become the intra block copy ones. With disable_frame_end_update_cdf the
 * surface keeps the CDFs the frame started with (set_prob() stored them).
 */
void v981_av1_finish(V981_Av1State *s, const unsigned char *aux_cpu)
{
    unsigned int sf;
    unsigned char *cdf;
    unsigned char stored_mv[V981_AV1_MVCDFS_BYTES];

    if (!s->pending)
        return;
    s->pending = 0;
    /* what the interrupt handler leaves: rk3588_vpu981_irq() writes 0 to
     * the interrupt register and the clock gate bit alone to the config */
    s->regs[V981_REG_INTERRUPT] = 0;
    s->regs[V981_REG_CONFIG] = V981_CONFIG_CLK_GATE_E;
    sf = s->pending_surface;
    if (!s->pending_update || !aux_cpu || sf >= V383_AV1_MAX_SURFACES)
        return;
    cdf = (unsigned char *)s->cdf[sf];
    v_copy(stored_mv, cdf + V981_AV1_CDFS_MV_OFF, V981_AV1_MVCDFS_BYTES);
    v_copy(cdf, aux_cpu + V981_AUX_PROB_TBL_OUT, V981_AV1_CDFS_BYTES);
    if (s->pending_intra) {
        v_copy(cdf + V981_AV1_CDFS_MV_OFF, stored_mv, V981_AV1_MVCDFS_BYTES);
        v_copy(s->ndvc[sf], aux_cpu + V981_AUX_PROB_TBL_OUT + V981_AV1_CDFS_MV_OFF, V981_AV1_MVCDFS_BYTES);
    }
}

/* rockchip_vpu981_av1_dec_set_prob(), with rockchip_av1_store_cdfs()
 * storing into the current surface */
static void set_prob(Ctx *c)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    V981_Av1State *s = c->s;
    int intra = is_intra(frame_type(c));
    const unsigned short *cdfs, *ndvc;
    unsigned char *tbl = c->in->aux_cpu + V981_AUX_PROB_TBL;

    if (c->er || intra || pp->primary_ref_frame == AV1_PRIMARY_REF_NONE) {
        v981_av1_default_coeff_probs(pp->quantization.base_qindex, s->def_cdf);
        cdfs = s->def_cdf;
        ndvc = s->def_ndvc;
    } else {
        int idx = frame_index(c, pp->primary_ref_frame);

        if (idx < 0)
            idx = any_surface(c);
        if (idx == (int)c->cur || !s->cdf_valid[idx]) {
            /* no CDFs kept for it (mainline would read a never-written
             * slot): the defaults, as for a reset frame */
            v981_av1_default_coeff_probs(pp->quantization.base_qindex, s->def_cdf);
            cdfs = s->def_cdf;
            ndvc = s->def_ndvc;
        } else {
            cdfs = s->cdf[idx];
            ndvc = s->ndvc[idx];
        }
    }
    v_copy(s->cdf[c->cur], cdfs, V981_AV1_CDFS_BYTES);
    v_copy(s->ndvc[c->cur], ndvc, V981_AV1_MVCDFS_BYTES);
    s->cdf_valid[c->cur] = 1;

    v_copy(tbl, s->cdf[c->cur], V981_AV1_CDFS_BYTES);
    if (intra)      /* the MV context area holds the intra block copy MV context */
        v_copy(tbl + V981_AV1_CDFS_MV_OFF, s->ndvc[c->cur], V981_AV1_MVCDFS_BYTES);

    v981_addr(c, AV1_PROP_TABLE_OUT, c->in->aux_dma + V981_AUX_PROB_TBL_OUT);
    v981_addr(c, AV1_PROP_TABLE, c->in->aux_dma + V981_AUX_PROB_TBL);

    s->pending = 1;
    s->pending_surface = (unsigned char)c->cur;
    s->pending_intra = (unsigned char)intra;
    s->pending_update = (unsigned char)!V383_AV1_DISABLE_END_CDF(pp);
}

/* --------------------------------------------------------- film grain */

/* rockchip_av1_filmgrain.c */
static const short gaussian_sequence[2048] = {
	56, 568, -180, 172, 124, -84, 172, -64, -900, 24, 820,
	224, 1248, 996, 272, -8, -916, -388, -732, -104, -188, 800,
	112, -652, -320, -376, 140, -252, 492, -168, 44, -788, 588,
	-584, 500, -228, 12, 680, 272, -476, 972, -100, 652, 368,
	432, -196, -720, -192, 1000, -332, 652, -136, -552, -604, -4,
	192, -220, -136, 1000, -52, 372, -96, -624, 124, -24, 396,
	540, -12, -104, 640, 464, 244, -208, -84, 368, -528, -740,
	248, -968, -848, 608, 376, -60, -292, -40, -156, 252, -292,
	248, 224, -280, 400, -244, 244, -60, 76, -80, 212, 532,
	340, 128, -36, 824, -352, -60, -264, -96, -612, 416, -704,
	220, -204, 640, -160, 1220, -408, 900, 336, 20, -336, -96,
	-792, 304, 48, -28, -1232, -1172, -448, 104, -292, -520, 244,
	60, -948, 0, -708, 268, 108, 356, -548, 488, -344, -136,
	488, -196, -224, 656, -236, -1128, 60, 4, 140, 276, -676,
	-376, 168, -108, 464, 8, 564, 64, 240, 308, -300, -400,
	-456, -136, 56, 120, -408, -116, 436, 504, -232, 328, 844,
	-164, -84, 784, -168, 232, -224, 348, -376, 128, 568, 96,
	-1244, -288, 276, 848, 832, -360, 656, 464, -384, -332, -356,
	728, -388, 160, -192, 468, 296, 224, 140, -776, -100, 280,
	4, 196, 44, -36, -648, 932, 16, 1428, 28, 528, 808,
	772, 20, 268, 88, -332, -284, 124, -384, -448, 208, -228,
	-1044, -328, 660, 380, -148, -300, 588, 240, 540, 28, 136,
	-88, -436, 256, 296, -1000, 1400, 0, -48, 1056, -136, 264,
	-528, -1108, 632, -484, -592, -344, 796, 124, -668, -768, 388,
	1296, -232, -188, -200, -288, -4, 308, 100, -168, 256, -500,
	204, -508, 648, -136, 372, -272, -120, -1004, -552, -548, -384,
	548, -296, 428, -108, -8, -912, -324, -224, -88, -112, -220,
	-100, 996, -796, 548, 360, -216, 180, 428, -200, -212, 148,
	96, 148, 284, 216, -412, -320, 120, -300, -384, -604, -572,
	-332, -8, -180, -176, 696, 116, -88, 628, 76, 44, -516,
	240, -208, -40, 100, -592, 344, -308, -452, -228, 20, 916,
	-1752, -136, -340, -804, 140, 40, 512, 340, 248, 184, -492,
	896, -156, 932, -628, 328, -688, -448, -616, -752, -100, 560,
	-1020, 180, -800, -64, 76, 576, 1068, 396, 660, 552, -108,
	-28, 320, -628, 312, -92, -92, -472, 268, 16, 560, 516,
	-672, -52, 492, -100, 260, 384, 284, 292, 304, -148, 88,
	-152, 1012, 1064, -228, 164, -376, -684, 592, -392, 156, 196,
	-524, -64, -884, 160, -176, 636, 648, 404, -396, -436, 864,
	424, -728, 988, -604, 904, -592, 296, -224, 536, -176, -920,
	436, -48, 1176, -884, 416, -776, -824, -884, 524, -548, -564,
	-68, -164, -96, 692, 364, -692, -1012, -68, 260, -480, 876,
	-1116, 452, -332, -352, 892, -1088, 1220, -676, 12, -292, 244,
	496, 372, -32, 280, 200, 112, -440, -96, 24, -644, -184,
	56, -432, 224, -980, 272, -260, 144, -436, 420, 356, 364,
	-528, 76, 172, -744, -368, 404, -752, -416, 684, -688, 72,
	540, 416, 92, 444, 480, -72, -1416, 164, -1172, -68, 24,
	424, 264, 1040, 128, -912, -524, -356, 64, 876, -12, 4,
	-88, 532, 272, -524, 320, 276, -508, 940, 24, -400, -120,
	756, 60, 236, -412, 100, 376, -484, 400, -100, -740, -108,
	-260, 328, -268, 224, -200, -416, 184, -604, -564, -20, 296,
	60, 892, -888, 60, 164, 68, -760, 216, -296, 904, -336,
	-28, 404, -356, -568, -208, -1480, -512, 296, 328, -360, -164,
	-1560, -776, 1156, -428, 164, -504, -112, 120, -216, -148, -264,
	308, 32, 64, -72, 72, 116, 176, -64, -272, 460, -536,
	-784, -280, 348, 108, -752, -132, 524, -540, -776, 116, -296,
	-1196, -288, -560, 1040, -472, 116, -848, -1116, 116, 636, 696,
	284, -176, 1016, 204, -864, -648, -248, 356, 972, -584, -204,
	264, 880, 528, -24, -184, 116, 448, -144, 828, 524, 212,
	-212, 52, 12, 200, 268, -488, -404, -880, 824, -672, -40,
	908, -248, 500, 716, -576, 492, -576, 16, 720, -108, 384,
	124, 344, 280, 576, -500, 252, 104, -308, 196, -188, -8,
	1268, 296, 1032, -1196, 436, 316, 372, -432, -200, -660, 704,
	-224, 596, -132, 268, 32, -452, 884, 104, -1008, 424, -1348,
	-280, 4, -1168, 368, 476, 696, 300, -8, 24, 180, -592,
	-196, 388, 304, 500, 724, -160, 244, -84, 272, -256, -420,
	320, 208, -144, -156, 156, 364, 452, 28, 540, 316, 220,
	-644, -248, 464, 72, 360, 32, -388, 496, -680, -48, 208,
	-116, -408, 60, -604, -392, 548, -840, 784, -460, 656, -544,
	-388, -264, 908, -800, -628, -612, -568, 572, -220, 164, 288,
	-16, -308, 308, -112, -636, -760, 280, -668, 432, 364, 240,
	-196, 604, 340, 384, 196, 592, -44, -500, 432, -580, -132,
	636, -76, 392, 4, -412, 540, 508, 328, -356, -36, 16,
	-220, -64, -248, -60, 24, -192, 368, 1040, 92, -24, -1044,
	-32, 40, 104, 148, 192, -136, -520, 56, -816, -224, 732,
	392, 356, 212, -80, -424, -1008, -324, 588, -1496, 576, 460,
	-816, -848, 56, -580, -92, -1372, -112, -496, 200, 364, 52,
	-140, 48, -48, -60, 84, 72, 40, 132, -356, -268, -104,
	-284, -404, 732, -520, 164, -304, -540, 120, 328, -76, -460,
	756, 388, 588, 236, -436, -72, -176, -404, -316, -148, 716,
	-604, 404, -72, -88, -888, -68, 944, 88, -220, -344, 960,
	472, 460, -232, 704, 120, 832, -228, 692, -508, 132, -476,
	844, -748, -364, -44, 1116, -1104, -1056, 76, 428, 552, -692,
	60, 356, 96, -384, -188, -612, -576, 736, 508, 892, 352,
	-1132, 504, -24, -352, 324, 332, -600, -312, 292, 508, -144,
	-8, 484, 48, 284, -260, -240, 256, -100, -292, -204, -44,
	472, -204, 908, -188, -1000, -256, 92, 1164, -392, 564, 356,
	652, -28, -884, 256, 484, -192, 760, -176, 376, -524, -452,
	-436, 860, -736, 212, 124, 504, -476, 468, 76, -472, 552,
	-692, -944, -620, 740, -240, 400, 132, 20, 192, -196, 264,
	-668, -1012, -60, 296, -316, -828, 76, -156, 284, -768, -448,
	-832, 148, 248, 652, 616, 1236, 288, -328, -400, -124, 588,
	220, 520, -696, 1032, 768, -740, -92, -272, 296, 448, -464,
	412, -200, 392, 440, -200, 264, -152, -260, 320, 1032, 216,
	320, -8, -64, 156, -1016, 1084, 1172, 536, 484, -432, 132,
	372, -52, -256, 84, 116, -352, 48, 116, 304, -384, 412,
	924, -300, 528, 628, 180, 648, 44, -980, -220, 1320, 48,
	332, 748, 524, -268, -720, 540, -276, 564, -344, -208, -196,
	436, 896, 88, -392, 132, 80, -964, -288, 568, 56, -48,
	-456, 888, 8, 552, -156, -292, 948, 288, 128, -716, -292,
	1192, -152, 876, 352, -600, -260, -812, -468, -28, -120, -32,
	-44, 1284, 496, 192, 464, 312, -76, -516, -380, -456, -1012,
	-48, 308, -156, 36, 492, -156, -808, 188, 1652, 68, -120,
	-116, 316, 160, -140, 352, 808, -416, 592, 316, -480, 56,
	528, -204, -568, 372, -232, 752, -344, 744, -4, 324, -416,
	-600, 768, 268, -248, -88, -132, -420, -432, 80, -288, 404,
	-316, -1216, -588, 520, -108, 92, -320, 368, -480, -216, -92,
	1688, -300, 180, 1020, -176, 820, -68, -228, -260, 436, -904,
	20, 40, -508, 440, -736, 312, 332, 204, 760, -372, 728,
	96, -20, -632, -520, -560, 336, 1076, -64, -532, 776, 584,
	192, 396, -728, -520, 276, -188, 80, -52, -612, -252, -48,
	648, 212, -688, 228, -52, -260, 428, -412, -272, -404, 180,
	816, -796, 48, 152, 484, -88, -216, 988, 696, 188, -528,
	648, -116, -180, 316, 476, 12, -564, 96, 476, -252, -364,
	-376, -392, 556, -256, -576, 260, -352, 120, -16, -136, -260,
	-492, 72, 556, 660, 580, 616, 772, 436, 424, -32, -324,
	-1268, 416, -324, -80, 920, 160, 228, 724, 32, -516, 64,
	384, 68, -128, 136, 240, 248, -204, -68, 252, -932, -120,
	-480, -628, -84, 192, 852, -404, -288, -132, 204, 100, 168,
	-68, -196, -868, 460, 1080, 380, -80, 244, 0, 484, -888,
	64, 184, 352, 600, 460, 164, 604, -196, 320, -64, 588,
	-184, 228, 12, 372, 48, -848, -344, 224, 208, -200, 484,
	128, -20, 272, -468, -840, 384, 256, -720, -520, -464, -580,
	112, -120, 644, -356, -208, -608, -528, 704, 560, -424, 392,
	828, 40, 84, 200, -152, 0, -144, 584, 280, -120, 80,
	-556, -972, -196, -472, 724, 80, 168, -32, 88, 160, -688,
	0, 160, 356, 372, -776, 740, -128, 676, -248, -480, 4,
	-364, 96, 544, 232, -1032, 956, 236, 356, 20, -40, 300,
	24, -676, -596, 132, 1120, -104, 532, -1096, 568, 648, 444,
	508, 380, 188, -376, -604, 1488, 424, 24, 756, -220, -192,
	716, 120, 920, 688, 168, 44, -460, 568, 284, 1144, 1160,
	600, 424, 888, 656, -356, -320, 220, 316, -176, -724, -188,
	-816, -628, -348, -228, -380, 1012, -452, -660, 736, 928, 404,
	-696, -72, -268, -892, 128, 184, -344, -780, 360, 336, 400,
	344, 428, 548, -112, 136, -228, -216, -820, -516, 340, 92,
	-136, 116, -300, 376, -244, 100, -316, -520, -284, -12, 824,
	164, -548, -180, -128, 116, -924, -828, 268, -368, -580, 620,
	192, 160, 0, -1676, 1068, 424, -56, -360, 468, -156, 720,
	288, -528, 556, -364, 548, -148, 504, 316, 152, -648, -620,
	-684, -24, -376, -384, -108, -920, -1032, 768, 180, -264, -508,
	-1268, -260, -60, 300, -240, 988, 724, -376, -576, -212, -736,
	556, 192, 1092, -620, -880, 376, -56, -4, -216, -32, 836,
	268, 396, 1332, 864, -600, 100, 56, -412, -92, 356, 180,
	884, -468, -436, 292, -388, -804, -704, -840, 368, -348, 140,
	-724, 1536, 940, 372, 112, -372, 436, -480, 1136, 296, -32,
	-228, 132, -48, -220, 868, -1016, -60, -1044, -464, 328, 916,
	244, 12, -736, -296, 360, 468, -376, -108, -92, 788, 368,
	-56, 544, 400, -672, -420, 728, 16, 320, 44, -284, -380,
	-796, 488, 132, 204, -596, -372, 88, -152, -908, -636, -572,
	-624, -116, -692, -200, -56, 276, -88, 484, -324, 948, 864,
	1000, -456, -184, -276, 292, -296, 156, 676, 320, 160, 908,
	-84, -1236, -288, -116, 260, -372, -644, 732, -756, -96, 84,
	344, -520, 348, -688, 240, -84, 216, -1044, -136, -676, -396,
	-1500, 960, -40, 176, 168, 1516, 420, -504, -344, -364, -360,
	1216, -940, -380, -212, 252, -660, -708, 484, -444, -152, 928,
	-120, 1112, 476, -260, 560, -148, -344, 108, -196, 228, -288,
	504, 560, -328, -88, 288, -1008, 460, -228, 468, -836, -196,
	76, 388, 232, 412, -1168, -716, -644, 756, -172, -356, -504,
	116, 432, 528, 48, 476, -168, -608, 448, 160, -532, -272,
	28, -676, -12, 828, 980, 456, 520, 104, -104, 256, -344,
	-4, -28, -368, -52, -524, -572, -556, -200, 768, 1124, -208,
	-512, 176, 232, 248, -148, -888, 604, -600, -304, 804, -156,
	-212, 488, -192, -804, -256, 368, -360, -916, -328, 228, -240,
	-448, -472, 856, -556, -364, 572, -12, -156, -368, -340, 432,
	252, -752, -152, 288, 268, -580, -848, -592, 108, -76, 244,
	312, -716, 592, -80, 436, 360, 4, -248, 160, 516, 584,
	732, 44, -468, -280, -292, -156, -588, 28, 308, 912, 24,
	124, 156, 180, -252, 944, -924, -772, -520, -428, -624, 300,
	-212, -1144, 32, -724, 800, -1128, -212, -1288, -848, 180, -416,
	440, 192, -576, -792, -76, -1080, 80, -532, -352, -132, 380,
	-820, 148, 1112, 128, 164, 456, 700, -924, 144, -668, -384,
	648, -832, 508, 552, -52, -100, -656, 208, -568, 748, -88,
	680, 232, 300, 192, -408, -1012, -152, -252, -268, 272, -876,
	-664, -648, -332, -136, 16, 12, 1152, -28, 332, -536, 320,
	-672, -460, -316, 532, -260, 228, -40, 1052, -816, 180, 88,
	-496, -556, -672, -368, 428, 92, 356, 404, -408, 252, 196,
	-176, -556, 792, 268, 32, 372, 40, 96, -332, 328, 120,
	372, -900, -40, 472, -264, -592, 952, 128, 656, 112, 664,
	-232, 420, 4, -344, -464, 556, 244, -416, -32, 252, 0,
	-412, 188, -696, 508, -476, 324, -1096, 656, -312, 560, 264,
	-136, 304, 160, -64, -580, 248, 336, -720, 560, -348, -288,
	-276, -196, -500, 852, -544, -236, -1128, -992, -776, 116, 56,
	52, 860, 884, 212, -12, 168, 1020, 512, -552, 924, -148,
	716, 188, 164, -340, -520, -184, 880, -152, -680, -208, -1156,
	-300, -528, -472, 364, 100, -744, -1056, -32, 540, 280, 144,
	-676, -32, -232, -280, -224, 96, 568, -76, 172, 148, 148,
	104, 32, -296, -32, 788, -80, 32, -16, 280, 288, 944,
	428, -484
};

static int round_power_of_two(const int val, int n)
{
    const int a = (int)1 << (n - 1);

    return (val + a) >> n;
}

static void init_random_generator(unsigned int luma_num, unsigned int seed, unsigned short *random_register)
{
    unsigned short random_reg = (unsigned short)seed;

    random_reg ^= (unsigned short)(((luma_num * 37 + 178) & 255) << 8);
    random_reg ^= (unsigned short)((luma_num * 173 + 105) & 255);
    *random_register = random_reg;
}

static void update_random_register(unsigned short *random_register)
{
    unsigned short bit;
    unsigned short random_reg = *random_register;

    bit = (unsigned short)(((random_reg >> 0) ^ (random_reg >> 1) ^ (random_reg >> 3) ^ (random_reg >> 12)) & 1);
    *random_register = (unsigned short)((random_reg >> 1) | (bit << 15));
}

static int get_random_number(unsigned short random_register)
{
    return (random_register >> 5) & ((1 << 11) - 1);
}

static void luma_grain(int (*luma_grain_block)[73][82], int bitdepth, unsigned int num_y_points,
                       int grain_scale_shift, int ar_coeff_lag, const int *ar_coeffs_y, int ar_coeff_shift,
                       int grain_min, int grain_max, unsigned int random_seed)
{
    int gauss_sec_shift = 12 - bitdepth + grain_scale_shift;
    unsigned short grain_random_register = (unsigned short)random_seed;
    int i, j;

    for (i = 0; i < 73; i++) {
        for (j = 0; j < 82; j++) {
            if (num_y_points > 0) {
                update_random_register(&grain_random_register);
                (*luma_grain_block)[i][j] =
                    round_power_of_two(gaussian_sequence[get_random_number(grain_random_register)], gauss_sec_shift);
            } else {
                (*luma_grain_block)[i][j] = 0;
            }
        }
    }

    for (i = 3; i < 73; i++)
        for (j = 3; j < 82 - 3; j++) {
            int pos = 0;
            int wsum = 0;
            int deltarow, deltacol;

            for (deltarow = -ar_coeff_lag; deltarow <= 0; deltarow++) {
                for (deltacol = -ar_coeff_lag; deltacol <= ar_coeff_lag; deltacol++) {
                    if (deltarow == 0 && deltacol == 0)
                        break;
                    wsum = wsum + ar_coeffs_y[pos] * (*luma_grain_block)[i + deltarow][j + deltacol];
                    ++pos;
                }
            }
            (*luma_grain_block)[i][j] =
                v_clamp((*luma_grain_block)[i][j] + round_power_of_two(wsum, ar_coeff_shift), grain_min, grain_max);
        }
}

static void chroma_grain(int (*luma_grain_block)[73][82], int (*cb_grain_block)[38][44],
                         int (*cr_grain_block)[38][44], int bitdepth, unsigned int num_y_points,
                         unsigned int num_cb_points, unsigned int num_cr_points, int grain_scale_shift,
                         int ar_coeff_lag, const int *ar_coeffs_cb, const int *ar_coeffs_cr, int ar_coeff_shift,
                         int grain_min, int grain_max, unsigned int chroma_scaling_from_luma,
                         unsigned int random_seed)
{
    int gauss_sec_shift = 12 - bitdepth + grain_scale_shift;
    unsigned short grain_random_register = 0;
    int i, j;

    init_random_generator(7, random_seed, &grain_random_register);
    for (i = 0; i < 38; i++) {
        for (j = 0; j < 44; j++) {
            if (num_cb_points || chroma_scaling_from_luma) {
                update_random_register(&grain_random_register);
                (*cb_grain_block)[i][j] =
                    round_power_of_two(gaussian_sequence[get_random_number(grain_random_register)], gauss_sec_shift);
            } else {
                (*cb_grain_block)[i][j] = 0;
            }
        }
    }

    init_random_generator(11, random_seed, &grain_random_register);
    for (i = 0; i < 38; i++) {
        for (j = 0; j < 44; j++) {
            if (num_cr_points || chroma_scaling_from_luma) {
                update_random_register(&grain_random_register);
                (*cr_grain_block)[i][j] =
                    round_power_of_two(gaussian_sequence[get_random_number(grain_random_register)], gauss_sec_shift);
            } else {
                (*cr_grain_block)[i][j] = 0;
            }
        }
    }

    for (i = 3; i < 38; i++) {
        for (j = 3; j < 44 - 3; j++) {
            int wsum_cb = 0;
            int wsum_cr = 0;
            int pos = 0;
            int deltarow, deltacol;

            for (deltarow = -ar_coeff_lag; deltarow <= 0; deltarow++) {
                for (deltacol = -ar_coeff_lag; deltacol <= ar_coeff_lag; deltacol++) {
                    if (deltarow == 0 && deltacol == 0)
                        break;
                    wsum_cb = wsum_cb + ar_coeffs_cb[pos] * (*cb_grain_block)[i + deltarow][j + deltacol];
                    wsum_cr = wsum_cr + ar_coeffs_cr[pos] * (*cr_grain_block)[i + deltarow][j + deltacol];
                    ++pos;
                }
            }

            if (num_y_points > 0) {
                int av_luma = 0;
                int luma_coord_y = (i << 1) - 3;
                int luma_coord_x = (j << 1) - 3;

                av_luma += (*luma_grain_block)[luma_coord_y][luma_coord_x];
                av_luma += (*luma_grain_block)[luma_coord_y][luma_coord_x + 1];
                av_luma += (*luma_grain_block)[luma_coord_y + 1][luma_coord_x];
                av_luma += (*luma_grain_block)[(luma_coord_y + 1)][luma_coord_x + 1];
                av_luma = round_power_of_two(av_luma, 2);

                wsum_cb = wsum_cb + ar_coeffs_cb[pos] * av_luma;
                wsum_cr = wsum_cr + ar_coeffs_cr[pos] * av_luma;
            }

            if (num_cb_points || chroma_scaling_from_luma)
                (*cb_grain_block)[i][j] = v_clamp((*cb_grain_block)[i][j] + round_power_of_two(wsum_cb, ar_coeff_shift),
                                                  grain_min, grain_max);
            if (num_cr_points || chroma_scaling_from_luma)
                (*cr_grain_block)[i][j] = v_clamp((*cr_grain_block)[i][j] + round_power_of_two(wsum_cr, ar_coeff_shift),
                                                  grain_min, grain_max);
        }
    }
}

/* rockchip_vpu981_av1_dec_init_scaling_function(); points[i] = { value, scaling } */
static void init_scaling_function(const unsigned char (*points)[2], unsigned int num_points,
                                  unsigned char *scaling_lut)
{
    int i;
    unsigned int point;

    if (num_points == 0) {
        v_zero(scaling_lut, 256);
        return;
    }

    for (point = 0; point < num_points - 1; point++) {
        int x;
        int delta_y = points[point + 1][1] - points[point][1];
        int delta_x = points[point + 1][0] - points[point][0];
        long long delta = delta_x ? delta_y * ((65536 + (delta_x >> 1)) / delta_x) : 0;

        for (x = 0; x < delta_x; x++)
            scaling_lut[points[point][0] + x] = (unsigned char)(points[point][1] + (int)((x * delta + 32768) >> 16));
    }

    for (i = points[num_points - 1][0]; i < 256; i++)
        scaling_lut[i] = points[num_points - 1][1];
}

static void set_fgs(Ctx *c)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    unsigned char *fg = c->in->aux_cpu + V981_AUX_FILM_GRAIN;
    unsigned int scaling_from_luma = V383_AV1_FG_CHROMA_FROM_LUMA(pp);
    int ar_coeffs_y[24], ar_coeffs_cb[25], ar_coeffs_cr[25];
    int ar_coeff_lag, ar_coeff_shift, grain_scale_shift, bitdepth, grain_center, grain_min, grain_max;
    unsigned int num_y = pp->film_grain.num_y_points, num_cb = pp->film_grain.num_cb_points;
    unsigned int num_cr = pp->film_grain.num_cr_points;
    int i, j;

    WR(c, av1_apply_grain, 0);

    if (!V383_AV1_FG_APPLY(pp)) {
        WR(c, av1_num_y_points_b, 0);
        WR(c, av1_num_cb_points_b, 0);
        WR(c, av1_num_cr_points_b, 0);
        WR(c, av1_scaling_shift, 0);
        WR(c, av1_cb_mult, 0);
        WR(c, av1_cb_luma_mult, 0);
        WR(c, av1_cb_offset, 0);
        WR(c, av1_cr_mult, 0);
        WR(c, av1_cr_luma_mult, 0);
        WR(c, av1_cr_offset, 0);
        WR(c, av1_overlap_flag, 0);
        WR(c, av1_clip_to_restricted_range, 0);
        WR(c, av1_chroma_scaling_from_luma, 0);
        WR(c, av1_random_seed, 0);
        v981_addr(c, AV1_FILM_GRAIN, 0);
        return;
    }

    /* the luma block reads ar_coeffs_cb/cr up to 24 and 25 entries; the
     * point arrays are bounded by DXVA's sizes */
    if (num_y > 14)
        num_y = 14;
    if (num_cb > 10)
        num_cb = 10;
    if (num_cr > 10)
        num_cr = 10;

    WR(c, av1_apply_grain, 1);

    WR(c, av1_num_y_points_b, num_y > 0);
    WR(c, av1_num_cb_points_b, num_cb > 0);
    WR(c, av1_num_cr_points_b, num_cr > 0);
    WR(c, av1_scaling_shift, V383_AV1_FG_SCALING_SHIFT_M8(pp) + 8);

    if (!scaling_from_luma) {
        WR(c, av1_cb_mult, (int)pp->film_grain.cb_mult - 128);
        WR(c, av1_cb_luma_mult, (int)pp->film_grain.cb_luma_mult - 128);
        WR(c, av1_cb_offset, (int)pp->film_grain.cb_offset - 256);
        WR(c, av1_cr_mult, (int)pp->film_grain.cr_mult - 128);
        WR(c, av1_cr_luma_mult, (int)pp->film_grain.cr_luma_mult - 128);
        WR(c, av1_cr_offset, (int)pp->film_grain.cr_offset - 256);
    } else {
        WR(c, av1_cb_mult, 0);
        WR(c, av1_cb_luma_mult, 0);
        WR(c, av1_cb_offset, 0);
        WR(c, av1_cr_mult, 0);
        WR(c, av1_cr_luma_mult, 0);
        WR(c, av1_cr_offset, 0);
    }

    WR(c, av1_overlap_flag, V383_AV1_FG_OVERLAP(pp));
    WR(c, av1_clip_to_restricted_range, V383_AV1_FG_CLIP_RESTRICTED(pp));
    WR(c, av1_chroma_scaling_from_luma, scaling_from_luma);
    WR(c, av1_random_seed, pp->film_grain.grain_seed);

    init_scaling_function((const unsigned char (*)[2])pp->film_grain.scaling_points_y, num_y, fg + FG_SCALING_LUT_Y);

    if (scaling_from_luma) {
        v_copy(fg + FG_SCALING_LUT_CB, fg + FG_SCALING_LUT_Y, 256);
        v_copy(fg + FG_SCALING_LUT_CR, fg + FG_SCALING_LUT_Y, 256);
    } else {
        init_scaling_function((const unsigned char (*)[2])pp->film_grain.scaling_points_cb, num_cb,
                              fg + FG_SCALING_LUT_CB);
        init_scaling_function((const unsigned char (*)[2])pp->film_grain.scaling_points_cr, num_cr,
                              fg + FG_SCALING_LUT_CR);
    }

    for (i = 0; i < 25; i++) {
        if (i < 24)
            ar_coeffs_y[i] = (int)pp->film_grain.ar_coeffs_y[i] - 128;
        ar_coeffs_cb[i] = (int)pp->film_grain.ar_coeffs_cb[i] - 128;
        ar_coeffs_cr[i] = (int)pp->film_grain.ar_coeffs_cr[i] - 128;
    }

    ar_coeff_lag = (int)V383_AV1_FG_AR_COEFF_LAG(pp);
    ar_coeff_shift = (int)V383_AV1_FG_AR_SHIFT_M6(pp) + 6;
    grain_scale_shift = (int)V383_AV1_FG_GRAIN_SCALE_SHIFT(pp);
    bitdepth = (int)c->bit_depth;
    grain_center = 128 << (bitdepth - 8);
    grain_min = 0 - grain_center;
    grain_max = (256 << (bitdepth - 8)) - 1 - grain_center;

    luma_grain(&c->s->grain_y, bitdepth, num_y, grain_scale_shift, ar_coeff_lag, ar_coeffs_y, ar_coeff_shift,
               grain_min, grain_max, pp->film_grain.grain_seed);

    chroma_grain(&c->s->grain_y, &c->s->grain_cb, &c->s->grain_cr, bitdepth, num_y, num_cb, num_cr,
                 grain_scale_shift, ar_coeff_lag, ar_coeffs_cb, ar_coeffs_cr, ar_coeff_shift, grain_min, grain_max,
                 scaling_from_luma, pp->film_grain.grain_seed);

    for (i = 0; i < 64; i++)
        for (j = 0; j < 64; j++)
            put_s16(fg + FG_LUMA_BLOCK + 2 * (i * 64 + j), c->s->grain_y[i + 9][j + 9]);

    for (i = 0; i < 32; i++) {
        for (j = 0; j < 32; j++) {
            put_s16(fg + FG_CHROMA_BLOCK + 2 * (i * 64 + 2 * j), c->s->grain_cb[i + 6][j + 6]);
            put_s16(fg + FG_CHROMA_BLOCK + 2 * (i * 64 + 2 * j + 1), c->s->grain_cr[i + 6][j + 6]);
        }
    }

    v981_addr(c, AV1_FILM_GRAIN, c->in->aux_dma + V981_AUX_FILM_GRAIN);
}

/* -------------------------------------------------- cdef, restoration */

static void set_cdef(Ctx *c, unsigned int cdef_col)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    unsigned int bits = V383_AV1_CDEF_BITS(pp), damping = V383_AV1_CDEF_DAMPING_M3(pp);
    unsigned int luma_pri_strength = 0, luma_sec_strength = 0;
    unsigned int chroma_pri_strength = 0, chroma_sec_strength = 0;
    int enable_cdef;
    unsigned int i;

    enable_cdef = !(bits == 0 && damping == 0 && V383_AV1_CDEF_PRI(pp->cdef.y_strengths[0]) == 0 &&
                    V383_AV1_CDEF_SEC(pp->cdef.y_strengths[0]) == 0 &&
                    V383_AV1_CDEF_PRI(pp->cdef.uv_strengths[0]) == 0 &&
                    V383_AV1_CDEF_SEC(pp->cdef.uv_strengths[0]) == 0);
    WR(c, av1_enable_cdef, enable_cdef);
    WR(c, av1_cdef_bits, bits);
    WR(c, av1_cdef_damping, damping);

    /* the coded secondary strength (0..3) is what mainline writes for the
     * spec's 0, 1, 2, 4 */
    for (i = 0; i < (1u << bits); i++) {
        luma_pri_strength |= V383_AV1_CDEF_PRI(pp->cdef.y_strengths[i]) << (i * 4);
        luma_sec_strength |= V383_AV1_CDEF_SEC(pp->cdef.y_strengths[i]) << (i * 2);
        chroma_pri_strength |= V383_AV1_CDEF_PRI(pp->cdef.uv_strengths[i]) << (i * 4);
        chroma_sec_strength |= V383_AV1_CDEF_SEC(pp->cdef.uv_strengths[i]) << (i * 2);
    }

    WR(c, av1_cdef_luma_primary_strength, luma_pri_strength);
    WR(c, av1_cdef_luma_secondary_strength, luma_sec_strength & 0xFFFF);
    WR(c, av1_cdef_chroma_primary_strength, chroma_pri_strength);
    WR(c, av1_cdef_chroma_secondary_strength, chroma_sec_strength & 0xFFFF);

    v981_addr(c, AV1_CDEF_COL, cdef_col);
}

static void set_lr(Ctx *c, unsigned int lr_col)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    unsigned int lr_type = 0, lr_unit_size = 0, uses_lr = 0;
    unsigned int restoration_unit_size[3] = { 3, 3, 3 };
    unsigned int i;

    for (i = 0; i < 3; i++)
        uses_lr |= pp->loop_filter.frame_restoration_type[i] != 0;
    if (uses_lr)
        for (i = 0; i < 3; i++)
            restoration_unit_size[i] = pp->loop_filter.log2_restoration_unit_size[i] >= 5 ?
                                       pp->loop_filter.log2_restoration_unit_size[i] - 5u : 0;

    for (i = 0; i < 3; i++) {
        lr_type |= (unsigned int)pp->loop_filter.frame_restoration_type[i] << (i * 2);
        lr_unit_size |= restoration_unit_size[i] << (i * 2);
    }

    WR(c, av1_lr_type, lr_type);
    WR(c, av1_lr_unit_size, lr_unit_size);
    v981_addr(c, AV1_LR_COL, lr_col);
}

static void set_superres_params(Ctx *c, unsigned int sr_col)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    unsigned int use_superres = V383_AV1_SUPERRES(pp);
    int upscaled_width = (int)pp->width;
    int superres_scale_denominator = SCALE_NUMERATOR;
    int superres_luma_step = RS_SCALE_SUBPEL_BITS;
    int superres_chroma_step = RS_SCALE_SUBPEL_BITS;
    int superres_luma_step_invra = RS_SCALE_SUBPEL_BITS;
    int superres_chroma_step_invra = RS_SCALE_SUBPEL_BITS;
    int superres_init_luma_subpel_x = 0;
    int superres_init_chroma_subpel_x = 0;
    int superres_is_scaled = 0;
    int min_w = upscaled_width < 16 ? upscaled_width : 16;
    int upscaled_luma, downscaled_luma;
    int downscaled_chroma, upscaled_chroma;
    int step_luma, step_chroma;
    int err_luma, err_chroma;
    int initial_luma, initial_chroma;
    int width = 0;

    if (use_superres)
        superres_scale_denominator = pp->superres_denom;

    if (superres_scale_denominator <= SCALE_NUMERATOR)
        goto set_regs;

    width = (upscaled_width * SCALE_NUMERATOR + (superres_scale_denominator / 2)) / superres_scale_denominator;

    if (width < min_w)
        width = min_w;

    if (width == upscaled_width)
        goto set_regs;

    superres_is_scaled = 1;
    upscaled_luma = upscaled_width;
    downscaled_luma = width;
    downscaled_chroma = (downscaled_luma + 1) >> 1;
    upscaled_chroma = (upscaled_luma + 1) >> 1;
    step_luma = ((downscaled_luma << RS_SCALE_SUBPEL_BITS) + (upscaled_luma / 2)) / upscaled_luma;
    step_chroma = ((downscaled_chroma << RS_SCALE_SUBPEL_BITS) + (upscaled_chroma / 2)) / upscaled_chroma;
    err_luma = (upscaled_luma * step_luma) - (downscaled_luma << RS_SCALE_SUBPEL_BITS);
    err_chroma = (upscaled_chroma * step_chroma) - (downscaled_chroma << RS_SCALE_SUBPEL_BITS);
    initial_luma =
        ((-((upscaled_luma - downscaled_luma) << (RS_SCALE_SUBPEL_BITS - 1)) + upscaled_luma / 2) / upscaled_luma +
         (1 << (RS_SCALE_EXTRA_BITS - 1)) - err_luma / 2) & RS_SCALE_SUBPEL_MASK;
    initial_chroma =
        ((-((upscaled_chroma - downscaled_chroma) << (RS_SCALE_SUBPEL_BITS - 1)) + upscaled_chroma / 2) /
             upscaled_chroma + (1 << (RS_SCALE_EXTRA_BITS - 1)) - err_chroma / 2) & RS_SCALE_SUBPEL_MASK;
    superres_luma_step = step_luma;
    superres_chroma_step = step_chroma;
    superres_luma_step_invra = ((upscaled_luma << RS_SCALE_SUBPEL_BITS) + (downscaled_luma / 2)) / downscaled_luma;
    superres_chroma_step_invra =
        ((upscaled_chroma << RS_SCALE_SUBPEL_BITS) + (downscaled_chroma / 2)) / downscaled_chroma;
    superres_init_luma_subpel_x = initial_luma;
    superres_init_chroma_subpel_x = initial_chroma;

set_regs:
    WR(c, av1_superres_pic_width, upscaled_width);

    if (use_superres)
        WR(c, av1_scale_denom_minus9, (int)pp->superres_denom - SUPERRES_SCALE_DENOMINATOR_MIN);
    else
        WR(c, av1_scale_denom_minus9, pp->superres_denom);

    WR(c, av1_superres_luma_step, superres_luma_step);
    WR(c, av1_superres_chroma_step, superres_chroma_step);
    WR(c, av1_superres_luma_step_invra, superres_luma_step_invra);
    WR(c, av1_superres_chroma_step_invra, superres_chroma_step_invra);
    WR(c, av1_superres_init_luma_subpel_x, superres_init_luma_subpel_x);
    WR(c, av1_superres_init_chroma_subpel_x, superres_init_chroma_subpel_x);
    WR(c, av1_superres_is_scaled, superres_is_scaled);

    v981_addr(c, AV1_SR_COL, sr_col);
}

static void set_picture_dimensions(Ctx *c, unsigned int sr_col)
{
    unsigned int w = c->width, h = c->height;

    WR(c, av1_pic_width_in_cbs, DIV_UP(w, 8u));
    WR(c, av1_pic_height_in_cbs, DIV_UP(h, 8u));
    WR(c, av1_pic_width_pad, ALIGN_UP(w, 8u) - w);
    WR(c, av1_pic_height_pad, ALIGN_UP(h, 8u) - h);

    set_superres_params(c, sr_col);
}

/* ------------------------------------------------- motion field (mfmv) */

/* is frame_refs[idx] usable for motion field projection: same size in
 * MI units, not intra */
static int mf_usable(const Ctx *c, int idx, int cur_mi_cols, int cur_mi_rows)
{
    return mi_cols_of(c, idx) == cur_mi_cols && mi_rows_of(c, idx) == cur_mi_rows &&
           !is_intra(c->s->v383.surf[idx].frame_type);
}

static void set_mf_offsets(Ctx *c, int which, int ref_sel)
{
    int rf = order_hint_of(c, ref_sel);
    int idx = frame_index(c, ref_sel);
    int v[7], k;

    for (k = 0; k < 7; k++)
        v[k] = idx >= 0 ? get_dist(c, rf, ref_hints_of(c, idx, REF_LAST + k)) : get_dist(c, rf, 0);
    if (which == 0) {
        WR(c, av1_use_temporal0_mvs, 1);
        WR(c, av1_mf1_last_offset, v[0]);
        WR(c, av1_mf1_last2_offset, v[1]);
        WR(c, av1_mf1_last3_offset, v[2]);
        WR(c, av1_mf1_golden_offset, v[3]);
        WR(c, av1_mf1_bwdref_offset, v[4]);
        WR(c, av1_mf1_altref2_offset, v[5]);
        WR(c, av1_mf1_altref_offset, v[6]);
    } else if (which == 1) {
        WR(c, av1_use_temporal1_mvs, 1);
        WR(c, av1_mf2_last_offset, v[0]);
        WR(c, av1_mf2_last2_offset, v[1]);
        WR(c, av1_mf2_last3_offset, v[2]);
        WR(c, av1_mf2_golden_offset, v[3]);
        WR(c, av1_mf2_bwdref_offset, v[4]);
        WR(c, av1_mf2_altref2_offset, v[5]);
        WR(c, av1_mf2_altref_offset, v[6]);
    } else {
        WR(c, av1_use_temporal2_mvs, 1);
        WR(c, av1_mf3_last_offset, v[0]);
        WR(c, av1_mf3_last2_offset, v[1]);
        WR(c, av1_mf3_last3_offset, v[2]);
        WR(c, av1_mf3_golden_offset, v[3]);
        WR(c, av1_mf3_bwdref_offset, v[4]);
        WR(c, av1_mf3_altref2_offset, v[5]);
        WR(c, av1_mf3_altref_offset, v[6]);
    }
}

/* rockchip_vpu981_av1_dec_set_other_frames() */
static void set_other_frames(Ctx *c)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    int use_ref_frame_mvs = (int)V383_AV1_USE_REF_FRAME_MVS(pp);
    int cur_frame_offset = pp->order_hint;
    int alt_frame_offset, gld_frame_offset, bwd_frame_offset, alt2_frame_offset;
    int refs_selected[3] = { 0, 0, 0 };
    int cur_mi_cols = (int)DIV_UP(c->width, 8u);
    int cur_mi_rows = (int)DIV_UP(c->height, 8u);
    int cur_offset[7];
    int cur_roffset[7];
    int mf_types[3] = { 0, 0, 0 };
    int ref_stamp = 2;
    int ref_ind = 0;
    int rf, idx, n;

    alt_frame_offset = order_hint_of(c, ALT_BUF_IDX);
    gld_frame_offset = order_hint_of(c, GLD_BUF_IDX);
    bwd_frame_offset = order_hint_of(c, BWD_BUF_IDX);
    alt2_frame_offset = order_hint_of(c, ALT2_BUF_IDX);

    idx = frame_index(c, LST_BUF_IDX);
    if (idx >= 0) {
        int alt_frame_offset_in_lst = ref_hints_of(c, idx, REF_ALTREF);
        int is_lst_overlay = (alt_frame_offset_in_lst == gld_frame_offset);

        if (!is_lst_overlay && mf_usable(c, idx, cur_mi_cols, cur_mi_rows)) {
            mf_types[ref_ind] = REF_LAST;
            refs_selected[ref_ind++] = LST_BUF_IDX;
        }
        ref_stamp--;
    }

    /* mainline reads frame_refs[idx] of BWD/ALT2/ALT without checking the
     * index when the distance is positive; a missing reference has order
     * hint 0 here, and is skipped */
    idx = frame_index(c, BWD_BUF_IDX);
    if (get_dist(c, bwd_frame_offset, cur_frame_offset) > 0 && idx >= 0 &&
        mf_usable(c, idx, cur_mi_cols, cur_mi_rows)) {
        mf_types[ref_ind] = REF_BWDREF;
        refs_selected[ref_ind++] = BWD_BUF_IDX;
        ref_stamp--;
    }

    idx = frame_index(c, ALT2_BUF_IDX);
    if (get_dist(c, alt2_frame_offset, cur_frame_offset) > 0 && idx >= 0 &&
        mf_usable(c, idx, cur_mi_cols, cur_mi_rows)) {
        mf_types[ref_ind] = REF_ALTREF2;
        refs_selected[ref_ind++] = ALT2_BUF_IDX;
        ref_stamp--;
    }

    idx = frame_index(c, ALT_BUF_IDX);
    if (get_dist(c, alt_frame_offset, cur_frame_offset) > 0 && ref_stamp >= 0 && idx >= 0 &&
        mf_usable(c, idx, cur_mi_cols, cur_mi_rows)) {
        mf_types[ref_ind] = REF_ALTREF;
        refs_selected[ref_ind++] = ALT_BUF_IDX;
        ref_stamp--;
    }

    idx = frame_index(c, LST2_BUF_IDX);
    if (idx >= 0 && ref_stamp >= 0 && mf_usable(c, idx, cur_mi_cols, cur_mi_rows)) {
        mf_types[ref_ind] = REF_LAST2;
        refs_selected[ref_ind++] = LST2_BUF_IDX;
        ref_stamp--;
    }

    for (rf = 0; rf < 7; ++rf) {
        idx = frame_index(c, rf);
        if (idx >= 0) {
            int rf_order_hint = order_hint_of(c, rf);

            cur_offset[rf] = get_dist(c, cur_frame_offset, rf_order_hint);
            cur_roffset[rf] = get_dist(c, rf_order_hint, cur_frame_offset);
        } else {
            cur_offset[rf] = 0;
            cur_roffset[rf] = 0;
        }
    }

    WR(c, av1_use_temporal0_mvs, 0);
    WR(c, av1_use_temporal1_mvs, 0);
    WR(c, av1_use_temporal2_mvs, 0);
    WR(c, av1_use_temporal3_mvs, 0);

    WR(c, av1_mf1_last_offset, 0);
    WR(c, av1_mf1_last2_offset, 0);
    WR(c, av1_mf1_last3_offset, 0);
    WR(c, av1_mf1_golden_offset, 0);
    WR(c, av1_mf1_bwdref_offset, 0);
    WR(c, av1_mf1_altref2_offset, 0);
    WR(c, av1_mf1_altref_offset, 0);

    for (n = 0; n < 3; n++) {
        if (n == 1) {
            WR(c, av1_mf2_last_offset, 0);
            WR(c, av1_mf2_last2_offset, 0);
            WR(c, av1_mf2_last3_offset, 0);
            WR(c, av1_mf2_golden_offset, 0);
            WR(c, av1_mf2_bwdref_offset, 0);
            WR(c, av1_mf2_altref2_offset, 0);
            WR(c, av1_mf2_altref_offset, 0);
        } else if (n == 2) {
            WR(c, av1_mf3_last_offset, 0);
            WR(c, av1_mf3_last2_offset, 0);
            WR(c, av1_mf3_last3_offset, 0);
            WR(c, av1_mf3_golden_offset, 0);
            WR(c, av1_mf3_bwdref_offset, 0);
            WR(c, av1_mf3_altref2_offset, 0);
            WR(c, av1_mf3_altref_offset, 0);
        }
        if (use_ref_frame_mvs && ref_ind > n && cur_offset[mf_types[n] - REF_LAST] <= MAX_FRAME_DISTANCE &&
            cur_offset[mf_types[n] - REF_LAST] >= -MAX_FRAME_DISTANCE)
            set_mf_offsets(c, n, refs_selected[n]);
    }

    WR(c, av1_cur_last_offset, cur_offset[0]);
    WR(c, av1_cur_last2_offset, cur_offset[1]);
    WR(c, av1_cur_last3_offset, cur_offset[2]);
    WR(c, av1_cur_golden_offset, cur_offset[3]);
    WR(c, av1_cur_bwdref_offset, cur_offset[4]);
    WR(c, av1_cur_altref2_offset, cur_offset[5]);
    WR(c, av1_cur_altref_offset, cur_offset[6]);

    WR(c, av1_cur_last_roffset, cur_roffset[0]);
    WR(c, av1_cur_last2_roffset, cur_roffset[1]);
    WR(c, av1_cur_last3_roffset, cur_roffset[2]);
    WR(c, av1_cur_golden_roffset, cur_roffset[3]);
    WR(c, av1_cur_bwdref_roffset, cur_roffset[4]);
    WR(c, av1_cur_altref2_roffset, cur_roffset[5]);
    WR(c, av1_cur_altref_roffset, cur_roffset[6]);

    WR(c, av1_mf1_type, mf_types[0] - REF_LAST);
    WR(c, av1_mf2_type, mf_types[1] - REF_LAST);
    WR(c, av1_mf3_type, mf_types[2] - REF_LAST);
}

/* rockchip_vpu981_av1_dec_set_reference_frames() */
static void set_reference_frames(Ctx *c)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    int allow_intrabc = (int)V383_AV1_INTRABC(pp);
    int ref_count[V383_AV1_MAX_SURFACES];
    int i, ref_frames = 0, scale_enable = 0;

    if (is_intra(frame_type(c)) && !allow_intrabc)
        return;

    v_zero(ref_count, sizeof(ref_count));
    if (!allow_intrabc) {
        for (i = 0; i < 7; i++) {
            int idx = frame_index(c, i);

            if (idx >= 0)
                ref_count[idx]++;
        }
        for (i = 0; i < V383_AV1_MAX_SURFACES; i++)
            if (ref_count[i])
                ref_frames++;
    } else {
        ref_frames = 1;
    }
    WR(c, av1_ref_frames, ref_frames);

    set_frame_sign_bias(c);

    for (i = REF_LAST; i <= REF_ALTREF; i++) {
        int ref = i - 1;
        int idx;
        int width, height;

        if (allow_intrabc) {
            idx = (int)c->cur;
            width = (int)c->width;
            height = (int)c->height;
        } else {
            idx = frame_index(c, ref);
            if (idx < 0)
                idx = any_surface(c);
            width = c->s->v383.surf[idx].width;
            height = c->s->v383.surf[idx].height;
            if (idx == (int)c->cur) {       /* nothing decoded yet */
                width = (int)c->width;
                height = (int)c->height;
            }
        }

        scale_enable |= set_ref(c, ref, idx, width, height);
        set_sign_bias(c, ref, c->s->sign_bias[i]);
    }
    WR(c, av1_ref_scaling_enable, scale_enable);

    WR(c, av1_ref0_gm_mode, V383_AV1_WM_TYPE(pp->frame_refs[0]));
    WR(c, av1_ref1_gm_mode, V383_AV1_WM_TYPE(pp->frame_refs[1]));
    WR(c, av1_ref2_gm_mode, V383_AV1_WM_TYPE(pp->frame_refs[2]));
    WR(c, av1_ref3_gm_mode, V383_AV1_WM_TYPE(pp->frame_refs[3]));
    WR(c, av1_ref4_gm_mode, V383_AV1_WM_TYPE(pp->frame_refs[4]));
    WR(c, av1_ref5_gm_mode, V383_AV1_WM_TYPE(pp->frame_refs[5]));
    WR(c, av1_ref6_gm_mode, V383_AV1_WM_TYPE(pp->frame_refs[6]));

    set_other_frames(c);
}

/* ---------------------------------------------------------- parameters */

static unsigned int hardware_tx_mode(unsigned int tx_mode)
{
    switch (tx_mode) {
    case 0: return ROCKCHIP_AV1_TX_MODE_ONLY_4X4;       /* V4L2_AV1_TX_MODE_ONLY_4X4 */
    case 1: return ROCKCHIP_AV1_TX_MODE_32x32;          /* _LARGEST */
    case 2: return ROCKCHIP_AV1_TX_MODE_SELECT;         /* _SELECT */
    default: return ROCKCHIP_AV1_TX_MODE_32x32;
    }
}

static void set_parameters(Ctx *c)
{
    const V383_DXVA_PicParams_AV1 *pp = c->pp;
    unsigned int skip0 = 0, skip1 = 0;

    WR(c, av1_skip_mode, V383_AV1_SKIP_MODE(pp));
    WR(c, av1_tempor_mvp_e, V383_AV1_USE_REF_FRAME_MVS(pp));
    WR(c, av1_delta_lf_res_log, pp->loop_filter.delta_lf_res);
    WR(c, av1_delta_lf_multi, V383_AV1_DELTA_LF_MULTI(pp));
    WR(c, av1_delta_lf_present, V383_AV1_DELTA_LF_PRESENT(pp));
    WR(c, av1_disable_cdf_update, V383_AV1_DISABLE_CDF_UPDATE(pp));
    WR(c, av1_allow_warp, V383_AV1_WARPED_MOTION(pp));
    WR(c, av1_show_frame, V383_AV1_SHOW_FRAME(pp));
    WR(c, av1_switchable_motion_mode, V383_AV1_SWITCHABLE_MOTION(pp));
    WR(c, av1_allow_masked_compound, V383_AV1_MASKED_COMPOUND(pp));
    WR(c, av1_allow_interintra, V383_AV1_INTERINTRA(pp));
    WR(c, av1_enable_intra_edge_filter, V383_AV1_INTRA_EDGE(pp));
    WR(c, av1_allow_filter_intra, V383_AV1_FILTER_INTRA(pp));
    WR(c, av1_enable_jnt_comp, V383_AV1_JNT_COMP(pp));
    WR(c, av1_enable_dual_filter, V383_AV1_DUAL_FILTER(pp));
    WR(c, av1_reduced_tx_set_used, V383_AV1_REDUCED_TX_SET(pp));
    WR(c, av1_allow_screen_content_tools, V383_AV1_SCREEN_CONTENT(pp));
    WR(c, av1_allow_intrabc, V383_AV1_INTRABC(pp));

    if (!V383_AV1_SCREEN_CONTENT(pp))
        WR(c, av1_force_interger_mv, 0);
    else
        WR(c, av1_force_interger_mv, V383_AV1_INTEGER_MV(pp));

    WR(c, av1_blackwhite_e, 0);
    WR(c, av1_delta_q_res_log, V383_AV1_DELTA_Q_RES(pp));
    WR(c, av1_delta_q_present, V383_AV1_DELTA_Q_PRESENT(pp));

    WR(c, av1_idr_pic_e, is_intra(frame_type(c)));
    WR(c, av1_quant_base_qindex, pp->quantization.base_qindex);
    WR(c, av1_bit_depth_y_minus8, c->bit_depth - 8);
    WR(c, av1_bit_depth_c_minus8, c->bit_depth - 8);

    WR(c, av1_mcomp_filt_type, pp->interp_filter);
    WR(c, av1_high_prec_mv_e, V383_AV1_HIGH_PRECISION_MV(pp));
    WR(c, av1_comp_pred_mode, V383_AV1_REFERENCE_MODE(pp) ? 2 : 0);

    WR(c, av1_transform_mode, hardware_tx_mode(V383_AV1_TX_MODE(pp)));
    WR(c, av1_max_cb_size, V383_AV1_SB128(pp) ? 7 : 6);
    WR(c, av1_min_cb_size, 3);

    WR(c, av1_comp_pred_fixed_ref, 0);
    WR(c, av1_comp_pred_var_ref0_av1, 0);
    WR(c, av1_comp_pred_var_ref1_av1, 0);
    WR(c, av1_filt_level_seg0, 0);
    WR(c, av1_filt_level_seg1, 0);
    WR(c, av1_filt_level_seg2, 0);
    WR(c, av1_filt_level_seg3, 0);
    WR(c, av1_filt_level_seg4, 0);
    WR(c, av1_filt_level_seg5, 0);
    WR(c, av1_filt_level_seg6, 0);
    WR(c, av1_filt_level_seg7, 0);

    WR(c, av1_qp_delta_y_dc_av1, pp->quantization.y_dc_delta_q);
    WR(c, av1_qp_delta_ch_dc_av1, pp->quantization.u_dc_delta_q);
    WR(c, av1_qp_delta_ch_ac_av1, pp->quantization.u_ac_delta_q);
    if (pp->quantization.qm_y != 0xFF) {        /* using_qmatrix */
        WR(c, av1_qmlevel_y, pp->quantization.qm_y);
        WR(c, av1_qmlevel_u, pp->quantization.qm_u);
        WR(c, av1_qmlevel_v, pp->quantization.qm_v);
    } else {
        WR(c, av1_qmlevel_y, 0xff);
        WR(c, av1_qmlevel_u, 0xff);
        WR(c, av1_qmlevel_v, 0xff);
    }

    WR(c, av1_lossless_e, is_lossless(c));
    WR(c, av1_quant_delta_v_dc, pp->quantization.v_dc_delta_q);
    WR(c, av1_quant_delta_v_ac, pp->quantization.v_ac_delta_q);

    /* SkipModeFrame[] (LAST = 1), whenever skip mode is allowed (the
     * V4L2 control carries them then, present or not) */
    skip0 = c->h.skip_ref0;
    skip1 = c->h.skip_ref1;
    WR(c, av1_skip_ref0, skip0 ? skip0 : 1);
    WR(c, av1_skip_ref1, skip1 ? skip1 : 1);

    v981_addr(c, AV1_MC_SYNC_CURR, c->in->aux_dma + V981_AUX_TILE_BUF);
    v981_addr(c, AV1_MC_SYNC_LEFT, c->in->aux_dma + V981_AUX_TILE_BUF);
}

/* ------------------------------------------------------------ buffers */

static void set_input_buffer(Ctx *c)
{
    unsigned int off0 = c->in->tiles[c->tile_of[0]].DataOffset;
    unsigned int start_bit = (off0 & 0xf) * 8;
    unsigned int offset = off0 & ~0xfu;

    WR(c, av1_strm_buffer_len, c->in->stream_buf_len);
    WR(c, av1_strm_start_bit, start_bit);
    WR(c, av1_stream_len, c->in->stream_len);
    WR(c, av1_strm_start_offset, 0);
    v981_addr(c, AV1_INPUT_STREAM, c->in->stream_dma + offset);
}

static void set_output_buffer(Ctx *c)
{
    unsigned int luma_addr = c->in->surfaces[c->cur].ref_dma;

    v981_addr(c, AV1_TILE_OUT_LU, luma_addr);
    v981_addr(c, AV1_TILE_OUT_CH, luma_addr + luma_size(c->in, c->bit_depth));
    v981_addr(c, AV1_TILE_OUT_MV, luma_addr + chroma_size(c->in, c->bit_depth));
}

/* rockchip_vpu981_postproc_enable() */
static void postproc_enable(Ctx *c)
{
    int width = (int)c->in->pic_width;
    int height = (int)c->in->pic_height;

    WR(c, av1_pp_out_e, 1);
    WR(c, av1_pp_in_format, 0);
    WR(c, av1_pp0_dup_hor, 1);
    WR(c, av1_pp0_dup_ver, 1);

    WR(c, av1_pp_in_height, height / 2);
    WR(c, av1_pp_in_width, width / 2);
    WR(c, av1_pp_out_height, height);
    WR(c, av1_pp_out_width, width);
    WR(c, av1_pp_out_y_stride, c->in->out_stride);
    WR(c, av1_pp_out_c_stride, c->in->out_stride);
    WR(c, av1_pp_out_format, c->bit_depth > 8 ? 1 : 3);         /* P010 : NV12 */

    WR(c, av1_ppd_blend_exist, 0);
    WR(c, av1_ppd_dith_exist, 0);
    WR(c, av1_ablend_crop_e, 0);
    WR(c, av1_pp_format_customer1_e, 0);
    WR(c, av1_pp_crop_exist, 0);
    WR(c, av1_pp_up_level, 0);
    WR(c, av1_pp_down_level, 0);
    WR(c, av1_pp_exist, 0);

    v981_addr(c, AV1_PP_OUT_LU, c->in->surfaces[c->cur].out_luma_dma);
    v981_addr(c, AV1_PP_OUT_CH, c->in->surfaces[c->cur].out_chroma_dma);
}

/* ------------------------------------------------------------- build */

void v981_av1_reset(V981_Av1State *s)
{
    v_zero(s, sizeof(*s));
    v383_av1_reset(&s->v383);
    v981_av1_set_default_cdfs((struct av1cdfs *)s->def_cdf, (struct mvcdfs *)s->def_ndvc);
}

int v981_av1_build(const V981_Av1Input *in, V383_RegFile *out)
{
    const V383_DXVA_PicParams_AV1 *pp = in->pp;
    V981_Av1State *s = in->state;
    Ctx ctx, *c = &ctx;
    unsigned int i, cols_base, col_need, height64, hsb, stripes, n;
    unsigned int db_data, db_ctrl, cdef, sr, lr;
    V383_Av1SurfState *cs;

    v_zero(out, sizeof(*out));
    if (!pp || !s || !in->aux_cpu || !in->surfaces || !in->tiles)
        return V383_E_INVALID;

    /* the previous frame's adapted CDFs first */
    v981_av1_finish(s, in->aux_cpu);

    v_zero(c, sizeof(*c));
    c->in = in;
    c->pp = pp;
    c->s = s;
    c->regs = s->regs;
    c->cur = pp->CurrPicTextureIndex;
    c->bit_depth = pp->bitdepth ? pp->bitdepth : 8;
    c->cols = pp->tiles.cols;
    c->rows = pp->tiles.rows;

    if (V383_AV1_MONO_CHROME(pp) || !V383_AV1_SUBSAMPLING_X(pp) || !V383_AV1_SUBSAMPLING_Y(pp) ||
        (c->bit_depth != 8 && c->bit_depth != 10))
        return V383_E_UNSUPPORTED;
    if (c->cur >= in->num_surfaces || c->cur >= V383_AV1_MAX_SURFACES)
        return V383_E_INVALID;
    if (!c->cols || !c->rows || c->cols > 64 || c->rows > 64 || c->cols * c->rows > V981_AV1_MAX_TILES ||
        in->num_tiles < c->cols * c->rows)
        return V383_E_UNSUPPORTED;

    v383_av1_derive(pp, 0, &s->v383, &c->h);
    c->width = c->h.frame_width;
    c->height = pp->height;
    if (!c->width || !c->height || c->width > in->pic_width || c->height > in->pic_height ||
        (in->pic_width & 15) || (in->pic_height & 15) || in->out_stride < in->pic_width * (c->bit_depth > 8 ? 2 : 1))
        return V383_E_UNSUPPORTED;

    if (in->error_resilient >= 0)
        c->er = in->error_resilient ? 1u : 0u;
    else
        c->er = (V383_AV1_FRAME_TYPE(pp) == V383_AV1_SWITCH_FRAME ||
                 (V383_AV1_FRAME_TYPE(pp) == V383_AV1_KEY_FRAME && V383_AV1_SHOW_FRAME(pp))) ? 1u : 0u;

    /* group_entry[]: tile id (row * cols + column) -> DXVA tile */
    for (i = 0; i < V981_AV1_MAX_TILES; i++)
        c->tile_of[i] = -1;
    for (i = 0; i < in->num_tiles; i++) {
        unsigned int id = (unsigned int)in->tiles[i].row * c->cols + in->tiles[i].column;

        if (in->tiles[i].row < c->rows && in->tiles[i].column < c->cols && c->tile_of[id] < 0)
            c->tile_of[id] = (int)i;
    }
    for (i = 0; i < c->cols * c->rows; i++)
        if (c->tile_of[i] < 0)
            return V383_E_INVALID;
    c->tile_size_bytes = in->tile_size_bytes ? in->tile_size_bytes : v981_av1_tile_size_bytes(in->tiles, in->num_tiles);
    if (!c->tile_size_bytes)
        c->tile_size_bytes = 4;

    /* the column buffers, as rockchip_vpu981_av1_dec_tiles_reallocate()
     * sizes them for this frame */
    height64 = ALIGN_UP(c->height, 64u);
    hsb = height64 / 64;
    stripes = ((height64 + 8) + 63) / 64;
    cols_base = in->aux_dma + V981_AUX_COLS;
    col_need = cols_size(c->height, c->bit_depth, c->cols);
    if (V981_AUX_COLS + col_need > in->aux_size)
        return V383_E_UNSUPPORTED;
    db_data = cols_base;
    n = ALIGN_UP(height64 * 12 * c->bit_depth / 8, 128u) * c->cols;
    db_ctrl = db_data + n;
    n = ALIGN_UP(height64 * 2 * 16 / 4, 128u) * c->cols;
    cdef = db_ctrl + n;
    n = ALIGN_UP(hsb * 44 * c->bit_depth * 16 / 8, 128u) * c->cols;
    sr = cdef + n;
    n = ALIGN_UP(hsb * (3040 + 1280), 128u) * c->cols;
    lr = sr + n;
    (void)stripes;

    /* rockchip_vpu981_postproc_enable() comes first (hantro_start_prepare_run()) */
    postproc_enable(c);

    set_parameters(c);
    set_global_model(c);
    set_tile_info(c);
    set_reference_frames(c);
    set_segmentation(c);
    set_loopfilter(c, db_data, db_ctrl);
    set_picture_dimensions(c, sr);
    set_cdef(c, cdef);
    set_lr(c, lr);
    set_fgs(c);
    set_prob(c);

    WR(c, av1_dec_mode, AV1_DEC_MODE);
    WR(c, av1_dec_out_ec_byte_word, 0);
    WR(c, av1_write_mvs_e, 1);
    WR(c, av1_dec_out_ec_bypass, 1);
    WR(c, av1_dec_clk_gate_e, 1);

    WR(c, av1_dec_abort_e, 0);
    WR(c, av1_dec_tile_int_e, 0);

    WR(c, av1_dec_alignment, 64);
    WR(c, av1_apf_disable, 0);
    WR(c, av1_apf_threshold, 8);
    WR(c, av1_dec_buswidth, 2);
    WR(c, av1_dec_max_burst, 16);
    WR(c, av1_error_conceal_e, 0);
    WR(c, av1_axi_rd_ostd_threshold, 64);
    WR(c, av1_axi_wr_ostd_threshold, 64);

    WR(c, av1_ext_timeout_cycles, 0xfffffff);
    WR(c, av1_ext_timeout_override_e, 1);
    WR(c, av1_timeout_cycles, 0xfffffff);
    WR(c, av1_timeout_override_e, 1);

    set_output_buffer(c);
    set_input_buffer(c);

    WR(c, av1_dec_e, 1);

    /* the register file: every register this state has written so far,
     * with its current value (the driver writes register 1, which starts
     * the decoder, last) */
    for (i = 0; i < V383_MASK_WORDS; i++) {
        s->touched[i] |= c->written[i];
        out->write_mask[i] = s->touched[i];
    }
    for (i = 0; i < V383_NUM_REGS; i++)
        out->regs[i] = (out->write_mask[i / 32] & (1u << (i % 32))) ? s->regs[i] : 0;
    out->core_timeout = 0;

    /* what later frames need to know of this surface (the VDPU383
     * builder's state, which v383_av1_derive() reads) */
    cs = &s->v383.surf[c->cur];
    cs->valid = 1;
    cs->frame_type = (unsigned char)V383_AV1_FRAME_TYPE(pp);
    cs->order_hint = pp->order_hint;
    for (i = 0; i < 7; i++)
        cs->ref_hints[i] = (unsigned char)c->h.slot_order_hint[c->h.ref_frame_idx[i]];
    cs->width = (unsigned short)c->width;
    cs->upscaled_width = (unsigned short)c->h.upscaled_width;
    cs->height = (unsigned short)c->height;
    s->v383.frames++;
    s->frames++;
    return V383_OK;
}
