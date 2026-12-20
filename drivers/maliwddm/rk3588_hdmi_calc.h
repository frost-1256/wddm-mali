/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The RK3588's HDMI outputs (hdmi.c with A->Hdmi.R88), the arithmetic:
 * where things are, which output the firmware left on which video port,
 * and the VOP2 and GRF values of an HDMI mode set on that port. No
 * register is touched here. Plain C with no WDK header, for
 * tests/rk3588-host.
 *
 * Sources (mainline Linux unless said otherwise):
 *   rockchip_drm_vop2.h      RK3568_DSP_IF_EN/CTRL, RK3588_SYS_DSP_INFACE_EN_*,
 *                            RK3588_DSP_IF_EDP_HDMI*_DIV, RK3588_GRF_VOP_CON2,
 *                            RK3588_GRF_VO1_CON0, RK3568_VP_DSP_CTRL__*
 *   rockchip_vop2_reg.c      rk3588_vop_video_ports (VP2 at 0xE00,
 *                            pre_scan_max_dly 52), rk3588_calc_cru_cfg
 *                            (HDMI: dclk_core = pixclk / 4, if_pixclk_div 2,
 *                            if_dclk_div 4), rk3588_set_intf_mux,
 *                            rk3588_get_hdmi_pol, rk3568_vop2_setup_bg_dly
 *   dw_hdmi_qp-rockchip.c    RK3588_GRF_SOC_STATUS1 (HDMI0 bits 20:16,
 *                            HDMI1 bits 28:24), RK3588_GRF_SOC_CON2,
 *                            RK3588_GRF_VO1_CON3/CON6 (colour format, depth)
 *   phy-rockchip-samsung-hdptx.c   the PHY sequences hdmi.c already has
 *   clk-rk3588.c, rst-rk3588.c     gates and resets below; dclk_vop2 =
 *                            CLKSEL_CON(112) bits 12:11 (dclk_vop2_src,
 *                            clk_hdmiphy_pixel0, clk_hdmiphy_pixel1)
 *   pm-domains.c             rk3588 PD_VOP / PD_VO1: repair status 0x290
 *                            bits 16 and 18
 *   rk3588-base.dtsi, rk3588-extra.dtsi   addresses
 *   edk2-rk3588 LcdGraphicsOutputDxe SetupDisplay: the firmware drives one
 *                            output, always on VP2 (CrtcID 2); Vop2Dxe
 *                            switches DCLK_VOP2 to the HDMI PHY's pixel
 *                            clock for HDMI.
 */
#pragma once
#include "dual_calc.h"      /* MwCfgDone, and hdmi_calc.h */

/* ---- where things are ---- */

#define R88H_PA_VOP              0xFDD90000u
#define R88H_PA_SYS_GRF          0xFD58C000u
#define R88H_PA_VOP_GRF          0xFD5A4000u
#define R88H_PA_VO1_GRF          0xFD5A8000u
#define R88H_PA_CRU              0xFD7C0000u
#define R88H_PA_PMU1CRU          0xFD7F0000u     /* CRU + 0x30000 (RK3588_PMU_CRU_BASE) */
#define R88H_PA_PMU              0xFD8D8000u
#define R88H_PA_HDMI(p)          ((p) ? 0xFDEA0000u : 0xFDE80000u)
#define R88H_PA_HDPTX(p)         ((p) ? 0xFED70000u : 0xFED60000u)
#define R88H_PA_HDPTX_GRF(p)     ((p) ? 0xFD5E4000u : 0xFD5E0000u)

/* PMU: power domains on (1) in the repair status */
#define R88H_PMU_REPAIR_STATUS   0x290u
#define R88H_PD_VOP              (1u << 16)
#define R88H_PD_VO1              (1u << 18)

/* SYS GRF: HPD */
#define R88H_GRF_SOC_CON2        0x308u
#define R88H_GRF_SOC_STATUS1     0x384u
#define R88H_HPD_SHIFT(p)        ((p) ? 24u : 16u)
#define R88H_HPD_LEVEL_INT       (1u << 0)       /* relative to R88H_HPD_SHIFT */
#define R88H_HPD_IHPD_PORT       (1u << 2)
#define R88H_HPD_PORT_LEVEL      (1u << 3)

/* VOP GRF and VO1 GRF */
#define R88H_GRF_VOP_CON2        0x08u
#define R88H_VOP_GRF_HDMITX_EN(p) ((p) ? (1u << 4) : (1u << 1))
#define R88H_GRF_VO1_CON0        0x00u
#define R88H_VO1_SYNC_SHIFT(p)   ((p) ? 7u : 5u)
#define R88H_GRF_VO1_COLOR(p)    ((p) ? 0x18u : 0x0Cu)  /* VO1_CON6 / VO1_CON3 */

/* CRU (offsets from R88H_PA_CRU) */
#define R88H_CRU_CLKSEL(n)       (0x300u + (n) * 4u)
#define R88H_CRU_GATE(n)         (0x800u + (n) * 4u)
#define R88H_CRU_SOFTRST(n)      (0xA00u + (n) * 4u)
#define R88H_DCLK_VOP2_SEL       112u            /* CLKSEL_CON(112) bits 12:11 */
#define R88H_DCLK_VOP2_SHIFT     11u
#define R88H_DCLK_VOP2_SRC       0u
#define R88H_DCLK_VOP2_PIXEL(p)  ((p) ? 2u : 1u)
#define R88H_DCLK_VOP2_GATE      53u             /* CLKGATE_CON(53) bit 1 */
#define R88H_DCLK_VOP2_GATE_BIT  (1u << 1)
/* PMU1CRU (offsets from R88H_PA_PMU1CRU) */
#define R88H_PMU1CRU_SOFTRST(n)  (0xA00u + (n) * 4u)

/* The clocks one port needs, as gate (word, mask) pairs: VO1 and HDCP1
 * roots (CLKGATE_CON59 bits 0, 2, 4, 9, 12), PCLK_HDMITX and
 * CLK_HDMITX_REF (CON60 bit 11 / CON61 bits 0; CON61 bits 2, 7 for
 * HDMI1), CLK_HDMIHDP (CON73 bit 12 / 13), PCLK_HDPTX (CON72 bit 5 / 6). */
typedef struct _MW_R88_GATE {
    mwh_u32 Con, Mask;
} MW_R88_GATE;

#define MW_R88_GATES            5u

MW_HC_INLINE unsigned MwR88Gates(unsigned Port, MW_R88_GATE *G)
{
    G[0].Con = 59;
    G[0].Mask = (1u << 0) | (1u << 2) | (1u << 4) | (1u << 9) | (1u << 12);
    if (Port) {
        G[1].Con = 61;
        G[1].Mask = (1u << 2) | (1u << 7);
        G[2].Con = 61;          /* nothing on CON60 for HDMI1: same word again */
        G[2].Mask = 0;
    } else {
        G[1].Con = 60;
        G[1].Mask = 1u << 11;
        G[2].Con = 61;
        G[2].Mask = 1u << 0;
    }
    G[3].Con = 73;
    G[3].Mask = Port ? (1u << 13) : (1u << 12);
    G[4].Con = 72;
    G[4].Mask = Port ? (1u << 6) : (1u << 5);
    return MW_R88_GATES;
}

/* The HDPTX resets (rst-rk3588.c): APB in the CRU (SOFTRST_CON72 bit 5 /
 * 6); INIT, CMN and LANE in the PMU1CRU: HDPTX0 CON03 bits 11, 12, 13;
 * HDPTX1 CON03 bit 15, CON04 bits 0, 1. Which: MW_R88_RST_* bits. Out
 * gets (register offset, mask) pairs, one per register touched. */
#define MW_R88_RST_INIT         1u
#define MW_R88_RST_CMN          2u
#define MW_R88_RST_LANE         4u

typedef struct _MW_R88_RST {
    mwh_u32 Off, Mask;
} MW_R88_RST;

MW_HC_INLINE unsigned MwR88PhyResets(unsigned Port, unsigned Which, MW_R88_RST *Out)
{
    mwh_u32 c3 = 0, c4 = 0;
    unsigned n = 0;

    if (Port == 0) {
        c3 = ((Which & MW_R88_RST_INIT) ? (1u << 11) : 0) | ((Which & MW_R88_RST_CMN) ? (1u << 12) : 0) |
             ((Which & MW_R88_RST_LANE) ? (1u << 13) : 0);
    } else {
        c3 = (Which & MW_R88_RST_INIT) ? (1u << 15) : 0;
        c4 = ((Which & MW_R88_RST_CMN) ? (1u << 0) : 0) | ((Which & MW_R88_RST_LANE) ? (1u << 1) : 0);
    }
    if (c3) {
        Out[n].Off = R88H_PMU1CRU_SOFTRST(3);
        Out[n++].Mask = c3;
    }
    if (c4) {
        Out[n].Off = R88H_PMU1CRU_SOFTRST(4);
        Out[n++].Mask = c4;
    }
    return n;
}

#define R88H_HDPTX_APB_RST_CON   72u
#define R88H_HDPTX_APB_RST(p)    ((p) ? (1u << 6) : (1u << 5))
/* The controller's resets the RK3576 path also releases: SRST_HDMITX_REF
 * (SOFTRST_CON61 bit 0 / 7), SRST_HDMIHDP (CON73 bit 12 / 13),
 * SRST_LINKSYM_HDMITXPHY (CON64 bit 12 / 13). */
#define R88H_RST_HDMITX_REF(p)   ((p) ? (1u << 7) : (1u << 0))
#define R88H_RST_HDMIHDP(p)      ((p) ? (1u << 13) : (1u << 12))
#define R88H_RST_LINKSYM(p)      ((p) ? (1u << 13) : (1u << 12))

/* ---- the VOP2 ---- */

#define R88H_FW_VP               2u              /* edk2-rk3588: always VP2 */
#define R88H_VOP_SIZE            0x2000u
#define R88H_DSP_IF_EN           0x028u
#define R88H_DSP_IF_CTRL         0x02Cu
#define R88H_LINE_FLAG(vp)       (0x70u + (vp) * 4u)
#define R88H_VP_INT_CLR(vp)      (0xA4u + (vp) * 0x10u)
#define R88H_VP_INT_RAW(vp)      (0xACu + (vp) * 0x10u)
#define R88H_VP(vp)              (0xC00u + (vp) * 0x100u)
#define R88H_OVL_PORT_SEL        0x608u
#define R88H_ESMART(n)           (0x1800u + (n) * 0x200u)

/* VP registers (offsets from R88H_VP(vp)), the RK3568 layout. */
#define R88H_VP_DSP_CTRL         0x00u
#define R88H_VP_MIPI_CTRL        0x04u
#define R88H_VP_COLOR_BAR        0x08u
#define R88H_VP_CLK_CTRL         0x0Cu
#define R88H_VP_PRE_SCAN         0x30u
#define R88H_VP_POST_HACT        0x34u
#define R88H_VP_POST_VACT        0x38u
#define R88H_VP_POST_SCL         0x3Cu
#define R88H_VP_POST_SCL_CTRL    0x40u
#define R88H_VP_HTOTAL_HS_END    0x48u
#define R88H_VP_HACT_ST_END      0x4Cu
#define R88H_VP_VTOTAL_VS_END    0x50u
#define R88H_VP_VACT_ST_END      0x54u

/* Window registers (offsets from R88H_ESMART(n)). */
#define R88H_WIN_REGION0_CTRL    0x10u
#define R88H_WIN_YRGB_MST        0x14u
#define R88H_WIN_VIR             0x1Cu
#define R88H_WIN_ACT_INFO        0x20u
#define R88H_WIN_DSP_INFO        0x24u
#define R88H_WIN_DSP_ST          0x28u
#define R88H_WIN_SCL_CTRL        0x30u

#define R88H_DSP_STANDBY         0x80000000u
#define R88H_DSP_OUT_MODE        0xFu            /* GENMASK(3, 0) */
#define R88H_DSP_OUT_AAAA        0xFu            /* RGB888 on a 10-bit port (VP2) */
/* What an HDMI timing does not carry over from the firmware's DSP_CTRL:
 * STANDBY, interlace, P2I, CORE_DCLK_DIV (YUV420 only) and OUT_MODE. */
#define R88H_DSP_NOT_KEPT        (R88H_DSP_STANDBY | (1u << 7) | (1u << 6) | (1u << 5) | (1u << 4) | R88H_DSP_OUT_MODE)

/* DSP_IF_EN */
#define R88H_IF_HDMI0            (1u << 3)
#define R88H_IF_HDMI1            (1u << 5)
#define R88H_IF_MIPI0            (1u << 6)
#define R88H_IF_MIPI1            (1u << 7)
#define R88H_IF_HDMI_EN(p)       ((p) ? R88H_IF_HDMI1 : R88H_IF_HDMI0)
#define R88H_IF_HDMI_MUX_SHIFT(p) ((p) ? 18u : 16u)  /* EDP_HDMI0 17:16, EDP_HDMI1 19:18 */
/* DSP_IF_CTRL: HDMI0 DCLK_DIV 17:16, PCLK_DIV 18; HDMI1 21:20, 22. */
#define R88H_IF_HDMI_DIV_SHIFT(p) ((p) ? 20u : 16u)

/* What the firmware left on VP2, from DSP_IF_EN. */
#define MW_R88_FW_NONE          0u      /* nothing this path knows on VP2 (DP, eDP, or more than one) */
#define MW_R88_FW_HDMI0         1u
#define MW_R88_FW_HDMI1         2u
#define MW_R88_FW_DSI           3u

MW_HC_INLINE unsigned MwR88FwOutput(mwh_u32 IfEn, unsigned *Port)
{
    unsigned n = 0, kind = MW_R88_FW_NONE;

    *Port = 0;
    if ((IfEn & R88H_IF_HDMI0) && ((IfEn >> 16) & 3) == R88H_FW_VP) {
        kind = MW_R88_FW_HDMI0;
        n++;
    }
    if ((IfEn & R88H_IF_HDMI1) && ((IfEn >> 18) & 3) == R88H_FW_VP) {
        kind = MW_R88_FW_HDMI1;
        *Port = 1;
        n++;
    }
    /* rk3588_get_mipi_port_mux: VP2 is mux 0 for both. */
    if ((IfEn & R88H_IF_MIPI0) && ((IfEn >> 20) & 1) == 0) {
        kind = MW_R88_FW_DSI;
        *Port = 0;
        n++;
    }
    if ((IfEn & R88H_IF_MIPI1) && ((IfEn >> 21) & 3) == 0) {
        kind = MW_R88_FW_DSI;
        *Port = 1;
        n++;
    }
    return n == 1 ? kind : MW_R88_FW_NONE;
}

/* DSP_IF_EN with HDMI Port alone on VP2: every HDMI and MIPI output that
 * was on VP2 off (one output at a time, as the firmware has it), HDMI
 * Port on with its mux at VP2. Outputs on other ports are left alone. */
MW_HC_INLINE mwh_u32 MwR88IfEnHdmi(mwh_u32 IfEn, unsigned Port)
{
    mwh_u32 v = IfEn;

    if (((v >> 16) & 3) == R88H_FW_VP)
        v &= ~R88H_IF_HDMI0;
    if (((v >> 18) & 3) == R88H_FW_VP)
        v &= ~R88H_IF_HDMI1;
    if (((v >> 20) & 1) == 0)
        v &= ~R88H_IF_MIPI0;
    if (((v >> 21) & 3) == 0)
        v &= ~R88H_IF_MIPI1;
    v &= ~(3u << R88H_IF_HDMI_MUX_SHIFT(Port));
    v |= R88H_IF_HDMI_EN(Port) | (R88H_FW_VP << R88H_IF_HDMI_MUX_SHIFT(Port));
    return v;
}

/* DSP_IF_CTRL for HDMI Port, RGB: if_dclk_div ilog2(4) = 2, if_pixclk_div
 * ilog2(2) = 1 (rk3588_calc_cru_cfg). */
MW_HC_INLINE mwh_u32 MwR88IfCtrlHdmi(mwh_u32 IfCtrl, unsigned Port)
{
    unsigned s = R88H_IF_HDMI_DIV_SHIFT(Port);

    return (IfCtrl & ~(7u << s)) | (2u << s) | (1u << (s + 2));
}

/* VO1_GRF_CON0 HDMI sync polarity, hiword-masked: rk3588_get_hdmi_pol sets
 * HSYNC_POSITIVE (bit 0) for a negative hsync and VSYNC_POSITIVE (bit 1)
 * for a negative vsync, as the firmware's Vop2IfConfig does. */
MW_HC_INLINE mwh_u32 MwR88SyncPol(const MW_TIMING *T, unsigned Port)
{
    mwh_u32 v = (T->PHSync ? 0u : 1u) | (T->PVSync ? 0u : 2u);
    unsigned s = R88H_VO1_SYNC_SHIFT(Port);

    return (3u << (s + 16)) | (v << s);
}

/* VP2 for an HDMI timing: the RK3576's MwVpRegsPort for the timing, the
 * post scaler and the line flag (the same RK3568 register layout), with
 * the RK3588's own PRE_SCAN (bg_dly 52, rk3568_vop2_setup_bg_dly: no
 * lower bound on hsync), CLK_CTRL (DCLK_CORE_DIV ilog2(4) = 2,
 * DCLK_OUT_DIV 0) and DSP_CTRL (the firmware's, with OUT_MODE AAAA). */
#define R88H_BG_DLY              52u

MW_HC_INLINE void MwR88VpRegs(const MW_TIMING *T, mwh_u32 FwDspCtrl, MW_VP_REGS *R)
{
    mwh_u32 hsync = (mwh_u32)T->HSyncEnd - T->HSyncStart;

    MwVpRegsPort(T, 0, R88H_FW_VP, R);
    R->PreScan = ((R88H_BG_DLY + (T->HDisplay >> 1) - 1) << 16) | hsync;
    R->ClkCtrl = 2;
    R->DspCtrl = (FwDspCtrl & ~R88H_DSP_NOT_KEPT) | R88H_DSP_OUT_AAAA;
    R->IfCtrl = 0;              /* the RK3588 has DSP_IF_EN/CTRL instead */
}

/* The HPD bits of one port in SOC_STATUS1, by HdmiHpdSource: 0 LEVEL_INT
 * (mainline's dw_hdmi_qp_rk3588_read_hpd, the firmware's DwHdmiReadHpd),
 * 1 HPD_PORT_LEVEL, 2 IHPD_PORT. */
MW_HC_INLINE int MwR88Hpd(mwh_u32 Status1, unsigned Port, unsigned Source)
{
    mwh_u32 b = (Status1 >> R88H_HPD_SHIFT(Port)) & 0x1F;

    switch (Source) {
    case 1:  return (b & R88H_HPD_PORT_LEVEL) != 0;
    case 2:  return (b & R88H_HPD_IHPD_PORT) != 0;
    default: return (b & R88H_HPD_LEVEL_INT) != 0;
    }
}

/* Hpd_Raw on the RK3588: HDMI0's five status bits in 4:0, HDMI1's in
 * 12:8, the port in use in bit 16, SOC_CON2 bits 15:12 (HPD_INT_CLR and
 * _MSK of both ports) in 23:20. */
MW_HC_INLINE mwh_u32 MwR88HpdRaw(mwh_u32 Status1, mwh_u32 Con2, unsigned Port)
{
    return ((Status1 >> 16) & 0x1F) | ((Status1 >> 24) & 0x1F) << 8 | (mwh_u32)(Port & 1) << 16 |
           ((Con2 >> 12) & 0xF) << 20;
}

/* ---- HdmiExtend: HDMI on VP0 next to the panel on VP2 ----
 *
 * On a DSI boot the panel keeps VP2, its window and its clock exactly as
 * the firmware left them; HDMI goes on VP0 (mainline: max_output
 * 4096x2304, the port the vendor DTs give HDMI) with an Esmart window of
 * its own and its pixel clock from the HDMI PHY (dclk_vop0 on
 * clk_hdmiphy_pixel0/1, as mainline does for HDMI on VP0/VP1).
 *
 * The overlay. edk2-rk3588 (Vop2Dxe GlobalInit, VpsConfigModeID 1) gives
 * VP0 no layer (PORT0_MUX 8), VP1 layers 0..3 (Cluster0, Cluster1,
 * Esmart0, Esmart1), VP2 layers 4..7 (Cluster2, Cluster3, Esmart2,
 * Esmart3): OVL_PORT_SEL 0xA5A47738, OVL_LAYER_SEL 0x76543210. VP0 gets
 * layer 0 (PORT0_MUX 0) with a free Esmart of VP1's that is moved onto it,
 * the window that was on layer 0 taking its old place, as
 * rk3568_vop2_setup_layer_mixer swaps them. VP1's last layer and VP2's
 * layers stay as they are, so the panel's mixer is not touched. */
#define R88H_EXT_VP              0u
#define R88H_OVL_CTRL            0x600u
#define R88H_OVL_LAYER_SEL       0x604u
#define R88H_OVL_REGDONE_IMD     (1u << 28)      /* RK3568_OVL_CTRL__LAYERSEL_REGDONE_IMD */
#define R88H_BG_MIX_CTRL(vp)     (0x6E0u + (vp) * 4u)
#define R88H_OVL_YUV_MODE(vp)    (1u << (vp))    /* RK3568_OVL_CTRL__YUV_MODE */
#define R88H_HDR0_SRC_COLOR_CTRL 0x6C0u          /* VP0's HDR mix, 0: off (vop2_setup_alpha) */
#define R88H_VP_DSP_BG           0x2Cu           /* RK3568_VP_DSP_BG, 0: black */
#define R88H_VP_BCSH_CTRL        0x60u           /* RK3568_VP_BCSH_CTRL .. COLOR_BAR at 0x6C */
/* rk3568_vop2_setup_bg_dly: pre_scan_max_dly[3] of rk3588_vop_video_ports,
 * 54 on VP0 and VP1, 52 on VP2 (R88H_BG_DLY). */
#define R88H_BG_DLY_VP(vp)       ((vp) >= 2 ? R88H_BG_DLY : 54u)

/* Esmart window registers not above (rk3568_vop_smart_regs). */
#define R88H_WIN_CTRL0           0x00u
#define R88H_WIN_CTRL1           0x04u
#define R88H_WIN_AXI_CTRL        0x08u           /* RK3588_SMART_AXI_CTRL, bus id in bit 1 */
#define R88H_WIN_SCL_FACTOR      0x34u
#define R88H_WIN_COLOR_KEY       0xD0u

/* dclk_vop<vp>: CLKSEL_CON(112) bits 8:7, 10:9, 12:11 (dclk_vop<vp>_src,
 * clk_hdmiphy_pixel0, clk_hdmiphy_pixel1), gates CLKGATE_CON(52) bit 13,
 * CON(53) bits 0, 1. dclk_vop0_src: CLKSEL_CON(111) mux 8:7 (gpll, cpll,
 * v0pll, aupll), divider 6:0, gate CON(52) bit 10 (clk-rk3588.c). VP2's
 * values are R88H_DCLK_VOP2_*. */
#define R88H_DCLK_VOP_SHIFT(vp)  (7u + 2u * (vp))
#define R88H_DCLK_VOP_GATE(vp)   ((vp) == 0 ? 52u : 53u)
#define R88H_DCLK_VOP_GATE_BIT(vp) ((vp) == 0 ? (1u << 13) : (vp) == 1 ? 1u : 2u)
#define R88H_DCLK_VOP0_SRC_SEL   111u
#define R88H_DCLK_VOP0_SRC_GATE_BIT (1u << 10)   /* CLKGATE_CON(52) */
/* dclk_vop0_src while VP0 waits in standby for the PHY's clock: GPLL / 8
 * (148.5 MHz from 1188 MHz), well under VP0's 600 MHz. Hiword-masked. */
#define R88H_DCLK_VOP0_SRC_SAFE  ((0x1FFu << 16) | (0u << 7) | 7u)

/* The Esmart windows' fixed data on the RK3588 (rk3588_vop_win_data):
 * layer_sel_id, AXI bus and read ids. */
MW_HC_INLINE unsigned MwR88EsmartLayerId(unsigned N)
{
    static const mwh_u8 id[4] = { 2, 3, 6, 7 };
    return N < 4 ? id[N] : 0xFu;
}

/* OVL_PORT_SEL's field for Esmart N (25:24, 27:26, 29:28, 31:30). */
#define R88H_PORT_SEL_ESMART_SHIFT(n) (24u + 2u * (n))

/* Why HdmiExtend cannot have VP0 (R88_DualOff): 0 it can. */
#define MW_R88_DUAL_OK          0u
#define MW_R88_DUAL_VP0_USED    1u      /* VP0 has layers already */
#define MW_R88_DUAL_VP1_EMPTY   2u      /* VP1 has fewer than two layers to give one from */
#define MW_R88_DUAL_NO_WIN      3u      /* no Esmart of VP1's free */

/* The overlay with HDMI's window on VP0: Win (0..3, never FwWin) and the
 * new OVL_PORT_SEL and OVL_LAYER_SEL, from what the firmware left. */
MW_HC_INLINE unsigned MwR88DualMix(mwh_u32 PortSel, mwh_u32 LayerSel, unsigned FwWin, unsigned *Win,
                                   mwh_u32 *NewPortSel, mwh_u32 *NewLayerSel)
{
    unsigned mux0 = PortSel & 0xF, mux1 = (PortSel >> 4) & 0xF;

    *Win = 4;
    *NewPortSel = PortSel;
    *NewLayerSel = LayerSel;
    if (mux0 == 0) {
        /* Already so (an adapter restart after HdmiExtend had VP0): layer
         * 0 an Esmart other than the firmware's, on VP0. */
        for (unsigned n = 0; n < 4; n++)
            if (n != FwWin && (LayerSel & 0xF) == MwR88EsmartLayerId(n) &&
                ((PortSel >> R88H_PORT_SEL_ESMART_SHIFT(n)) & 3) == R88H_EXT_VP) {
                *Win = n;
                return MW_R88_DUAL_OK;
            }
    }
    if (mux0 != 8)
        return MW_R88_DUAL_VP0_USED;
    if (mux1 < 1 || mux1 > 7)
        return MW_R88_DUAL_VP1_EMPTY;
    for (unsigned n = 0; n < 4; n++) {
        unsigned id = MwR88EsmartLayerId(n), l;
        if (n == FwWin)
            continue;
        for (l = 0; l <= mux1; l++)
            if (((LayerSel >> (4 * l)) & 0xF) == id)
                break;
        if (l > mux1)
            continue;
        /* Layer 0 gets the window; whatever layer 0 had goes to layer l. */
        {
            mwh_u32 first = LayerSel & 0xF;
            mwh_u32 ls = LayerSel & ~(0xFu << (4 * l)) & ~0xFu;
            ls |= id | first << (4 * l);
            *NewLayerSel = ls;
        }
        *NewPortSel = (PortSel & ~0xFu & ~(3u << R88H_PORT_SEL_ESMART_SHIFT(n))) | (R88H_EXT_VP << R88H_PORT_SEL_ESMART_SHIFT(n));
        *Win = n;
        return MW_R88_DUAL_OK;
    }
    return MW_R88_DUAL_NO_WIN;
}

/* DSP_IF_EN with HDMI Port on Vp (VP0 or VP1), next to whatever else runs:
 * an HDMI output already on Vp is let go of, the panel's MIPI on VP2 is
 * not touched (MwR88IfEnHdmi is the single-output VP2 version). */
MW_HC_INLINE mwh_u32 MwR88IfEnHdmiOn(mwh_u32 IfEn, unsigned Port, unsigned Vp)
{
    mwh_u32 v = IfEn;

    if ((v & R88H_IF_HDMI0) && ((v >> 16) & 3) == Vp)
        v &= ~R88H_IF_HDMI0;
    if ((v & R88H_IF_HDMI1) && ((v >> 18) & 3) == Vp)
        v &= ~R88H_IF_HDMI1;
    v &= ~(3u << R88H_IF_HDMI_MUX_SHIFT(Port));
    v |= R88H_IF_HDMI_EN(Port) | ((mwh_u32)(Vp & 3) << R88H_IF_HDMI_MUX_SHIFT(Port));
    return v;
}

/* DSP_IF_EN with no HDMI output on Vp; the mux fields stay. */
MW_HC_INLINE mwh_u32 MwR88IfEnHdmiOff(mwh_u32 IfEn, unsigned Vp)
{
    mwh_u32 v = IfEn;

    if ((v & R88H_IF_HDMI0) && ((v >> 16) & 3) == Vp)
        v &= ~R88H_IF_HDMI0;
    if ((v & R88H_IF_HDMI1) && ((v >> 18) & 3) == Vp)
        v &= ~R88H_IF_HDMI1;
    return v;
}

/* VP Vp's registers for an HDMI timing: MwR88VpRegs with that port's
 * bg_dly in PRE_SCAN. On VP2 it is MwR88VpRegs. */
MW_HC_INLINE void MwR88VpRegsOn(const MW_TIMING *T, mwh_u32 FwDspCtrl, unsigned Vp, MW_VP_REGS *R)
{
    mwh_u32 hsync = (mwh_u32)T->HSyncEnd - T->HSyncStart;

    MwR88VpRegs(T, FwDspCtrl, R);
    R->PreScan = ((R88H_BG_DLY_VP(Vp) + (T->HDisplay >> 1) - 1) << 16) | hsync;
}

/* HDMI's window on VP0: every register the firmware or mainline writes on
 * an Esmart enable for ARGB8888 at Addr, unscaled, at the origin, as
 * (offset, value) pairs; the enable (REGION0_CTRL = the firmware window's
 * format bits | EN) is written after these. Ctrl1 and AxiCtrl are the
 * window's values now: only their read-id and bus fields change
 * (VOP2_WIN_AXI_YRGB_R_ID 8:4, _UV_R_ID 16:12, YMIRROR 31; AXI_BUS_ID 1). */
#define MW_R88_WIN_WRITES       11u
MW_HC_INLINE unsigned MwR88EsmartWrites(unsigned N, unsigned W, unsigned H, unsigned Pitch, mwh_u32 Addr,
                                        mwh_u32 Ctrl1, mwh_u32 AxiCtrl, MW_REGW *Out)
{
    static const mwh_u8 bus[4] = { 0, 0, 1, 1 };
    static const mwh_u8 yrid[4] = { 0x0A, 0x0C, 0x0A, 0x0C };
    static const mwh_u8 uvrid[4] = { 0x0B, 0x01, 0x0B, 0x0D };
    mwh_u32 b = R88H_ESMART(N & 3), size = ((mwh_u32)H - 1) << 16 | (((mwh_u32)W - 1) & 0xFFFF);
    unsigned n = 0;

    Out[n].Off = b + R88H_WIN_CTRL0;       Out[n++].Val = 0;
    Out[n].Off = b + R88H_WIN_CTRL1;
    Out[n++].Val = (Ctrl1 & ~((0x1Fu << 4) | (0x1Fu << 12) | (1u << 31))) | (mwh_u32)yrid[N & 3] << 4 |
                   (mwh_u32)uvrid[N & 3] << 12;
    Out[n].Off = b + R88H_WIN_AXI_CTRL;    Out[n++].Val = (AxiCtrl & ~2u) | (mwh_u32)bus[N & 3] << 1;
    Out[n].Off = b + R88H_WIN_COLOR_KEY;   Out[n++].Val = 0;
    Out[n].Off = b + R88H_WIN_SCL_CTRL;    Out[n++].Val = 0;
    Out[n].Off = b + R88H_WIN_SCL_FACTOR;  Out[n++].Val = 0x10001000u;
    Out[n].Off = b + R88H_WIN_VIR;         Out[n++].Val = Pitch / 4;
    Out[n].Off = b + R88H_WIN_YRGB_MST;    Out[n++].Val = Addr;
    Out[n].Off = b + R88H_WIN_ACT_INFO;    Out[n++].Val = size;
    Out[n].Off = b + R88H_WIN_DSP_INFO;    Out[n++].Val = size;
    Out[n].Off = b + R88H_WIN_DSP_ST;      Out[n++].Val = 0;
    return n;
}

/* The window a target is shown through with HdmiExtend (hpd.c DualBind):
 * the panel through the firmware's window on VP2 unless it is off, HDMI
 * through HdmiWin on VP0. */
MW_HC_INLINE int MwR88DualWin(unsigned Target, unsigned PanelVp, unsigned FwWin, unsigned HdmiWin, MW_DUAL_WIN *W)
{
    unsigned win, vp;

    if (Target == MW_DUAL_PANEL && PanelVp != MW_PANEL_OFF) {
        win = FwWin;
        vp = R88H_FW_VP;
    } else if (Target == MW_DUAL_HDMI && HdmiWin < 4) {
        win = HdmiWin;
        vp = R88H_EXT_VP;
    } else {
        return 0;
    }
    W->Esmart = win;
    W->Vp = vp;
    W->Mst = R88H_ESMART(win) + R88H_WIN_YRGB_MST;
    W->Vir = R88H_ESMART(win) + R88H_WIN_VIR;
    W->CfgDone = MwCfgDone(vp);
    return 1;
}

/* ---- HdmiDuplicate: the panel's desktop on the second display ----
 *
 * Duplicate (one VidPN source, the panel and HDMI or DP) on the RK3588:
 * the second display shows the desktop the panel shows, upright (an
 * unrotated copy, hpd.c MwHpdCloneCopy), as large as it fits with its
 * shape kept, in the middle, black around (letterbox). Its window scales
 * it (mainline vop2_setup_scale for an Esmart window): SCL_FACTOR_YRGB
 * from vop2_scale_factor, the modes and filters in SCL_CTRL (hor mode 1:0,
 * hor filter 3:2, ver mode 5:4, ver filter 7:6: up 1, down 2; filters up
 * bicubic 2 across, bilinear 1 down the screen, down bilinear 1). Only up
 * to 8 times up (max_upscale_factor 8) and less than 2 times down (no
 * VSD_GT2/GT4 pre-scale), so REGION0_CTRL never changes. */
typedef struct _MW_R88_SCL {
    unsigned X, Y, W, H;                /* where the picture is on the screen */
    mwh_u32 ActInfo, DspInfo, DspSt, SclFactor, SclCtrl;
} MW_R88_SCL;

/* vop2_scale_factor: 0 for no scaling, else
 * DIV_ROUND_UP((src - 1) << shift, dst - 1) - 1, shift 12 down, 16 up. */
MW_HC_INLINE mwh_u32 MwR88SclFactor(unsigned Src, unsigned Dst)
{
    unsigned long long f;
    unsigned shift;

    if (Src == Dst)
        return 0;
    if (Dst < 2)
        return 0xFFFF;
    if (Src < 2)
        return 0;
    shift = Src > Dst ? 12 : 16;
    f = (((unsigned long long)(Src - 1) << shift) + (Dst - 2)) / (Dst - 1) - 1;
    return f > 0xFFFF ? 0xFFFF : (mwh_u32)f;
}

/* scl_get_scl_mode */
MW_HC_INLINE unsigned MwR88SclMode(unsigned Src, unsigned Dst)
{
    return Src < Dst ? 1u : Src > Dst ? 2u : 0u;
}

/* A W x H picture letterboxed on an Sw x Sh screen. 0 when the window
 * cannot (more than 8 times up, 2 times down or more). */
MW_HC_INLINE int MwR88CloneScale(unsigned W, unsigned H, unsigned Sw, unsigned Sh, MW_R88_SCL *O)
{
    unsigned dw, dh, hm, vm;

    if (W < 2 || H < 2 || Sw < 2 || Sh < 2 || W > 0xFFFF || H > 0xFFFF)
        return 0;
    if ((unsigned long long)W * Sh >= (unsigned long long)H * Sw) {
        dw = Sw;                                        /* full width, bars above and below */
        dh = (unsigned)(((unsigned long long)H * Sw + W / 2) / W);
    } else {
        dh = Sh;                                        /* full height, bars at the sides */
        dw = (unsigned)(((unsigned long long)W * Sh + H / 2) / H);
    }
    if (dw > Sw) dw = Sw;
    if (dh > Sh) dh = Sh;
    if (dw < Sw) dw &= ~1u;                             /* even, as scale-down wants (vop2_setup_scale) */
    if (dh < Sh) dh &= ~1u;
    if (dw < 2 || dh < 2 || dw > W * 8 || dh > H * 8 || W >= dw * 2 || H >= dh * 2)
        return 0;
    hm = MwR88SclMode(W, dw);
    vm = MwR88SclMode(H, dh);
    O->W = dw;
    O->H = dh;
    O->X = (Sw - dw) / 2;
    O->Y = (Sh - dh) / 2;
    O->ActInfo = (mwh_u32)(H - 1) << 16 | (W - 1);
    O->DspInfo = (mwh_u32)(dh - 1) << 16 | (dw - 1);
    O->DspSt = (mwh_u32)O->Y << 16 | O->X;
    O->SclFactor = MwR88SclFactor(H, dh) << 16 | MwR88SclFactor(W, dw);
    O->SclCtrl = hm | (hm == 1 ? 2u : 1u) << 2 | vm << 4 | 1u << 6;
    return 1;
}

/* The desktop the panel shows, as the second display shows it: the
 * panel's source mode turned by the panel path's rotation. */
MW_HC_INLINE void MwR88CloneSize(unsigned PanelW, unsigned PanelH, unsigned Deg, unsigned *W, unsigned *H)
{
    if (Deg == 90 || Deg == 270) {
        *W = PanelH;
        *H = PanelW;
    } else {
        *W = PanelW;
        *H = PanelH;
    }
}
