/*
 * vpu981_av1.h - DXVA AV1 picture -> register file of the RK3588's AV1
 * decoder (VPU981, a Verisilicon block at 0xFDC70000)
 *
 * The RK3588 does not decode AV1 in its VDPU381 cores: it has a separate
 * Verisilicon decoder with its own IOMMU (verisilicon,iommu-1.2 at
 * 0xFDCA0000), its own interrupts (SPI 108 decoder, SPI 109 IOMMU), power
 * domain (PD_AV1), clocks and resets. vdpu383.sys runs it as a third
 * decoder kind (ip 981, ACPI\RKCP0981), with the same buffers, sessions,
 * imports and IOCTLs as the other two.
 *
 * Under the library's rules: no KMDF, WDM, Win32 or C library calls, no
 * allocation, no floating point.
 *
 * What the decoder does itself, and what it is given (mainline
 * rockchip_vpu981_hw_av1_dec.c, from which this is ported):
 *
 * - It reads the tile data: the stream buffer and a tile table (start and
 *   end of every tile). DXVA's bitstream buffer and DXVA_Tile_AV1 are
 *   exactly that, so nothing is wrapped in OBUs (unlike the RK3576's
 *   VDPU383, which parses OBUs itself).
 * - The frame header comes in registers; global motion, film grain and
 *   the tile table in small buffers.
 * - It does NOT keep CDFs: it reads one probability table and writes the
 *   adapted one. The builder keeps the adapted CDFs of every surface
 *   (V981_Av1State) as mainline keeps them per reference slot, and builds
 *   the next frame's table from the primary reference's.
 * - It decodes into its own picture format (4x4 tiled, with the motion
 *   vectors behind it); references are read from there. The post-processor
 *   writes the output picture, linear NV12 (or P010 for 10 bit), into the
 *   surface the application sees.
 *
 * DXVA_PicParams_AV1 lacks a few things a V4L2 frame control has: the
 * slots' order hints, frame types and sizes and the order hints of their
 * own references (kept per surface from when each was decoded), the skip
 * mode frames (derived, v383_av1_derive()), TileSizeBytes (the gap between
 * consecutive tiles' data in the bitstream buffer, V981_Av1Input.
 * tile_size_bytes if the caller knows better) and refresh_frame_flags
 * (not needed: CDFs are kept per surface).
 *
 * Register numbering: index r of V383_RegFile.regs is hardware register r
 * (byte offset 4 * r) for r < 383; index 383 (V981_REG_SLOT_394) carries
 * hardware register 394, the post-processor's duplication factors, the
 * one register past 383 the decoder needs. vdpu383_check.h says which
 * registers a decode may write (v981_reg_writable).
 *
 * Copyright (c) 2026 Ga Hing Woo <gahing@gahingwoo.com>
 * SPDX-License-Identifier: GPL-2.0-only
 */

#ifndef VPU981_AV1_H
#define VPU981_AV1_H

#include "vdpu383_av1.h"        /* V383_RegFile, DXVA AV1, v383_av1_derive() */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- the hardware (rk3588-base.dtsi av1d, av1d_mmu; rockchip_vpu981_regs.h) */

#define V981_REG_BLOCK_SIZE     0x800       /* the decoder's ACPI memory resource */
#define V981_MMU_BLOCK_SIZE     0x600       /* the IOMMU's */
#define V981_HW_REGS            (V981_REG_BLOCK_SIZE / 4)
#define V981_REG_SLOT_394       383         /* regs[383] is hardware register 394 */
#define V981_HW_REG(i)          ((i) == V981_REG_SLOT_394 ? 394u : (unsigned)(i))

#define V981_REG_ID             0
#define V981_REG_INTERRUPT      1           /* AV1_REG_INTERRUPT; bit 0 dec_e starts */
#define V981_REG_CONFIG         2           /* AV1_REG_CONFIG */
#define V981_INT_DEC_E          0x00000001u
#define V981_INT_DEC_IRQ        0x00000100u /* Hantro sw_dec_irq */
#define V981_INT_RDY            0x00001000u /* AV1_REG_INTERRUPT_DEC_RDY_INT */
#define V981_INT_BUS            0x00002000u
#define V981_INT_BUFFER         0x00004000u
#define V981_INT_ASO            0x00008000u
#define V981_INT_ERROR          0x00010000u
#define V981_INT_SLICE          0x00020000u
#define V981_INT_TIMEOUT        0x00040000u
#define V981_INT_EXT_TIMEOUT    0x00080000u
/* what the driver takes as "the decoder raised its interrupt", and what as
 * an error; mainline looks only at DEC_RDY (rk3588_vpu981_irq()) */
#define V981_INT_ANY            0x000FF100u
#define V981_INT_ERROR_MASK     0x000EE000u
#define V981_CONFIG_CLK_GATE_E  0x00000400u /* AV1_REG_CONFIG_DEC_CLK_GATE_E */

/* vsi-iommu.c (verisilicon,iommu-1.2), offsets in its own block */
#define V981_MMU_FLUSH          0x184       /* write BIT(4), then 0 */
#define V981_MMU_FLUSH_BIT      0x10
#define V981_MMU_CONFIG1        0x1AC
#define V981_MMU_OUT_OF_BOUND   0x10000000u /* CONFIG1 */
#define V981_MMU_FAULT_ADDR     0x380       /* read */
#define V981_MMU_EXCEPTION      0x380       /* write: BIT(0) enables */
#define V981_MMU_STATUS         0x384       /* irq status, [2:0]; write 0 to clear */
#define V981_MMU_CONTROL        0x388       /* BIT(0): enable (translation on) */
#define V981_MMU_TLB_ARRAY      0x38C       /* the "page table array" page */
#define V981_MMU_IRQ_MASK       0x7
/* table entries: the RK v2 layout with the two high nibbles the other way
 * round (address bits 35:32 in 7:4, 39:36 in 11:8), writable bit 2, valid
 * bit 0, no readable bit; directory entries are page table addresses below
 * 4 GiB | valid. The array page's first 64-bit entry is the directory's
 * address bits 31:10 | 0 (4 KiB pages). */
#define V981_PTE_W_VALID        0x5u
#define V981_DTE_VALID          0x1u

/* ---- buffers */

#define V981_AV1_MAX_TILES      128         /* the tile table (AV1_MAX_TILES) */
#define V981_AV1_CDFS_BYTES     12256       /* struct av1cdfs (vpu981_av1_cdf.h) */
#define V981_AV1_MVCDFS_BYTES   138         /* struct mvcdfs */
#define V981_AV1_CDFS_MV_OFF    2192        /* offsetof(struct av1cdfs, mv_cdf) */

/* The auxiliary buffer (v981_av1_aux_size(), 4 KiB aligned, device
 * readable and writable, mapped for the CPU; zeroed before the first
 * frame): the small buffers of mainline's hantro_av1_dec_hw_ctx at fixed
 * offsets, then the five column buffers sized for the largest frame. */
#define V981_AUX_GLOBAL_MODEL   0x0000      /* 2048: GLOBAL_MODEL_SIZE */
#define V981_AUX_TILE_INFO      0x0800      /* 2048: AV1_TILE_INFO_SIZE */
#define V981_AUX_TILE_BUF       0x1000      /* 4096: AV1_TILE_SIZE (MC sync) */
#define V981_AUX_FILM_GRAIN     0x2000      /* 14336: struct rockchip_av1_film_grain, to 2048 */
#define V981_AUX_PROB_TBL       0x5800      /* 12288: the CDFs the decoder reads */
#define V981_AUX_PROB_TBL_OUT   0x8800      /* 12288: the CDFs it writes */
#define V981_AUX_COLS           0xB800      /* db data, db ctrl, cdef, sr, lr columns */

/* One surface: the post-processor's output (what the application sees),
 * and the decoder's own picture with its motion vectors, which later
 * frames read as a reference (v981_av1_ref_size() bytes). */
typedef struct V981_Av1Surface {
    unsigned int out_luma_dma;
    unsigned int out_chroma_dma;
    unsigned int ref_dma;
} V981_Av1Surface;

typedef struct V981_Av1State {
    V383_Av1State v383;                 /* per surface: sizes, frame type, order hints */
    unsigned int regs[V383_NUM_REGS];   /* the register file as the decoder was left */
    unsigned int touched[V383_MASK_WORDS];  /* registers written by any frame so far */
    unsigned char sign_bias[8];         /* ref_frame_sign_bias, kept between frames */
    unsigned char cdf_valid[V383_AV1_MAX_SURFACES];
    /* finishing the last frame: its surface gets the decoder's adapted CDFs
     * (rockchip_vpu981_av1_dec_update_prob()) */
    unsigned char pending, pending_surface, pending_intra, pending_update;
    unsigned int frames;
    /* default CDFs, coefficient part replaced per frame as mainline does */
    unsigned short def_cdf[V981_AV1_CDFS_BYTES / 2];
    unsigned short def_ndvc[V981_AV1_MVCDFS_BYTES / 2];
    /* per surface: the CDFs a frame referring to it starts from */
    unsigned short cdf[V383_AV1_MAX_SURFACES][V981_AV1_CDFS_BYTES / 2];
    unsigned short ndvc[V383_AV1_MAX_SURFACES][V981_AV1_MVCDFS_BYTES / 2];
    /* film grain scratch (mainline allocates these per frame) */
    int grain_y[73][82];
    int grain_cb[38][44];
    int grain_cr[38][44];
} V981_Av1State;

typedef struct V981_Av1Input {
    const V383_DXVA_PicParams_AV1 *pp;
    const V383_DXVA_Tile_AV1 *tiles;
    unsigned int   num_tiles;
    V981_Av1State *state;

    /* the bitstream buffer: tile data at the tiles' DataOffset */
    unsigned int   stream_dma;
    unsigned int   stream_len;          /* bytes of data from stream_dma */
    unsigned int   stream_buf_len;      /* the buffer's size */
    unsigned int   tile_size_bytes;     /* 0: from the gaps between the tiles */
    /* error_resilient_mode, which DXVA does not carry: 0 or 1 when the
     * caller knows it, -1 to take it as the spec forces it (1 for a
     * switch frame and a shown key frame, else 0) */
    int            error_resilient;

    unsigned char *aux_cpu;
    unsigned int   aux_dma;
    unsigned int   aux_size;

    const V981_Av1Surface *surfaces;    /* indexed by DXVA texture index */
    unsigned int   num_surfaces;
    /* the decoder's picture size for this stream: multiples of 16, as large
     * as every frame (mainline: the CAPTURE format), and the output's row
     * pitch in bytes */
    unsigned int   pic_width, pic_height;
    unsigned int   out_stride;
} V981_Av1Input;

void v981_av1_reset(V981_Av1State *s);

/* Bytes of the auxiliary buffer for frames up to width x height. */
unsigned int v981_av1_aux_size(unsigned int width, unsigned int height, unsigned int bit_depth);
/* Bytes of one row of the decoder's own (reference) picture: the row's
 * bits rounded up to 128, as MPP (352 wide, 10 bit: 448, not 440). */
unsigned int v981_av1_ref_row_bytes(unsigned int pic_width, unsigned int bit_depth);
/* Bytes of a surface's reference picture (pic_width, pic_height as in
 * V981_Av1Input). */
unsigned int v981_av1_ref_size(unsigned int pic_width, unsigned int pic_height, unsigned int bit_depth);
/* The output: luma rows of out_stride bytes, pic_height of them, then the
 * chroma (mainline: chroma_offset = bytesperline * height). */
unsigned int v981_av1_out_size(unsigned int out_stride, unsigned int pic_height);

/* TileSizeBytes from the tile list, 0 when it cannot be told. */
unsigned int v981_av1_tile_size_bytes(const V383_DXVA_Tile_AV1 *tiles, unsigned int num_tiles);

/*
 * Build the register file (out: every register a decode writes, in the
 * write mask) and the auxiliary buffer's contents for one frame. Finishes
 * the previous frame first (its adapted CDFs, read from aux_cpu), so call
 * it only once the previous decode is over. V383_E_UNSUPPORTED: not 4:2:0,
 * more than 10 bits, more than 128 tiles, larger than the buffers.
 */
int v981_av1_build(const V981_Av1Input *in, V383_RegFile *out);

/* The previous frame's adapted CDFs into its surface now (build() does it
 * by itself); aux_cpu the auxiliary buffer the decoder wrote. */
void v981_av1_finish(V981_Av1State *s, const unsigned char *aux_cpu);

#ifdef __cplusplus
}
#endif

#endif /* VPU981_AV1_H */
