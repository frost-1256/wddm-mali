/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DisplayPort over USB-C on the RK3588 (UsbcDp, docs/USBC-DP.md), the
 * arithmetic: no register is touched here. dp.c's RK3588 path drives DP0
 * (DW DP, quad pixel mode) on VP1 through Esmart1, next to the panel on
 * VP2 and HDMI on VP0 (HdmiExtend), or next to HDMI on VP2 (an HDMI boot).
 *
 * The firmware (edk2-rk3588 UsbDpPhyDxe/USBC-DP.md, TaishanPi 4M) enters
 * DisplayPort Alt Mode at boot and at ExitBootServices leaves: the DP half
 * of USBDP PHY0 powered (PMA 0x288 lane mux and enables, DP_INIT_RSTN), the
 * lane select and AUX polarity in VO0_GRF_CON0 [9:0], and DP0's HPD input
 * forced high (VO0_GRF_CON0 [11:10] = 11). Two lanes for pin D, four for
 * pins C and E. The PHY and GRF fields are the RK3576's (dp_calc.h), at
 * other addresses.
 *
 * Sources (mainline Linux):
 *   rk3588-base.dtsi           dp0 0xfde50000, PD_VO0, clocks PCLK_DP0,
 *                              CLK_AUX16M_0 (16 MHz), CLK_DP0; usbdp_phy0
 *                              0xfed80000 (PMA + 0x8000), vo0_grf 0xfd5a6000
 *   dw_dp-rockchip.c           rk3588: 8.1 Gb/s, DW_DP_MP_QUAD_PIXEL
 *   phy-rockchip-usbdp.c       rk3588_udphy_cfgs: hpd_trigger and lane
 *                              select in vo0 grf 0x0000 for PHY0; the
 *                              typec drive tables are the rk3576's
 *   pm-domains.c               rk3588 PD_VO0: repair status 0x290 bit 17
 *   clk-rk3588.c               vo0 gates CLKGATE_CON(55) bits 0 1 3 5 10,
 *                              CON(56) bits 2 4 8; clk_aux16m_0 = gpll /
 *                              (CLKSEL_CON(117) [7:0] + 1); dclk_vop1_src
 *                              CLKSEL_CON(111) mux [15:14] (gpll, cpll,
 *                              v0pll, aupll) div [13:9], gate CON(52) bit
 *                              11; dclk_vop1 CLKSEL_CON(112) [10:9], gate
 *                              CON(53) bit 0; cpll PLL_CON(104), gpll
 *                              PLL_CON(112), pll_rk3588 layout
 *   rockchip_vop2_reg.c        rk3588_calc_cru_cfg for DP (dclk = pixel
 *                              clock up to 600 MHz, dclk_core and dclk_out
 *                              div ilog2(4) = 2), rk3588_set_intf_mux
 *                              (DSP_IF_EN DP0 bit 0, DP0_MUX [13:12];
 *                              DSP_IF_POL DP0_PIN_POL [10:8])
 *   rockchip_drm_vop2.c        rk3568_vop2_setup_layer_mixer (a port's
 *                              first layer is its bottom window)
 *
 * The pixel clock: V0PLL is the panel's (VP2) and AUPLL the audio's, so DP
 * gets GPLL or CPLL divided by 1..32 (as mainline's clk core would pick
 * without reparenting a PLL). 1080p60 and 2160p60 are exact (GPLL / 8, / 2);
 * other modes run within MW_R88DP_CLK_TOL_PPM of their own clock, and the
 * mode is offered with the clock it really gets (its refresh rate as
 * Windows shows it). The DP controller measures the pixel clock for the
 * MSA itself; TU and thresholds are worked out from the real clock.
 *
 * Plain C with no WDK header, so that tests/dp-host can build it.
 */
#pragma once
#include "dp_calc.h"
#include "rk3588_hdmi_calc.h"

/* ---- where things are ---- */

#define R88D_PA_DP0             0xFDE50000u
#define R88D_DP_SIZE            0x1000u
#define R88D_PA_PMA             0xFED88000u     /* USBDP PHY0 0xFED80000 + 0x8000 */
#define R88D_PMA_SIZE           0x3000u
#define R88D_PA_VO0_GRF         0xFD5A6000u
#define R88D_VO0_GRF_CON0       0x000u          /* the fields of MW_VO1_GRF_SOC_CON0 */

#define R88D_PD_VO0             (1u << 17)      /* R88H_PMU_REPAIR_STATUS */

/* CRU (R88H_CRU_GATE / _CLKSEL / _SOFTRST offsets) */
#define R88D_GATE_VO0           55u
#define R88D_GATE_VO0_MASK      ((1u << 0) | (1u << 1) | (1u << 3) | (1u << 5) | (1u << 10))
#define R88D_GATE_DP0           56u
#define R88D_GATE_DP0_MASK      ((1u << 2) | (1u << 4) | (1u << 8))
#define R88D_GATE_BUS_VO0       (1u << 3)       /* pclk_vo0_root: DP0's APB */
#define R88D_GATE_BUS_DP0       (1u << 4)       /* pclk_dp0 */
#define R88D_AUX16M_SEL         117u            /* CLKSEL_CON(117) [7:0] */
#define R88D_SRST_DP0_CON       56u             /* SOFTRST_CON(56) bit 8, SRST_DP0 */
#define R88D_SRST_DP0_BIT       (1u << 8)
#define R88D_PMA_RST            0xB20u          /* SOFTRST_CON(72) bit 2: PHY0 pma_apb (UsbDpPhyDxe) */
#define R88D_PMA_RST_BIT        (1u << 2)
#define R88D_CPLL_CON(n)        (0x1A0u + (mwh_u32)(n) * 4u)
#define R88D_GPLL_CON(n)        (0x1C0u + (mwh_u32)(n) * 4u)
#define R88D_DCLK_VOP1_SRC_SEL  111u
#define R88D_DCLK_VOP1_SRC_GATE 52u
#define R88D_DCLK_VOP1_SRC_GATE_BIT (1u << 11)

/* VOP2 */
#define R88D_VP                 1u
#define R88D_ESMART             1u              /* Esmart1 */
#define R88D_DSP_IF_POL         0x030u
#define R88D_IF_DP0             (1u << 0)
#define R88D_IF_DP0_MUX_SHIFT   12u
#define R88D_IF_POL_CFG_DONE_IMD (1u << 28)

/* VP1's limits (rk3588_vop_video_ports max_output 4096x2304) and the
 * 600 MHz dclk of rk3588_calc_cru_cfg. */
#define R88D_MAX_W              4096u
#define R88D_MAX_H              2304u
#define R88D_MAX_KHZ            600000u
#define MW_R88DP_CLK_TOL_PPM    20000u          /* 2 %: 2560x1440 RB 241.5 MHz runs at GPLL / 5 */
#define R88D_GPLL_KHZ           1188000u        /* what the firmware runs, if the registers say nothing usable */
#define R88D_CPLL_KHZ           1500000u

/* ---- the clocks ---- */

/* A pll_rk3588 rate from its registers: 24 MHz * (m + k / 65536) / p >> s
 * (CON0 m [9:0], CON1 p [5:0] s [8:6], CON2 k [15:0] signed). 0 when the
 * values make no sense. */
MW_HC_INLINE mwh_u32 MwR88PllKhz(mwh_u32 Con0, mwh_u32 Con1, mwh_u32 Con2)
{
    mwh_u32 m = Con0 & 0x3FF, p = Con1 & 0x3F, s = (Con1 >> 6) & 7;
    long long k = (short)(Con2 & 0xFFFF);      /* s16, over p * 65536: rockchip_rk3588_pll_recalc_rate */
    long long f;

    if (m < 64 || p == 0)
        return 0;
    f = (24000ll * 65536 * m + 24000ll * k) / ((long long)p * 65536);
    f >>= s;
    return (f < 100000 || f > 4500000) ? 0 : (mwh_u32)f;
}

/* clk_aux16m_0's divider field for 16 MHz from GPLL, as the clk core sets
 * assigned-clock-rates 16000000 (the rate at or below it). */
MW_HC_INLINE mwh_u32 MwR88Aux16Div(mwh_u32 GpllKhz)
{
    mwh_u32 d = (GpllKhz + 16000 - 1) / 16000;
    if (d < 1)
        d = 1;
    if (d > 256)
        d = 256;
    return d - 1;
}

/* The pixel clock DP gets for PixelKhz: GPLL (Sel 0) or CPLL (Sel 1) over
 * Div 1..32, at most 600 MHz, the nearest; GPLL when both are as near.
 * Returns |error| in ppm (0xFFFFFFFF: none). */
typedef struct _MW_R88DP_DCLK {
    mwh_u32 Sel, Div, Khz;
} MW_R88DP_DCLK;

MW_HC_INLINE mwh_u32 MwR88DpDclk(mwh_u32 PixelKhz, mwh_u32 GpllKhz, mwh_u32 CpllKhz, MW_R88DP_DCLK *D)
{
    mwh_u32 par[2];
    mwh_u32 best = 0xFFFFFFFFu;

    par[0] = GpllKhz;
    par[1] = CpllKhz;
    D->Sel = D->Div = D->Khz = 0;
    if (PixelKhz == 0)
        return best;
    for (mwh_u32 s = 0; s < 2; s++)
        for (mwh_u32 d = 1; par[s] != 0 && d <= 32; d++) {
            mwh_u32 f = par[s] / d, e;
            if (f > R88D_MAX_KHZ)
                continue;
            e = (mwh_u32)((f > PixelKhz ? (unsigned long long)(f - PixelKhz) : (unsigned long long)(PixelKhz - f)) *
                          1000000ull / PixelKhz);
            if (e < best) {
                best = e;
                D->Sel = s;
                D->Div = d;
                D->Khz = f;
            }
        }
    return best;
}

/* dclk_vop1_src = parent / Div and dclk_vop1 on it, both gated across the
 * change (hiword-masked writes, as R88DclkOn does the mux). */
#define MW_R88DP_DCLK_WRITES    5u
MW_HC_INLINE unsigned MwR88DpDclkWrites(const MW_R88DP_DCLK *D, MW_REGW *Out)
{
    unsigned n = 0;

    Out[n].Off = R88H_CRU_GATE(R88H_DCLK_VOP_GATE(1));
    Out[n++].Val = R88H_DCLK_VOP_GATE_BIT(1) << 16 | R88H_DCLK_VOP_GATE_BIT(1);
    Out[n].Off = R88H_CRU_CLKSEL(R88D_DCLK_VOP1_SRC_SEL);
    Out[n++].Val = (0x7Fu << 9) << 16 | (D->Sel & 3) << 14 | ((D->Div - 1) & 0x1F) << 9;
    Out[n].Off = R88H_CRU_GATE(R88D_DCLK_VOP1_SRC_GATE);
    Out[n++].Val = R88D_DCLK_VOP1_SRC_GATE_BIT << 16;
    Out[n].Off = R88H_CRU_CLKSEL(R88H_DCLK_VOP2_SEL);
    Out[n++].Val = (3u << (R88H_DCLK_VOP_SHIFT(1) + 16)) | (0u << R88H_DCLK_VOP_SHIFT(1));
    Out[n].Off = R88H_CRU_GATE(R88H_DCLK_VOP_GATE(1));
    Out[n++].Val = R88H_DCLK_VOP_GATE_BIT(1) << 16;
    return n;
}

/* ---- VP1 and the interface ---- */

/* VP1's registers for DP: the HDMI port values with VP1's bg_dly, and
 * CLK_CTRL DCLK_CORE_DIV 2 | DCLK_OUT_DIV 2 (dclk = pixel clock, core and
 * out a quarter of it: rk3588_calc_cru_cfg's DP branch). */
MW_HC_INLINE void MwR88DpVpRegs(const MW_TIMING *T, mwh_u32 FwDspCtrl, MW_VP_REGS *R)
{
    MwR88VpRegsOn(T, FwDspCtrl, R88D_VP, R);
    R->ClkCtrl = 2u | 2u << 2;
}

/* DSP_IF_EN with DP0 on Vp, everything else as it is. */
MW_HC_INLINE mwh_u32 MwR88IfEnDpOn(mwh_u32 IfEn, unsigned Vp)
{
    return (IfEn & ~(3u << R88D_IF_DP0_MUX_SHIFT)) | R88D_IF_DP0 | (mwh_u32)(Vp & 3) << R88D_IF_DP0_MUX_SHIFT;
}

MW_HC_INLINE mwh_u32 MwR88IfEnDpOff(mwh_u32 IfEn)
{
    return IfEn & ~R88D_IF_DP0;
}

/* DSP_IF_POL with DP0's sync polarity (polflags: bit 0 HSYNC_POSITIVE for a
 * positive hsync, bit 1 for vsync) and CFG_DONE_IMD. */
MW_HC_INLINE mwh_u32 MwR88DpPol(mwh_u32 Pol, const MW_TIMING *T)
{
    mwh_u32 f = (T->PHSync ? 1u : 0) | (T->PVSync ? 2u : 0);
    return (Pol & ~(7u << 8)) | f << 8 | R88D_IF_POL_CFG_DONE_IMD;
}

/* The overlay with Win as VP1's bottom layer: VP1 owns layers First..Last
 * (PORT0_MUX + 1, or 0 when VP0 has none, to PORT1_MUX); Win's layer and
 * the first swap places, Win's PORT_SEL field is VP1. 0 fine, 1 VP1 has no
 * layer, 2 Win is not one of VP1's. VP0's and VP2's layers do not move, so
 * neither do their mixers. */
#define MW_R88DP_MIX_OK         0u
#define MW_R88DP_MIX_NO_LAYER   1u
#define MW_R88DP_MIX_NOT_VP1    2u

MW_HC_INLINE unsigned MwR88DpMix(mwh_u32 PortSel, mwh_u32 LayerSel, unsigned Win, mwh_u32 *NewPortSel,
                                 mwh_u32 *NewLayerSel)
{
    unsigned mux0 = PortSel & 0xF, mux1 = (PortSel >> 4) & 0xF;
    unsigned first = mux0 == 8 ? 0 : mux0 + 1, id = MwR88EsmartLayerId(Win), l;
    mwh_u32 ls, a, b;

    *NewPortSel = PortSel;
    *NewLayerSel = LayerSel;
    if (mux1 > 7 || mux1 < first)
        return MW_R88DP_MIX_NO_LAYER;
    for (l = first; l <= mux1; l++)
        if (((LayerSel >> (4 * l)) & 0xF) == id)
            break;
    if (l > mux1)
        return MW_R88DP_MIX_NOT_VP1;
    a = (LayerSel >> (4 * first)) & 0xF;
    b = (LayerSel >> (4 * l)) & 0xF;
    ls = LayerSel & ~(0xFu << (4 * first)) & ~(0xFu << (4 * l));
    ls |= b << (4 * first) | a << (4 * l);
    *NewLayerSel = ls;
    *NewPortSel = (PortSel & ~(3u << R88H_PORT_SEL_ESMART_SHIFT(Win))) |
                  ((mwh_u32)R88D_VP << R88H_PORT_SEL_ESMART_SHIFT(Win));
    return MW_R88DP_MIX_OK;
}

/* DP's window for hpd.c's DualBind: Esmart1 on VP1. */
MW_HC_INLINE void MwR88DpWin(MW_DUAL_WIN *W)
{
    W->Esmart = R88D_ESMART;
    W->Vp = R88D_VP;
    W->Mst = R88H_ESMART(R88D_ESMART) + R88H_WIN_YRGB_MST;
    W->Vir = R88H_ESMART(R88D_ESMART) + R88H_WIN_VIR;
    W->CfgDone = MwCfgDone(R88D_VP);
}

/* ---- lanes ---- */

/* The pads of DP lanes 0..3, from the enables and DP mux bits the firmware
 * set in PMA 0x288 and the lane select in VO0_GRF_CON0 (dp_calc.h's
 * MwDpLanePads for four lanes). Returns the lanes usable from lane 0 up:
 * 4, 2, 1, or 0. */
MW_HC_INLINE unsigned MwR88DpLanePads(mwh_u32 MuxEn, mwh_u32 Grf, mwh_u8 Pad[4])
{
    unsigned n;

    for (unsigned i = 0; i < 4; i++)
        Pad[i] = 0xFF;
    for (unsigned pad = 0; pad < 4; pad++) {
        mwh_u32 lane;
        if (!(MuxEn & (1u << pad)) || !(MuxEn & (1u << (pad + 4))))
            continue;
        lane = (Grf >> (2 * pad)) & 3;
        if (Pad[lane] == 0xFF)
            Pad[lane] = (mwh_u8)pad;
    }
    n = 0;
    while (n < 4 && Pad[n] != 0xFF)
        n++;
    return n >= 4 ? 4u : n >= 2 ? 2u : n;
}

/* The lanes to train: the most of 4, 2, 1 that both the firmware's mapping
 * and the sink (DPCD MAX_LANE_COUNT) have. */
MW_HC_INLINE unsigned MwR88DpLanes(unsigned FwLanes, unsigned SinkLanes)
{
    unsigned m = FwLanes < SinkLanes ? FwLanes : SinkLanes;
    return m >= 4 ? 4u : m >= 2 ? 2u : m >= 1 ? 1u : 0u;
}

/* ---- a mode DP can carry ---- */

/* A timing the RK3588 path may program, with the clock it would get
 * (*Khz): progressive, within VP1, a width of whole 4-pixel groups (quad
 * pixel mode), dw-dp's porch limits, a dclk within the tolerance, and the
 * link at Rate on Lanes carrying the clock it gets. */
MW_HC_INLINE int MwR88DpTimingOk(const MW_TIMING *T, mwh_u32 Rate, mwh_u32 Lanes, mwh_u32 MaxPixels,
                                 mwh_u32 GpllKhz, mwh_u32 CpllKhz, mwh_u32 *Khz)
{
    MW_R88DP_DCLK d;
    mwh_u32 hfp, hs, hbp;

    if (T->Clock < MW_DP_MIN_KHZ || T->Clock > R88D_MAX_KHZ)
        return 0;
    if (T->HDisplay == 0 || T->VDisplay == 0 || T->HDisplay > R88D_MAX_W || T->VDisplay > R88D_MAX_H)
        return 0;
    if ((T->HDisplay & 3) != 0 || (mwh_u32)T->HDisplay * T->VDisplay > MaxPixels)
        return 0;
    if (!(T->HSyncStart > T->HDisplay && T->HSyncEnd > T->HSyncStart && T->HTotal > T->HSyncEnd))
        return 0;
    if (!(T->VSyncStart > T->VDisplay && T->VSyncEnd > T->VSyncStart && T->VTotal > T->VSyncEnd))
        return 0;
    hfp = (mwh_u32)T->HSyncStart - T->HDisplay;
    hs = (mwh_u32)T->HSyncEnd - T->HSyncStart;
    hbp = (mwh_u32)T->HTotal - T->HSyncEnd;
    if ((hfp & 1) != 0 || hs < 9 || hbp < 16)
        return 0;
    if (MwR88DpDclk(T->Clock, GpllKhz, CpllKhz, &d) > MW_R88DP_CLK_TOL_PPM)
        return 0;
    if (!MwDpLinkCarries(d.Khz, Rate, Lanes))
        return 0;
    *Khz = d.Khz;
    return 1;
}

/* The EDID's modes (MwHdmiModes: the same sources, the same order) that
 * MwR88DpTimingOk takes, each with the clock it gets; later ones that come
 * out the same as an earlier one are left out. */
MW_HC_INLINE mwh_u32 MwR88DpModes(const mwh_u8 *E, mwh_u32 Len, mwh_u32 Rate, mwh_u32 Lanes, mwh_u32 MaxPixels,
                                  mwh_u32 GpllKhz, mwh_u32 CpllKhz, MW_TIMING *Out, mwh_u32 Max)
{
    MW_TIMING all[48];
    mwh_u32 n = MwHdmiModes(E, Len, MaxPixels, all, 48), k = 0;

    for (mwh_u32 i = 0; i < n && k < Max; i++) {
        mwh_u32 khz = 0;
        int dup = 0;
        if (!MwR88DpTimingOk(&all[i], Rate, Lanes, MaxPixels, GpllKhz, CpllKhz, &khz))
            continue;
        all[i].Clock = khz;
        for (mwh_u32 j = 0; j < k; j++)
            if (MwTimingEqual(&Out[j], &all[i]))
                dup = 1;
        if (!dup)
            Out[k++] = all[i];
    }
    return k;
}
