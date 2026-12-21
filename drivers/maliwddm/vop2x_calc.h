/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The VOP2 hardware cursor and gamma LUT (vop2x.c, docs/CURSOR-GAMMA.md),
 * the arithmetic: pointer shapes into the cursor buffer, where the cursor
 * window goes on a port, the cursor layer's blend words, and gamma ramps
 * into the port's LUT words. No register is touched here. Plain C with no
 * WDK header, for tests/vop2x-host.
 *
 * Sources (mainline Linux unless said otherwise):
 *   rockchip_vop2_reg.c      rk3576_vop_win_data / rk3588_vop_win_data
 *                            (layer_sel_id, possible_vp_mask), union
 *                            vop2_alpha_ctrl, vop2_parse_alpha,
 *                            vop2_setup_alpha (offset = (mixer_id + zpos
 *                            - 1) * 0x10, RK3576 per port),
 *                            rk3568_vop2_setup_layer_mixer (PORTn_MUX),
 *                            rk3576_vop2_setup_layer_mixer,
 *                            rk3576/rk3588_vop_video_ports (gamma_lut_len
 *                            1024 on every port)
 *   rockchip_drm_vop2.c      vop2_crtc_write_gamma_lut (word = blue << 20
 *                            | green << 10 | red, drm_color_lut_extract),
 *                            vop2_crtc_atomic_set_gamma_seamless (LUT_PORT_SEL
 *                            GAMMA_AHB_WRITE_SEL, DSP_LUT_EN, the words,
 *                            GAMMA_UPDATE_EN), vop2_plane_atomic_check
 *                            (4x4 minimum window)
 *   rockchip_drm_vop2.h      RK3568_LUT_PORT_SEL 0x058, DSP_LUT_EN bit 28,
 *                            RK3588_VP_DSP_CTRL__GAMMA_UPDATE_EN bit 22,
 *                            RK3588_LUT_PORT_SEL__GAMMA_AHB_WRITE_SEL 13:12,
 *                            RK3568_MIX0_*_CTRL 0x650, RK3576_OVL_MIX0_*(vp),
 *                            RK3588_SYS_PD_CTRL 0x034 (VOP2_PD_ESMART bit 7)
 *   rk3576.dtsi, rk3588-base.dtsi   the "gamma-lut" region at VOP + 0x5000
 *   Microsoft Learn          DXGKARG_SETPOINTERSHAPE (the three bitmaps),
 *                            DXGK_POINTERFLAGS, DXGK_SETPOINTERPOSITIONFLAGS,
 *                            D3DKMDT_GAMMA_RAMP, D3DDDI_GAMMA_RAMP_DXGI_1,
 *                            "Using gamma correction" (scale and offset
 *                            after the curve)
 *   Mesa d3d10umd DxgiFns.cpp _GetGammaCaps: 17 control points at i / 16,
 *                            range 0..1, no scale and offset
 */
#pragma once
#include "rk3588_hdmi_calc.h"   /* dual_calc.h, MW_REGW, the window writes */

/* ---- the cursor buffer ---- */

#define MW_CUR_SIZE             64u
#define MW_CUR_PITCH            (MW_CUR_SIZE * 4u)
#define MW_CUR_BYTES            (MW_CUR_PITCH * MW_CUR_SIZE)

/* DXGK_POINTERFLAGS bits */
#define MW_CUR_MONO             1u
#define MW_CUR_COLOR            2u
#define MW_CUR_MASKED           4u

/* MwCurConvert's answers. Anything but OK: the software cursor. */
#define MW_CUR_OK               0u
#define MW_CUR_BAD_SIZE         1u      /* empty, above 64x64, or a pitch too small */
#define MW_CUR_INVERT           2u      /* a pixel inverts the screen: no blend does that */
#define MW_CUR_BAD_KIND         3u      /* none or several of the three flags */
#define MW_CUR_BAD_MASK         4u      /* masked colour with a mask other than 0 or 0xFF */

/* Conversion options (the HwCursor setting's bits 1 and 3). */
#define MW_CUR_OPT_PREMUL       1u      /* colour shapes are already premultiplied */
#define MW_CUR_OPT_BOTTOM_UP    2u      /* rows come bottom first */

MW_HC_INLINE mwh_u32 MwCurPremul(mwh_u32 P)
{
    mwh_u32 a = P >> 24, r = (P >> 16) & 0xFF, g = (P >> 8) & 0xFF, b = P & 0xFF;

    r = (r * a + 127) / 255;
    g = (g * a + 127) / 255;
    b = (b * a + 127) / 255;
    return a << 24 | r << 16 | g << 8 | b;
}

MW_HC_INLINE mwh_u32 MwCurRd32(const mwh_u8 *P)
{
    return (mwh_u32)P[0] | (mwh_u32)P[1] << 8 | (mwh_u32)P[2] << 16 | (mwh_u32)P[3] << 24;
}

/* A pointer shape (DXGKARG_SETPOINTERSHAPE: Kind the flags, W x H, Pitch
 * bytes a row, Pix its bitmap) as premultiplied ARGB8888 in Out, 64 x 64,
 * transparent around it. Monochrome: an AND mask of H rows, then an XOR
 * mask of H rows, 1 bpp, most significant bit first; AND 1 XOR 0 is
 * transparent, AND 0 the XOR bit as black or white, AND 1 XOR 1 inverts
 * (refused). Colour: ARGB with alpha, premultiplied here unless Opt says it
 * is already. Masked colour: mask 0 is the colour, opaque; mask 0xFF XORs
 * the colour onto the screen, which is transparent only for colour 0
 * (others refused). Out is written only on MW_CUR_OK. */
MW_HC_INLINE unsigned MwCurConvert(unsigned Kind, unsigned W, unsigned H, unsigned Pitch,
                                          const mwh_u8 *Pix, unsigned Opt, mwh_u32 *Out)
{
    unsigned x, y, i;

    if (Kind != MW_CUR_MONO && Kind != MW_CUR_COLOR && Kind != MW_CUR_MASKED)
        return MW_CUR_BAD_KIND;
    if (W == 0 || H == 0 || W > MW_CUR_SIZE || H > MW_CUR_SIZE || Pix == 0)
        return MW_CUR_BAD_SIZE;
    if (Pitch < (Kind == MW_CUR_MONO ? (W + 7) / 8 : W * 4))
        return MW_CUR_BAD_SIZE;
    /* Checked whole first: a refused shape leaves Out as it was. */
    for (y = 0; y < H; y++) {
        unsigned row = (Opt & MW_CUR_OPT_BOTTOM_UP) ? H - 1 - y : y;
        for (x = 0; x < W; x++) {
            if (Kind == MW_CUR_MONO) {
                unsigned a = (Pix[row * Pitch + x / 8] >> (7 - x % 8)) & 1;
                unsigned b = (Pix[(H + row) * Pitch + x / 8] >> (7 - x % 8)) & 1;
                if (a && b)
                    return MW_CUR_INVERT;
            } else if (Kind == MW_CUR_MASKED) {
                mwh_u32 p = MwCurRd32(Pix + row * Pitch + x * 4);
                if ((p >> 24) != 0 && (p >> 24) != 0xFF)
                    return MW_CUR_BAD_MASK;
                if ((p >> 24) == 0xFF && (p & 0xFFFFFF) != 0)
                    return MW_CUR_INVERT;
            }
        }
    }
    for (i = 0; i < MW_CUR_SIZE * MW_CUR_SIZE; i++)
        Out[i] = 0;
    for (y = 0; y < H; y++) {
        unsigned row = (Opt & MW_CUR_OPT_BOTTOM_UP) ? H - 1 - y : y;
        for (x = 0; x < W; x++) {
            mwh_u32 o;
            if (Kind == MW_CUR_MONO) {
                unsigned a = (Pix[row * Pitch + x / 8] >> (7 - x % 8)) & 1;
                unsigned b = (Pix[(H + row) * Pitch + x / 8] >> (7 - x % 8)) & 1;
                o = a ? 0 : (b ? 0xFFFFFFFFu : 0xFF000000u);
            } else if (Kind == MW_CUR_MASKED) {
                mwh_u32 p = MwCurRd32(Pix + row * Pitch + x * 4);
                o = (p >> 24) == 0 ? (0xFF000000u | (p & 0xFFFFFF)) : 0;
            } else {
                mwh_u32 p = MwCurRd32(Pix + row * Pitch + x * 4);
                o = (Opt & MW_CUR_OPT_PREMUL) ? p : MwCurPremul(p);
            }
            Out[y * MW_CUR_SIZE + x] = o;
        }
    }
    return MW_CUR_OK;
}

/* ---- where the cursor window goes ---- */

typedef struct _MW_CUR_PLACE {
    int Visible;
    mwh_u32 SrcX, SrcY;         /* first pixel of the buffer shown */
    mwh_u32 W, H;               /* shown, at least 4 x 4 */
    mwh_u32 DstX, DstY;         /* on the port's active area */
} MW_CUR_PLACE;

/* The 64 x 64 buffer with its top left at (X, Y) on a ScrW x ScrH screen:
 * clipped to it, as drm_atomic_helper_check_plane_state clips a plane to
 * its CRTC (the window cannot start left of or above the screen, nor run
 * past it). Less than 4 x 4 left (vop2_plane_atomic_check): hidden. */
MW_HC_INLINE void MwCurPlace(int X, int Y, unsigned ScrW, unsigned ScrH, MW_CUR_PLACE *P)
{
    long x0 = X, y0 = Y, x1 = (long)X + MW_CUR_SIZE, y1 = (long)Y + MW_CUR_SIZE;

    P->Visible = 0;
    P->SrcX = P->SrcY = P->W = P->H = P->DstX = P->DstY = 0;
    if (x0 < 0)
        x0 = 0;
    if (y0 < 0)
        y0 = 0;
    if (x1 > (long)ScrW)
        x1 = (long)ScrW;
    if (y1 > (long)ScrH)
        y1 = (long)ScrH;
    if (x1 - x0 < 4 || y1 - y0 < 4)
        return;
    P->Visible = 1;
    P->SrcX = (mwh_u32)(x0 - X);
    P->SrcY = (mwh_u32)(y0 - Y);
    P->W = (mwh_u32)(x1 - x0);
    P->H = (mwh_u32)(y1 - y0);
    P->DstX = (mwh_u32)x0;
    P->DstY = (mwh_u32)y0;
}

/* The buffer (0 or 1) a new shape goes into: never the one the window reads
 * (Shown, when it is On), also after shapes the window was not moved to
 * yet (Buf, the newest). */
MW_HC_INLINE unsigned MwCurNextBuf(int On, unsigned Shown, unsigned Buf)
{
    return (On ? Shown : Buf) ^ 1;
}

/* The window's four placement registers for P, Base the buffer's address
 * (mainline: yrgb_mst = dma_addr + src.y1 * pitch + src.x1 * bpp / 8). */
#define MW_CUR_PLACE_WRITES     4u
MW_HC_INLINE unsigned MwCurPlaceWrites(mwh_u32 WinBase, mwh_u32 Base, const MW_CUR_PLACE *P, MW_REGW *Out)
{
    mwh_u32 size = (P->H - 1) << 16 | ((P->W - 1) & 0xFFFF);
    unsigned n = 0;

    Out[n].Off = WinBase + MW_ESMART_YRGB_MST;
    Out[n++].Val = Base + P->SrcY * MW_CUR_PITCH + P->SrcX * 4;
    Out[n].Off = WinBase + MW_ESMART_ACT_INFO;
    Out[n++].Val = size;
    Out[n].Off = WinBase + MW_ESMART_DSP_INFO;
    Out[n++].Val = size;
    Out[n].Off = WinBase + MW_ESMART_DSP_ST;
    Out[n++].Val = P->DstY << 16 | (P->DstX & 0xFFFF);
    return n;
}

/* ---- the RK3576: a cursor window for each port ----
 *
 * Every port has its own overlay (RK3576_OVL_LAYER_SEL(vp)), so a second
 * layer is the port's own business. Its Esmart, from layer_sel_id: VP0
 * Esmart2 (id 3), VP1 Esmart3 (id 3), VP2 Esmart3 (id 3), each the one the
 * port's primary is not (Esmart0 on VP0, Esmart1 on VP1 and VP2). VP1 and
 * VP2 never both drive a display here (UsbcDp is an HDMI boot's, the panel
 * on VP2 a DSI boot's); vop2x.c also keeps one owner per window. */
MW_HC_INLINE int MwCur76Win(unsigned Vp, unsigned PrimaryEsmart, unsigned *Esmart)
{
    unsigned e;

    if (Vp == 0)
        e = 2;
    else if (Vp == 1 || Vp == 2)
        e = 3;
    else
        return 0;
    if (e == PrimaryEsmart || MwEsmartLayerId(e, Vp) == 0xF || MwEsmartLayerId(PrimaryEsmart, Vp) == 0xF)
        return 0;
    *Esmart = e;
    return 1;
}

/* The port's layer selection with the primary at zpos 0 and the cursor at
 * zpos 1, the others off (rk3576_vop2_setup_layer_mixer). */
MW_HC_INLINE mwh_u32 MwCur76LayerSel(unsigned Vp, unsigned PrimaryEsmart, unsigned CurEsmart)
{
    return 0xFF00u | (mwh_u32)(MwEsmartLayerId(CurEsmart, Vp) & 0xF) << 4 | (MwEsmartLayerId(PrimaryEsmart, Vp) & 0xF);
}

/* ---- the RK3588: the port's top layer, as the firmware left it ----
 *
 * One overlay for all ports (RK3568_OVL_LAYER_SEL, RK3568_OVL_PORT_SEL):
 * the ports take consecutive layers, PORTn_MUX the last of port n (8 none,
 * PORT3 fixed at 7). Giving a port another layer moves every port after
 * it, so the cursor is only put where a free Esmart already is the port's
 * top layer: on the TaishanPi 4M that is Esmart3 at layer 7 of VP2
 * (OVL_PORT_SEL 0xA5A47738, LAYER_SEL 0x76543210), and nothing on VP0 or
 * VP1 (HdmiExtend gives VP0 one layer; DP's Esmart1 is VP1's top). */
#define MW_R88_CUR_OK           0u
#define MW_R88_CUR_NO_LAYERS    1u      /* the port has none */
#define MW_R88_CUR_NOT_ESMART   2u      /* its top layer is a Cluster */
#define MW_R88_CUR_PRIMARY      3u      /* its top layer is the primary */
#define MW_R88_CUR_OTHER_PORT   4u      /* the Esmart's port bits say another port */

MW_HC_INLINE unsigned MwR88CurTop(mwh_u32 PortSel, mwh_u32 LayerSel, unsigned Vp, unsigned PrimaryEsmart,
                                         unsigned *Esmart, unsigned *Layer)
{
    /* layer_sel_id of Esmart0..3 is 2, 3, 6, 7 on every port */
    static const mwh_u8 esm[8] = { 0xFF, 0xFF, 0, 1, 0xFF, 0xFF, 2, 3 };
    int last = -1;
    unsigned mux, top, id, e;

    if (Vp > 2)
        return MW_R88_CUR_NO_LAYERS;
    for (unsigned p = 0; p < Vp; p++) {
        mux = (PortSel >> (4 * p)) & 0xF;
        if (mux < 8)
            last = (int)mux;
    }
    mux = (PortSel >> (4 * Vp)) & 0xF;
    if (mux >= 8 || (int)mux <= last)
        return MW_R88_CUR_NO_LAYERS;
    top = mux;
    id = (LayerSel >> (4 * top)) & 0xF;
    if (id > 7 || esm[id] == 0xFF)
        return MW_R88_CUR_NOT_ESMART;
    e = esm[id];
    if (e == PrimaryEsmart)
        return MW_R88_CUR_PRIMARY;
    if (((PortSel >> (24 + 2 * e)) & 3) != Vp)
        return MW_R88_CUR_OTHER_PORT;
    *Esmart = e;
    *Layer = top;
    return MW_R88_CUR_OK;
}

#define MW_R88_SYS_PD_CTRL      0x034u
#define MW_R88_PD_ESMART        (1u << 7)
#define MW_R88_MIX0             0x650u  /* RK3568_MIX0_SRC_COLOR_CTRL; the mixer of layer L is (L - 1) */

/* ---- blending (vop2_parse_alpha) ---- */

typedef struct _MW_VOP_ALPHA {
    mwh_u32 SrcColor, DstColor, SrcAlpha, DstAlpha;
} MW_VOP_ALPHA;

/* union vop2_alpha_ctrl: color_mode 0, alpha_mode 1, blend_mode 3:2,
 * alpha_cal_mode 4, factor_mode 7:5, alpha_en 8, glb_alpha 23:16. Enum
 * values from rockchip_drm_vop.h / rockchip_drm_vop2.h. */
#define MW_AL_PRE_MUL           0u      /* ALPHA_SRC_PRE_MUL */
#define MW_AL_NO_PRE_MUL        1u
#define MW_AL_GLOBAL            0u      /* blend modes */
#define MW_AL_PER_PIX           1u
#define MW_AL_PER_PIX_GLOBAL    2u
#define MW_AL_NO_SATURATION     1u
#define MW_AL_FAC_ONE           1u      /* ALPHA_ONE, SRC_FAC_ALPHA_ONE */
#define MW_AL_FAC_SRC_INVERSE   3u      /* ALPHA_SRC_INVERSE */
#define MW_AL_FAC_SRC_GLOBAL    5u      /* SRC_FAC_ALPHA_SRC_GLOBAL */

MW_HC_INLINE mwh_u32 MwAlWord(unsigned ColorMode, unsigned Blend, unsigned Cal, unsigned Factor, unsigned En,
                                     unsigned Glb)
{
    return (ColorMode & 1) | (Blend & 3) << 2 | (Cal & 1) << 4 | (Factor & 7) << 5 | (En & 1) << 8 |
           (mwh_u32)(Glb & 0xFF) << 16;
}

/* vop2_parse_alpha for opaque global alphas (0xFF both), dst pixel alpha
 * on ("alpha value need transfer to next mix"). */
MW_HC_INLINE MW_VOP_ALPHA MwVopAlpha(int SrcPremul, int DstPremul, int SrcPixelAlpha)
{
    MW_VOP_ALPHA a;
    unsigned blend = SrcPixelAlpha ? MW_AL_PER_PIX : MW_AL_GLOBAL;
    unsigned cm = SrcPremul ? MW_AL_PRE_MUL : MW_AL_NO_PRE_MUL;

    a.SrcColor = MwAlWord(cm, blend, 0, SrcPixelAlpha ? MW_AL_FAC_ONE : MW_AL_FAC_SRC_GLOBAL, 1, 0xFF);
    a.DstColor = MwAlWord(DstPremul ? MW_AL_PRE_MUL : MW_AL_NO_PRE_MUL, MW_AL_GLOBAL, 0, MW_AL_FAC_SRC_INVERSE, 0, 0xFF);
    a.SrcAlpha = MwAlWord(0, blend, 0, MW_AL_FAC_ONE, 0, 0);
    a.DstAlpha = MwAlWord(0, MW_AL_PER_PIX, MW_AL_NO_SATURATION, MW_AL_FAC_SRC_INVERSE, 0, 0);
    return a;
}

/* The cursor's: Cd = Cs + (1 - As) * Cd, Cs premultiplied with its own
 * alpha (vop2_setup_alpha for a non-cluster window, DRM_MODE_BLEND_PREMULTI). */
MW_HC_INLINE MW_VOP_ALPHA MwCurAlpha(void)
{
    return MwVopAlpha(1, 1, 1);
}

/* The four words of the mixer at Mix (its SRC_COLOR_CTRL register). */
#define MW_MIX_WRITES           4u
MW_HC_INLINE unsigned MwMixWrites(mwh_u32 Mix, MW_VOP_ALPHA A, MW_REGW *Out)
{
    Out[0].Off = Mix;        Out[0].Val = A.SrcColor;
    Out[1].Off = Mix + 4;    Out[1].Val = A.DstColor;
    Out[2].Off = Mix + 8;    Out[2].Val = A.SrcAlpha;
    Out[3].Off = Mix + 12;   Out[3].Val = A.DstAlpha;
    return MW_MIX_WRITES;
}

/* ---- the gamma LUT ---- */

#define MW_GAM_LEN              1024u
#define MW_GAM_LUT_OFF          0x5000u   /* "gamma-lut" from the VOP2's base */
#define MW_GAM_LUT_PORT_SEL     0x058u
#define MW_GAM_AHB_SEL(vp)      ((mwh_u32)((vp) & 3) << 12)
#define MW_GAM_DSP_LUT_EN       (1u << 28)
#define MW_GAM_UPDATE_EN        (1u << 22)

/* drm_color_lut_extract(v, 10) */
MW_HC_INLINE mwh_u32 MwGam10(mwh_u32 V16)
{
    mwh_u32 v = (V16 + 32) >> 6;
    return v > 1023 ? 1023 : v;
}

MW_HC_INLINE mwh_u32 MwGamWord(mwh_u32 R16, mwh_u32 G16, mwh_u32 B16)
{
    return MwGam10(B16) << 20 | MwGam10(G16) << 10 | MwGam10(R16);
}

/* 256 entries a channel (D3DDDI_GAMMA_RAMP_RGB256x3x16) stretched to the
 * LUT's 1024, linearly between neighbours. */
MW_HC_INLINE mwh_u32 MwGamLerp256(const mwh_u16 *C, unsigned I)
{
    mwh_u32 p = I * 255u, k = p / 1023u, f = p % 1023u;
    mwh_u32 a = C[k], b = C[k < 255 ? k + 1 : 255];

    return (a * (1023u - f) + b * f + 511u) / 1023u;
}

MW_HC_INLINE void MwGamFromRgb256(const mwh_u16 *R, const mwh_u16 *G, const mwh_u16 *B, mwh_u32 *Out)
{
    for (unsigned i = 0; i < MW_GAM_LEN; i++)
        Out[i] = MwGamWord(MwGamLerp256(R, i), MwGamLerp256(G, i), MwGamLerp256(B, i));
}

/* An IEEE single (its bits) in 1/65536ths, rounded toward zero, clamped
 * to -2^30..2^30: the DXGI ramp's floats without the FPU. */
MW_HC_INLINE long MwF32Q16(mwh_u32 Bits)
{
    int e = (int)((Bits >> 23) & 0xFF) - 127;
    unsigned long long m = (Bits & 0x7FFFFFu) | 0x800000u;
    long v;

    if (((Bits >> 23) & 0xFF) == 0)
        return 0;                       /* zero and denormals */
    if (((Bits >> 23) & 0xFF) == 0xFF)
        v = 1L << 30;                   /* Inf, NaN */
    else if (e >= 14)
        v = 1L << 30;
    else if (e + 16 - 23 >= 0)
        v = (long)(m << (e + 16 - 23));
    else if (23 - 16 - e < 40)
        v = (long)(m >> (23 - 16 - e));
    else
        v = 0;
    return (Bits >> 31) ? -v : v;
}

MW_HC_INLINE mwh_u32 MwQ16To16(long V)
{
    if (V <= 0)
        return 0;
    if (V >= 65536)
        return 65535;
    return (mwh_u32)V;
}

/* D3DDDI_GAMMA_RAMP_DXGI_1, as 3 + 3 + 1025 * 3 floats (their bits):
 * Scale, Offset, GammaCurve. The curve's control points are evenly spaced
 * on 0..1: our UMD offers 17 (Mesa's _GetGammaCaps), so only GammaCurve[0..16]
 * are the application's when everything after them is 0; otherwise all
 * 1025. Output: curve(x) * Scale + Offset ("Using gamma correction": the
 * hardware scales and then offsets what comes out of the table). Returns
 * the number of control points used. */
#define MW_GAM_DXGI_FLOATS      (6u + 1025u * 3u)
#define MW_GAM_UMD_POINTS       17u
MW_HC_INLINE unsigned MwGamFromDxgi(const mwh_u32 *F, mwh_u32 *Out)
{
    const mwh_u32 *curve = F + 6;
    unsigned n = MW_GAM_UMD_POINTS, i, c;

    for (i = MW_GAM_UMD_POINTS * 3; i < 1025u * 3; i++)
        if ((curve[i] & 0x7FFFFFFFu) != 0) {
            n = 1025;
            break;
        }
    for (i = 0; i < MW_GAM_LEN; i++) {
        mwh_u32 ch[3];
        for (c = 0; c < 3; c++) {
            /* input i / 1023 at point position (n - 1) * i / 1023 */
            unsigned long long p = (unsigned long long)(n - 1) * i * 65536u / 1023u;
            unsigned k = (unsigned)(p >> 16), f = (unsigned)(p & 0xFFFF);
            long a = MwF32Q16(curve[k * 3 + c]);
            long b = MwF32Q16(curve[(k + 1 < n ? k + 1 : n - 1) * 3 + c]);
            long long v = (long long)a * (65536 - f) / 65536 + (long long)b * f / 65536;
            v = v * MwF32Q16(F[c]) / 65536 + MwF32Q16(F[3 + c]);
            ch[c] = MwQ16To16((long)(v > (1LL << 30) ? (1LL << 30) : v < -(1LL << 30) ? -(1LL << 30) : v));
        }
        Out[i] = MwGamWord(ch[0], ch[1], ch[2]);
    }
    return n;
}

/* The ramp that changes nothing, within one 10-bit step: the LUT off. */
MW_HC_INLINE int MwGamIsIdentity(const mwh_u32 *L)
{
    for (unsigned i = 0; i < MW_GAM_LEN; i++)
        for (unsigned c = 0; c < 3; c++) {
            long d = (long)((L[i] >> (10 * c)) & 0x3FF) - (long)i;
            if (d < -1 || d > 1)
                return 0;
        }
    return 1;
}

/* VP_DSP_CTRL with the LUT on or off: Base is the port's value without
 * either bit (vop2_vp_dsp_lut_enable, vop2_vp_dsp_lut_update_enable). */
MW_HC_INLINE mwh_u32 MwGamDspCtrl(mwh_u32 Base, int On, int Update)
{
    mwh_u32 v = Base & ~(MW_GAM_DSP_LUT_EN | MW_GAM_UPDATE_EN);

    if (On)
        v |= MW_GAM_DSP_LUT_EN | (Update ? MW_GAM_UPDATE_EN : 0);
    return v;
}

/* ---- which port a source is on ----
 *
 * A source's window is its YRGB_MST register and its port's CFG_DONE word
 * (A->Win0Mst/Win0Cfg, MW_SRC2 WinMst/WinCfg): the Esmart and the port. */
MW_HC_INLINE int MwVxWinOf(mwh_u32 Mst, mwh_u32 Cfg, unsigned *Esmart, unsigned *Vp)
{
    mwh_u32 b;

    if (Mst < MW_ESMART_BASE(0) + MW_ESMART_YRGB_MST)
        return 0;
    b = Mst - MW_ESMART_YRGB_MST - MW_ESMART_BASE(0);
    if (b % 0x200u != 0 || b / 0x200u > 3)
        return 0;
    for (unsigned v = 0; v < 4; v++)
        if (Cfg == MwCfgDone(v)) {
            *Esmart = b / 0x200u;
            *Vp = v;
            return 1;
        }
    return 0;
}
