// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/dp_calc.h (UsbcDp, docs/USBC-DP.md) against mainline
 * Linux's numbers, worked out by hand from the sources dp_calc.h names:
 *
 *  - AUX_CMD for a 16-byte DPCD read at 0 (dw_dp_aux_transfer), an I2C
 *    address-only stop, an EDID offset write with MOT.
 *  - VPLL settings for the common DP modes, each exact, VCO in range, the
 *    divider even (the vendor's rule), and the CRU writes for one of them.
 *  - TU and init threshold for 1080p60 and 1440p60 on two lanes
 *    (dw_dp_video_enable's dual-pixel branch), the HBLANK interval.
 *  - The drive tables rk3576 uses, picked by rate (RBR/HBR share one).
 *  - The lanes the firmware sets for each plug orientation (UsbHcd.c
 *    Rk3576UsbDpDpEnable): normal pads 2 and 3, flipped 0 and 1.
 *  - Training: CR/EQ status, the request clamp of
 *    dw_dp_link_get_adjustments, the lane-set byte.
 *  - DP0_IF_CTRL for 1080p60 on VP1 (rk3576_set_intf_mux), staged without EN.
 *  - The mode filter: VP1's limits, the controller's porch limits, what
 *    two lanes carry.
 *
 * The RK3588 (rk3588_dp_calc.h):
 *  - GPLL and CPLL from their registers (1188 and 1500 MHz as the firmware
 *    sets them), clk_aux16m_0's divider for 16 MHz (gpll / 75, the clk
 *    core's rate at or below).
 *  - The pixel clock from GPLL or CPLL / 1..32: 1080p60, 2160p60, 720p60
 *    exact, 1440p60 RB at GPLL / 5 (1.6 % low, offered), 1920x1200 RB
 *    (2.6 % off at best) left out; the CRU writes for 1080p60.
 *  - DSP_IF_EN, DSP_IF_POL and VP1's CLK_CTRL (rk3588_set_intf_mux,
 *    rk3588_calc_cru_cfg's DP branch).
 *  - The overlay on an HDMI boot and on top of HdmiExtend's (the firmware's
 *    OVL_PORT_SEL 0xA5A47738, OVL_LAYER_SEL 0x76543210).
 *  - The lanes for pins C and D in both orientations, as UsbDpTypecMap.h
 *    maps them (UdpTypecMap, UdpGrfLaneSel, UdpPmaLaneMuxEn).
 *  - Quad pixel TU and threshold for 1080p60 on four lanes of HBR2.
 *  - Three VidPN sources: the topology check and the source of a primary.
 */
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/dp_calc.h"
#include "../../drivers/maliwddm/rk3588_dp_calc.h"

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

static MW_TIMING mode(mwh_u32 clk, unsigned hd, unsigned hss, unsigned hse, unsigned ht,
                      unsigned vd, unsigned vss, unsigned vse, unsigned vt, int ph, int pv)
{
    MW_TIMING t;
    memset(&t, 0, sizeof(t));
    t.Clock = clk;
    t.HDisplay = (mwh_u16)hd; t.HSyncStart = (mwh_u16)hss; t.HSyncEnd = (mwh_u16)hse; t.HTotal = (mwh_u16)ht;
    t.VDisplay = (mwh_u16)vd; t.VSyncStart = (mwh_u16)vss; t.VSyncEnd = (mwh_u16)vse; t.VTotal = (mwh_u16)vt;
    t.PHSync = (mwh_u8)ph; t.PVSync = (mwh_u8)pv;
    return t;
}

static void test_aux(void)
{
    CHECK(MwAuxCmd(MW_AUX_NATIVE_READ, 0x000, 16) == 0x9000000Fu, "native read 16 at 0: 0x%08x",
          MwAuxCmd(MW_AUX_NATIVE_READ, 0, 16));
    CHECK(MwAuxCmd(MW_AUX_NATIVE_WRITE, 0x100, 2) == 0x80010001u, "native write 2 at 0x100");
    CHECK(MwAuxCmd(MW_AUX_I2C_READ, 0x50, 0) == 0x10005010u, "I2C address-only read: 0x%08x",
          MwAuxCmd(MW_AUX_I2C_READ, 0x50, 0));
    CHECK(MwAuxCmd(MW_AUX_I2C_WRITE | MW_AUX_I2C_MOT, 0x50, 1) == 0x40005000u, "EDID offset write with MOT");
    CHECK(MW_AUX_BYTES(17u << 19) == 17 && MW_AUX_REPLY(0x20) == 2 && MW_AUX_TIMEOUT(1u << 17), "status fields");
}

static void test_vpll(void)
{
    static const mwh_u32 clk[] = { 148500, 241500, 154000, 268500, 108000, 74250, 138500, 297000 };
    for (unsigned i = 0; i < sizeof(clk) / sizeof(clk[0]); i++) {
        MW_VPLL v;
        unsigned long long vco;
        int ok = MwVpllFor(clk[i], &v);
        CHECK(ok, "VPLL for %u kHz", clk[i]);
        if (!ok)
            continue;
        vco = 24000ull * v.M / v.P;
        CHECK(24000ull * v.M % v.P == 0, "%u: integer VCO", clk[i]);
        CHECK(vco >= 2250000 && vco <= 4500000, "%u: VCO %llu in range", clk[i], vco);
        CHECK((vco >> v.S) == v.Khz, "%u: Fout", clk[i]);
        CHECK(v.Khz == clk[i] * v.Div, "%u: exact, div %u", clk[i], v.Div);
        CHECK(v.Div % 2 == 0 && v.Div <= 16, "%u: even divider", clk[i]);
        CHECK(v.M >= 64 && v.M <= 1023 && v.P >= 1 && v.P <= 63 && v.S <= 6, "%u: field ranges", clk[i]);
    }
    {
        MW_VPLL v;
        MW_REGW w[MW_VPLL_WRITES];
        unsigned n;
        MwVpllFor(148500, &v);
        CHECK(v.Khz == 594000 && v.Div == 4 && v.M == 99 && v.P == 1 && v.S == 2,
              "1080p60: VPLL 594 MHz / 4 (the vendor's rate), m %u p %u s %u", v.M, v.P, v.S);
        n = MwVpllWrites(&v, w);
        CHECK(n == 6, "six writes");
        CHECK(w[0].Off == 0x280 && w[0].Val == 0x00300000u, "VPLL to slow mode first");
        CHECK(w[2].Off == 0x160 && w[2].Val == (0x03FF0000u | 99), "m");
        CHECK(w[3].Off == 0x164 && w[3].Val == (0x01FF0000u | 2u << 6 | 1), "p and s");
        CHECK(w[5].Off == 0x164 && w[5].Val == 0x20000000u, "power up");
        CHECK(MwVpllNormal().Val == 0x00300010u, "normal mode");
    }
    {
        MW_REGW w[MW_DCLK_WRITES];
        unsigned n = MwDclkWrites(1, MW_DCLK_VPLL, 4, w);
        CHECK(n == 5, "VP1's dclk: five writes (gates in two registers)");
        CHECK(w[2].Off == 0x548 && w[2].Val == (0x07FF0000u | 2u << 8 | 3), "CLKSEL_CON146: VPLL / 4");
    }
}

static void test_video(void)
{
    MW_TIMING t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    MW_DP_VIDEO v;

    t.Vic = 16;
    /* HBR, 2 lanes: ts = 445500 * 64 / 540 = 52800 -> 52.8 bytes per TU. */
    MwDpVideo(&t, 270000, 2, &v);
    CHECK(v.AvgTu == 52 && v.AvgTuFrac == 8, "1080p60 HBR x2: TU %u.%u", v.AvgTu, v.AvgTuFrac);
    /* t1 = 333 * 2, t2 = 67500 * 1000 / 148500 = 454, t3 = 53: 666 * 454 * 53 / 1e6 = 16 -> 40 */
    CHECK(v.InitThr == 40, "1080p60 HBR x2: init threshold %u", v.InitThr);
    CHECK(v.Vsample == 0x00210000u, "dual pixel, RGB 8 bit: 0x%08x", v.Vsample);
    CHECK(v.Pol == 3, "both syncs positive");
    CHECK(v.Cfg1 == (1920u << 16 | 280u << 2), "CONFIG1 0x%08x", v.Cfg1);
    CHECK(v.Cfg2 == (45u << 16 | 1080), "CONFIG2");
    CHECK(v.Cfg3 == (44u << 16 | 88), "CONFIG3: hsync 44, hfp 88");
    CHECK(v.Cfg4 == (5u << 16 | 4), "CONFIG4: vsync 5, vfp 4");
    CHECK(v.Msa1 == (41u << 16 | 192), "MSA1: vstart 41, hstart 192");
    CHECK(v.Msa2 == 0x20000000u, "MISC0 RGB 8 bpc");
    CHECK(v.Hblank == (0x10000u | (280u * 67500 / 148500)), "HBLANK interval 0x%08x", v.Hblank);

    /* 2560x1440@60 CVT-RB, HBR2 x2: 241500*3 = 724500; *64 / 1080 = 42933 */
    t = mode(241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, 1, 0);
    MwDpVideo(&t, 540000, 2, &v);
    CHECK(v.AvgTu == 42 && v.AvgTuFrac == 9, "1440p60 HBR2 x2: TU %u.%u", v.AvgTu, v.AvgTuFrac);
    CHECK(v.Pol == 2, "hsync positive, vsync negative");
}

static void test_drive(void)
{
    mwh_u8 d[4];
    MwUdphyDrive(0, 0, 0, d);
    CHECK(d[0] == 0x20 && d[1] == 0x10 && d[2] == 0x42 && d[3] == 0xe5, "RBR vs0 pe0");
    MwUdphyDrive(1, 2, 0, d);
    CHECK(d[0] == 0x27 && d[3] == 0x67, "HBR vs2 pe0: the typec entry");
    MwUdphyDrive(2, 0, 3, d);
    CHECK(d[0] == 0x2a && d[1] == 0x19, "HBR2 vs0 pe3");
    MwUdphyDrive(3, 3, 3, d);
    CHECK(d[0] == 0x28 && d[1] == 0x10, "HBR3 vs3: pre-emphasis clamped to 0");
    CHECK(MwUdphyTxClkInv(1) && !MwUdphyTxClkInv(2), "TXCLK_INV at RBR/HBR only");
    CHECK(MwUdphyBw(162000) == 0 && MwUdphyBw(540000) == 2, "PHY bw codes");
}

static void test_lanes(void)
{
    mwh_u8 p[2];
    /* normal: mux 0xC0 | enables 0x0C, GRF lane 0 on pad 2, lane 1 on pad 3 */
    CHECK(MwDpLanePads(0xCC, 0x0C40, p) == 2 && p[0] == 2 && p[1] == 3, "normal: pads %u %u", p[0], p[1]);
    /* flipped: mux 0x30 | 0x03, lane 0 on pad 0, lane 1 on pad 1, AUX inverted */
    CHECK(MwDpLanePads(0x33, 0x0F04, p) == 2 && p[0] == 0 && p[1] == 1, "flipped: pads %u %u", p[0], p[1]);
    CHECK(MwDpLanePads(0xC0, 0x0040, p) == 0, "USB only (no enables): no DP lanes");
}

static void test_train(void)
{
    mwh_u8 s[6] = { 0x11, 0, 0, 0, 0, 0 };
    MW_DP_TRAIN t;
    memset(&t, 0, sizeof(t));
    CHECK(MwDpCrOk(s, 2) && !MwDpEqOk(s, 2), "CR on both lanes, no EQ");
    s[0] = 0x77; s[2] = 1;
    CHECK(MwDpEqOk(s, 2), "EQ, symbol lock, interlane align");
    s[2] = 0;
    CHECK(!MwDpEqOk(s, 2), "no interlane align: not done");
    /* lane 0 asks vs 3 pe 2 (impossible: clamp vs to 1), lane 1 vs 1 pe 1 */
    s[4] = (mwh_u8)(0x3 | 2 << 2 | (1 | 1 << 2) << 4);
    CHECK(MwDpAdjust(s, 2, &t) == 1, "changed");
    CHECK(t.Vs[0] == 1 && t.Pe[0] == 2 && t.Vs[1] == 1 && t.Pe[1] == 1, "clamped %u/%u %u/%u",
          t.Vs[0], t.Pe[0], t.Vs[1], t.Pe[1]);
    CHECK(MwDpAdjust(s, 2, &t) == 0, "same request: not changed");
    CHECK(MwDpLaneSet(&t, 0) == (1 | 2 << 3), "lane set byte 0x%02x", MwDpLaneSet(&t, 0));
    s[4] = 0x03 | (3u << 2);
    MwDpAdjust(s, 1, &t);
    CHECK(t.Pe[0] == 3 && t.PeMax[0] && t.Vs[0] == 0, "pe 3: max reached, vs 0");
    CHECK(MwDpPatternDpcd(1) == 0x21 && MwDpPatternDpcd(3) == 0x23 && MwDpPatternDpcd(4) == 0x07 &&
          MwDpPatternDpcd(0) == 0, "TRAINING_PATTERN_SET values");
}

static void test_caps_and_modes(void)
{
    mwh_u8 d[16] = { 0x12, 0x14, 0xC4, 0x81, 0, 0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    MW_DP_CAPS c;
    MW_TIMING t;

    MwDpCaps(d, &c);
    CHECK(c.MaxRate == 540000 && c.MaxLanes == 4 && c.Enhanced && c.Tps3 && c.Tps4 && c.Ssc && c.Coding8b10b,
          "DPCD 1.2 HBR2 x4 caps");
    CHECK(MwDpStartRate(&c) == 540000 && MwDpEqPattern(&c) == 4, "start HBR2, TPS4");
    d[1] = 0x1E;
    MwDpCaps(d, &c);
    CHECK(MwDpStartRate(&c) == 540000, "HBR3 sink: still HBR2 here");
    CHECK(MwDpLowerRate(540000) == 270000 && MwDpLowerRate(162000) == 0, "downgrade");
    CHECK(MwDpCrDelayUs(&c) == 100 && MwDpEqDelayUs(&c) == 400, "no AUX read interval: 100/400 us");

    t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    CHECK(MwDpTimingOk(&t, 270000, 2560 * 1600), "1080p60 on HBR x2");
    CHECK(!MwDpTimingOk(&t, 162000, 2560 * 1600), "1080p60 does not fit RBR x2");
    t = mode(268500, 2560, 2608, 2640, 2720, 1600, 1603, 1609, 1646, 1, 0);
    CHECK(MwDpTimingOk(&t, 540000, 2560 * 1600), "2560x1600@60 RB on HBR2 x2");
    t = mode(297000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, 1, 1);
    CHECK(!MwDpTimingOk(&t, 540000, 4096 * 2304), "4K30: wider than VP1");
    t = mode(148500, 1920, 2009, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    CHECK(!MwDpTimingOk(&t, 270000, 2560 * 1600), "odd front porch refused");
    {
        MW_TIMING m[16];
        mwh_u32 n = MwDpModes(NULL, 0, 270000, 2560 * 1600, m, 16);
        CHECK(n == 2 && m[0].HDisplay == 1920 && m[1].HDisplay == 1280, "no EDID: the safe pair, %u", n);
    }
}

static void test_vop(void)
{
    MW_TIMING t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    MW_VP_REGS r;
    MW_DUAL_WIN w;

    MwVpRegsPort(&t, 0, 1, &r);
    CHECK(r.IfCtrl == 0x80100037u, "DP0_IF_CTRL on VP1: 0x%08x", r.IfCtrl);
    CHECK(MwDp0IfStaged(r.IfCtrl) == 0x80100036u, "staged without EN");
    CHECK(r.ClkCtrl == 0 && r.DspCtrl == MW_VP_OUT_MODE_AAAA, "VP1: one pixel a clock, AAAA");
    CHECK(MwCfgDone(1) == 0x00028002u, "CFG_DONE VP1");
    CHECK(MwEsmartLayerId(MW_DP_ESMART, 1) == 2, "Esmart1 is layer 2 on VP1");
    CHECK(MwDpDualWin(MW_DPX_DP, &w) && w.Vp == 1 && w.Esmart == 1 && w.Mst == 0x1A14, "DP's window");
    CHECK(MwDpDualWin(MW_DPX_HDMI, &w) && w.Vp == 0 && w.Esmart == 0 && w.Mst == 0x1814, "HDMI's window");
    {
        MW_REGW o[MW_OVL_WRITES];
        unsigned n = MwOvlWrites(1, 2, o);
        CHECK(o[0].Off == 0x700 && o[1].Off == 0x704 && o[1].Val == 0xFFF2 && o[n - 1].Off == 0x770 &&
              o[n - 1].Val == 0x10000000u, "VP1 overlay");
    }
}


static void test_r88_clocks(void)
{
    MW_R88DP_DCLK d;
    MW_REGW w[MW_R88DP_DCLK_WRITES];
    mwh_u32 e;
    unsigned n;

    CHECK(MwR88PllKhz(198, 2u | 1u << 6, 0) == 1188000, "GPLL 1188 MHz: %u", MwR88PllKhz(198, 2u | 1u << 6, 0));
    CHECK(MwR88PllKhz(250, 2u | 1u << 6, 0) == 1500000, "CPLL 1500 MHz");
    CHECK(MwR88PllKhz(0, 2, 0) == 0 && MwR88PllKhz(198, 0, 0) == 0, "nonsense registers: 0");
    CHECK(MwR88PllKhz(198, 2u | 1u << 6, 0x8000) == 1185000, "negative k (m - 0.5): %u", MwR88PllKhz(198, 2u | 1u << 6, 0x8000));
    CHECK(MwR88Aux16Div(1188000) == 74, "aux16m divider 74 (15.84 MHz): %u", MwR88Aux16Div(1188000));

    e = MwR88DpDclk(148500, 1188000, 1500000, &d);
    CHECK(e == 0 && d.Sel == 0 && d.Div == 8 && d.Khz == 148500, "1080p60: GPLL / 8");
    e = MwR88DpDclk(594000, 1188000, 1500000, &d);
    CHECK(e == 0 && d.Sel == 0 && d.Div == 2, "2160p60: GPLL / 2");
    e = MwR88DpDclk(74250, 1188000, 1500000, &d);
    CHECK(e == 0 && d.Sel == 0 && d.Div == 16, "720p60: GPLL / 16");
    e = MwR88DpDclk(241500, 1188000, 1500000, &d);
    CHECK(d.Sel == 0 && d.Div == 5 && d.Khz == 237600 && e == 16149 && e <= MW_R88DP_CLK_TOL_PPM,
          "1440p60 RB: GPLL / 5, %u ppm", e);
    e = MwR88DpDclk(154000, 1188000, 1500000, &d);
    CHECK(e > MW_R88DP_CLK_TOL_PPM, "1920x1200 RB: %u ppm, out", e);
    e = MwR88DpDclk(65000, 1188000, 1500000, &d);
    CHECK(d.Sel == 1 && d.Div == 23 && e < 5000, "1024x768: CPLL / 23, %u ppm", e);
    e = MwR88DpDclk(1200000, 1188000, 1500000, &d);
    CHECK(d.Khz <= R88D_MAX_KHZ, "never above 600 MHz");

    MwR88DpDclk(148500, 1188000, 1500000, &d);
    n = MwR88DpDclkWrites(&d, w);
    CHECK(n == 5, "five writes");
    CHECK(w[0].Off == 0x8D4 && w[0].Val == 0x00010001u, "dclk_vop1 gated: 0x%x 0x%08x", w[0].Off, w[0].Val);
    CHECK(w[1].Off == 0x4BC && w[1].Val == 0xFE000E00u, "dclk_vop1_src GPLL / 8: 0x%x 0x%08x", w[1].Off, w[1].Val);
    CHECK(w[2].Off == 0x8D0 && w[2].Val == 0x08000000u, "dclk_vop1_src ungated: 0x%08x", w[2].Val);
    CHECK(w[3].Off == 0x4C0 && w[3].Val == 0x06000000u, "dclk_vop1 on dclk_vop1_src: 0x%08x", w[3].Val);
    CHECK(w[4].Off == 0x8D4 && w[4].Val == 0x00010000u, "dclk_vop1 ungated");
}

static void test_r88_vop(void)
{
    MW_TIMING t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    MW_VP_REGS r;
    MW_DUAL_WIN w;
    mwh_u32 ps, ls, ps2 = 0, ls2 = 0;
    unsigned win = 4;

    /* The panel boot's DSP_IF_EN: MIPI1 on VP2; HdmiExtend adds HDMI0 on VP0. */
    CHECK(MwR88IfEnDpOn(0x88, 1) == 0x1089, "DP0 on VP1: 0x%x", MwR88IfEnDpOn(0x88, 1));
    CHECK(MwR88IfEnDpOff(0x1089) == 0x1088, "DP0 off, mux kept");
    CHECK(MwR88IfEnDpOn(0x3089, 1) == 0x1089, "an old DP0 mux replaced");
    CHECK(MwR88DpPol(0, &t) == 0x10000300u, "+h +v: 0x%08x", MwR88DpPol(0, &t));
    t.PHSync = 0;
    CHECK(MwR88DpPol(0xFFFFFFFFu, &t) == 0xFFFFFAFFu, "-h +v, the rest kept: 0x%08x", MwR88DpPol(0xFFFFFFFFu, &t));
    t.PHSync = 1;
    MwR88DpVpRegs(&t, 0x0000000Fu, &r);
    CHECK(r.ClkCtrl == 0xA, "CLK_CTRL core / 4, out / 4: 0x%x", r.ClkCtrl);
    CHECK((r.DspCtrl & 0xF) == 0xF && !(r.DspCtrl & R88H_DSP_STANDBY), "AAAA, not in standby");
    CHECK(r.PreScan >> 16 == 54 + 960 - 1, "VP1's bg_dly 54 in PRE_SCAN: %u", r.PreScan >> 16);

    /* An HDMI boot: VP0 has no layer, VP1 layers 0..3, Esmart1 on layer 3. */
    CHECK(MwR88DpMix(0xA5A47738u, 0x76543210u, 1, &ps, &ls) == MW_R88DP_MIX_OK, "HDMI boot mix");
    CHECK(ls == 0x76540213u && ps == 0xA5A47738u, "Esmart1 to VP1's bottom: 0x%08x 0x%08x", ls, ps);
    CHECK(MwR88DpMix(ps, ls, 1, &ps2, &ls2) == MW_R88DP_MIX_OK && ls2 == ls && ps2 == ps, "again: unchanged");
    /* Next to HdmiExtend (the panel on Esmart2, VP2): on top of its mix. */
    CHECK(MwR88DualMix(0xA5A47738u, 0x76543210u, 2, &win, &ps, &ls) == MW_R88_DUAL_OK && win == 0, "HdmiExtend mix");
    CHECK(MwR88DpMix(ps, ls, 1, &ps2, &ls2) == MW_R88DP_MIX_OK, "DP mix on top");
    CHECK(ls2 == 0x76541032u && ps2 == 0xA4A47730u, "VP0 Esmart0, VP1 Esmart1 first: 0x%08x 0x%08x", ls2, ps2);
    CHECK((ls2 & 0xFFFF0000u) == 0x76540000u, "VP2's layers untouched");
    CHECK(MwR88DpMix(0xA5A47888u, 0x76543210u, 1, &ps, &ls) == MW_R88DP_MIX_NO_LAYER, "VP1 without layers");
    CHECK(MwR88DpMix(0xA5A47731u, 0x76540123u, 1, &ps, &ls) == MW_R88DP_MIX_NOT_VP1, "Esmart1 on VP0's layers");
    MwR88DpWin(&w);
    CHECK(w.Esmart == 1 && w.Vp == 1 && w.Mst == 0x1A14 && w.CfgDone == 0x00028002u, "Esmart1 on VP1");
}

/* UsbDpTypecMap.h's mapping, as the firmware programs it. */
static void fw_map(int flip, unsigned lanes, mwh_u32 *mux, mwh_u32 *grf)
{
    static const unsigned norm[4] = { 2, 3, 1, 0 }, flp[4] = { 0, 1, 3, 2 };
    const unsigned *sel = flip ? flp : norm;
    *mux = 0;
    *grf = 0xC00u | (flip ? 0x300u : 0);
    for (unsigned i = 0; i < lanes; i++) {
        *mux |= 1u << (sel[i] + 4) | 1u << sel[i];
        *grf |= i << (2 * sel[i]);
    }
}

static void test_r88_lanes(void)
{
    mwh_u8 pad[4];
    mwh_u32 mux, grf;

    fw_map(0, 4, &mux, &grf);
    CHECK(mux == 0xFF && grf == 0xC4B, "pin C normal: 0x%x 0x%x", mux, grf);
    CHECK(MwR88DpLanePads(mux, grf, pad) == 4 && pad[0] == 2 && pad[1] == 3 && pad[2] == 1 && pad[3] == 0,
          "pin C normal pads 2 3 1 0");
    fw_map(1, 4, &mux, &grf);
    CHECK(MwR88DpLanePads(mux, grf, pad) == 4 && pad[0] == 0 && pad[1] == 1 && pad[2] == 3 && pad[3] == 2,
          "pin C flipped pads 0 1 3 2");
    fw_map(0, 2, &mux, &grf);
    CHECK(MwR88DpLanePads(mux, grf, pad) == 2 && pad[0] == 2 && pad[1] == 3, "pin D normal pads 2 3");
    fw_map(1, 2, &mux, &grf);
    CHECK(MwR88DpLanePads(mux, grf, pad) == 2 && pad[0] == 0 && pad[1] == 1, "pin D flipped pads 0 1");
    CHECK(MwR88DpLanePads(0xC0, 0x40, pad) == 0, "muxed but not enabled: none");
    CHECK(MwR88DpLanes(4, 4) == 4 && MwR88DpLanes(4, 2) == 2 && MwR88DpLanes(2, 4) == 2 && MwR88DpLanes(4, 1) == 1 &&
          MwR88DpLanes(4, 3) == 2 && MwR88DpLanes(0, 4) == 0, "lanes to train");
}

static void test_r88_modes(void)
{
    MW_TIMING t = mode(148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1);
    MW_TIMING k4 = mode(594000, 3840, 4016, 4104, 4400, 2160, 2168, 2178, 2250, 1, 1);
    MW_TIMING qhd = mode(241500, 2560, 2608, 2640, 2720, 1440, 1443, 1448, 1481, 1, 0);
    MW_TIMING m[48];
    MW_DP_VIDEO v;
    mwh_u32 khz = 0, n;
    int seen1080 = 0;

    CHECK(MwR88DpTimingOk(&t, 540000, 4, 3840 * 2160, 1188000, 1500000, &khz) && khz == 148500, "1080p60 4 x HBR2");
    CHECK(!MwR88DpTimingOk(&t, 162000, 2, 3840 * 2160, 1188000, 1500000, &khz), "1080p60 not on 2 x RBR");
    CHECK(MwR88DpTimingOk(&t, 270000, 2, 3840 * 2160, 1188000, 1500000, &khz), "1080p60 on 2 x HBR");
    CHECK(MwR88DpTimingOk(&k4, 540000, 4, 3840 * 2160, 1188000, 1500000, &khz) && khz == 594000, "2160p60 4 x HBR2");
    CHECK(!MwR88DpTimingOk(&k4, 540000, 2, 3840 * 2160, 1188000, 1500000, &khz), "2160p60 not on 2 lanes");
    CHECK(!MwR88DpTimingOk(&k4, 540000, 4, 2560 * 1600, 1188000, 1500000, &khz), "2160p60 not in a 2560x1600 buffer");
    CHECK(MwR88DpTimingOk(&qhd, 540000, 2, 3840 * 2160, 1188000, 1500000, &khz) && khz == 237600,
          "1440p60 RB at 237.6 MHz");
    n = MwR88DpModes(NULL, 0, 540000, 4, 3840 * 2160, 1188000, 1500000, m, 48);
    for (mwh_u32 i = 0; i < n; i++)
        if (m[i].HDisplay == 1920 && m[i].VDisplay == 1080 && m[i].Clock == 148500)
            seen1080 = 1;
    CHECK(n == 2 && seen1080, "safe set (1080p60, 720p60): %u modes, 1080p60 in it", n);

    MwDpVideoPm(&t, 540000, 4, 1, &v);
    CHECK(v.Vsample == 0x410000u, "quad pixel, RGB 8 bit: 0x%x", v.Vsample);
    CHECK(v.AvgTu == 13 && v.AvgTuFrac == 2 && v.InitThr == 40, "TU 13.2, threshold 40: %u %u %u", v.AvgTu,
          v.AvgTuFrac, v.InitThr);
    CHECK(v.Cfg5 == 0x2140Du, "VIDEO_CONFIG5 0x%x", v.Cfg5);
}

static void test_three_sources(void)
{
    MW_DUAL_PATH p[3] = { { 0, 0, 1 }, { 1, 1, 1 }, { 2, 2, 1 } };
    mwh_u8 t[3];
    MW_DUAL_SRCSIZE s[3] = { { 1, 800, 1280 }, { 1, 1920, 1080 }, { 1, 2560, 1440 } };

    CHECK(MwDualCheckN(p, 3, 3, 3) == MW_DUAL_OK, "panel, HDMI, DP");
    CHECK(MwDualCheckN(p, 3, 3, 2) == MW_DUAL_TOO_MANY && MwDualCheck(p, 3, 3) == MW_DUAL_TOO_MANY, "three paths, two sources");
    p[2].Src = 1;
    CHECK(MwDualCheckN(p, 3, 3, 3) == MW_DUAL_CLONE, "clone refused");
    p[2].Src = 2;
    p[2].RotIdentity = 0;
    CHECK(MwDualCheckN(p, 3, 3, 3) == MW_DUAL_ROTATED, "source 2 rotated");
    p[2].RotIdentity = 1;
    MwDualMapN(p, 2, t, 3);
    CHECK(t[0] == 0 && t[1] == 1 && t[2] == MW_DUAL_NONE, "source 2 without a path");
    CHECK(MwDualSourceOfN(2560, 1440, s, 3) == 2 && MwDualSourceOfN(1920, 1080, s, 3) == 1 &&
          MwDualSourceOfN(800, 1280, s, 3) == 0, "by size");
    s[2].W = 1920;
    s[2].H = 1080;
    CHECK(MwDualSourceOfN(1920, 1080, s, 3) == 0, "HDMI and DP the same size: source 0");
    CHECK(MwDualSourceOfN(1920, 1080, s, 2) == 1, "two sources as before");
}

int main(void)
{
    test_aux();
    test_vpll();
    test_video();
    test_drive();
    test_lanes();
    test_train();
    test_caps_and_modes();
    test_vop();
    test_r88_clocks();
    test_r88_vop();
    test_r88_lanes();
    test_r88_modes();
    test_three_sources();
    printf("dp-host: %d checks, %d failed\n", checks, fails);
    return fails != 0;
}
