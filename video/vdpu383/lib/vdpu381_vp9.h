/*
 * vdpu381_vp9.h - DXVA VP9 frame -> RK3588 VDPU381 register file
 *
 * The VDPU381 counterpart of vdpu383_vp9.h, under the same rules (no
 * KMDF, WDM, Win32 or C library calls, no allocation, no floating point).
 *
 * What differs from the VDPU383, and why this is a builder of its own:
 *
 * - The VDPU381 does not read the compressed header. Its probability
 *   updates are handed over as a flag per probability and the coded update
 *   value (the "delta" record, register 160), which the decoder merges into
 *   the context it starts from (register 162). So the compressed header is
 *   read here, with a boolean decoder (v381_vp9_read_compressed_header()),
 *   and the bitstream's CPU view is needed.
 * - It reads the uncompressed header itself (the stream starts at the
 *   frame's first byte), but keeps nothing across frames: the previous
 *   frame's segmentation features, loop filter deltas and flags are given
 *   in registers 67..75 and 94.
 * - It adapts the probabilities at the end of the frame itself and writes
 *   the result (register 172), with symbol counts in a buffer of its own
 *   (register 167).
 *
 * Where the layouts come from: Rockchip MPP, the VDPU381 HAL
 * mpp/hal/rkdec/vp9d/hal_vp9d_vdpu34x.c (registers) and hal_vp9d_com.c
 * hal_vp9d_prob_flag_delta() (the delta record), both Apache-2.0 only:
 * nothing of them is copied, the packer and the register setup are written
 * from their field lists. The compressed header reader is a port of MPP's
 * mpp/codec/dec/vp9/vp9d_parser.c read_compressed_header() and
 * vp9d_codec.c (boolean decoder), which are Apache-2.0 OR MIT, used here
 * under MIT. The default probability table and its layout are the VDPU383
 * library's (vdpu383_vp9.c; MPP writes both decoders' with one function).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef VDPU381_VP9_H
#define VDPU381_VP9_H

#include "vdpu381_h264.h"
#include "vdpu383_vp9.h"        /* V383_Vp9Probs, default tables, DXVA VP9 */

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The auxiliary buffer: V381_VP9_AUX_SIZE bytes, 4 KiB aligned, below
 * 4 GiB, device readable and writable, zeroed before the first frame and
 * kept for the whole stream.
 */
#define V381_VP9_AUX_DELTA_OFF      0x00000     /* flag/delta record, rewritten per frame */
#define V381_VP9_DELTA_BYTES        4864
#define V381_VP9_AUX_COUNT_OFF      0x02000     /* symbol counts, the decoder's */
#define V381_VP9_COUNT_BYTES        13208
#define V381_VP9_AUX_DEFPROB_OFF    0x06000     /* default probabilities, constant */
#define V381_VP9_AUX_SCRATCH_OFF    0x08000     /* adapted context of a frame that keeps none */
#define V381_VP9_AUX_CTX_OFF(i)     (0x0A000 + (i) * 0x2000)   /* frame contexts 0..3 */
#define V381_VP9_AUX_SEGID_OFF(i)   (0x12000 + (i) * 0x48000)  /* segment maps 0, 1 */
#define V381_VP9_SEGID_BYTES        (73728 * 4)                /* 32 bytes per 64x64: 8192 x 4608 */
#define V381_VP9_AUX_HYBRID_OFF     0xA2000     /* V381_VP9_OPT_INTRA_DEFAULT_COEF's table */
#define V381_VP9_AUX_SIZE           0xA4000

/* What the compressed header says: tx_mode, reference_select (0 single,
 * 1 compound, 2 per block) and per probability whether it is updated and
 * the coded update value (diff_update_prob()'s delp, or for the motion
 * vector probabilities the new probability (v << 1) | 1). Fields as
 * V383_Vp9Probs, spec order (partition context 0 is 8x8); uv_mode unused. */
typedef struct V381_Vp9CompHdr {
    unsigned char tx_mode;
    unsigned char reference_mode;
    V383_Vp9Probs flag;
    V383_Vp9Probs delta;
} V381_Vp9CompHdr;

/* What the decoder remembers between frames, as V383_Vp9State: reset
 * before the first frame, built exactly once per frame submitted. */
typedef struct V381_Vp9State {
    unsigned char  ctx_valid[4];
    unsigned char  segid_flag;          /* MPP last_segid_flag */
    unsigned char  colmv_last;
    unsigned char  tables_written;
    unsigned char  frames;              /* saturating */
    unsigned char  last_show_frame;
    unsigned char  last_intra_only;
    unsigned char  last_seg_enabled;    /* MPP: sticky, cleared by an intra frame */
    unsigned char  segid_zero;          /* bit i: segment map i is known to be all zero */
    unsigned char  last_abs_delta;
    unsigned char  last_feature_mask[8];
    short          last_feature_data[8][3];
    signed char    last_ref_deltas[4];
    signed char    last_mode_deltas[2];
    unsigned int   last_width, last_height;
    unsigned int   mv_base, pre_mv;     /* V381_VP9_OPT_SURFACE_COLMV: MPP's mv_base_addr, pre_mv_base_addr */
    /* the decoder's frame numbers (MPP's multi-core bookkeeping) */
    unsigned int   poc;
    unsigned int   col_ref_poc, segid_ref_poc, prob_ref_poc[4];
    unsigned int   surface_poc[128];
    /* this frame's compressed header (kept here, off the stack) */
    V381_Vp9CompHdr hdr;
} V381_Vp9State;

/* Choices for which MPP and the VP9 specification differ (vdpu381_vp9.c). */
#define V381_VP9_OPT_MPP_INTRA_RESET    0x01    /* as V383_VP9_OPT_MPP_INTRA_RESET */
#define V381_VP9_OPT_MPP_UPDATE_BUF     0x02    /* as V383_VP9_OPT_MPP_UPDATE_BUF */
#define V381_VP9_OPT_EXACT_LASTTILE     0x04    /* register 78: the last tile's length, not MPP's
                                                 * (length - compressed header) */
#define V381_VP9_OPT_INTRA_DEFAULT_COEF 0x08    /* an intra-only frame starts from context 0 with
                                                 * default skip, tx and coefficient probabilities
                                                 * (what MPP's default table holds then) */
#define V381_VP9_OPT_SURFACE_COLMV      0x10    /* MPP's co-located MVs: one buffer per surface
                                                 * (V383_Surface.colmv_dma), registers 181..183
                                                 * the references' own, 170 MPP's pre_mv */
#define V381_VP9_OPT_COLMV_RAW          0x20    /* colmv compression off (register 12 bit 1) */
#define V381_VP9_OPT_CLEAR_COUNTS       0x40    /* zero the symbol count buffer before each frame */
#define V381_VP9_OPT_ALLOW_TINY         0x80    /* decode frames under V381_VP9_MIN_SIZE anyway */

/* Frames narrower or lower than this are refused (V383_E_UNSUPPORTED): on
 * the TaishanPi 4M every inter frame of the vp90-2-02-size vectors with a
 * side of 8 to 18 decoded wrong (key frames right), 32 and up right. */
#define V381_VP9_MIN_SIZE               32

typedef struct V381_Vp9Input {
    const V383_DXVA_PicParams_VP9 *pp;
    V381_Vp9State *state;
    unsigned int   options;             /* V381_VP9_OPT_* */

    /* The frame from its first byte (the uncompressed header): CPU view
     * (the compressed header is read) and bus address. The decoder reads
     * v381_vp9_stream_read_len(stream_len) bytes, which the caller
     * provides, zero past stream_len. */
    const unsigned char *stream_cpu;
    unsigned int   stream_dma;
    unsigned int   stream_len;

    unsigned char *aux_cpu;             /* V381_VP9_AUX_SIZE, kept between frames */
    unsigned int   aux_dma;
    unsigned int   rcb_dma;             /* v381_rcb_size() bytes */
    unsigned int   colmv_dma[2];        /* two of v381_vp9_colmv_size() bytes, kept between frames */

    /* Surfaces, indexed by DXVA Index7Bits, all with the same strides,
     * NV12; colmv_dma (v381_vp9_colmv_size() bytes) only with
     * V381_VP9_OPT_SURFACE_COLMV. */
    const V383_Surface *surfaces;
    unsigned int   num_surfaces;
    unsigned int   hor_stride;          /* bytes, multiple of 16; 10 bit: v381_nv15_hor_stride() */
    unsigned int   ver_stride;          /* lines, multiple of 8 */
} V381_Vp9Input;

void v381_vp9_reset(V381_Vp9State *s);

/* Bytes the decoder reads for a frame of stream_len bytes (MPP: to 16, + 128). */
unsigned int v381_vp9_stream_read_len(unsigned int stream_len);

/* Bytes of one co-located motion vector buffer (MPP's size, compressed). */
unsigned int v381_vp9_colmv_size(unsigned int width, unsigned int height);

/* Read the compressed header of the frame (stream from its first byte).
 * 0, or V383_E_STREAM when it does not fit or its marker bit is set. */
int v381_vp9_read_compressed_header(const V383_DXVA_PicParams_VP9 *pp, const unsigned char *stream,
                                    unsigned int stream_len, V381_Vp9CompHdr *out);

/* The flag/delta record (V381_VP9_DELTA_BYTES) on its own (selftest). */
void v381_vp9_write_delta(const V383_DXVA_PicParams_VP9 *pp, const V381_Vp9CompHdr *h, unsigned char *out);

/* Build the register file, fill the auxiliary buffer and advance the state.
 * V383_E_UNSUPPORTED: not profile 0 (8 bit) or 2 (10 bit) 4:2:0, or more superblocks than 8192 x 4608. */
int v381_vp9_build(const V381_Vp9Input *in, V383_RegFile *out);

#ifdef __cplusplus
}
#endif

#endif /* VDPU381_VP9_H */
