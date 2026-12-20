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

    /* ---- HdmiExtend: HDMI on VP0 next to the panel on VP2 ---- */
    {
        /* edk2-rk3588 Vop2Dxe GlobalInit with VpsConfigModeID 1 (what
         * LcdGraphicsOutputDxe asks for): VP0 none (8), VP1 Cluster0,
         * Cluster1, Esmart0, Esmart1 (mux 3), VP2 Cluster2, Cluster3,
         * Esmart2, Esmart3 (mux 7), VP3 7; window ports C1/E0/E1 1, C2/C3/
         * E2/E3 2, Cluster0 skipped (0). Layers by FFS of the plane mask. */
        const mwh_u32 fwPs = 0xA5A47738u, fwLs = 0x76543210u;
        unsigned win = 9, why;
        mwh_u32 ps = 0, ls = 0;
        MW_REGW w[MW_R88_WIN_WRITES];
        MW_DUAL_WIN dw;

        CHECK(MwR88EsmartLayerId(0) == 2 && MwR88EsmartLayerId(2) == 6 && MwR88EsmartLayerId(3) == 7,
              "layer_sel_id (rk3588_vop_win_data)");
        CHECK(((fwPs >> R88H_PORT_SEL_ESMART_SHIFT(2)) & 3) == 2, "firmware: Esmart2 on VP2 (R88Win)");
        why = MwR88DualMix(fwPs, fwLs, 2, &win, &ps, &ls);
        CHECK(why == MW_R88_DUAL_OK && win == 0, "Esmart0 for HDMI: why %u win %u", why, win);
        CHECK(ls == 0x76543012u, "layer 0 Esmart0, Cluster0 to layer 2: 0x%08x", ls);
        CHECK(ps == 0xA4A47730u, "PORT0_MUX 0, Esmart0 on VP0, VP1/VP2 muxes kept: 0x%08x", ps);
        CHECK((ps & 0xFF0u) == (fwPs & 0xFF0u) && (ls >> 16) == (fwLs >> 16) && ((ps >> 20) & 0xF) == ((fwPs >> 20) & 0xF) &&
                  (ps >> 28) == (fwPs >> 28),
              "VP2's layers 4..7, its windows and its mux untouched");
        /* Again after an adapter restart: recognised as already so. */
        win = 9;
        why = MwR88DualMix(0xA4A47730u, 0x76543012u, 2, &win, &ps, &ls);
        CHECK(why == MW_R88_DUAL_OK && win == 0 && ps == 0xA4A47730u && ls == 0x76543012u, "already so");
        /* The firmware's window is never taken; Esmart1 when Esmart0 is it. */
        why = MwR88DualMix(fwPs, fwLs, 0, &win, &ps, &ls);
        CHECK(why == MW_R88_DUAL_OK && win == 1 && ls == 0x76540213u, "Esmart1 when Esmart0 is the firmware's: 0x%08x", ls);
        /* Refusals. */
        CHECK(MwR88DualMix(0xA5A47731u, fwLs, 2, &win, &ps, &ls) == MW_R88_DUAL_VP0_USED, "VP0 with layers");
        CHECK(MwR88DualMix(0xA5A47788u, fwLs, 2, &win, &ps, &ls) == MW_R88_DUAL_VP1_EMPTY, "VP1 with none");
        CHECK(MwR88DualMix(0xA5A47708u, fwLs, 2, &win, &ps, &ls) == MW_R88_DUAL_VP1_EMPTY, "VP1 with one");
        CHECK(MwR88DualMix(0xA5A47738u, 0x76325410u, 2, &win, &ps, &ls) == MW_R88_DUAL_NO_WIN,
              "no Esmart in VP1's layers");

        /* DSP_IF_EN: HDMI0/1 on VP0, the panel's MIPI1 (mux 0 = VP2) kept. */
        CHECK(MwR88IfEnHdmiOn(1u << 7, 0, 0) == ((1u << 7) | (1u << 3)), "MIPI1 kept, HDMI0 on VP0: 0x%x",
              MwR88IfEnHdmiOn(1u << 7, 0, 0));
        CHECK(MwR88IfEnHdmiOn((1u << 7) | (1u << 3), 1, 0) == ((1u << 7) | (1u << 5)), "HDMI0 off VP0, HDMI1 on");
        CHECK(MwR88IfEnHdmiOn((1u << 6) | (2u << 18), 1, 0) == ((1u << 6) | (1u << 5)), "HDMI1's old mux replaced");
        CHECK(MwR88IfEnHdmiOn((1u << 3) | (2u << 16), 1, 0) == ((1u << 3) | (2u << 16) | (1u << 5)),
              "an HDMI on another port stays");
        CHECK(MwR88IfEnHdmiOff((1u << 7) | (1u << 5), 0) == (1u << 7), "park: HDMI1 off VP0, MIPI1 kept");
        CHECK(MwR88IfEnHdmiOff((1u << 7) | (1u << 3) | (2u << 16), 0) == ((1u << 7) | (1u << 3) | (2u << 16)),
              "park: HDMI on VP2 not ours");

        /* VP0 timing: as VP2's but bg_dly 54 (pre_scan_max_dly[3]). */
        MwR88VpRegsOn(&m1080, 0x0001000Fu, 0, &r);
        CHECK(r.PreScan == ((1013u << 16) | 44) && r.ClkCtrl == 2 && r.HTotalHsEnd == ((2200u << 16) | 44),
              "VP0 prescan 0x%x", r.PreScan);
        MwR88VpRegsOn(&m1080, 0x0001000Fu, 2, &r);
        CHECK(r.PreScan == ((1011u << 16) | 44), "VP2 via MwR88VpRegsOn is MwR88VpRegs");
        CHECK(R88H_BG_MIX_CTRL(0) == 0x6E0 && R88H_BG_DLY_VP(0) == 54 && R88H_BG_DLY_VP(2) == 52, "bg mix");

        /* Clocks (clk-rk3588.c): VP2's are what the board-tested path writes. */
        CHECK(R88H_DCLK_VOP_SHIFT(2) == R88H_DCLK_VOP2_SHIFT && R88H_DCLK_VOP_GATE(2) == R88H_DCLK_VOP2_GATE &&
                  R88H_DCLK_VOP_GATE_BIT(2) == R88H_DCLK_VOP2_GATE_BIT,
              "VP2 dclk unchanged");
        CHECK(R88H_DCLK_VOP_SHIFT(0) == 7 && R88H_DCLK_VOP_GATE(0) == 52 && R88H_DCLK_VOP_GATE_BIT(0) == (1u << 13),
              "VP0 dclk: CLKSEL_CON112 8:7, CLKGATE_CON52 bit 13");
        CHECK(R88H_DCLK_VOP_SHIFT(1) == 9 && R88H_DCLK_VOP_GATE(1) == 53 && R88H_DCLK_VOP_GATE_BIT(1) == 1u,
              "VP1 dclk");
        CHECK(R88H_CRU_CLKSEL(R88H_DCLK_VOP0_SRC_SEL) == 0x4BC && R88H_DCLK_VOP0_SRC_SAFE == 0x01FF0007u,
              "dclk_vop0_src GPLL / 8");

        /* HDMI's window: Esmart0, bus 0, read ids 0x0a/0x0b, other bits kept. */
        n = MwR88EsmartWrites(0, 2560, 1440, 2560 * 4, 0x12340000u, 0x80000000u | (0x1Fu << 4) | (1u << 20),
                              0x00010002u, w);
        CHECK(n == MW_R88_WIN_WRITES, "writes %u", n);
        CHECK(w[0].Off == 0x1800 && w[0].Val == 0, "ctrl0");
        CHECK(w[1].Off == 0x1804 && w[1].Val == ((1u << 20) | (0x0Au << 4) | (0x0Bu << 12)), "ctrl1 0x%x", w[1].Val);
        CHECK(w[2].Off == 0x1808 && w[2].Val == 0x00010000u, "axi bus 0, bit 16 kept: 0x%x", w[2].Val);
        CHECK(w[6].Off == 0x181C && w[6].Val == 2560, "vir");
        CHECK(w[7].Off == 0x1814 && w[7].Val == 0x12340000u, "mst");
        CHECK(w[8].Off == 0x1820 && w[8].Val == ((1439u << 16) | 2559), "act");
        CHECK(w[9].Val == w[8].Val && w[10].Off == 0x1828 && w[10].Val == 0, "dsp, st");
        n = MwR88EsmartWrites(3, 64, 64, 256, 0, 0, 0, w);
        CHECK(w[1].Val == ((0x0Cu << 4) | (0x0Du << 12)) && w[2].Val == 2u, "Esmart3 bus 1, 0x0c/0x0d");

        /* The window per target. */
        CHECK(MwR88DualWin(MW_DUAL_PANEL, MW_PANEL_VP0, 2, 0, &dw) && dw.Mst == 0x1C14 && dw.CfgDone == MwCfgDone(2),
              "panel: Esmart2 on VP2");
        CHECK(MwR88DualWin(MW_DUAL_PANEL, MW_PANEL_VP2, 2, 0, &dw) && dw.Vp == 2, "panel next to HDMI: still VP2");
        CHECK(!MwR88DualWin(MW_DUAL_PANEL, MW_PANEL_OFF, 2, 0, &dw), "panel off: none");
        CHECK(MwR88DualWin(MW_DUAL_HDMI, MW_PANEL_VP2, 2, 0, &dw) && dw.Mst == 0x1814 && dw.CfgDone == 0x00018001u,
              "HDMI: Esmart0 on VP0");
        CHECK(!MwR88DualWin(MW_DUAL_HDMI, MW_PANEL_VP2, 2, 4, &dw), "HDMI without a window: none");
    }

    /* ---- HdmiDuplicate: letterbox scaling (vop2_setup_scale) ---- */
    {
        MW_R88_SCL c;
        unsigned w = 0, h = 0;

        /* vop2_scale_factor, by hand: DIV_ROUND_UP((src - 1) << shift, dst - 1) - 1. */
        CHECK(MwR88SclFactor(800, 1440) == 0x8E24 && MwR88SclFactor(1280, 2304) == 0x8E2C, "up factors");
        CHECK(MwR88SclFactor(1280, 1080) == 0x12F7 && MwR88SclFactor(800, 674) == 0x12FE, "down factors");
        CHECK(MwR88SclFactor(1280, 1280) == 0 && MwR88SclFactor(5, 1) == 0xFFFF, "none, degenerate");
        /* The panel turned to landscape, 1280x800 (16:10), on 2560x1440 (16:9): full height. */
        MwR88CloneSize(800, 1280, 90, &w, &h);
        CHECK(w == 1280 && h == 800, "rotated desktop");
        CHECK(MwR88CloneScale(1280, 800, 2560, 1440, &c) && c.W == 2304 && c.H == 1440 && c.X == 128 && c.Y == 0,
              "1280x800 on 1440p: %ux%u at %u,%u", c.W, c.H, c.X, c.Y);
        CHECK(c.ActInfo == ((799u << 16) | 1279) && c.DspInfo == ((1439u << 16) | 2303) && c.DspSt == 128,
              "1280x800 on 1440p registers");
        CHECK(c.SclFactor == (0x8E24u << 16 | 0x8E2C) && c.SclCtrl == (1u | 2u << 2 | 1u << 4 | 1u << 6),
              "up both ways, bicubic across, bilinear down: 0x%x", c.SclCtrl);
        /* Portrait 800x1280 on 1920x1080: down both ways, bars at the sides. */
        CHECK(MwR88CloneScale(800, 1280, 1920, 1080, &c) && c.W == 674 && c.H == 1080 && c.X == 623 && c.Y == 0,
              "800x1280 on 1080p: %ux%u at %u,%u", c.W, c.H, c.X, c.Y);
        CHECK(c.SclFactor == (0x12F7u << 16 | 0x12FE) && c.SclCtrl == (2u | 1u << 2 | 2u << 4 | 1u << 6),
              "down both ways, bilinear: 0x%x", c.SclCtrl);
        /* Same shape: the whole screen. */
        CHECK(MwR88CloneScale(1280, 800, 1920, 1200, &c) && c.W == 1920 && c.H == 1200 && c.X == 0 && c.Y == 0,
              "16:10 on 16:10");
        /* Limits: 2x down or more, more than 8x up. */
        CHECK(!MwR88CloneScale(800, 1280, 800, 600, &c), "1280 to 600 lines is 2x down: refused");
        CHECK(!MwR88CloneScale(160, 100, 1920, 1200, &c), "12x up refused");
        CHECK(MwR88CloneScale(1280, 800, 3840, 2160, &c) && c.W == 3456 && c.H == 2160, "4K: 3456x2160");
        /* Every orientation of the panel on the usual monitors fits. */
        {
            static const unsigned mon[][2] = { { 1280, 720 }, { 1920, 1080 }, { 2560, 1440 }, { 3840, 2160 },
                                               { 1920, 1200 }, { 1024, 768 } };
            for (unsigned i = 0; i < sizeof(mon) / sizeof(mon[0]); i++)
                for (unsigned d = 0; d < 360; d += 90) {
                    MwR88CloneSize(800, 1280, d, &w, &h);
                    CHECK(MwR88CloneScale(w, h, mon[i][0], mon[i][1], &c) && c.X + c.W <= mon[i][0] &&
                              c.Y + c.H <= mon[i][1] && (c.W == mon[i][0] || c.H == mon[i][1]),
                          "panel at %u on %ux%u", d, mon[i][0], mon[i][1]);
                }
        }
    }

    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
