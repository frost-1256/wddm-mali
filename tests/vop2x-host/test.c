// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/vop2x_calc.h (the VOP2 hardware cursor and gamma LUT,
 * docs/CURSOR-GAMMA.md):
 *
 *  - the blend words reproduce what the firmware leaves in the RK3576's
 *    mixers for an opaque layer (0x00FF01A1, 0x00FF0060, 0x20, 0x74, the
 *    values MwOvlWrites copies), so the field layout is the hardware's;
 *  - the three pointer shapes, including the ones refused (inverting);
 *  - clipping at every edge, and the window's address offset;
 *  - the RK3576 cursor windows per port, never the primary's;
 *  - the RK3588's top-layer rule on the TaishanPi 4M's overlay, before and
 *    after HdmiExtend's mix;
 *  - gamma: identity ramps of both kinds give an identity LUT, the word
 *    layout of vop2_crtc_write_gamma_lut, float decoding, DXGI's 17 points.
 */
#include <math.h>
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/vop2x_calc.h"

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

static mwh_u32 fbits(float f)
{
    mwh_u32 u;
    memcpy(&u, &f, 4);
    return u;
}

static mwh_u32 out[64 * 64];

static void test_alpha(void)
{
    MW_VOP_ALPHA o = MwVopAlpha(0, 1, 0), c = MwCurAlpha();
    CHECK(o.SrcColor == 0x00FF01A1u && o.DstColor == 0x00FF0060u && o.SrcAlpha == 0x20u && o.DstAlpha == 0x74u,
          "opaque %08x %08x %08x %08x", o.SrcColor, o.DstColor, o.SrcAlpha, o.DstAlpha);
    CHECK(c.SrcColor == 0x00FF0124u && c.DstColor == 0x00FF0060u && c.SrcAlpha == 0x24u && c.DstAlpha == 0x74u,
          "cursor %08x %08x %08x %08x", c.SrcColor, c.DstColor, c.SrcAlpha, c.DstAlpha);
    MW_REGW w[4];
    CHECK(MwMixWrites(MW_OVL_MIX0(2), c, w) == 4 && w[0].Off == 0x820 && w[3].Off == 0x82C, "mix regs");
}

static void test_shapes(void)
{
    /* Monochrome 8x2: row 0 AND 0xF0 XOR 0x30, row 1 AND 0x00 XOR 0xFF. */
    mwh_u8 mono[4] = { 0xF0, 0x00, 0x30 & 0x0F, 0xFF };
    mono[2] = 0x0C;     /* XOR row 0: pixels 4,5 white */
    CHECK(MwCurConvert(MW_CUR_MONO, 8, 2, 1, mono, 0, out) == MW_CUR_OK, "mono");
    CHECK(out[0] == 0 && out[3] == 0, "mono transparent");
    CHECK(out[4] == 0xFFFFFFFFu && out[5] == 0xFFFFFFFFu && out[6] == 0xFF000000u, "mono white/black %08x %08x", out[4], out[6]);
    CHECK(out[64] == 0xFFFFFFFFu && out[64 + 7] == 0xFFFFFFFFu, "mono row 1");
    CHECK(out[8] == 0 && out[2 * 64] == 0, "mono padding");
    mwh_u8 inv[4] = { 0x80, 0, 0x80, 0 };
    out[0] = 0x12345678;
    CHECK(MwCurConvert(MW_CUR_MONO, 8, 2, 1, inv, 0, out) == MW_CUR_INVERT && out[0] == 0x12345678, "mono invert refused");
    /* Bottom-up rows. */
    CHECK(MwCurConvert(MW_CUR_MONO, 8, 2, 1, mono, MW_CUR_OPT_BOTTOM_UP, out) == MW_CUR_OK && out[4] == 0xFFFFFFFFu &&
          out[64 + 4] == 0xFFFFFFFFu && out[64 + 6] == 0xFF000000u && out[0] == 0xFFFFFFFFu, "mono bottom up");

    /* Colour: straight alpha premultiplied, or kept. */
    mwh_u8 col[8] = { 0xFF, 0x80, 0x40, 0x80, 0x10, 0x20, 0x30, 0xFF };
    CHECK(MwCurConvert(MW_CUR_COLOR, 2, 1, 8, col, 0, out) == MW_CUR_OK, "colour");
    CHECK(out[0] == 0x80204080u && out[1] == 0xFF302010u, "premul %08x %08x", out[0], out[1]);
    CHECK(MwCurConvert(MW_CUR_COLOR, 2, 1, 8, col, MW_CUR_OPT_PREMUL, out) == MW_CUR_OK && out[0] == 0x804080FFu, "kept");

    /* Masked colour. */
    mwh_u8 msk[12] = { 0x11, 0x22, 0x33, 0x00, 0, 0, 0, 0xFF, 0, 0, 0, 0x00 };
    CHECK(MwCurConvert(MW_CUR_MASKED, 3, 1, 12, msk, 0, out) == MW_CUR_OK, "masked");
    CHECK(out[0] == 0xFF332211u && out[1] == 0 && out[2] == 0xFF000000u, "masked %08x %08x %08x", out[0], out[1], out[2]);
    msk[4] = 1;
    CHECK(MwCurConvert(MW_CUR_MASKED, 3, 1, 12, msk, 0, out) == MW_CUR_INVERT, "masked xor refused");
    msk[4] = 0; msk[7] = 0x80;
    CHECK(MwCurConvert(MW_CUR_MASKED, 3, 1, 12, msk, 0, out) == MW_CUR_BAD_MASK, "masked bad mask");

    CHECK(MwCurConvert(MW_CUR_COLOR, 65, 1, 260, col, 0, out) == MW_CUR_BAD_SIZE, "too wide");
    CHECK(MwCurConvert(MW_CUR_COLOR, 2, 1, 4, col, 0, out) == MW_CUR_BAD_SIZE, "pitch");
    CHECK(MwCurConvert(MW_CUR_COLOR | MW_CUR_MONO, 2, 1, 8, col, 0, out) == MW_CUR_BAD_KIND, "two kinds");
}

static void test_place(void)
{
    MW_CUR_PLACE p;
    MW_REGW w[4];
    MwCurPlace(100, 200, 1920, 1080, &p);
    CHECK(p.Visible && p.SrcX == 0 && p.W == 64 && p.H == 64 && p.DstX == 100 && p.DstY == 200, "inside");
    MwCurPlace(-10, -3, 1920, 1080, &p);
    CHECK(p.Visible && p.SrcX == 10 && p.SrcY == 3 && p.W == 54 && p.H == 61 && p.DstX == 0 && p.DstY == 0, "top left");
    MwCurPlaceWrites(MW_ESMART_BASE(2), 0x40000000u, &p, w);
    CHECK(w[0].Off == 0x1C14 && w[0].Val == 0x40000000u + 3 * 256 + 40, "mst %x", w[0].Val);
    CHECK(w[1].Val == (60u << 16 | 53u) && w[3].Val == 0, "act/st");
    MwCurPlace(1900, 1070, 1920, 1080, &p);
    CHECK(p.Visible && p.W == 20 && p.H == 10 && p.DstX == 1900 && p.DstY == 1070, "bottom right");
    MwCurPlace(1917, 500, 1920, 1080, &p);
    CHECK(!p.Visible, "3 columns left: hidden");
    MwCurPlace(-61, 500, 1920, 1080, &p);
    CHECK(!p.Visible, "3 columns left of the edge: hidden");
    MwCurPlace(-60, -60, 1920, 1080, &p);
    CHECK(p.Visible && p.W == 4 && p.H == 4 && p.SrcX == 60, "4x4 corner");
    MwCurPlace(5000, 5000, 1920, 1080, &p);
    CHECK(!p.Visible, "off screen");
}

static void test_r76(void)
{
    unsigned e = 9;
    CHECK(MwCur76Win(0, 0, &e) && e == 2, "VP0 Esmart2");
    CHECK(MwCur76Win(1, 1, &e) && e == 3, "VP1 Esmart3");
    CHECK(MwCur76Win(2, 1, &e) && e == 3, "VP2 Esmart3");
    CHECK(!MwCur76Win(0, 2, &e), "VP0 with Esmart2 the primary");
    CHECK(!MwCur76Win(1, 0, &e), "Esmart0 cannot be on VP1");
    CHECK(MwCur76LayerSel(0, 0, 2) == 0xFF32u, "VP0 sel %x", MwCur76LayerSel(0, 0, 2));
    CHECK(MwCur76LayerSel(2, 1, 3) == 0xFF31u, "VP2 sel %x", MwCur76LayerSel(2, 1, 3));
    CHECK(MwCur76LayerSel(1, 1, 3) == 0xFF32u, "VP1 sel %x", MwCur76LayerSel(1, 1, 3));
}

static void test_r88(void)
{
    unsigned e = 9, l = 9;
    /* The firmware's: VP0 none, VP1 0..3, VP2 4..7 with Esmart2 the panel. */
    CHECK(MwR88CurTop(0xA5A47738u, 0x76543210u, 2, 2, &e, &l) == MW_R88_CUR_OK && e == 3 && l == 7, "VP2 Esmart3 %u %u", e, l);
    CHECK(MwR88CurTop(0xA5A47738u, 0x76543210u, 0, 0, &e, &l) == MW_R88_CUR_NO_LAYERS, "VP0 none");
    CHECK(MwR88CurTop(0xA5A47738u, 0x76543210u, 2, 3, &e, &l) == MW_R88_CUR_PRIMARY, "Esmart3 the primary");
    /* HdmiExtend's mix: VP0 = Esmart0 alone, VP1 1..3 with Esmart1 on top. */
    CHECK(MwR88CurTop(0xA4A47730u, 0x76543012u, 0, 0, &e, &l) == MW_R88_CUR_PRIMARY, "VP0 one layer");
    CHECK(MwR88CurTop(0xA4A47730u, 0x76543012u, 1, 1, &e, &l) == MW_R88_CUR_PRIMARY, "VP1 DP on top");
    CHECK(MwR88CurTop(0xA4A47730u, 0x76543012u, 2, 2, &e, &l) == MW_R88_CUR_OK && e == 3 && l == 7, "VP2 after mix");
    /* A Cluster on top, and an Esmart whose port bits say another port. */
    CHECK(MwR88CurTop(0xA5A47738u, 0x56743210u, 2, 2, &e, &l) == MW_R88_CUR_NOT_ESMART, "cluster on top");
    CHECK(MwR88CurTop(0x65A47738u, 0x76543210u, 2, 2, &e, &l) == MW_R88_CUR_OTHER_PORT, "port bits");
    CHECK(MW_R88_MIX0 + (7 - 1) * 0x10 == 0x6B0, "layer 7's mixer below HDR0 (0x6C0)");
}

static void test_gamma(void)
{
    static mwh_u16 r[256], g[256], b[256];
    static mwh_u32 lut[1024], f[MW_GAM_DXGI_FLOATS];
    for (int i = 0; i < 256; i++)
        r[i] = g[i] = b[i] = (mwh_u16)(i * 257);
    MwGamFromRgb256(r, g, b, lut);
    CHECK(MwGamIsIdentity(lut), "rgb256 identity");
    CHECK(lut[0] == 0 && lut[1023] == (1023u << 20 | 1023u << 10 | 1023u), "ends %x", lut[1023]);
    /* Night light-like: blue at 60 %, green 85 %. */
    for (int i = 0; i < 256; i++) {
        g[i] = (mwh_u16)(i * 257 * 85 / 100);
        b[i] = (mwh_u16)(i * 257 * 60 / 100);
    }
    MwGamFromRgb256(r, g, b, lut);
    CHECK(!MwGamIsIdentity(lut), "tinted");
    CHECK((lut[1023] & 0x3FF) == 1023 && ((lut[1023] >> 10) & 0x3FF) == 870 && (lut[1023] >> 20) == 614,
          "tint %u %u %u", lut[1023] & 0x3FF, (lut[1023] >> 10) & 0x3FF, lut[1023] >> 20);
    CHECK(MwGam10(65535) == 1023 && MwGam10(0) == 0 && MwGam10(32) == 1, "extract");

    CHECK(MwF32Q16(fbits(1.0f)) == 65536 && MwF32Q16(fbits(0.5f)) == 32768 && MwF32Q16(fbits(-2.0f)) == -131072,
          "floats");
    CHECK(MwF32Q16(fbits(0.0f)) == 0 && MwF32Q16(fbits(1e30f)) == (1L << 30) && MwF32Q16(fbits(1e-9f)) == 0, "edges");

    /* DXGI with the UMD's 17 points: identity. */
    memset(f, 0, sizeof(f));
    for (int c = 0; c < 3; c++)
        f[c] = fbits(1.0f);
    for (int i = 0; i < 17; i++)
        for (int c = 0; c < 3; c++)
            f[6 + i * 3 + c] = fbits(i / 16.0f);
    CHECK(MwGamFromDxgi(f, lut) == 17, "17 points");
    CHECK(MwGamIsIdentity(lut), "dxgi 17 identity");
    /* 1025 points, gamma 2.2 on red, offset 0.1 on blue. */
    for (int i = 0; i < 1025; i++) {
        f[6 + i * 3 + 0] = fbits(powf(i / 1024.0f, 2.2f));
        f[6 + i * 3 + 1] = fbits(i / 1024.0f);
        f[6 + i * 3 + 2] = fbits(i / 1024.0f);
    }
    f[5] = fbits(0.1f);
    CHECK(MwGamFromDxgi(f, lut) == 1025, "1025 points");
    {
        unsigned rr = lut[512] & 0x3FF, gg = (lut[512] >> 10) & 0x3FF, bb = lut[512] >> 20;
        unsigned want = (unsigned)lroundf(powf(512 / 1023.0f, 2.2f) * 1023);
        CHECK(rr + 1 >= want && rr <= want + 1, "red %u want %u", rr, want);
        CHECK(gg >= 511 && gg <= 513, "green %u", gg);
        CHECK(bb >= 613 && bb <= 615, "blue %u", bb);
        CHECK((lut[1023] >> 20) == 1023, "blue clamps");
    }
    CHECK(MwGamDspCtrl(0x0000000Fu | MW_GAM_UPDATE_EN, 1, 1) == (0x0Fu | MW_GAM_DSP_LUT_EN | MW_GAM_UPDATE_EN), "dsp on");
    CHECK(MwGamDspCtrl(0x0000000Fu | MW_GAM_DSP_LUT_EN | MW_GAM_UPDATE_EN, 0, 0) == 0x0Fu, "dsp off");
}

static void test_nextbuf(void)
{
    /* Shape, shape, shape: the two in turn while the window follows. */
    CHECK(MwCurNextBuf(1, 0, 0) == 1 && MwCurNextBuf(1, 1, 1) == 0, "in turn");
    CHECK(MwCurNextBuf(0, 0, 1) == 0 && MwCurNextBuf(0, 1, 0) == 1, "off: the older one");
    /* The window still on 0 after a shape went into 1: 1 again, not 0. */
    CHECK(MwCurNextBuf(1, 0, 1) == 1, "never the one being read");
}

/* A move latched half way (any old and new placement mixed) reads no more
 * than one buffer past the window's own. */
static void test_halfmove(void)
{
    MW_CUR_PLACE a, b;
    unsigned worst = 0;

    for (int x = -60; x <= 60; x += 4)
        for (int y = -60; y <= 60; y += 4) {
            MwCurPlace(500, 500, 1920, 1080, &a);
            MwCurPlace(x, y, 1920, 1080, &b);
            unsigned end = (b.SrcY + a.H - 1) * MW_CUR_PITCH + (b.SrcX + a.W) * 4;
            if (b.Visible && end > worst)
                worst = end;
        }
    CHECK(worst > MW_CUR_BYTES && worst <= 2 * MW_CUR_BYTES, "worst end %u", worst);
}

static void test_winof(void)
{
    unsigned e = 9, v = 9;
    CHECK(MwVxWinOf(0x1814, 0x00018001, &e, &v) && e == 0 && v == 0, "Esmart0 VP0");
    CHECK(MwVxWinOf(MW_ESMART_BASE(1) + MW_ESMART_YRGB_MST, MwCfgDone(2), &e, &v) && e == 1 && v == 2, "Esmart1 VP2");
    CHECK(MwVxWinOf(R88H_ESMART(2) + R88H_WIN_YRGB_MST, MwCfgDone(2), &e, &v) && e == 2, "R88 Esmart2");
    CHECK(!MwVxWinOf(0, 0, &e, &v) && !MwVxWinOf(0x1814, 0x3, &e, &v) && !MwVxWinOf(0x1818, 0x00018001, &e, &v), "bad");
}

int main(void)
{
    test_alpha();
    test_shapes();
    test_place();
    test_r76();
    test_r88();
    test_gamma();
    test_winof();
    test_nextbuf();
    test_halfmove();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
