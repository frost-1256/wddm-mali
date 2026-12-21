// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/dual_calc.h (HdmiExtend, docs/DUAL-DISPLAY.md) against
 * what is known to work on the TaishanPi 3M:
 *
 *  - The panel on VP2 as the vendor 6.1 kernel ran it, from its register
 *    dump of 2026-11-17 (tspi3m-backup/dsi-linux-dump-2026-11-17,
 *    vop2-active-regs.txt): MIPI0_IF_CTRL 0x8010003b, VP2 timing words
 *    (0xe30 0x019f0008, 0xe34 0x00380358, 0xe38 0x00160516, 0xe48
 *    0x038c0008, 0xe4c 0x00380358, 0xe50 0x05250006, 0xe54 0x00160516),
 *    VP2_CLK_CTRL 0, BG_DLY 16 in 0x870's top byte, the window's size words
 *    0x04ff031f and VIR 0x320, OVL_LAYER_SEL(2) 0xfff2 for its Esmart2.
 *  - dclk_vp2 = CPLL / 15 = 66.67 MHz for the 71 MHz panel (clk_summary.txt).
 *  - For VP0, the four CRU writes of hdmi.c's DclkToCru, and CFG_DONE
 *    0x00018001 as scanout.c writes it.
 *  - The topology rules, the panel's port for each combination of outputs,
 *    and the steps between every pair of arrangements: never a port taken
 *    from the panel while its backlight is on, never the panel on two ports.
 */
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/dual_calc.h"
#include "../../include/maliwddm_abi.h"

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

/* The TaishanPi 3M's panel, as hpd.c's TspiPanel has it. */
static MW_TIMING panel(void)
{
    MW_TIMING t;
    memset(&t, 0, sizeof(t));
    t.Clock = 71000;
    t.HDisplay = 800;
    t.HSyncStart = 852;
    t.HSyncEnd = 860;
    t.HTotal = 908;
    t.VDisplay = 1280;
    t.VSyncStart = 1295;
    t.VSyncEnd = 1301;
    t.VTotal = 1317;
    return t;
}

static mwh_u32 find(const MW_REGW *W, unsigned N, mwh_u32 Off, int *Found)
{
    for (unsigned i = 0; i < N; i++)
        if (W[i].Off == Off) {
            *Found = 1;
            return W[i].Val;
        }
    *Found = 0;
    return 0;
}

static void test_vp2_against_vendor(void)
{
    MW_TIMING t = panel();
    MW_VP_REGS r;
    MW_REGW w[MW_ESMART_WRITES], o[MW_OVL_WRITES];
    unsigned n;
    int f;

    MwVpRegsPort(&t, 1, 2, &r);
    CHECK(r.IfCtrl == 0x8010003bu, "MIPI0 on VP2 0x%08x", r.IfCtrl);
    CHECK(r.PreScan == 0x019f0008u, "VP2 PRE_SCAN 0x%08x", r.PreScan);
    CHECK(r.PostHAct == 0x00380358u, "VP2 POST_DSP_HACT 0x%08x", r.PostHAct);
    CHECK(r.PostVAct == 0x00160516u, "VP2 POST_DSP_VACT 0x%08x", r.PostVAct);
    CHECK(r.HTotalHsEnd == 0x038c0008u, "VP2 HTOTAL 0x%08x", r.HTotalHsEnd);
    CHECK(r.HActStEnd == 0x00380358u, "VP2 HACT 0x%08x", r.HActStEnd);
    CHECK(r.VTotalVsEnd == 0x05250006u, "VP2 VTOTAL 0x%08x", r.VTotalVsEnd);
    CHECK(r.VActStEnd == 0x00160516u, "VP2 VACT 0x%08x", r.VActStEnd);
    CHECK(r.ClkCtrl == 0, "VP2_CLK_CTRL %u", r.ClkCtrl);
    CHECK(r.DspCtrl == MW_VP_OUT_MODE_P888, "VP2 out mode P888, no pre-dither: 0x%08x", r.DspCtrl);
    CHECK(r.PostSclFactor == 0x10001000u, "VP2 post scaler identity 0x%08x", r.PostSclFactor);

    n = MwEsmartWrites(1, 2, 800, 1280, 3200, 0x12340000u, w);
    CHECK(n == MW_ESMART_WRITES, "Esmart1 writes %u", n);
    CHECK(find(w, n, 0x1AF4, &f) == 2 && f, "Esmart1 PORT_SEL 2");
    CHECK(find(w, n, 0x1AF8, &f) == 0 && f, "Esmart1 DLY_NUM 0 (reset value 0x17)");
    CHECK(find(w, n, 0x1A20, &f) == 0x04ff031fu && f, "Esmart1 ACT_INFO as the vendor's window");
    CHECK(find(w, n, 0x1A24, &f) == 0x04ff031fu && f, "Esmart1 DSP_INFO as the vendor's window");
    CHECK(find(w, n, 0x1A1C, &f) == 0x320u && f, "Esmart1 VIR 800 words");
    CHECK(find(w, n, 0x1A14, &f) == 0x12340000u && f, "Esmart1 address");
    CHECK(find(w, n, 0x1A04, &f) == (0x12u << 4 | 0x13u << 12) && f, "Esmart1 AXI read IDs 0x12/0x13 (firmware table)");
    CHECK(find(w, n, 0x1A08, &f) == 0x00010000u && f, "Esmart1 AXI bus 0, bit 16 as in the dump");
    CHECK(find(w, n, 0x1AD8, &f) == 0xFFFFFFFFu && f, "Esmart1 alpha map opaque");
    CHECK(find(w, n, 0x1A34, &f) == 0x10001000u && f, "Esmart1 scaler identity");
    CHECK(MwEsmartEnable(1, 1).Off == 0x1A10 && MwEsmartEnable(1, 1).Val == 1, "Esmart1 enable");
    CHECK(MwEsmartEnable(1, 0).Val == 0, "Esmart1 disable");
    /* Esmart2 as the vendor kernel ran it: bus 1 (AXI_CTRL 0x00010002 in the dump). */
    n = MwEsmartWrites(2, 2, 800, 1280, 3200, 0, w);
    CHECK(find(w, n, 0x1C08, &f) == 0x00010002u && f, "Esmart2 AXI_CTRL as the dump");
    CHECK(find(w, n, 0x1CF4, &f) == 2 && f, "Esmart2 PORT_SEL as the dump");

    CHECK(MwEsmartLayerId(2, 2) == 2, "Esmart2 on VP2 is layer id 2 (dump 0xfff2)");
    CHECK(MwEsmartLayerId(1, 2) == 1, "Esmart1 on VP2 is layer id 1");
    CHECK(MwEsmartLayerId(0, 0) == 2, "Esmart0 on VP0 is layer id 2");
    CHECK(MwEsmartLayerId(1, 0) == 0xF, "Esmart1 cannot go on VP0");
    n = MwOvlWrites(2, MwEsmartLayerId(2, 2), o);
    CHECK(n == MW_OVL_WRITES, "overlay writes %u", n);
    CHECK(find(o, n, 0x804, &f) == 0xfff2u && f, "OVL_LAYER_SEL(2) as the dump");
    CHECK((find(o, n, 0x870, &f) >> 24) == 0x10 && f, "BG_DLY 16 on VP2 as the dump");
    CHECK(find(o, n, 0x800, &f) == 0 && f, "OVL_CTRL(2) RGB");
    CHECK(find(o, n, 0x820, &f) == 0x00FF01A1u && find(o, n, 0x84C, &f) == 0x74u, "VP2 mixers, the firmware's values");
    n = MwOvlWrites(0, 2, o);
    CHECK(find(o, n, 0x604, &f) == 0xfff2u && (find(o, n, 0x670, &f) >> 24) == 20, "VP0 overlay: Esmart0, BG_DLY 20");
    n = MwOvlWrites(2, 0xF, o);
    CHECK(find(o, n, 0x804, &f) == 0xffffu, "a parked VP2 has every layer off");
}

static void test_clock(void)
{
    MW_REGW w[MW_DCLK_WRITES];
    unsigned n, div;

    div = MwDclkDiv(1000000, 71000);
    CHECK(div == 15, "CPLL / 15 for 71 MHz, got %u", div);
    CHECK(1000000 / div == 66666, "66.67 MHz as Linux's dclk_vp2");
    CHECK(MwDclkDiv(1000000, 1000000) == 1 && MwDclkDiv(1000000, 1000) == 256, "divider clamped to 1..256");
    CHECK(MwDclkDiv(0, 71000) == 0 && MwDclkDiv(1000000, 0) == 0, "no clock, no divider");
    CHECK(MwDclkDiv(1188000, 71000) == 17, "GPLL: rounded up, never above the mode");

    /* VP0: exactly hdmi.c's DclkToCru(H, 15). */
    n = MwDclkWrites(0, MW_DCLK_CPLL, 15, w);
    CHECK(n == 4, "VP0 four writes, got %u", n);
    CHECK(w[0].Off == 0x8F4 && w[0].Val == 0x20002000u, "gate DCLK_VP0 0x%x 0x%08x", w[0].Off, w[0].Val);
    CHECK(w[1].Off == 0x54C && w[1].Val == 0x08000000u, "DCLK_VP0 on its source 0x%08x", w[1].Val);
    CHECK(w[2].Off == 0x544 && w[2].Val == (0x7FFu << 16 | 1u << 8 | 14), "dclk_vp0_src CPLL/15 0x%08x", w[2].Val);
    CHECK(w[3].Off == 0x8F4 && w[3].Val == ((1u << 10 | 1u << 13) << 16), "ungate 0x%08x", w[3].Val);

    /* VP2: CLKSEL_CON147 [10:0] and bit 13, GATE_CON61 bit 12, GATE_CON62 bit 1. */
    n = MwDclkWrites(2, MW_DCLK_CPLL, 15, w);
    CHECK(n == 5, "VP2 five writes, got %u", n);
    CHECK(w[0].Off == 0x8F8 && w[0].Val == 0x00020002u, "gate DCLK_VP2 0x%x 0x%08x", w[0].Off, w[0].Val);
    CHECK(w[1].Off == 0x54C && w[1].Val == 0x20000000u, "DCLK_VP2 on dclk_vp2_src 0x%08x", w[1].Val);
    CHECK(w[2].Off == 0x54C && w[2].Val == (0x7FFu << 16 | 1u << 8 | 14), "dclk_vp2_src CPLL/15 0x%08x", w[2].Val);
    CHECK((w[2].Val >> 16 & (1u << 11 | 1u << 12 | 1u << 13)) == 0, "the source write leaves the three DCLK muxes alone");
    CHECK(w[3].Off == 0x8F4 && w[3].Val == (1u << 12) << 16, "ungate dclk_vp2_src");
    CHECK(w[4].Off == 0x8F8 && w[4].Val == (1u << 1) << 16, "ungate DCLK_VP2");
    CHECK(MwDclkWrites(3, MW_DCLK_CPLL, 15, w) == 0 && MwDclkWrites(2, MW_DCLK_CPLL, 0, w) == 0, "refused");
}

static void test_topology(void)
{
    MW_DUAL_PATH p[3] = { { 0 } };
    mwh_u8 t[2];

    CHECK(MwDualCheck(p, 0, 2) == MW_DUAL_OK, "no path: everything off");
    p[0] = (MW_DUAL_PATH){ 0, 0, 1 };
    CHECK(MwDualCheck(p, 1, 2) == MW_DUAL_OK, "panel alone on source 0");
    p[0] = (MW_DUAL_PATH){ 0, 1, 1 };
    CHECK(MwDualCheck(p, 1, 2) == MW_DUAL_OK, "HDMI alone on source 0");
    p[0] = (MW_DUAL_PATH){ 1, 1, 1 };
    CHECK(MwDualCheck(p, 1, 2) == MW_DUAL_OK, "HDMI alone on source 1");
    p[0] = (MW_DUAL_PATH){ 0, 0, 1 };
    p[1] = (MW_DUAL_PATH){ 1, 1, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_OK, "extend");
    MwDualMap(p, 2, t);
    CHECK(t[0] == 0 && t[1] == 1, "extend map %u %u", t[0], t[1]);
    p[0] = (MW_DUAL_PATH){ 0, 1, 0 };
    p[1] = (MW_DUAL_PATH){ 1, 0, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_OK, "extend the other way round, source 0 rotated");
    MwDualMap(p, 2, t);
    CHECK(t[0] == 1 && t[1] == 0, "swapped map");
    p[1] = (MW_DUAL_PATH){ 1, 0, 0 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_ROTATED, "source 1 rotated");
    p[0] = (MW_DUAL_PATH){ 0, 0, 1 };
    p[1] = (MW_DUAL_PATH){ 0, 1, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_CLONE, "clone refused");
    p[1] = (MW_DUAL_PATH){ 1, 0, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_TGT_TWICE, "two sources on the panel");
    p[1] = (MW_DUAL_PATH){ 2, 1, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_BAD_ID, "source 2");
    p[1] = (MW_DUAL_PATH){ 1, 2, 1 };
    CHECK(MwDualCheck(p, 2, 2) == MW_DUAL_BAD_ID, "target 2");
    p[2] = (MW_DUAL_PATH){ 1, 1, 1 };
    CHECK(MwDualCheck(p, 3, 2) == MW_DUAL_TOO_MANY, "three paths");
    MwDualMap(p, 0, t);
    CHECK(t[0] == MW_DUAL_NONE && t[1] == MW_DUAL_NONE, "empty map");

    CHECK(MwDualPanelVpFor(1, 0, MW_PANEL_VP2) == MW_PANEL_VP0, "panel alone: VP0, as the single display");
    CHECK(MwDualPanelVpFor(1, 1, MW_PANEL_VP0) == MW_PANEL_VP2, "both: panel on VP2");
    CHECK(MwDualPanelVpFor(0, 1, MW_PANEL_VP2) == MW_PANEL_OFF, "HDMI alone: panel off");
    for (unsigned c = 0; c < 3; c++) {
        unsigned cur = c == 0 ? MW_PANEL_VP0 : c == 1 ? MW_PANEL_VP2 : MW_PANEL_OFF;
        CHECK(MwDualPanelVpFor(0, 0, cur) == cur, "nothing on: stays");
    }
}

/* Every step list between every pair of arrangements, run on a model of
 * the hardware: where the panel is, whether VP0 is HDMI's, the backlight. */
static void test_steps(void)
{
    static const unsigned vps[3] = { MW_PANEL_VP0, MW_PANEL_VP2, MW_PANEL_OFF };
    mwh_u8 s[8];
    unsigned n;

    for (unsigned a = 0; a < 3; a++)
        for (unsigned b = 0; b < 3; b++)
            for (int hdmi = 0; hdmi <= 1; hdmi++) {
                unsigned cur = vps[a], next = vps[b];
                /* The model. The panel's port; VP0 is the panel's when it is
                 * on VP0, else HDMI's or nobody's; the backlight is on when
                 * the panel has a port. */
                unsigned panel = cur;
                int bl = cur != MW_PANEL_OFF, vp0hdmi = cur != MW_PANEL_VP0, ok = 1, sawHdmi = 0;
                int hdmiNeeded = hdmi && next != MW_PANEL_VP0;

                if (next == MW_PANEL_OFF && !hdmi)
                    continue;   /* the panel off means HDMI alone (MwDualPanelVpFor) */

                n = MwDualSteps(cur, next, hdmiNeeded, s);
                CHECK(n <= 8, "%u steps", n);
                for (unsigned i = 0; i < n; i++) {
                    switch (s[i]) {
                    case MW_DSTEP_PARK:
                        ok &= panel == MW_PANEL_VP2;
                        /* Going dark for good: the backlight first. */
                        if (next == MW_PANEL_OFF)
                            ok &= !bl;
                        panel = MW_PANEL_OFF;
                        break;
                    case MW_DSTEP_PANEL_VP0:
                        ok &= panel == MW_PANEL_OFF;    /* never on two ports */
                        panel = MW_PANEL_VP0;
                        vp0hdmi = 0;
                        break;
                    case MW_DSTEP_PANEL_VP2:
                        ok &= panel != MW_PANEL_VP2;
                        if (panel == MW_PANEL_VP0)
                            vp0hdmi = 0;        /* VP0 in standby, nobody's */
                        panel = MW_PANEL_VP2;
                        break;
                    case MW_DSTEP_HDMI:
                        /* The mode set takes VP0, and MIPI0 off it if the
                         * panel was there (hdmi.c VpProgram): only dark. */
                        if (panel == MW_PANEL_VP0) {
                            ok &= !bl;
                            panel = MW_PANEL_OFF;
                        }
                        vp0hdmi = 1;
                        sawHdmi = 1;
                        break;
                    case MW_DSTEP_BL_ON:
                        ok &= panel != MW_PANEL_OFF;
                        bl = 1;
                        break;
                    case MW_DSTEP_BL_OFF:
                        bl = 0;
                        break;
                    default:
                        ok = 0;
                    }
                }
                CHECK(ok, "steps from %u to %u valid", cur, next);
                CHECK(panel == next, "from %u to %u the panel ends on %u", cur, next, panel);
                CHECK(bl == (next != MW_PANEL_OFF), "from %u to %u backlight %d", cur, next, bl);
                CHECK(!hdmiNeeded || (sawHdmi && vp0hdmi), "from %u to %u HDMI set", cur, next);
                CHECK(n > 0 || (cur == next && !hdmiNeeded), "from %u to %u: steps when anything changes", cur, next);
            }

    /* The common ones, spelled out. */
    n = MwDualSteps(MW_PANEL_VP0, MW_PANEL_VP2, 1, s);
    CHECK(n == 2 && s[0] == MW_DSTEP_PANEL_VP2 && s[1] == MW_DSTEP_HDMI, "plug HDMI, extend: panel to VP2 then HDMI");
    CHECK(MwDualStepsPacked(s, n) == 0x43u, "packed 0x%x", MwDualStepsPacked(s, n));
    n = MwDualSteps(MW_PANEL_VP2, MW_PANEL_VP0, 0, s);
    CHECK(n == 2 && s[0] == MW_DSTEP_PARK && s[1] == MW_DSTEP_PANEL_VP0, "unplug: park VP2, panel back on VP0");
    n = MwDualSteps(MW_PANEL_VP2, MW_PANEL_OFF, 1, s);
    CHECK(n == 3 && s[0] == MW_DSTEP_BL_OFF && s[1] == MW_DSTEP_PARK && s[2] == MW_DSTEP_HDMI, "second screen only");
    n = MwDualSteps(MW_PANEL_OFF, MW_PANEL_VP2, 1, s);
    CHECK(n == 3 && s[0] == MW_DSTEP_PANEL_VP2 && s[1] == MW_DSTEP_BL_ON && s[2] == MW_DSTEP_HDMI, "HDMI only to extend");
    n = MwDualSteps(MW_PANEL_VP0, MW_PANEL_VP0, 0, s);
    CHECK(n == 0, "panel alone stays: nothing written");
}

static void test_windows(void)
{
    MW_DUAL_WIN w;

    CHECK(MwDualWin(MW_DUAL_HDMI, MW_PANEL_VP2, &w) && w.Esmart == 0 && w.Vp == 0 && w.Mst == 0x1814 &&
              w.CfgDone == 0x00018001u, "HDMI: Esmart0 on VP0 as scanout.c");
    CHECK(MwDualWin(MW_DUAL_PANEL, MW_PANEL_VP0, &w) && w.Mst == 0x1814 && w.Vir == 0x181C && w.CfgDone == 0x00018001u,
          "panel alone: Esmart0 on VP0, the single display's");
    CHECK(MwDualWin(MW_DUAL_PANEL, MW_PANEL_VP2, &w) && w.Esmart == 1 && w.Vp == 2 && w.Mst == 0x1A14 &&
              w.Vir == 0x1A1C && w.CfgDone == 0x00048004u, "panel with HDMI: Esmart1 on VP2, CFG_DONE 0x%08x", w.CfgDone);
    CHECK(!MwDualWin(MW_DUAL_PANEL, MW_PANEL_OFF, &w), "panel off: no window");
    CHECK(!MwDualWin(5, MW_PANEL_VP0, &w), "no such target");
    CHECK(MwCfgDone(1) == 0x00028002u, "VP1 CFG_DONE");
    /* Each window may go on its port (mainline possible_vp_mask). */
    CHECK(MwEsmartLayerId(0, 0) != 0xF && MwEsmartLayerId(1, 2) != 0xF, "windows allowed on their ports");
}

static void test_swap_src(void)
{
    CHECK(MwDualSwapSrc(0, 0) == 0 && MwDualSwapSrc(0, 1) == 1 && MwDualSwapSrc(0, 2) == 2, "no swap");
    CHECK(MwDualSwapSrc(1, 1) == 0 && MwDualSwapSrc(1, 0) == 1, "panel on source 1: swapped with 0");
    CHECK(MwDualSwapSrc(1, 2) == 2, "a third source untouched");
    CHECK(MwDualSwapSrc(2, 2) == 0 && MwDualSwapSrc(2, 0) == 2 && MwDualSwapSrc(2, 1) == 1, "panel on source 2");
    for (unsigned k = 0; k < 3; k++)
        for (unsigned s = 0; s < 3; s++)
            CHECK(MwDualSwapSrc(k, MwDualSwapSrc(k, s)) == s, "its own inverse k %u s %u", k, s);
}

/* The topologies Windows tries with the panel (target 0) and a second
 * display (target 1) on the RK3588: each source assignment, the panel
 * rotated or not. IsSupportedVidPn's check (MwDualRotAccepted, MwDualCheck
 * on VidPN sources) must accept every extend and single-display one; the
 * commit's check (MwDualCheck on the driver's sources after MwDualSwapSrc)
 * too, with the panel on the driver's 0 and the other on 1. Clone (one
 * source, both targets) is refused: the panel has one mode and there is no
 * scaling to show it on the other display. */
static void test_rk3588_topologies(void)
{
    static const unsigned rots[2] = { 1, 0 };   /* identity, rotated */
    unsigned tried = 0;

    for (unsigned ps = 0; ps < 2; ps++)
        for (unsigned r = 0; r < 2; r++) {
            /* Extend: panel on ps, the other display on the other source. */
            MW_DUAL_PATH v[2] = { { (mwh_u8)ps, MW_DUAL_PANEL, 0 }, { (mwh_u8)(ps ^ 1), MW_DUAL_HDMI, 1 } };
            MW_DUAL_PATH in[2];
            unsigned k = ps;    /* PanelSource */
            v[0].RotIdentity = (mwh_u8)MwDualRotAccepted(MW_DUAL_PANEL, (int)rots[r], 1);
            CHECK(MwDualCheck(v, 2, 2) == MW_DUAL_OK, "extend, panel on %u, rot %u: IsSupported", ps, r);
            for (unsigned i = 0; i < 2; i++) {
                in[i] = v[i];
                in[i].Src = (mwh_u8)MwDualSwapSrc(k, v[i].Src);
            }
            in[0].RotIdentity = (mwh_u8)rots[r];  /* the commit checks the real rotation */
            CHECK(MwDualCheck(in, 2, 2) == MW_DUAL_OK && in[0].Src == 0 && in[1].Src == 1,
                  "extend, panel on %u, rot %u: commit binds the panel to the driver's 0", ps, r);
            /* The other order of paths. */
            {
                MW_DUAL_PATH w[2] = { v[1], v[0] };
                CHECK(MwDualCheck(w, 2, 2) == MW_DUAL_OK, "extend, paths swapped, panel on %u", ps);
            }
            /* The panel alone on ps ("PC screen only"). */
            CHECK(MwDualCheck(v, 1, 2) == MW_DUAL_OK && MwDualSwapSrc(k, ps) == 0, "panel alone on %u, rot %u", ps, r);
            /* The other display alone on either source ("Second screen only"): no panel, no swap. */
            {
                MW_DUAL_PATH o = { (mwh_u8)ps, MW_DUAL_HDMI, 1 };
                CHECK(MwDualCheck(&o, 1, 2) == MW_DUAL_OK && MwDualSwapSrc(0, ps) == ps, "second screen alone on %u", ps);
            }
            /* Clone: both targets on ps. */
            {
                MW_DUAL_PATH c[2] = { { (mwh_u8)ps, MW_DUAL_PANEL, 1 }, { (mwh_u8)ps, MW_DUAL_HDMI, 1 } };
                CHECK(MwDualCheck(c, 2, 2) == MW_DUAL_CLONE, "clone on %u refused", ps);
            }
            tried++;
        }
    /* The second display rotated stays refused on the driver's 1. */
    {
        MW_DUAL_PATH v[2] = { { 0, MW_DUAL_PANEL, 1 }, { 1, MW_DUAL_HDMI, 0 } };
        v[1].RotIdentity = (mwh_u8)MwDualRotAccepted(MW_DUAL_HDMI, 0, 1);
        CHECK(MwDualCheck(v, 2, 2) == MW_DUAL_ROTATED, "second display rotated on source 1 refused");
    }
    CHECK(tried == 4, "tried %u", tried);
}

static int has_step(const mwh_u8 *S, unsigned N, unsigned Step)
{
    for (unsigned i = 0; i < N; i++)
        if (S[i] == Step)
            return 1;
    return 0;
}

/* Win+P on the RK3588 with the panel, any source Windows picks, with two
 * targets or three (UsbcDp's DP child next to HdmiExtend): "PC screen only"
 * is the panel alone, accepted rotated or not and committed to the panel
 * (the driver's source 0, target 0, VP0, backlight on, HDMI not touched);
 * "Second screen only" is HDMI alone, committed to HDMI with the panel off
 * and nothing of the panel's steps. From each arrangement the board can be
 * in (panel on VP0, both on, HDMI alone). */
static void test_panel_alone_any_source(void)
{
    static const unsigned cur[3] = { MW_PANEL_VP0, MW_PANEL_VP2, MW_PANEL_OFF };

    for (unsigned targets = 2; targets <= 3; targets++) {
        unsigned nsrc = targets;
        for (unsigned ps = 0; ps < nsrc; ps++)
            for (unsigned rot = 0; rot < 2; rot++) {
                int ident = rot == 0;
                MW_DUAL_PATH v = { (mwh_u8)ps, MW_DUAL_PANEL, (mwh_u8)MwDualRotAccepted(MW_DUAL_PANEL, ident, 1) };
                MW_DUAL_PATH in;
                mwh_u8 map[MW_DUAL_SOURCES_MAX], steps[MW_DSTEP_MAX];
                unsigned k = ps, n;

                CHECK(MwDualCheckN(&v, 1, targets, nsrc) == MW_DUAL_OK,
                      "panel alone, %u targets, source %u, rot %u: IsSupported", targets, ps, rot);
                in = v;
                in.Src = (mwh_u8)MwDualSwapSrc(k, v.Src);
                in.RotIdentity = (mwh_u8)ident;
                CHECK(in.Src == 0 && MwDualCheckN(&in, 1, targets, nsrc) == MW_DUAL_OK,
                      "panel alone, %u targets, source %u, rot %u: committed on the driver's 0", targets, ps, rot);
                MwDualMapN(&in, 1, map, nsrc);
                CHECK(map[0] == MW_DUAL_PANEL, "panel alone on %u: the driver's 0 shows the panel", ps);
                for (unsigned s = 1; s < nsrc; s++)
                    CHECK(map[s] == MW_DUAL_NONE, "panel alone on %u: source %u off", ps, s);
                for (unsigned c = 0; c < 3; c++) {
                    CHECK(MwDualPanelVpFor(1, 0, cur[c]) == MW_PANEL_VP0, "panel alone from %u: VP0", cur[c]);
                    n = MwDualSteps(cur[c], MW_PANEL_VP0, 0, steps);
                    CHECK(!has_step(steps, n, MW_DSTEP_HDMI) && !has_step(steps, n, MW_DSTEP_BL_OFF),
                          "panel alone from %u: no HDMI step, backlight not turned off", cur[c]);
                    CHECK(cur[c] != MW_PANEL_OFF || (has_step(steps, n, MW_DSTEP_PANEL_VP0) &&
                                                     has_step(steps, n, MW_DSTEP_BL_ON)),
                          "panel alone after HDMI alone: panel back on VP0, backlight on");
                }
            }
        for (unsigned hs = 0; hs < nsrc; hs++) {
            /* No panel path: PanelSource is 0, no swap. */
            MW_DUAL_PATH o = { (mwh_u8)hs, MW_DUAL_HDMI, 1 };
            mwh_u8 map[MW_DUAL_SOURCES_MAX], steps[MW_DSTEP_MAX];
            unsigned n;

            CHECK(MwDualCheckN(&o, 1, targets, nsrc) == MW_DUAL_OK, "HDMI alone on %u: IsSupported", hs);
            o.Src = (mwh_u8)MwDualSwapSrc(0, o.Src);
            MwDualMapN(&o, 1, map, nsrc);
            CHECK(map[hs] == MW_DUAL_HDMI, "HDMI alone on %u: committed to HDMI", hs);
            for (unsigned s = 0; s < nsrc; s++)
                CHECK(s == hs || map[s] == MW_DUAL_NONE, "HDMI alone on %u: nothing on the panel", hs);
            for (unsigned c = 0; c < 3; c++) {
                CHECK(MwDualPanelVpFor(0, 1, cur[c]) == MW_PANEL_OFF, "HDMI alone from %u: panel off", cur[c]);
                n = MwDualSteps(cur[c], MW_PANEL_OFF, 1, steps);
                CHECK(!has_step(steps, n, MW_DSTEP_PANEL_VP0) && !has_step(steps, n, MW_DSTEP_PANEL_VP2) &&
                          !has_step(steps, n, MW_DSTEP_BL_ON) && has_step(steps, n, MW_DSTEP_HDMI),
                      "HDMI alone from %u: HDMI set, the panel not lit", cur[c]);
            }
        }
    }
}

static void test_sup_word(void)
{
    MW_DUAL_SUPPATH p[2] = { { 1, MW_DUAL_PANEL, 1, 1, 0 }, { 0, MW_DUAL_HDMI, 0, 1, 1 } };

    /* The panel alone on source 1, rotated, source mode pinned. */
    CHECK(MwDualSupWord(1, 1, MW_DUAL_OK, 0, 3, p) == (0xB1u << 16 | 3u << 9 | 1u << 2 | 1u),
          "panel alone: 0x%08x", MwDualSupWord(1, 1, MW_DUAL_OK, 0, 3, p));
    /* Extend refused for path 1's size (reason 3). */
    CHECK(MwDualSupWord(2, 0, MW_DUAL_OK, 3, 1, p) == (0xE4u << 24 | 0xB1u << 16 | 1u << 9 | 3u << 6 | 2u),
          "extend refused: 0x%08x", MwDualSupWord(2, 0, MW_DUAL_OK, 3, 1, p));
    CHECK((MwDualSupWord(5, 0, MW_DUAL_TOO_MANY, 0, 3, p) & 0x3Fu) == (3u | MW_DUAL_TOO_MANY << 3), "many paths");
    CHECK(MwDualSupWord(0, 1, MW_DUAL_OK, 0, 3, p) == (3u << 9 | 1u << 2), "no path: everything off");
}

static void test_clone(void)
{
    MW_DUAL_PATH c[2] = { { 0, MW_DUAL_PANEL, 0 }, { 0, MW_DUAL_HDMI, 1 } };

    CHECK(MwDualCheck(c, 2, 3) == MW_DUAL_CLONE && MwDualCloneOk(c, 2), "panel rotated + HDMI on source 0");
    c[0].Src = c[1].Src = 1;
    CHECK(MwDualCloneOk(c, 2), "on source 1 too");
    c[1].Tgt = 2;
    CHECK(MwDualCloneOk(c, 2), "panel + DP");
    c[1].RotIdentity = 0;
    CHECK(!MwDualCloneOk(c, 2), "the second display rotated: refused");
    c[1].RotIdentity = 1;
    c[1].Src = 0;
    CHECK(!MwDualCloneOk(c, 2), "two sources: not a clone");
    c[1].Src = 1;
    c[0].Tgt = MW_DUAL_HDMI;
    CHECK(!MwDualCloneOk(c, 2), "HDMI + DP without the panel: refused");
    CHECK(!MwDualCloneOk(c, 1), "one path");
}

/* MwDualSupportUpdate: outside a clone, what the driver did before (both
 * restated when unpinned, nothing on any transformation pivot); on a
 * clone's paths the rotation support is restated with the rotation pinned
 * too, so a Duplicate's orientation can be pinned. */
static void test_support_update(void)
{
    const unsigned S = MW_DUAL_UPD_SCALING, R = MW_DUAL_UPD_ROTATION, U = MW_VPPR_UNPINNED;

    for (unsigned c = 0; c < 2; c++) {
        CHECK(MwDualSupportUpdate(1, U, 0, 0, (int)c) == (S | R), "clone %u: both unpinned", c);
        CHECK(MwDualSupportUpdate(0, U, 0, 0, (int)c) == R, "clone %u: rotation unpinned", c);
        CHECK(MwDualSupportUpdate(1, 1, 0, 0, (int)c) == (c ? S | R : S), "clone %u: rotation pinned", c);
        CHECK(MwDualSupportUpdate(1, U, 0, 1, (int)c) == 0, "clone %u: rotation pivot", c);
        CHECK(MwDualSupportUpdate(1, 2, 0, 1, (int)c) == 0, "clone %u: rotation pivot, pinned", c);
    }
    CHECK(MwDualSupportUpdate(0, 1, 0, 0, 0) == 0, "both pinned, no clone: nothing (as before)");
    CHECK(MwDualSupportUpdate(1, U, 1, 0, 0) == 0, "scaling pivot, no clone: nothing (as before)");
    CHECK(MwDualSupportUpdate(0, 1, 0, 0, 1) == R, "both pinned, clone: rotation (the fix)");
    for (unsigned r = 1; r <= 4; r++)
        CHECK(MwDualSupportUpdate(0, r, 1, 0, 1) == R, "clone, scaling pivot, rotation %u pinned", r);
    CHECK(MwDualSupportUpdate(1, U, 1, 0, 1) == R, "clone, scaling pivot: rotation, not scaling");
    for (unsigned r = 5; r <= 16; r++)
        CHECK(MwDualSupportUpdate(0, r, 0, 0, 1) == 0, "clone, pinned with an offset (%u): left alone", r);
    CHECK(MwDualSupportUpdate(0, 0, 0, 0, 1) == 0, "uninitialized: left alone");
    CHECK(MwDualSupportUpdate(0, 255, 0, 0, 1) == 0, "not specified: left alone");
}

static void test_source_of(void)
{
    MW_DUAL_SRCSIZE s[2] = { { 1, 800, 1280 }, { 1, 2560, 1440 } };

    CHECK(MwDualSourceOf(800, 1280, s) == 0, "panel primary is source 0's");
    CHECK(MwDualSourceOf(2560, 1440, s) == 1, "HDMI primary is source 1's");
    CHECK(MwDualSourceOf(1920, 1080, s) == 0, "unknown size: source 0");
    s[1].Active = 0;
    CHECK(MwDualSourceOf(2560, 1440, s) == 0, "source 1 off: source 0");
    s[0] = (MW_DUAL_SRCSIZE){ 1, 2560, 1440 };
    s[1] = (MW_DUAL_SRCSIZE){ 1, 800, 1280 };
    CHECK(MwDualSourceOf(800, 1280, s) == 1 && MwDualSourceOf(2560, 1440, s) == 0, "swapped sources");
    s[1] = (MW_DUAL_SRCSIZE){ 1, 2560, 1440 };
    CHECK(MwDualSourceOf(2560, 1440, s) == 0, "same size on both: source 0");
}

static void test_vsync_target(void)
{
    CHECK(MwDualVsyncTarget(1, 1, 2) == 1, "active source: its target");
    CHECK(MwDualVsyncTarget(0, 1, 2) == MW_DUAL_NONE, "inactive: none");
    CHECK(MwDualVsyncTarget(1, MW_DUAL_NONE, 2) == MW_DUAL_NONE, "active read before the unbind, target after: none");
    CHECK(MwDualVsyncTarget(1, 2, 2) == MW_DUAL_NONE, "a target the adapter does not have: none");
    CHECK(MwDualVsyncTarget(1, 2, 3) == 2, "three targets: DP's");
}

static void test_clone_vsync(void)
{
    CHECK(MwCloneVsyncTarget(1, MW_DUAL_HDMI, MW_DUAL_PANEL, 0, MW_DUAL_NONE, 2) == MW_DUAL_HDMI,
          "clone of the panel and HDMI: HDMI's vsync too");
    CHECK(MwCloneVsyncTarget(1, 2, MW_DUAL_PANEL, 0, MW_DUAL_NONE, 3) == 2, "clone with DP: DP's");
    CHECK(MwCloneVsyncTarget(0, MW_DUAL_HDMI, MW_DUAL_PANEL, 0, MW_DUAL_NONE, 2) == MW_DUAL_NONE, "no clone: none");
    CHECK(MwCloneVsyncTarget(1, MW_DUAL_PANEL, MW_DUAL_PANEL, 0, MW_DUAL_NONE, 2) == MW_DUAL_NONE,
          "the panel's own target: not twice");
    CHECK(MwCloneVsyncTarget(1, 2, MW_DUAL_PANEL, 0, MW_DUAL_NONE, 2) == MW_DUAL_NONE,
          "a target the adapter does not have: none");
    CHECK(MwCloneVsyncTarget(1, MW_DUAL_NONE, MW_DUAL_PANEL, 0, MW_DUAL_NONE, 3) == MW_DUAL_NONE,
          "MW_DUAL_NONE: none");
    CHECK(MwCloneVsyncTarget(1, MW_DUAL_HDMI, MW_DUAL_PANEL, 1, MW_DUAL_HDMI, 2) == MW_DUAL_NONE,
          "source 1 reports on it already: not twice");
}

static void test_bind_order(void)
{
    mwh_u8 t[3], o[3];

    t[0] = 1; t[1] = MW_DUAL_NONE; t[2] = 0;
    MwDualBindOrder(t, 3, o);
    CHECK(o[0] == 1 && o[1] == 0 && o[2] == 2, "pathless source 1 first, then 0 and 2");
    t[0] = MW_DUAL_NONE; t[1] = MW_DUAL_NONE; t[2] = 2;
    MwDualBindOrder(t, 3, o);
    CHECK(o[0] == 0 && o[1] == 1 && o[2] == 2, "two pathless, by number");
    t[0] = 0; t[1] = 1;
    MwDualBindOrder(t, 2, o);
    CHECK(o[0] == 0 && o[1] == 1, "all bound: source order as before");
    t[0] = MW_DUAL_NONE; t[1] = MW_DUAL_NONE;
    MwDualBindOrder(t, 2, o);
    CHECK(o[0] == 0 && o[1] == 1, "none bound: source order as before");
}

static void test_source_of_id(void)
{
    MW_DUAL_SRCSIZE s[3] = { { 1, 800, 1280 }, { 1, 1920, 1080 }, { 1, 1920, 1080 } };

    CHECK(MwDualSourceOfId(0, 1920, 1080, s, 3) == 0, "not known, two of the size: by size, source 0");
    CHECK(MwDualSourceOfId(2, 1920, 1080, s, 3) == 1 && MwDualSourceOfId(3, 1920, 1080, s, 3) == 2,
          "known: HDMI and DP of the same size told apart");
    CHECK(MwDualSourceOfId(1, 1920, 1080, s, 3) == 0, "known source 0");
    CHECK(MwDualSourceOfId(3, 1920, 1080, s, 2) == 0, "a source the adapter does not have: 0");
    CHECK(MwDualSourceOfId(9, 1920, 1080, s, 3) == 0, "out of range: 0");
    s[2].Active = 0;
    CHECK(MwDualSourceOfId(3, 1920, 1080, s, 3) == 0, "known source without a path: 0, as by size");
    CHECK(MwDualSourceOfId(0, 1920, 1080, s, 3) == 1, "not known, one active of the size: by size");
    {
        MW_DUAL_SRCSIZE t[2] = { { 1, 800, 1280 }, { 1, 2560, 1440 } };
        CHECK(MwDualSourceOfId(0, 2560, 1440, t, 2) == MwDualSourceOf(2560, 1440, t) &&
                  MwDualSourceOfId(0, 800, 1280, t, 2) == MwDualSourceOf(800, 1280, t),
              "two sources, not known: MwDualSourceOf's answers");
    }
}

/* Board 2026-12-21, Duplicate (HdmiDuplicate 1): the panel (60 Hz) and HDMI
 * 2560x1440 (CVT-RB 241.5 MHz, 2720 x 1481: 59.95 Hz) on one source.
 * dxgkrnl created the source's shared primary, described it, turned the
 * source off and destroyed it, six times a second, and never flipped: the
 * driver described it at the panel's rate. memory.c MwDescribeAllocation's
 * choice, modelled: what a primary of the clone's source is described at
 * must be what dxgkrnl created it with, whichever target that rate is. */
static void describe(int Clone, unsigned long long OwnN, unsigned long long OwnD, unsigned long long SrcN,
                     unsigned long long SrcD, unsigned long long ComN, unsigned long long ComD,
                     unsigned long long *N, unsigned long long *D)
{
    unsigned k = MwDescRefPick(Clone, OwnN != 0 && OwnD != 0, SrcN != 0 && SrcD != 0);

    *N = k == MW_DESC_REF_OWN ? OwnN : k == MW_DESC_REF_SRC ? SrcN : ComN;
    *D = k == MW_DESC_REF_OWN ? OwnD : k == MW_DESC_REF_SRC ? SrcD : ComD;
}

static void test_desc_ref(void)
{
    const unsigned long long hn = 241500000ull, hd = 2720ull * 1481, pn = 60, pd = 1;
    unsigned long long n, d;

    CHECK(!MwRefSame(hn, hd, pn, pd), "the board's two rates differ (59.95 against 60)");
    CHECK(MwRefSame(120, 2, 60, 1) && !MwRefSame(60, 0, 60, 0), "MwRefSame");
    /* The board's sequence: commit (committed rate the panel's), then
     * dxgkrnl's shared primary at HDMI's rate, then its description. */
    describe(1, hn, hd, hn, hd, pn, pd, &n, &d);
    CHECK(MwRefSame(n, d, hn, hd), "clone: the shared primary described at the rate dxgkrnl created it with");
    describe(1, pn, pd, pn, pd, pn, pd, &n, &d);
    CHECK(MwRefSame(n, d, pn, pd), "clone at the panel's rate: the panel's, as before");
    /* DWM's own primaries (the UMD's, no creation rate): the source's. */
    describe(1, 0, 0, hn, hd, pn, pd, &n, &d);
    CHECK(MwRefSame(n, d, hn, hd), "clone, a UMD primary: the rate dxgkrnl gave the source's shared primary");
    describe(1, 0, 0, 0, 0, pn, pd, &n, &d);
    CHECK(MwRefSame(n, d, pn, pd), "clone, nothing known: the committed target's");
    /* Not a clone: the committed target's, as board-tested (Extend, one
     * display), whatever dxgkrnl passed. */
    describe(0, hn, hd, hn, hd, pn, pd, &n, &d);
    CHECK(MwRefSame(n, d, pn, pd), "no clone: the committed target's rate");
    CHECK(MwDescRefPick(1, 1, 1) == MW_DESC_REF_OWN && MwDescRefPick(1, 0, 1) == MW_DESC_REF_SRC &&
              MwDescRefPick(1, 0, 0) == MW_DESC_REF_COMMITTED && MwDescRefPick(0, 1, 1) == MW_DESC_REF_COMMITTED,
          "MwDescRefPick's order");
}

/* PanelEdid: the panel's EDID parses back to its own timing (as
 * hdmi_calc.h reads an EDID), sums to 0, and a timing with no sync
 * positions (the firmware's) still gives a valid one. */
static void test_panel_edid(void)
{
    MW_TIMING p = { 0 }, back;
    mwh_u8 e[MW_PANEL_EDID_SIZE];
    mwh_u32 w, h, sum = 0;

    /* The TaishanPi 4M kit panel as VP2 ran it (portrait 800 x 1280). */
    p.Clock = 70000;
    p.HDisplay = 800, p.HSyncStart = 840, p.HSyncEnd = 860, p.HTotal = 880;
    p.VDisplay = 1280, p.VSyncStart = 1290, p.VSyncEnd = 1294, p.VTotal = 1310;
    MwPanelSizeMm(0, 101, p.HDisplay, p.VDisplay, &w, &h);
    CHECK(w >= 135 && w <= 137 && h >= 217 && h <= 218, "10.1in at 800 x 1280: about 136 x 217 mm");
    MwPanelSizeMm(150u << 16 | 240u, 101, 800, 1280, &w, &h);
    CHECK(w == 150 && h == 240, "PanelSizeMm wins over the diagonal");
    MwPanelSizeMm(0, 101, 800, 1280, &w, &h);
    CHECK(MwPanelEdid(e, &p, w, h), "the panel's timing makes an EDID");
    for (unsigned i = 0; i < sizeof(e); i++)
        sum += e[i];
    CHECK((sum & 0xFF) == 0, "the EDID's checksum");
    CHECK(e[0] == 0 && e[1] == 0xFF && e[7] == 0 && e[18] == 1 && e[19] == 4 && (e[20] & 0x80), "EDID 1.4, digital");
    CHECK(e[126] == 0, "no extension block");
    CHECK(MwEdidDtd(e + 54, &back), "its detailed timing parses");
    CHECK(back.HDisplay == 800 && back.VDisplay == 1280 && back.HTotal == 880 && back.VTotal == 1310 &&
              back.HSyncStart == 840 && back.HSyncEnd == 860 && back.VSyncStart == 1290 && back.VSyncEnd == 1294 &&
              back.Clock == 70000, "and is the panel's timing");
    CHECK(e[72 + 3] == 0xFC, "a name descriptor");
    CHECK(e[21] == 14 && e[22] == 22, "the size in cm");

    /* The firmware's timing: no sync positions, an odd clock. */
    p.HSyncStart = p.HSyncEnd = p.VSyncStart = p.VSyncEnd = 0;
    p.Clock = 69996;
    CHECK(MwPanelEdid(e, &p, w, h) && MwEdidDtd(e + 54, &back), "the firmware's timing: sync made up, still valid");
    CHECK(back.HTotal == 880 && back.VTotal == 1310 && back.Clock == 70000, "totals kept, clock to 10 kHz");
    sum = 0;
    for (unsigned i = 0; i < sizeof(e); i++)
        sum += e[i];
    CHECK((sum & 0xFF) == 0, "its checksum");

    p.HTotal = 800;
    CHECK(!MwPanelEdid(e, &p, w, h), "no horizontal blanking: no EDID");
    p.HTotal = 880, p.Clock = 0;
    CHECK(!MwPanelEdid(e, &p, w, h), "no clock: no EDID");
}

/* Board 2026-12-21: the panel (800x1280, 60 Hz), DP and HDMI at
 * 2560x1440 each in Extend. A primary DWM created without its source (an
 * older UMD) must still be one of sources 1 and 2, not the panel's 0. */
static void test_source_of_id_ref(void)
{
    MW_DUAL_SRCSIZE s[3] = { { 1, 800, 1280 }, { 1, 2560, 1440 }, { 1, 2560, 1440 } };
    mwh_u32 num[3] = { 60, 241500000u, 241500000u }, den[3] = { 1, 2720u * 1481u, 2720u * 1481u };
    int amb = 0;

    CHECK(MwDualSourceOfIdRef(0, 2560, 1440, s, 3, num, den, &amb) == 1 && amb == 1,
          "two of the size at one rate: the first, ambiguous noted");
    CHECK(MwDualSourceOfIdRef(3, 2560, 1440, s, 3, num, den, &amb) == 2 && amb == 0, "known: that source");
    CHECK(MwDualSourceOfIdRef(0, 800, 1280, s, 3, num, den, &amb) == 0 && amb == 0, "the panel's size: 0");
    num[2] = 148500000u, den[2] = 2200u * 1125u;
    CHECK(MwDualSourceOfIdRef(0, 2560, 1440, s, 3, num, den, &amb) == 0 && amb == 1,
          "two of the size at two rates: not known, 0 as before");
    den[1] = den[2] = 0;
    CHECK(MwDualSourceOfIdRef(0, 2560, 1440, s, 3, num, den, NULL) == 0, "rates not known: 0 as before");
    s[2].Active = 0;
    CHECK(MwDualSourceOfIdRef(0, 2560, 1440, s, 3, num, den, &amb) == 1 && amb == 0, "one of the size: that one");
    CHECK(MW_ALLOC_SRC_FLAGS(2) == 3u << 8 && MW_ALLOC_SRC_FLAGS(15) == 0, "the UMD's source bits");
}

/* The RK3588 with the panel, HDMI and DP (UsbcDp next to HdmiExtend:
 * three targets, three sources), Win+P "Extend" as the board traced it on
 * 2026-12-21 (Dual_ComRing, oldest first: e9e00606 panel + DP, e9e00607
 * all three, e6e00606 panel + HDMI on source 2, 00e00605 the panel alone;
 * Dual_SupRing a8e00606 / a4e00606, the two clones of the panel). The
 * words must decode to those topologies, and each step of the sequence
 * must be one the driver accepts and carries out with the steps it has. */
static void test_three_extend(void)
{
    const MW_DUAL_SUPPATH panel = { 0, MW_DUAL_PANEL, 0, 1, 1 }, dp = { 1, 2, 0, 1, 1 }, hdmi = { 2, MW_DUAL_HDMI, 0, 1, 1 };
    MW_DUAL_SUPPATH t[4];
    MW_DUAL_PATH p[4];
    mwh_u8 map[3], order[3], steps[8];
    unsigned n, vp;

    /* The words, as traced. */
    t[0] = panel, t[1] = dp, t[2] = hdmi;
    CHECK(MwDualSupWord(2, 1, MW_DUAL_OK, 0, 3, t) == 0xe9e00606u, "panel + DP: 0x%08x", MwDualSupWord(2, 1, MW_DUAL_OK, 0, 3, t));
    CHECK(MwDualSupWord(3, 1, MW_DUAL_OK, 0, 3, t) == 0xe9e00607u, "all three: 0x%08x", MwDualSupWord(3, 1, MW_DUAL_OK, 0, 3, t));
    CHECK(MwDualSupWordX(3, t) == (3u << 16 | 0xe6u), "all three, the third path: 0x%08x", MwDualSupWordX(3, t));
    CHECK(MwDualSupWordX(2, t) == 0 && MwDualSupWordX(1, t) == 0, "two paths or fewer: no extra word");
    t[3] = (MW_DUAL_SUPPATH){ 0, 3, 1, 0, 0 };
    CHECK(MwDualSupWordX(4, t) == (4u << 16 | 0x9Cu << 8 | 0xe6u), "four paths: 0x%08x", MwDualSupWordX(4, t));
    CHECK((MwDualSupWordX(300, t) >> 16) == 255, "a path count that does not fit");
    t[1] = hdmi;
    CHECK(MwDualSupWord(2, 1, MW_DUAL_OK, 0, 3, t) == 0xe6e00606u, "panel + HDMI on 2");
    CHECK(MwDualSupWord(1, 1, MW_DUAL_OK, 0, 3, t) == 0x00e00605u, "the panel alone");
    t[1] = (MW_DUAL_SUPPATH){ 0, 2, 0, 1, 0 };
    CHECK(MwDualSupWord(2, 1, MW_DUAL_OK, 0, 3, t) == 0xa8e00606u, "the clone panel + DP");
    t[1] = (MW_DUAL_SUPPATH){ 0, MW_DUAL_HDMI, 0, 1, 0 };
    CHECK(MwDualSupWord(2, 1, MW_DUAL_OK, 0, 3, t) == 0xa4e00606u, "the clone panel + HDMI");

    /* Panel + DP (VP0 in dual_calc.h's terms: the panel without HDMI). */
    p[0] = (MW_DUAL_PATH){ 0, MW_DUAL_PANEL, 1 };
    p[1] = (MW_DUAL_PATH){ 1, 2, 1 };
    p[2] = (MW_DUAL_PATH){ 2, MW_DUAL_HDMI, 1 };
    CHECK(MwDualCheckN(p, 2, 3, 3) == MW_DUAL_OK, "panel + DP");
    vp = MwDualPanelVpFor(1, 0, MW_PANEL_VP0);
    CHECK(vp == MW_PANEL_VP0, "panel + DP: the panel stays");

    /* All three: accepted, each source on its own target, HDMI's steps. */
    CHECK(MwDualCheckN(p, 3, 3, 3) == MW_DUAL_OK, "all three accepted");
    CHECK(MwDualCheckN(p, 3, 3, 2) == MW_DUAL_TOO_MANY, "all three with two sources: too many");
    MwDualMapN(p, 3, map, 3);
    CHECK(map[0] == MW_DUAL_PANEL && map[1] == 2 && map[2] == MW_DUAL_HDMI, "all three: the map");
    MwDualBindOrder(map, 3, order);
    CHECK(order[0] == 0 && order[1] == 1 && order[2] == 2, "all three: bound in source order");
    vp = MwDualPanelVpFor(1, 1, MW_PANEL_VP0);
    n = MwDualSteps(MW_PANEL_VP0, vp, 1, steps);
    CHECK(vp == MW_PANEL_VP2 && n == 2 && steps[0] == MW_DSTEP_PANEL_VP2 && steps[1] == MW_DSTEP_HDMI,
          "all three from panel + DP: the panel's port, then HDMI (%u steps)", n);

    /* Panel + HDMI on source 2, DP dropped: source 1 let go of first. */
    CHECK(MwDualCheckN((MW_DUAL_PATH[]){ p[0], p[2] }, 2, 3, 3) == MW_DUAL_OK, "panel + HDMI on 2");
    MwDualMapN((MW_DUAL_PATH[]){ p[0], p[2] }, 2, map, 3);
    MwDualBindOrder(map, 3, order);
    CHECK(map[1] == MW_DUAL_NONE && order[0] == 1 && order[1] == 0 && order[2] == 2, "panel + HDMI on 2: source 1 first");
    n = MwDualSteps(MW_PANEL_VP2, MwDualPanelVpFor(1, 1, MW_PANEL_VP2), 1, steps);
    CHECK(n == 1 && steps[0] == MW_DSTEP_HDMI, "panel + HDMI after all three: HDMI's mode set only");

    /* The panel alone: back to its own port, HDMI let go of. */
    vp = MwDualPanelVpFor(1, 0, MW_PANEL_VP2);
    n = MwDualSteps(MW_PANEL_VP2, vp, 0, steps);
    CHECK(vp == MW_PANEL_VP0 && n == 2 && steps[0] == MW_DSTEP_PARK && steps[1] == MW_DSTEP_PANEL_VP0,
          "the panel alone after: park, panel back");

    /* Clones with three paths are not HdmiDuplicate's: refused. */
    {
        MW_DUAL_PATH c[3] = { { 0, MW_DUAL_PANEL, 1 }, { 0, MW_DUAL_HDMI, 1 }, { 0, 2, 1 } };
        CHECK(MwDualCheckN(c, 3, 3, 3) == MW_DUAL_CLONE && !MwDualCloneOk(c, 3), "all three on one source refused");
        c[2].Src = 1;
        CHECK(MwDualCheckN(c, 3, 3, 3) == MW_DUAL_CLONE && !MwDualCloneOk(c, 3), "a clone and an extend refused");
    }
    /* The two clones Windows asks about are HdmiDuplicate's. */
    {
        MW_DUAL_PATH c[2] = { { 0, MW_DUAL_PANEL, 1 }, { 0, 2, 1 } };
        CHECK(MwDualCheckN(c, 2, 3, 3) == MW_DUAL_CLONE && MwDualCloneOk(c, 2), "the clone panel + DP");
        c[1].Tgt = MW_DUAL_HDMI;
        CHECK(MwDualCheckN(c, 2, 3, 3) == MW_DUAL_CLONE && MwDualCloneOk(c, 2), "the clone panel + HDMI");
    }

    /* How a commit ended. */
    CHECK(MwDualComEnd(MW_DCOM_OK, 0) == 0, "bound");
    CHECK(MwDualComEnd(MW_DCOM_REFUSED, 0xC01E0300u) == 0x101E0300u, "refused: 0x%08x",
          MwDualComEnd(MW_DCOM_REFUSED, 0xC01E0300u));
    CHECK(MwDualComEnd(MW_DCOM_STEPS, 0xC0000001u) == 0x30000001u, "a mode set failed");
}

int main(void)
{
    test_vp2_against_vendor();
    test_clock();
    test_topology();
    test_steps();
    test_windows();
    test_swap_src();
    test_rk3588_topologies();
    test_clone();
    test_support_update();
    test_panel_alone_any_source();
    test_sup_word();
    test_source_of();
    test_vsync_target();
    test_clone_vsync();
    test_bind_order();
    test_source_of_id();
    test_desc_ref();
    test_panel_edid();
    test_three_extend();
    test_source_of_id_ref();
    printf("%d checks, %d failures\n", checks, fails);
    return fails != 0;
}
