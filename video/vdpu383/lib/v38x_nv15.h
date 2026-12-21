/*
 * v38x_nv15.h - the decoders' 10-bit output (NV15) to P010
 *
 * The RK3576 VDPU383 and the RK3588 VDPU381 write 10-bit pictures as NV15:
 * the NV12 plane layout, each row four samples in five bytes, least
 * significant bits first (mainline V4L2_PIX_FMT_NV15; MPP
 * MPP_FMT_YUV420SP_10BIT). Neither writes P010 (mainline's rkvdec offers
 * NV15 as the only 10-bit format for both), which is what D3D11 10-bit
 * decoding uses (DXGI_FORMAT_P010: 16-bit samples, the value in the upper
 * ten bits, chroma interleaved). A 10-bit decoder therefore decodes into
 * its own NV15 surfaces and this unpacks each shown picture into the
 * application's P010 texture: on the CPU here, a GPU shader later.
 *
 * Header only, no C library, no floating point: kernel, UMD and
 * vdpu383test use it alike.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef V38X_NV15_H
#define V38X_NV15_H

#ifndef V383_INLINE
#ifdef _MSC_VER
#define V383_INLINE static __inline
#else
#define V383_INLINE static inline
#endif
#endif

/* Sample x of an NV15 row (0..1023). */
V383_INLINE unsigned int v38x_nv15_sample(const unsigned char *row, unsigned int x)
{
    unsigned int bit = x * 10, v = row[bit >> 3] | ((unsigned int)row[(bit >> 3) + 1] << 8);

    return (v >> (bit & 7)) & 0x3FF;
}

/* One row of n samples (a chroma row: n = 2 * its width) into P010:
 * little-endian 16-bit words, the sample in bits 6..15. */
V383_INLINE void v38x_nv15_row_to_p010(const unsigned char *src, unsigned short *dst, unsigned int n)
{
    unsigned int i = 0;

    /* whole groups of four samples (five bytes) */
    for (; i + 4 <= n; i += 4, src += 5) {
        unsigned int b0 = src[0], b1 = src[1], b2 = src[2], b3 = src[3], b4 = src[4];

        dst[i + 0] = (unsigned short)(((b0 | (b1 << 8)) & 0x3FF) << 6);
        dst[i + 1] = (unsigned short)((((b1 >> 2) | (b2 << 6)) & 0x3FF) << 6);
        dst[i + 2] = (unsigned short)((((b2 >> 4) | (b3 << 4)) & 0x3FF) << 6);
        dst[i + 3] = (unsigned short)((((b3 >> 6) | (b4 << 2)) & 0x3FF) << 6);
    }
    for (; i < n; i++) {
        unsigned int bit = (i & 3) * 10, v = src[bit >> 3] | ((unsigned int)src[(bit >> 3) + 1] << 8);

        dst[i] = (unsigned short)(((v >> (bit & 7)) & 0x3FF) << 6);
    }
}

/*
 * A picture: width x height luma samples from src (rows src_stride bytes
 * apart, chroma at src + src_stride * src_height), to dst (rows dst_stride
 * bytes apart, chroma at dst + dst_stride * dst_height). Width and height
 * even (D3D11 P010 sizes are).
 */
V383_INLINE void v38x_nv15_to_p010(const unsigned char *src, unsigned int src_stride, unsigned int src_height,
                                   unsigned char *dst, unsigned int dst_stride, unsigned int dst_height,
                                   unsigned int width, unsigned int height)
{
    unsigned int y;

    for (y = 0; y < height; y++)
        v38x_nv15_row_to_p010(src + (unsigned long long)y * src_stride,
                              (unsigned short *)(dst + (unsigned long long)y * dst_stride), width);
    src += (unsigned long long)src_stride * src_height;
    dst += (unsigned long long)dst_stride * dst_height;
    for (y = 0; y < height / 2; y++)
        v38x_nv15_row_to_p010(src + (unsigned long long)y * src_stride,
                              (unsigned short *)(dst + (unsigned long long)y * dst_stride), width);
}

/* The codecs v381_nv15_hor_stride() knows. */
#define V381_NV15_HEVC 0
#define V381_NV15_VP9  1

/*
 * Row pitch in bytes of a 10-bit (NV15) picture width samples wide on the
 * RK3588's VDPU381: MPP's. MPP drives the RK3588's decoder with its vdpu34x
 * HALs, which set the frame slots' horizontal alignment to
 * mpp_align_256_odd() (hal_h265d_vdpu34x.c, hal_vp9d_vdpu34x.c; osal
 * mpp_common.c: MPP_ALIGN(v, 256) | 256, an odd multiple of 256), applied
 * to the row's bytes (mpp_buf_slot.c prepare_info_set_legacy()). HEVC: the
 * parser's row is the width aligned to 64 samples, times 10 / 8
 * (h265d_dpb.c); VP9 leaves it to the slots: width * 10 / 8. The bytes
 * are rounded up here (MPP truncates), so a row whose last sample is cut
 * by the truncation still fits.
 *
 * Board (TaishanPi 4M): VP9 profile 2 at 352 x 288 with a 448-byte pitch
 * mismatched from the first frame; with 768 it matched FFmpeg.
 */
V383_INLINE unsigned int v381_nv15_hor_stride(unsigned int width, unsigned int codec)
{
    unsigned int px = codec == V381_NV15_HEVC ? (width + 63) & ~63u : width;
    unsigned int bytes = (px * 10 + 7) / 8;

    return ((bytes + 255) & ~255u) | 256;
}

#endif /* V38X_NV15_H */
