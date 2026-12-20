// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/rk3588_hdmi_calc.h against values worked out by hand
 * from mainline Linux (rockchip_vop2_reg.c rk3588_set_intf_mux,
 * rk3588_calc_cru_cfg and rk3568_vop2_setup_bg_dly, dw_hdmi_qp-rockchip.c,
 * rst-rk3588.c, clk-rk3588.c) and edk2-rk3588 (PhyRockchipSamsungHdptxHdmi.c
 * HdptxPrePowerUp's reset words, Vop2Dxe's VP2).
 */
#include <stdio.h>
#include "../../drivers/maliwddm/rk3588_hdmi_calc.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* CEA 1920x1080p60 (VIC 16), positive syncs; DMT 1280x1024p60 with
 * positive syncs; a made-up negative-sync timing. */
static const MW_TIMING m1080 = { 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1, 16, 0 };
static const MW_TIMING mneg = { 25175, 640, 656, 752, 800, 480, 490, 492, 525, 0, 0, 1, 0 };

int main(void)
{
    unsigned port = 9, n;
    MW_VP_REGS r;
    MW_R88_RST rst[2];
    MW_R88_GATE g[MW_R88_GATES];

    /* What the firmware left on VP2. */
    CHECK(MwR88FwOutput((1u << 5) | (2u << 18), &port) == MW_R88_FW_HDMI1 && port == 1, "HDMI1 on VP2");
    CHECK(MwR88FwOutput((1u << 3) | (2u << 16), &port) == MW_R88_FW_HDMI0 && port == 0, "HDMI0 on VP2");
    CHECK(MwR88FwOutput(1u << 7, &port) == MW_R88_FW_DSI && port == 1, "MIPI1 on VP2 (mux 0)");
    CHECK(MwR88FwOutput(1u << 6, &port) == MW_R88_FW_DSI && port == 0, "MIPI0 on VP2 (mux 0)");
    CHECK(MwR88FwOutput((1u << 7) | (1u << 21), &port) == MW_R88_FW_NONE, "MIPI1 on VP3 is not ours");
    CHECK(MwR88FwOutput((1u << 3) | (0u << 16), &port) == MW_R88_FW_NONE, "HDMI0 on VP0 is not ours");
    CHECK(MwR88FwOutput((1u << 3) | (2u << 16) | (1u << 7), &port) == MW_R88_FW_NONE, "two outputs on VP2");
    CHECK(MwR88FwOutput(1u << 0, &port) == MW_R88_FW_NONE, "DP0 alone");

    /* DSP_IF_EN for HDMI on VP2 (rk3588_set_intf_mux). */
    CHECK(MwR88IfEnHdmi(1u << 7, 0) == ((1u << 3) | (2u << 16)), "panel off, HDMI0 on: 0x%x", MwR88IfEnHdmi(1u << 7, 0));
    CHECK(MwR88IfEnHdmi((1u << 5) | (2u << 18), 0) == ((1u << 3) | (2u << 16) | (2u << 18)),
          "HDMI1 off, HDMI0 on (HDMI1's mux field stays)");
    CHECK(MwR88IfEnHdmi((1u << 3) | (2u << 16), 1) == ((1u << 5) | (2u << 18) | (2u << 16)), "HDMI0 off, HDMI1 on");
    CHECK(MwR88IfEnHdmi((1u << 0) | (1u << 12), 1) == ((1u << 0) | (1u << 12) | (1u << 5) | (2u << 18)),
          "DP0 on VP1 untouched");
    CHECK(MwR88IfEnHdmi((1u << 7) | (3u << 21), 1) == ((1u << 7) | (3u << 21) | (1u << 5) | (2u << 18)),
          "MIPI1 on VP1 untouched");

    /* DSP_IF_CTRL: HDMI0 DCLK_DIV 17:16 = 2, PCLK_DIV 18 = 1; HDMI1 21:20, 22. */
    CHECK(MwR88IfCtrlHdmi(0, 0) == 0x00060000u, "if ctrl hdmi0 0x%x", MwR88IfCtrlHdmi(0, 0));
    CHECK(MwR88IfCtrlHdmi(0, 1) == 0x00600000u, "if ctrl hdmi1 0x%x", MwR88IfCtrlHdmi(0, 1));
    CHECK(MwR88IfCtrlHdmi(0x0F000000u | 0x00070000u, 1) == (0x0F000000u | 0x00070000u | 0x00600000u),
          "if ctrl keeps MIPI and HDMI0");
    CHECK(MwR88IfCtrlHdmi(0x00010000u, 0) == 0x00060000u, "if ctrl replaces HDMI0's");

    /* VO1_GRF_CON0 sync polarity: bit set for a negative sync. */
    CHECK(MwR88SyncPol(&m1080, 0) == (3u << 21), "pol hdmi0 positive 0x%x", MwR88SyncPol(&m1080, 0));
    CHECK(MwR88SyncPol(&mneg, 0) == ((3u << 21) | (3u << 5)), "pol hdmi0 negative");
    CHECK(MwR88SyncPol(&mneg, 1) == ((3u << 23) | (3u << 7)), "pol hdmi1 negative");

    /* VP2 at 1080p60: hact_st 192, vact_st 41, PRE_SCAN (52 + 960 - 1) << 16 | 44. */
    MwR88VpRegs(&m1080, 0x8001000Fu, &r);
    CHECK(r.HTotalHsEnd == ((2200u << 16) | 44), "htotal 0x%x", r.HTotalHsEnd);
    CHECK(r.HActStEnd == ((192u << 16) | 2112), "hact 0x%x", r.HActStEnd);
    CHECK(r.VTotalVsEnd == ((1125u << 16) | 5), "vtotal 0x%x", r.VTotalVsEnd);
    CHECK(r.VActStEnd == ((41u << 16) | 1121), "vact 0x%x", r.VActStEnd);
    CHECK(r.PreScan == ((1011u << 16) | 44), "prescan 0x%x", r.PreScan);
    CHECK(r.ClkCtrl == 2, "clk ctrl %u", r.ClkCtrl);
    CHECK(r.DspCtrl == 0x0001000Fu, "dsp ctrl from an HDMI firmware 0x%x", r.DspCtrl);
    CHECK(r.PostHAct == r.HActStEnd && r.PostVAct == r.VActStEnd && r.PostSclCtrl == 0, "post scaler pass-through");
    CHECK(r.LineFlag == ((1121u << 16) | 1121), "line flag");
    MwR88VpRegs(&m1080, 0x000100F0u, &r);
    CHECK(r.DspCtrl == 0x0001000Fu, "dsp ctrl from a DSI firmware (P888, field bits) 0x%x", r.DspCtrl);

    /* HPD in SOC_STATUS1. */
    CHECK(MwR88Hpd(1u << 16, 0, 0) && !MwR88Hpd(1u << 16, 1, 0), "LEVEL_INT hdmi0");
    CHECK(MwR88Hpd(1u << 24, 1, 0) && !MwR88Hpd(1u << 24, 0, 0), "LEVEL_INT hdmi1");
    CHECK(MwR88Hpd(1u << 19, 0, 1) && !MwR88Hpd(1u << 19, 0, 0), "PORT_LEVEL hdmi0");
    CHECK(MwR88Hpd(1u << 26, 1, 2), "IHPD hdmi1");
    CHECK(MwR88HpdRaw((0x1Fu << 16) | (0x09u << 24), 0xF000u, 1) == (0x1Fu | (0x09u << 8) | (1u << 16) | (0xFu << 20)),
          "raw 0x%x", MwR88HpdRaw((0x1Fu << 16) | (0x09u << 24), 0xF000u, 1));

    /* PHY resets: edk2-rk3588 HdptxPrePowerUp writes CON03 0x3800 for
     * HDPTX0, CON03 BIT(15) and CON04 0x3 for HDPTX1. */
    n = MwR88PhyResets(0, MW_R88_RST_INIT | MW_R88_RST_CMN | MW_R88_RST_LANE, rst);
    CHECK(n == 1 && rst[0].Off == 0xA0C && rst[0].Mask == 0x3800, "hdptx0 all");
    n = MwR88PhyResets(1, MW_R88_RST_INIT | MW_R88_RST_CMN | MW_R88_RST_LANE, rst);
    CHECK(n == 2 && rst[0].Off == 0xA0C && rst[0].Mask == 0x8000 && rst[1].Off == 0xA10 && rst[1].Mask == 0x3,
          "hdptx1 all");
    n = MwR88PhyResets(1, MW_R88_RST_CMN, rst);
    CHECK(n == 1 && rst[0].Off == 0xA10 && rst[0].Mask == 0x1, "hdptx1 cmn");
    n = MwR88PhyResets(0, MW_R88_RST_LANE, rst);
    CHECK(n == 1 && rst[0].Mask == (1u << 13), "hdptx0 lane");

    /* Gates (clk-rk3588.c). */
    n = MwR88Gates(0, g);
    CHECK(n == 5 && g[1].Con == 60 && g[1].Mask == (1u << 11) && g[2].Con == 61 && g[2].Mask == 1 &&
              g[3].Con == 73 && g[3].Mask == (1u << 12) && g[4].Con == 72 && g[4].Mask == (1u << 5),
          "gates hdmi0");
    n = MwR88Gates(1, g);
    CHECK(n == 5 && g[1].Con == 61 && g[1].Mask == ((1u << 2) | (1u << 7)) && g[2].Mask == 0 &&
              g[3].Mask == (1u << 13) && g[4].Mask == (1u << 6),
          "gates hdmi1");

    /* Addresses and fields (dtsi, rockchip_drm_vop2.h). */
    CHECK(R88H_PA_HDMI(1) == 0xFDEA0000u && R88H_PA_HDPTX(0) == 0xFED60000u && R88H_PA_HDPTX_GRF(1) == 0xFD5E4000u,
          "addresses");
    CHECK(R88H_VP(R88H_FW_VP) == 0xE00 && R88H_VP_INT_RAW(2) == 0xCC && R88H_LINE_FLAG(2) == 0x78, "VP2 registers");
    CHECK(MwCfgDone(2) == 0x00048004u, "cfg done VP2");
    CHECK(R88H_CRU_CLKSEL(112) == 0x4C0 && R88H_CRU_GATE(53) == 0x8D4 && R88H_PMU1CRU_SOFTRST(3) == 0xA0C, "CRU");

    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
