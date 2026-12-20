/*
 * vdpu381_h264.h - DXVA H.264 picture -> RK3588 VDPU381 (rkvdec2) register file
 *
 * The RK3588's two video decoder cores (rkvdec0 at 0xFDC38000, rkvdec1 at
 * 0xFDC40000) are VDPU381: the same block layout as the RK3576's VDPU383
 * (link registers at +0x000, the function block at +0x100, the reference
 * read cache at +0x600) but a different register file, started through
 * function register 10 instead of the link block, with its interrupt
 * status in function register 224. The IOMMU instances are at +0x700 and
 * +0x740 (rk3588-base.dtsi vdec0_mmu), the same v2 format as the RK3576's.
 *
 * Same rules as vdpu383_h264.h: plain C, no allocation, no floating point,
 * no C library; the input structure (V383_H264Input) and the output
 * (V383_RegFile, of which registers 0..V381_NUM_REGS-1 are used) are the
 * VDPU383 library's, so a caller that has one has the other.
 *
 * Where the values come from: mainline Linux 7.4,
 * drivers/media/platform/rockchip/rkvdec/rkvdec-vdpu381-h264.c,
 * rkvdec-vdpu381-regs.h, rkvdec-h264-common.c and rkvdec.c (vdpu381
 * variant: RCB sizes, colmv size, interrupt handling). The reference
 * picture set record, the default reference lists and the CABAC table
 * are the ones the VDPU383 library already builds: mainline uses one
 * format (and one table) for both.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef VDPU381_H264_H
#define VDPU381_H264_H

#include "vdpu383_h264.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------ hardware */

#define V381_NUM_REGS           320         /* function registers 0..319 (0x100..0x5FF) */

#define V381_MMU0_OFFSET        0x700
#define V381_MMU1_OFFSET        0x740

/* Function registers (word index). */
#define V381_REG_DEC_MODE       9
#define V381_REG_DEC_E          10          /* write 1: start (VDPU381_REG_DEC_E, 0x28) */
#define V381_REG_IMPORTANT_EN   11
#define V381_REG_STRM_LEN       16
#define V381_REG_TIMEOUT        32
#define V381_REG_STRM_BASE      128
#define V381_REG_STA_INT        224         /* VDPU381_REG_STA_INT, 0x380; write 0 to clear */

/* Register 224 (vendor mpp_rkvdec2.h RKVDEC_*_STA) */
#define V381_STA_IRQ            0x0001
#define V381_STA_IRQ_RAW        0x0002
#define V381_STA_FRAME_RDY      0x0004
#define V381_STA_BUS_ERR        0x0008
#define V381_STA_ERROR          0x0010
#define V381_STA_TIMEOUT        0x0020
#define V381_STA_BUF_EMPTY      0x0040
#define V381_STA_COLMV_REF_ERR  0x0080
#define V381_STA_CABAC_END      0x0100
#define V381_STA_SOFTRESET_RDY  0x0200
#define V381_STA_ERROR_MASK     0x00F8

/* Reference read caches (vendor mpp_rkvdec2.h RKVDEC_REG_CACHE*, function
 * offsets 0x510..0x59c = block offsets 0x610..0x69c): three of them. */
#define V381_CACHE_CLR(n)       (0x610 + (n) * 0x40)
#define V381_CACHE_MAX_READS    0x618
#define V381_CACHE_SIZE(n)      (0x61C + (n) * 0x40)

/* ----------------------------------------------------------- buffers */

/*
 * The auxiliary buffer: V383_H264_AUX_SIZE bytes, as for the VDPU383,
 * laid out as mainline's struct rkvdec_h264_priv_tbl split into pages.
 */
#define V381_H264_AUX_CABAC_OFF     0x0000      /* 3712 bytes */
#define V381_H264_AUX_RPS_OFF       0x1000      /* 128 bytes used */
#define V381_H264_AUX_SCALING_OFF   0x2000      /* 6 x 16 + 6 x 64 bytes, then 128 of padding */
#define V381_H264_AUX_PPS_OFF       0x3000      /* 256 x 48 bytes, by pps id */
#define V381_H264_SPSPPS_BYTES      48          /* struct rkvdec_sps_pps */

/* ----------------------------------------------------------- functions */

/* Row buffer bytes for a picture of this size (luma pixels), the ten
 * buffers of mainline's vdpu381_rcb_sizes each 4 KiB aligned. */
unsigned int v381_h264_rcb_size(unsigned int width, unsigned int height);

/* Co-located MV bytes per surface (mainline rkvdec_colmv_size()). */
unsigned int v381_h264_colmv_size(unsigned int width, unsigned int height);

/* 1 when the first NAL unit of the buffer is an IDR slice (type 5). */
int v381_h264_stream_is_idr(const unsigned char *stream, unsigned int len);

/* Build the register file and fill the auxiliary buffer. The address
 * registers the driver checks are v381_is_addr_reg()'s (vdpu383_check.h). */
int v381_h264_build(const V383_H264Input *in, V383_RegFile *out);

#ifdef __cplusplus
}
#endif

#endif /* VDPU381_H264_H */
