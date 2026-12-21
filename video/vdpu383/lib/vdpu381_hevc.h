/*
 * vdpu381_hevc.h - DXVA HEVC picture -> RK3588 VDPU381 register file
 *
 * The HEVC counterpart of vdpu381_h264.h. Input and output are the VDPU383
 * library's (V383_HevcInput, V383_RegFile, registers 0..V381_NUM_REGS-1
 * used), so a caller that builds VDPU383 HEVC pictures builds these too:
 * only the auxiliary buffer layout, the colmv size and the row buffer size
 * differ, below.
 *
 * Where the values come from: mainline Linux 7.4,
 * drivers/media/platform/rockchip/rkvdec/rkvdec-vdpu381-hevc.c,
 * rkvdec-hevc-common.c (RPS table, scaling list layout) and rkvdec.c
 * (vdpu381 variant: row buffers, colmv size, transpose_and_flatten_matrices).
 * The RPS table has the VDPU383's format (one writer in mainline for both),
 * so v383_hevc_rebuild_rps() and v383_hevc_write_rps_table() serve here too.
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef VDPU381_HEVC_H
#define VDPU381_HEVC_H

#include "vdpu381_h264.h"
#include "vdpu383_hevc.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * The auxiliary buffer: V383_HEVC_AUX_SIZE (64 KiB) as for the VDPU383,
 * laid out as mainline's struct rkvdec_hevc_priv_tbl split into pages.
 */
#define V381_HEVC_AUX_PPS_OFF       0x0000      /* 64 x 112 bytes, by pps id */
#define V381_HEVC_SPSPPS_BYTES      112         /* struct rkvdec_sps_pps_packet */
#define V381_HEVC_AUX_RPS_OFF       0x2000      /* V383_HEVC_RPS_BYTES */
#define V381_HEVC_AUX_SCALING_OFF   0x3000      /* struct scaling_factor, 1360 bytes */
#define V381_HEVC_SCALING_BYTES     1360
#define V381_HEVC_AUX_CABAC_OFF     0x4000      /* V383_HEVC_CABAC_BYTES (mainline's table) */

/* Row buffer bytes for a picture of this size: the ten buffers of
 * mainline's vdpu381_rcb_sizes, 64-aligned width and height, each 4 KiB
 * aligned (the layout v381_set_rcb() writes). Also used for VP9. */
unsigned int v381_rcb_size(unsigned int width, unsigned int height);

/* Registers 133..142: the row buffers in rcb_dma, as v381_rcb_size(). */
void v381_set_rcb(V383_RegFile *rf, unsigned int rcb_dma, unsigned int width, unsigned int height);

/* Co-located MV bytes per surface: v381_h264_colmv_size() (mainline's
 * rkvdec_colmv_size(), colmv compression off). */
unsigned int v381_hevc_colmv_size(unsigned int width, unsigned int height);

/* The SPS/PPS record on its own (vdpu381test selftest). */
void v381_hevc_write_spspps(const V383_DXVA_PicParams_HEVC *pp, unsigned int vps_id, unsigned int sps_id,
                            unsigned int pps_id, unsigned char out[V381_HEVC_SPSPPS_BYTES]);

/* The scaling list record on its own (selftest). */
void v381_hevc_write_scaling(const V383_DXVA_Qmatrix_HEVC *qm, unsigned char out[V381_HEVC_SCALING_BYTES]);

/* Build the register file and fill the auxiliary buffer. The surfaces'
 * colmv_dma are v381_hevc_colmv_size() bytes each; rcb_dma is
 * v381_rcb_size() bytes. 4:2:0, 8 bit (Main, NV12) or 10 bit (Main 10,
 * NV15: hor_stride at least width * 10 / 8; give it MPP's,
 * v381_nv15_hor_stride() in v38x_nv15.h). */
int v381_hevc_build(const V383_HevcInput *in, V383_RegFile *out);

#ifdef __cplusplus
}
#endif

#endif /* VDPU381_HEVC_H */
