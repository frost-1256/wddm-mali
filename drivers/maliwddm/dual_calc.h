/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Two displays at once on the TaishanPi 3M (HdmiExtend, docs/DUAL-DISPLAY.md),
 * the arithmetic and the decisions: no register is touched here.
 *
 * The hardware arrangement is what Linux runs on this board (Armbian 7.3.5
 * mainline, and the vendor 6.1 kernel's register dump of 2026-11-17 in
 * tspi3m-backup/dsi-linux-dump-2026-11-17): HDMI on VP0, the MIPI DSI panel
 * on VP2. The firmware and the single-display driver put the panel on VP0,
 * and that stays so whenever the panel is the only output in use; the
 * panel moves to VP2 only while both outputs are.
 *
 *   window      VP0 shows Esmart0 (as today); VP2 shows Esmart1. Mainline
 *               rk3576_vop_win_data: Esmart0 possible_vp_mask VP0|VP2,
 *               Esmart1 VP1|VP2, layer_sel_id on VP2: Esmart0 0, Esmart1 1,
 *               Esmart2 2 (the vendor dump's OVL_LAYER_SEL(2) 0xfff2 with
 *               Esmart2), Esmart3 3; AXI bus and read IDs as the firmware's
 *               Vop2SetSmartWin table (Esmart1: bus 0, 0x12, 0x13).
 *   overlay     RK3576_OVL_CTRL(vp) 0x600 + vp * 0x100, OVL_LAYER_SEL
 *               0x604 + vp * 0x100 (0xf: layer off), the three mixers with
 *               the firmware's four values (memory:
 *               project_rk3576_vop2_mixers_stripes), BG_MIX_CTRL 0x670 +
 *               vp * 0x100 with BG_DLY 20 on VP0 and 16 on VP1/VP2
 *               (rk3576_vop2_setup_bg_dly).
 *   clock       dclk_vp2_src from CPLL (CLKSEL_CON147 [10:8] = 1, [7:0] =
 *               div - 1), DCLK_VP2 on it (CON147 bit 13 = 0), gates
 *               GATE_CON61 bit 12 and GATE_CON62 bit 1 (mainline
 *               clk-rk3576.c). The divider rounds up as the firmware's
 *               Vop2IfConfig does: CPLL 1 GHz / 15 = 66.67 MHz for the
 *               panel's 71 MHz mode, as Linux has it (clk_summary.txt).
 *   port        MIPI0_IF_CTRL MUX 2 with PCLK_DIV: 0x8010003b
 *               (hdmi_calc.h MwVpRegsPort, the vendor dump's value).
 *
 * tests/dual-host checks all of it against the vendor dump and against
 * the single-display driver's own sequences.
 *
 * Plain C with no WDK header, so that the host test can build it.
 */
#pragma once
#include "hdmi_calc.h"

/* ---- targets, sources, and where the panel's pixels come from ---- */

#define MW_DUAL_PANEL           0u      /* target (child) 0 on a DSI boot: the panel */
#define MW_DUAL_HDMI            1u      /* target (child) 1: HDMI */
#define MW_DUAL_SOURCES         2u
#define MW_DUAL_SOURCES_MAX     3u      /* RK3588 UsbcDp next to HdmiExtend: panel, HDMI, DP */
#define MW_DUAL_NONE            0xFFu

#define MW_PANEL_VP0            0u      /* the firmware's arrangement, and the single display's */
#define MW_PANEL_VP2            2u      /* while both outputs are in use */
#define MW_PANEL_OFF            0xFu    /* no port drives MIPI0 (HDMI alone) */

typedef struct _MW_DUAL_PATH {
    mwh_u8 Src, Tgt;
    mwh_u8 RotIdentity;         /* 1: the path's rotation is identity or not pinned */
} MW_DUAL_PATH;

/* IsSupportedVidPn's answer for a topology (hpd.c reports it as Dual_IsSup):
 * 0 fine; 1 a source with two paths (clone, not offered); 2 a target with
 * two paths; 3 a source or target that does not exist; 4 more paths than
 * there are targets; 5 source 1 rotated (only source 0 rotates, display.c's
 * rotation is the adapter's, not per source). No path at all is fine: it is
 * everything being switched off. */
#define MW_DUAL_OK              0u
#define MW_DUAL_CLONE           1u
#define MW_DUAL_TGT_TWICE       2u
#define MW_DUAL_BAD_ID          3u
#define MW_DUAL_TOO_MANY        4u
#define MW_DUAL_ROTATED         5u

/* With Sources sources (2, or 3 on the RK3588 with UsbcDp next to
 * HdmiExtend); MwDualCheck is the two-source answer. */
MW_HC_INLINE unsigned MwDualCheckN(const MW_DUAL_PATH *P, unsigned N, unsigned Targets, unsigned Sources)
{
    if (N > Targets || N > Sources)
        return MW_DUAL_TOO_MANY;
    for (unsigned i = 0; i < N; i++) {
        if (P[i].Src >= Sources || P[i].Tgt >= Targets)
            return MW_DUAL_BAD_ID;
        for (unsigned j = 0; j < i; j++) {
            if (P[j].Src == P[i].Src)
                return MW_DUAL_CLONE;
            if (P[j].Tgt == P[i].Tgt)
                return MW_DUAL_TGT_TWICE;
        }
        if (P[i].Src != 0 && !P[i].RotIdentity)
            return MW_DUAL_ROTATED;
    }
    return MW_DUAL_OK;
}

MW_HC_INLINE unsigned MwDualCheck(const MW_DUAL_PATH *P, unsigned N, unsigned Targets)
{
    return MwDualCheckN(P, N, Targets, MW_DUAL_SOURCES);
}

/* Each source's target in a checked topology, MW_DUAL_NONE for a source
 * without a path; Sources entries. */
MW_HC_INLINE void MwDualMapN(const MW_DUAL_PATH *P, unsigned N, mwh_u8 *Tgt, unsigned Sources)
{
    for (unsigned s = 0; s < Sources; s++)
        Tgt[s] = MW_DUAL_NONE;
    for (unsigned i = 0; i < N; i++)
        if (P[i].Src < Sources)
            Tgt[P[i].Src] = P[i].Tgt;
}

MW_HC_INLINE void MwDualMap(const MW_DUAL_PATH *P, unsigned N, mwh_u8 Tgt[MW_DUAL_SOURCES])
{
    MwDualMapN(P, N, Tgt, MW_DUAL_SOURCES);
}

/* Where the panel goes for the outputs in use. Nothing in use (every path
 * switched off): leave it where it is. */
MW_HC_INLINE unsigned MwDualPanelVpFor(int PanelOn, int HdmiOn, unsigned Cur)
{
    if (PanelOn && HdmiOn)
        return MW_PANEL_VP2;
    if (PanelOn)
        return MW_PANEL_VP0;
    if (HdmiOn)
        return MW_PANEL_OFF;
    return Cur;
}

/* The RK3588 with the panel: rotation is the driver's source 0's alone
 * (A->RotDeg, its copies and presents), so the VidPN source Windows puts
 * the panel on, K, is the driver's 0 and 0 is K: a swap, its own inverse.
 * K 0: no swap. */
MW_HC_INLINE unsigned MwDualSwapSrc(unsigned K, unsigned Src)
{
    return K == 0 ? Src : Src == K ? 0u : Src == 0 ? K : Src;
}

/* IsSupportedVidPn's RotIdentity for a path: the panel's path may be
 * rotated on any source when PanelRotates (the RK3588 with the panel: its
 * source becomes the driver's 0 at the commit, MwDualSwapSrc). */
MW_HC_INLINE int MwDualRotAccepted(unsigned Tgt, int RotIdentity, int PanelRotates)
{
    return RotIdentity || (PanelRotates && Tgt == MW_DUAL_PANEL);
}

/* ---- which supports EnumVidPnCofuncModality restates on a path ----
 *
 * dxgkrnl checks a rotation Windows pins against the RotationSupport the
 * path holds at that moment, and refuses it there, before any driver call
 * (dxgkrnl 10.0.28000.3779: DXGDMM_VIDPNTOPOLOGY_INTERFACE_V1_IMPL::
 * PinPathContentRotation 0x1403d2d80 -> DMMVIDPNPRESENTPATH::
 * PinContentRotation 0x14002a83c -> IsRotationTransformationSupported
 * 0x14002a8e4, 0xC01E0306 when the bit is off). A path dxgkrnl creates holds
 * Identity | Offset0 (0x11, the path constructor at 0x140046552) until the
 * driver's pfnUpdatePathSupportInfo says more, and that call is taken with
 * the rotation pinned too (UpdatePathSupportInfo 0x140389cb0 -> SetRotation-
 * Support). A Duplicate's paths reach us with the rotation already pinned
 * (identity): restated only when unpinned, the clone's paths kept 0x11, so
 * Settings' orientation was refused before IsSupportedVidPn was asked.
 *
 * Bit 0 ScalingSupport, bit 1 RotationSupport. Rotation is D3DKMDT_VPPR_*
 * (1..4 identity to 270, 5..16 with an offset, 254 unpinned). Neither is
 * restated on the path that is the enumeration's pivot of that kind; on a
 * clone's paths (Clone) the rotation is restated pinned or not, but not
 * when pinned with an offset (the driver offers Offset0 only). */
#define MW_DUAL_UPD_SCALING     1u
#define MW_DUAL_UPD_ROTATION    2u
#define MW_VPPR_UNPINNED        254u

MW_HC_INLINE unsigned MwDualSupportUpdate(int ScalingUnpinned, unsigned Rotation, int ScalingPivot,
                                          int RotationPivot, int Clone)
{
    unsigned u = 0;

    if (ScalingUnpinned && !ScalingPivot && !RotationPivot)
        u |= MW_DUAL_UPD_SCALING;
    if (!RotationPivot) {
        if (Rotation == MW_VPPR_UNPINNED && (!ScalingPivot || Clone))
            u |= MW_DUAL_UPD_ROTATION;
        else if (Clone && Rotation >= 1 && Rotation <= 4)
            u |= MW_DUAL_UPD_ROTATION;
    }
    return u;
}

/* ---- the topologies Windows asks about, for the trace ----
 *
 * One word per IsSupportedVidPn or CommitVidPn (hpd.c Dual_SupRing*,
 * Dual_ComRing*), in VidPN source ids as Windows gave them (before
 * MwDualSwapSrc): bits 0-1 the number of paths (3: three or more), bit 2
 * supported (a commit: accepted), bits 3-5 MwDualCheckN's answer, bits 6-8
 * the path reason (IsSupported) or the panel's VidPN source (a commit),
 * bits 9-10 the path that failed (3: none), then the first two paths a
 * byte each from bit 16: source & 3 | target & 3 << 2 | rotated << 4 |
 * source mode pinned << 5 | target mode pinned << 6 | 1 << 7. */
typedef struct _MW_DUAL_SUPPATH {
    mwh_u8 Src, Tgt;
    mwh_u8 Rotated;             /* a rotation other than identity is pinned */
    mwh_u8 SrcPinned, TgtPinned;
} MW_DUAL_SUPPATH;

MW_HC_INLINE mwh_u32 MwDualSupWord(unsigned Paths, int Supported, unsigned Dual, unsigned Reason, unsigned FailPath,
                                   const MW_DUAL_SUPPATH *P)
{
    mwh_u32 v = (Paths > 3 ? 3u : Paths) | (Supported ? 1u : 0) << 2 | (Dual & 7) << 3 | (Reason & 7) << 6 |
                (FailPath > 3 ? 3u : FailPath) << 9;

    for (unsigned i = 0; i < 2 && i < Paths; i++)
        v |= (mwh_u32)((P[i].Src & 3) | (P[i].Tgt & 3) << 2 | (P[i].Rotated ? 1 : 0) << 4 |
                       (P[i].SrcPinned ? 1 : 0) << 5 | (P[i].TgtPinned ? 1 : 0) << 6 | 0x80) << (16 + 8 * i);
    return v;
}

/* The paths MwDualSupWord has no room for (hpd.c Dual_SupRingX*,
 * Dual_ComRingX*, written next to the word of the same index): the third
 * and fourth paths a byte each, as MwDualSupWord's, from bit 0, and the
 * number of paths (up to 255) from bit 16. 0 for two paths or fewer, so a
 * two-path word reads as it always did. */
MW_HC_INLINE mwh_u32 MwDualSupWordX(unsigned Paths, const MW_DUAL_SUPPATH *P)
{
    mwh_u32 v;

    if (Paths <= 2)
        return 0;
    v = (mwh_u32)(Paths > 255 ? 255 : Paths) << 16;
    for (unsigned i = 2; i < 4 && i < Paths; i++)
        v |= (mwh_u32)((P[i].Src & 3) | (P[i].Tgt & 3) << 2 | (P[i].Rotated ? 1 : 0) << 4 |
                       (P[i].SrcPinned ? 1 : 0) << 5 | (P[i].TgtPinned ? 1 : 0) << 6 | 0x80) << (8 * (i - 2));
    return v;
}

/* How a CommitVidPn ended (hpd.c Dual_ComEnd*, next to the Dual_ComRing
 * word of the same index): the stage << 28 | the status's low 28 bits. */
#define MW_DCOM_OK              0u      /* bound, Dual_CommitStatus 0 */
#define MW_DCOM_REFUSED         1u      /* the topology or a mode, before anything was touched */
#define MW_DCOM_DP              2u      /* DP's mode set (DualDp) failed */
#define MW_DCOM_STEPS           3u      /* the panel's steps or HDMI's mode set failed */
#define MW_DCOM_NOPATH          4u      /* no path: everything switched off */

MW_HC_INLINE mwh_u32 MwDualComEnd(unsigned Stage, mwh_u32 Status)
{
    return (mwh_u32)(Stage & 0xF) << 28 | (Status & 0x0FFFFFFFu);
}

/* ---- the panel's EDID (PanelEdid, hpd.c) ----
 *
 * Win+P "PC screen only" (SDC_TOPOLOGY_INTERNAL) is the topology that has
 * only dxgkrnl's anchor target on it (CCD_TOPOLOGY::QueryTopologyClass),
 * and "Second screen only" every target but the anchor. The anchor is the
 * best target by BTL_TOPOLOGY_CONSTRUCTOR::_ANCHOR_INFO::_IsBetterAnchorTarget
 * (dxgkrnl 10.0.22621.2428 and 10.0.28000.3779, amd64, public symbols,
 * tools/re/dxgk-annotate.py), in this order: adapter, monitor type,
 * DMMVIDEOPRESENTTARGET byte 0x19c, TargetPriorityList, and only then the
 * output technology (_GetVotPreference: INTERNAL 1, DP embedded 2, HDMI 5).
 * Byte 0x19c is VIDPN_MGR::OnMonitorConnectionChanged's copy of the third
 * flag of DXGMONITOR::_GetMonitorNativeFlags, "the monitor has no parsed
 * EDID", and a target with it set loses to one without. A panel with no
 * EDID beside an HDMI monitor with one therefore made HDMI the anchor:
 * "PC screen only" lit HDMI and "Second screen only" the panel, though
 * the panel is D3DKMDT_VOT_INTERNAL. With an EDID the two tie up to the
 * output technology and the panel wins.
 *
 * The EDID: version 1.4, digital, one detailed timing (the panel's, as
 * its port runs it), the physical size, a name. Its pixel clock is in
 * 10 kHz steps; the exact mode stays the one RecommendMonitorModes adds. */
#define MW_PANEL_EDID_SIZE  128u

MW_HC_INLINE mwh_u32 MwIsqrt64(unsigned long long X)
{
    unsigned long long r = 0, b = 1ull << 62;

    while (b > X)
        b >>= 2;
    while (b != 0) {
        if (X >= r + b) {
            X -= r + b;
            r = (r >> 1) + b;
        } else {
            r >>= 1;
        }
        b >>= 2;
    }
    return (mwh_u32)r;
}

/* The physical size: SizeMm (width << 16 | height) when set, else from a
 * diagonal in tenths of an inch and the panel's shape. */
MW_HC_INLINE void MwPanelSizeMm(mwh_u32 SizeMm, mwh_u32 Diag10, mwh_u32 W, mwh_u32 H, mwh_u32 *Wmm, mwh_u32 *Hmm)
{
    mwh_u32 d;

    if (SizeMm != 0) {
        *Wmm = SizeMm >> 16;
        *Hmm = SizeMm & 0xFFFF;
        return;
    }
    d = MwIsqrt64((unsigned long long)W * W + (unsigned long long)H * H);
    *Wmm = d ? (mwh_u32)((unsigned long long)Diag10 * 254 * W / ((unsigned long long)d * 100)) : 0;
    *Hmm = d ? (mwh_u32)((unsigned long long)Diag10 * 254 * H / ((unsigned long long)d * 100)) : 0;
}

/* E: 128 bytes. T: the panel's timing; a timing without sync positions
 * (the firmware's, MwHpdStart's FwTiming) gets them a quarter into its
 * blanking. Clock in kHz. 0 when the timing cannot be described. */
MW_HC_INLINE int MwPanelEdid(mwh_u8 *E, const MW_TIMING *T, mwh_u32 Wmm, mwh_u32 Hmm)
{
    static const mwh_u8 chroma[10] = { 0xEE, 0x91, 0xA3, 0x54, 0x4C, 0x99, 0x26, 0x0F, 0x50, 0x54 };   /* sRGB */
    static const char name[13] = { 'B', 'u', 'i', 'l', 't', '-', 'i', 'n', ' ', 'D', 'S', 'I', '\n' };
    mwh_u32 ha = T->HDisplay, va = T->VDisplay, hb, vb, hfp, hsw, vfp, vsw, clk = (T->Clock + 5) / 10;
    mwh_u8 *d, sum = 0;
    unsigned i;

    if (ha == 0 || va == 0 || ha > 4095 || va > 4095 || T->HTotal <= ha || T->VTotal <= va || clk == 0 ||
        clk > 0xFFFF)
        return 0;
    hb = T->HTotal - ha;
    vb = T->VTotal - va;
    if (hb > 4095 || vb > 4095)
        return 0;
    if (T->HSyncStart > ha && T->HSyncEnd > T->HSyncStart && T->HSyncEnd < T->HTotal &&
        T->VSyncStart > va && T->VSyncEnd > T->VSyncStart && T->VSyncEnd < T->VTotal) {
        hfp = T->HSyncStart - ha;
        hsw = T->HSyncEnd - T->HSyncStart;
        vfp = T->VSyncStart - va;
        vsw = T->VSyncEnd - T->VSyncStart;
    } else {
        hfp = hb / 4 ? hb / 4 : 1;
        hsw = hb / 4 ? hb / 4 : 1;
        vfp = vb / 4 ? vb / 4 : 1;
        vsw = vb / 4 ? vb / 4 : 1;
    }
    if (hfp > 1023)
        hfp = 1023;
    if (hsw > 1023)
        hsw = 1023;
    if (vfp > 63)
        vfp = 63;
    if (vsw > 63)
        vsw = 63;
    if (hfp + hsw >= hb || vfp + vsw >= vb)
        return 0;
    if (Wmm > 4095)
        Wmm = 4095;
    if (Hmm > 4095)
        Hmm = 4095;

    for (i = 0; i < MW_PANEL_EDID_SIZE; i++)
        E[i] = 0;
    E[1] = E[2] = E[3] = E[4] = E[5] = E[6] = 0xFF;
    /* Manufacturer "MWD" (5-bit letters), product 0x0001, no serial. */
    E[8] = (mwh_u8)(('M' - '@') << 2 | ('W' - '@') >> 3);
    E[9] = (mwh_u8)((('W' - '@') & 7) << 5 | ('D' - '@'));
    E[10] = 0x01;
    E[16] = 0;                  /* week unknown */
    E[17] = 2026 - 1990;
    E[18] = 1;
    E[19] = 4;
    E[20] = 0xA0;               /* digital, 8 bits per colour, interface not defined */
    E[21] = (mwh_u8)((Wmm + 5) / 10 > 255 ? 255 : (Wmm + 5) / 10);
    E[22] = (mwh_u8)((Hmm + 5) / 10 > 255 ? 255 : (Hmm + 5) / 10);
    E[23] = 120;                /* gamma 2.2 */
    E[24] = 0x06;               /* sRGB default, preferred timing is native */
    for (i = 0; i < 10; i++)
        E[25 + i] = chroma[i];
    for (i = 38; i < 54; i++)
        E[i] = 0x01;            /* no standard timings */

    d = E + 54;                 /* the detailed timing */
    d[0] = (mwh_u8)(clk & 0xFF);
    d[1] = (mwh_u8)(clk >> 8);
    d[2] = (mwh_u8)(ha & 0xFF);
    d[3] = (mwh_u8)(hb & 0xFF);
    d[4] = (mwh_u8)((ha >> 8) << 4 | (hb >> 8));
    d[5] = (mwh_u8)(va & 0xFF);
    d[6] = (mwh_u8)(vb & 0xFF);
    d[7] = (mwh_u8)((va >> 8) << 4 | (vb >> 8));
    d[8] = (mwh_u8)(hfp & 0xFF);
    d[9] = (mwh_u8)(hsw & 0xFF);
    d[10] = (mwh_u8)((vfp & 0xF) << 4 | (vsw & 0xF));
    d[11] = (mwh_u8)((hfp >> 8) << 6 | (hsw >> 8) << 4 | (vfp >> 4) << 2 | (vsw >> 4));
    d[12] = (mwh_u8)(Wmm & 0xFF);
    d[13] = (mwh_u8)(Hmm & 0xFF);
    d[14] = (mwh_u8)((Wmm >> 8) << 4 | (Hmm >> 8));
    d[17] = (mwh_u8)(0x18 | (T->PVSync ? 0x04 : 0) | (T->PHSync ? 0x02 : 0));   /* digital separate sync */

    d = E + 72;                 /* the name */
    d[3] = 0xFC;
    for (i = 0; i < 13; i++)
        d[5 + i] = (mwh_u8)name[i];
    E[90 + 3] = 0x10;           /* two dummy descriptors */
    E[108 + 3] = 0x10;

    for (i = 0; i < MW_PANEL_EDID_SIZE - 1; i++)
        sum = (mwh_u8)(sum + E[i]);
    E[127] = (mwh_u8)(0x100 - sum);
    return 1;
}

/* ---- the steps from one arrangement to the next ----
 *
 * hpd.c carries them out in this order, each under HwLock:
 *   PARK       VP2 to standby, Esmart1 off, VP2's layer off, MIPI0 off VP2
 *   PANEL_VP0  the panel on VP0 (hdmi.c MwHdmiDsiRestore, board-proven)
 *   PANEL_VP2  the panel onto VP2; VP0 to standby first if it was the
 *              panel's, else VP0 (HDMI) is not touched
 *   HDMI       HDMI on VP0 at the target's timing, if VP0 does not already
 *              drive it; MIPI0 is left alone while the panel is on VP2
 *   BL_ON/OFF  the panel's backlight
 * The backlight goes off before the panel loses its port and on after it
 * has one again, as the single-display switch does it (hpd.c Apply). */
#define MW_DSTEP_PARK           1u
#define MW_DSTEP_PANEL_VP0      2u
#define MW_DSTEP_PANEL_VP2      3u
#define MW_DSTEP_HDMI           4u
#define MW_DSTEP_BL_ON          5u
#define MW_DSTEP_BL_OFF         6u
#define MW_DSTEP_MAX            6u

MW_HC_INLINE unsigned MwDualSteps(unsigned Cur, unsigned Next, int HdmiOn, mwh_u8 *Out)
{
    unsigned n = 0;

    switch (Next) {
    case MW_PANEL_VP0:
        if (Cur == MW_PANEL_VP2)
            Out[n++] = MW_DSTEP_PARK;
        if (Cur != MW_PANEL_VP0)
            Out[n++] = MW_DSTEP_PANEL_VP0;
        if (Cur == MW_PANEL_OFF)
            Out[n++] = MW_DSTEP_BL_ON;
        break;
    case MW_PANEL_VP2:
        if (Cur != MW_PANEL_VP2)
            Out[n++] = MW_DSTEP_PANEL_VP2;
        if (Cur == MW_PANEL_OFF)
            Out[n++] = MW_DSTEP_BL_ON;
        if (HdmiOn)
            Out[n++] = MW_DSTEP_HDMI;
        break;
    case MW_PANEL_OFF:
        if (Cur != MW_PANEL_OFF)
            Out[n++] = MW_DSTEP_BL_OFF;
        if (Cur == MW_PANEL_VP2)
            Out[n++] = MW_DSTEP_PARK;
        if (HdmiOn)
            Out[n++] = MW_DSTEP_HDMI;
        break;
    default:
        break;
    }
    return n;
}

/* The steps packed for the trace, a nibble each, first step lowest. */
MW_HC_INLINE mwh_u32 MwDualStepsPacked(const mwh_u8 *S, unsigned N)
{
    mwh_u32 v = 0;
    for (unsigned i = 0; i < N && i < 8; i++)
        v |= (mwh_u32)(S[i] & 0xF) << (4 * i);
    return v;
}

/* ---- the window a target is shown through ---- */

#define MW_VOP_CFG_DONE         0x000u
#define MW_ESMART_BASE(i)       (0x1800u + (mwh_u32)(i) * 0x200u)
#define MW_ESMART_CTRL1         0x04u
#define MW_ESMART_AXI_CTRL      0x08u
#define MW_ESMART_REGION0_CTRL  0x10u
#define MW_ESMART_YRGB_MST      0x14u
#define MW_ESMART_VIR           0x1Cu
#define MW_ESMART_ACT_INFO      0x20u
#define MW_ESMART_DSP_INFO      0x24u
#define MW_ESMART_DSP_ST        0x28u
#define MW_ESMART_SCL_CTRL      0x30u
#define MW_ESMART_SCL_FACTOR    0x34u
#define MW_ESMART_ALPHA_MAP     0xD8u
#define MW_ESMART_PORT_SEL      0xF4u
#define MW_ESMART_DLY_NUM       0xF8u

/* CFG_DONE for one port: CFG_DONE_EN, the port's bit and its write mask
 * (Vop2SetSmartWin: CFG_DONE_EN | BIT(vp) | BIT(vp) << 16). VP0 is the
 * 0x00018001 that scanout.c and hdmi.c write. */
MW_HC_INLINE mwh_u32 MwCfgDone(unsigned Vp)
{
    return 0x8000u | (1u << Vp) | (1u << (Vp + 16));
}

typedef struct _MW_DUAL_WIN {
    mwh_u32 Esmart;             /* 0..3 */
    mwh_u32 Vp;
    mwh_u32 Mst;                /* the window's YRGB_MST register */
    mwh_u32 Vir;
    mwh_u32 CfgDone;
} MW_DUAL_WIN;

/* FALSE when nothing shows the target in this arrangement (the panel with
 * MW_PANEL_OFF). */
MW_HC_INLINE int MwDualWin(unsigned Target, unsigned PanelVp, MW_DUAL_WIN *W)
{
    unsigned esmart, vp;

    if (Target == MW_DUAL_HDMI) {
        esmart = 0;
        vp = 0;
    } else if (Target == MW_DUAL_PANEL && PanelVp == MW_PANEL_VP0) {
        esmart = 0;
        vp = 0;
    } else if (Target == MW_DUAL_PANEL && PanelVp == MW_PANEL_VP2) {
        esmart = 1;
        vp = 2;
    } else {
        return 0;
    }
    W->Esmart = esmart;
    W->Vp = vp;
    W->Mst = MW_ESMART_BASE(esmart) + MW_ESMART_YRGB_MST;
    W->Vir = MW_ESMART_BASE(esmart) + MW_ESMART_VIR;
    W->CfgDone = MwCfgDone(vp);
    return 1;
}

/* ---- register writes, as lists hdmi.c writes in order ---- */

typedef struct _MW_REGW {
    mwh_u32 Off, Val;
} MW_REGW;

/* An Esmart window on a port, showing W x H at Addr with Pitch bytes per
 * line, ARGB8888, no scaling, at the origin. Only registers the firmware or
 * mainline write on a window enable, each written whole: the VOP2 is not
 * read back (hdmi.c). CTRL0 is left alone (its reset value has the
 * window's scale engine number, the vendor kernel's scale_engine_num, and
 * zero CSC/R2Y, which is RGB in and out). AXI_CTRL keeps bit 16, set in
 * every Esmart of the vendor dump, enabled or not. */
#define MW_ESMART_WRITES        12u
MW_HC_INLINE unsigned MwEsmartWrites(unsigned Esmart, unsigned Vp, unsigned W, unsigned H, unsigned Pitch,
                                     mwh_u32 Addr, MW_REGW *Out)
{
    static const mwh_u8 bus[4] = { 0, 0, 1, 1 };
    static const mwh_u8 yrid[4] = { 0x10, 0x12, 0x0A, 0x0C };
    static const mwh_u8 uvrid[4] = { 0x11, 0x13, 0x0B, 0x0D };
    mwh_u32 b = MW_ESMART_BASE(Esmart & 3);
    mwh_u32 size = ((mwh_u32)H - 1) << 16 | (((mwh_u32)W - 1) & 0xFFFF);
    unsigned n = 0;

    Out[n].Off = b + MW_ESMART_PORT_SEL;   Out[n++].Val = Vp & 3;
    Out[n].Off = b + MW_ESMART_DLY_NUM;    Out[n++].Val = 0;
    Out[n].Off = b + MW_ESMART_AXI_CTRL;   Out[n++].Val = 0x00010000u | (mwh_u32)bus[Esmart & 3] << 1;
    Out[n].Off = b + MW_ESMART_CTRL1;      Out[n++].Val = (mwh_u32)yrid[Esmart & 3] << 4 | (mwh_u32)uvrid[Esmart & 3] << 12;
    Out[n].Off = b + MW_ESMART_ALPHA_MAP;  Out[n++].Val = 0xFFFFFFFFu;
    Out[n].Off = b + MW_ESMART_SCL_CTRL;   Out[n++].Val = 0;
    Out[n].Off = b + MW_ESMART_SCL_FACTOR; Out[n++].Val = 0x10001000u;
    Out[n].Off = b + MW_ESMART_VIR;        Out[n++].Val = Pitch / 4;
    Out[n].Off = b + MW_ESMART_YRGB_MST;   Out[n++].Val = Addr;
    Out[n].Off = b + MW_ESMART_ACT_INFO;   Out[n++].Val = size;
    Out[n].Off = b + MW_ESMART_DSP_INFO;   Out[n++].Val = size;
    Out[n].Off = b + MW_ESMART_DSP_ST;     Out[n++].Val = 0;
    return n;
}

/* The window's enable, written after everything else (Vop2SetSmartWin
 * enables last): REGION0_CTRL with format 0 (ARGB8888) and EN, or 0. */
MW_HC_INLINE MW_REGW MwEsmartEnable(unsigned Esmart, int On)
{
    MW_REGW w;
    w.Off = MW_ESMART_BASE(Esmart & 3) + MW_ESMART_REGION0_CTRL;
    w.Val = On ? 1u : 0u;
    return w;
}

/* Layer selection ids by port (mainline rk3576_vop_win_data layer_sel_id),
 * 0xF where the window cannot go. */
MW_HC_INLINE unsigned MwEsmartLayerId(unsigned Esmart, unsigned Vp)
{
    static const mwh_u8 id[4][3] = {
        { 2, 0xF, 0 },          /* Esmart0 */
        { 0xF, 2, 1 },          /* Esmart1 */
        { 3, 0xF, 2 },          /* Esmart2 */
        { 0xF, 3, 3 },          /* Esmart3 */
    };
    return (Esmart < 4 && Vp < 3) ? id[Esmart][Vp] : 0xFu;
}

#define MW_OVL_CTRL(vp)         (0x600u + (mwh_u32)(vp) * 0x100u)
#define MW_OVL_LAYER_SEL(vp)    (0x604u + (mwh_u32)(vp) * 0x100u)
#define MW_OVL_MIX0(vp)         (0x620u + (mwh_u32)(vp) * 0x100u)
#define MW_OVL_BG_MIX_CTRL(vp)  (0x670u + (mwh_u32)(vp) * 0x100u)

/* A port's overlay with one layer, Esmart at zpos 0: RGB overlay, the
 * layer selection, the three mixers with the firmware's values, BG_DLY.
 * Layer 0xF: the port's layers all off (a port parked). */
#define MW_OVL_WRITES           15u
MW_HC_INLINE unsigned MwOvlWrites(unsigned Vp, unsigned LayerId, MW_REGW *Out)
{
    static const mwh_u32 mix[4] = { 0x00FF01A1u, 0x00FF0060u, 0x00000020u, 0x00000074u };
    unsigned n = 0;

    Out[n].Off = MW_OVL_CTRL(Vp);      Out[n++].Val = 0;
    Out[n].Off = MW_OVL_LAYER_SEL(Vp); Out[n++].Val = 0xFFF0u | (LayerId & 0xF);
    for (unsigned m = 0; m < 3; m++)
        for (unsigned k = 0; k < 4; k++) {
            Out[n].Off = MW_OVL_MIX0(Vp) + m * 0x10u + k * 4u;
            Out[n++].Val = mix[k];
        }
    Out[n].Off = MW_OVL_BG_MIX_CTRL(Vp);
    Out[n++].Val = (Vp == 0 ? 20u : 16u) << 24;
    return n;
}

/* ---- the port's pixel clock ---- */

#define MW_CRU_CLKSEL(n)        (0x300u + (mwh_u32)(n) * 4u)
#define MW_CRU_GATE(n)          (0x800u + (mwh_u32)(n) * 4u)
#define MW_DCLK_GPLL            0u
#define MW_DCLK_CPLL            1u
#define MW_DCLK_VPLL            2u

/* The divider for Pixel kHz from Parent kHz, rounded up so the clock is
 * never above the mode's (Vop2IfConfig: (1000000 + clock - 1) / clock with
 * CPLL taken as 1 GHz), 1 to 256. 0 for no clock. */
MW_HC_INLINE unsigned MwDclkDiv(mwh_u32 ParentKhz, mwh_u32 PixelKhz)
{
    unsigned long long d;

    if (ParentKhz == 0 || PixelKhz == 0)
        return 0;
    d = ((unsigned long long)ParentKhz + PixelKhz - 1) / PixelKhz;
    if (d < 1)
        d = 1;
    if (d > 256)
        d = 256;
    return (unsigned)d;
}

/* dclk_vp<n>_src = Parent / Div and DCLK_VP<n> on it, with both gated
 * across the change: the same four steps as hdmi.c's DclkToCru for VP0
 * (gate, DCLK_VPn back on its source, the source's mux and divider,
 * ungate). Hiword-masked writes. */
#define MW_DCLK_WRITES          5u      /* 4 on VP0, where both gates are in one register */
MW_HC_INLINE unsigned MwDclkWrites(unsigned Vp, unsigned Parent, unsigned Div, MW_REGW *Out)
{
    /* source select register, source gate (con, bit), DCLK mux bit in
     * CLKSEL_CON147, DCLK gate (con, bit) */
    static const mwh_u8 sel[3] = { 145, 146, 147 };
    static const mwh_u8 srcGate[3][2] = { { 61, 10 }, { 61, 11 }, { 61, 12 } };
    static const mwh_u8 mux[3] = { 11, 12, 13 };
    static const mwh_u8 dclkGate[3][2] = { { 61, 13 }, { 62, 0 }, { 62, 1 } };
    unsigned n = 0;

    if (Vp > 2 || Div < 1 || Div > 256)
        return 0;
    Out[n].Off = MW_CRU_GATE(dclkGate[Vp][0]);
    Out[n++].Val = (1u << dclkGate[Vp][1]) << 16 | 1u << dclkGate[Vp][1];
    Out[n].Off = MW_CRU_CLKSEL(147);
    Out[n++].Val = (1u << mux[Vp]) << 16;
    Out[n].Off = MW_CRU_CLKSEL(sel[Vp]);
    Out[n++].Val = 0x7FFu << 16 | (Parent & 7) << 8 | (Div - 1);
    if (srcGate[Vp][0] == dclkGate[Vp][0]) {
        Out[n].Off = MW_CRU_GATE(srcGate[Vp][0]);
        Out[n++].Val = ((1u << srcGate[Vp][1]) | (1u << dclkGate[Vp][1])) << 16;
    } else {
        Out[n].Off = MW_CRU_GATE(srcGate[Vp][0]);
        Out[n++].Val = (1u << srcGate[Vp][1]) << 16;
        Out[n].Off = MW_CRU_GATE(dclkGate[Vp][0]);
        Out[n++].Val = (1u << dclkGate[Vp][1]) << 16;
    }
    return n;
}

/* The order a commit binds its sources in (hpd.c DualBind), from each
 * source's target (MwDualMapN): first every source without a path, then
 * the others, each group by source number. A source losing its path lets
 * go of its window before another source is put on it, so nothing left of
 * the old binding (a flip, a window put back on its framebuffer) can land
 * in the window the other source has now. Sources entries in Order. */
MW_HC_INLINE void MwDualBindOrder(const mwh_u8 *Tgt, unsigned Sources, mwh_u8 *Order)
{
    unsigned k = 0;

    for (unsigned s = 0; s < Sources; s++)
        if (Tgt[s] == MW_DUAL_NONE)
            Order[k++] = (mwh_u8)s;
    for (unsigned s = 0; s < Sources; s++)
        if (Tgt[s] != MW_DUAL_NONE)
            Order[k++] = (mwh_u8)s;
}

/* ---- an extra source's vsync ----
 *
 * The target an extra source's vsync is reported on (command.c SyncVsync),
 * from one reading of its Active and Target: DualBind changes them from
 * another processor, and a source losing its path goes Active 0, Target
 * MW_DUAL_NONE, so two separate reads could see Active 1 with Target
 * MW_DUAL_NONE. MW_DUAL_NONE: report nothing (inactive, or not one of the
 * Targets the adapter has). */
MW_HC_INLINE unsigned MwDualVsyncTarget(int Active, unsigned Target, unsigned Targets)
{
    return (Active && Target < Targets) ? Target : MW_DUAL_NONE;
}

/* ---- the clone's second vsync ----
 *
 * HdmiDuplicate: source 0 drives two targets, the panel (Src0Tgt) and the
 * clone's second display (CloneTgt). A display controller in clone mode
 * raises a vsync on every CRTC, each reported with its own target, and
 * dxgkrnl may complete the source's flip from the vsync of the path it
 * holds primary, which need not be the panel's. With the panel's alone a
 * flip of the clone's source never retired (board 2026-12-21: Per_Flips 1,
 * then a TDR with the GPU idle, six times, 0x116). So each emulated vsync
 * of source 0 is reported on the clone's second target too, from one
 * reading of Clone and CloneTgt. MW_DUAL_NONE: none (no clone, a target
 * the adapter does not have, the panel's own, or one an extra source is
 * reporting on: S2Active, S2Tgt). */
MW_HC_INLINE unsigned MwCloneVsyncTarget(int Clone, unsigned CloneTgt, unsigned Src0Tgt, int S2Active,
                                         unsigned S2Tgt, unsigned Targets)
{
    if (!Clone || CloneTgt >= Targets || CloneTgt == Src0Tgt || (S2Active && S2Tgt == CloneTgt))
        return MW_DUAL_NONE;
    return CloneTgt;
}

/* ---- which source a primary belongs to ---- */

typedef struct _MW_DUAL_SRCSIZE {
    int Active;
    unsigned W, H;
} MW_DUAL_SRCSIZE;

/* By its size: the committed source mode it has. The runtime does not say
 * which source a primary is for when the UMD creates it, and DescribeAllocation
 * has to report that source's refresh rate. Both sources of the same size,
 * or neither: source 0, which is what the single-source driver answers. */
MW_HC_INLINE unsigned MwDualSourceOf(unsigned W, unsigned H, const MW_DUAL_SRCSIZE S[MW_DUAL_SOURCES])
{
    int m0 = S[0].Active && S[0].W == W && S[0].H == H;
    int m1 = S[1].Active && S[1].W == W && S[1].H == H;

    return (m1 && !m0) ? 1u : 0u;
}

/* The same for N sources (at most MW_DUAL_SOURCES_MAX): the one source
 * other than 0 that has the size, when source 0 does not; else 0. */
MW_HC_INLINE unsigned MwDualSourceOfN(unsigned W, unsigned H, const MW_DUAL_SRCSIZE *S, unsigned N)
{
    unsigned hit = 0, hits = 0;

    if (S[0].Active && S[0].W == W && S[0].H == H)
        return 0;
    for (unsigned i = 1; i < N && i < MW_DUAL_SOURCES_MAX; i++)
        if (S[i].Active && S[i].W == W && S[i].H == H) {
            hit = i;
            hits++;
        }
    return hits == 1 ? hit : 0u;
}

/* ---- HdmiDuplicate (RK3588): one source on the panel and one more ----
 *
 * The clone MwDualCheck refuses, allowed when it is exactly the panel and
 * one other target on one source, that other path not rotated (it shows
 * the desktop upright, scaled: rk3588_hdmi_calc.h MwR88CloneScale). */
MW_HC_INLINE int MwDualCloneOk(const MW_DUAL_PATH *P, unsigned N)
{
    unsigned panel;

    if (N != 2 || P[0].Src != P[1].Src || P[0].Tgt == P[1].Tgt)
        return 0;
    if (P[0].Tgt == MW_DUAL_PANEL)
        panel = 0;
    else if (P[1].Tgt == MW_DUAL_PANEL)
        panel = 1;
    else
        return 0;
    return P[panel ^ 1].RotIdentity != 0;
}

/* By the source the runtime created it for, when that is known (IdPlus1:
 * VidPnSourceId + 1, 0 not known): that source while it has a path, else
 * 0 as for a size no active source has. Not known (a primary the UMD
 * created): by size, MwDualSourceOfN. */
MW_HC_INLINE unsigned MwDualSourceOfId(unsigned IdPlus1, unsigned W, unsigned H, const MW_DUAL_SRCSIZE *S,
                                       unsigned N)
{
    if (IdPlus1 != 0) {
        unsigned src = IdPlus1 - 1;
        return (src != 0 && src < N && src < MW_DUAL_SOURCES_MAX && S[src].Active) ? src : 0u;
    }
    return MwDualSourceOfN(W, H, S, N);
}

/* ---- the refresh rate a primary describes ----
 *
 * dxgkrnl lets a source flip only to a primary whose DescribeAllocation
 * matches the mode it has, refresh rate included: a primary that does not
 * is created, described, turned off and destroyed again, and DWM never
 * flips (board 2026-11-22 at 59.998 Hz against 60/1; board 2026-12-21 in
 * Duplicate, panel and HDMI on one source). A source with one target has
 * that target's rate. The clone's source (HdmiDuplicate) has two targets
 * at two rates, the panel's and the second display's, and dxgkrnl's rate
 * for the source is one of them; the driver is not told which.
 *
 * So memory.c MwDescribeAllocation reports, for a primary of the clone's
 * source: the rate dxgkrnl created it with, when it is dxgkrnl's shared
 * primary (Own); else the rate dxgkrnl last created that source's shared
 * primary with (SrcShared); else the committed target's, the panel's.
 * Every other source keeps the committed target's rate, as board-tested.
 * Each argument: that rate is known (numerator and denominator not 0). */
#define MW_DESC_REF_OWN         0u
#define MW_DESC_REF_SRC         1u
#define MW_DESC_REF_COMMITTED   2u

MW_HC_INLINE unsigned MwDescRefPick(int Clone, int Own, int SrcShared)
{
    if (Clone && Own)
        return MW_DESC_REF_OWN;
    if (Clone && SrcShared)
        return MW_DESC_REF_SRC;
    return MW_DESC_REF_COMMITTED;
}

/* Two refresh rates the same (N1 / D1 == N2 / D2, denominators not 0). */
MW_HC_INLINE int MwRefSame(unsigned long long N1, unsigned long long D1, unsigned long long N2,
                           unsigned long long D2)
{
    return D1 != 0 && D2 != 0 && N1 * D2 == N2 * D1;
}

/* MwDualSourceOfId with the sources' committed refresh rates (Num / Den,
 * N entries, 0 / 0 not known), for a primary the UMD created without its
 * source (an older UMD): of several extra sources with the primary's size
 * the first, when they all have one rate, since that rate is then the
 * one DescribeAllocation must give whichever of them it is. Board
 * 2026-12-21, the panel, HDMI and DP at 2560x1440 each in Extend: by size
 * alone such a primary fell back to source 0, was described at the
 * panel's rate, and DWM created, turned off and destroyed primaries of
 * sources 1 and 2 (Per_PrimCreates 1200, Per2_VisOff and Per3_VisOff 590)
 * until Windows gave up on the topology. *Ambig (may be NULL): set to 1
 * when more than one extra source has the size. */
MW_HC_INLINE unsigned MwDualSourceOfIdRef(unsigned IdPlus1, unsigned W, unsigned H, const MW_DUAL_SRCSIZE *S,
                                          unsigned N, const mwh_u32 *Num, const mwh_u32 *Den, int *Ambig)
{
    unsigned first = 0, hits = 0, same = 1;

    if (Ambig != 0)
        *Ambig = 0;
    if (IdPlus1 != 0)
        return MwDualSourceOfId(IdPlus1, W, H, S, N);
    if (S[0].Active && S[0].W == W && S[0].H == H)
        return 0;
    for (unsigned i = 1; i < N && i < MW_DUAL_SOURCES_MAX; i++)
        if (S[i].Active && S[i].W == W && S[i].H == H) {
            if (hits == 0)
                first = i;
            else if (!MwRefSame(Num[i], Den[i], Num[first], Den[first]))
                same = 0;
            hits++;
        }
    if (hits > 1 && Ambig != 0)
        *Ambig = 1;
    if (hits == 1 || (hits > 1 && same))
        return first;
    return 0;
}
