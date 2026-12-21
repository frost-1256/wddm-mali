/* SPDX-License-Identifier: GPL-2.0 */
/*
 * DisplayPort over USB-C (UsbcDp, docs/USBC-DP.md): the DW DP controller
 * (DP0), the DP half of the USBDP PHY and VOP2 VP1, for a second display
 * next to HDMI on VP0. Off unless the UsbcDp Device Parameter is 1, and
 * then only on an HDMI boot whose firmware entered DisplayPort Alt Mode
 * (edk2-rk3576 docs/usbc-dp.md, setup option "USB-C DisplayPort"); the
 * firmware leaves PD_VO1 up, the controller's clocks on, two DP lanes
 * muxed and enabled in the PHY and the controller's HPD forced high.
 *
 * What runs here is what mainline Linux runs in dw-dp.c and in
 * phy-rockchip-usbdp.c's DP phy_configure, polled: AUX (native and I2C over
 * AUX for the EDID), link training (clock recovery, channel equalisation,
 * rate fallback), the video stream; and VP1 with Esmart1, dclk_vp1 from
 * VPLL. Every register value comes from dp_calc.h, which tests/dp-host
 * checks. NOT RUN ON HARDWARE.
 *
 * The RK3588 (D->R88, rk3588_dp_calc.h, at the end of this file): DP0 at
 * 0xFDE50000 in quad pixel mode, PHY0's PMA and VO0 GRF, the lanes the
 * firmware muxed (two or four), VP1 through Esmart1 with dclk_vop1 from
 * GPLL or CPLL. AUX, EDID, training and the video registers are shared.
 *
 * Locking: every function here runs at PASSIVE_LEVEL with the caller
 * holding HwLock (hpd.c), as the HDMI mode sets do.
 */
#include "maliwddm.h"
#include "dp_calc.h"

#define PA_DP_PMU_REPAIR        0x570u
#define PD_VO1_ON               (1u << 14)
#define CRU_GATE67              0x90Cu
#define CRU_GATE68              0x910u

static __inline void Wr(PUCHAR B, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((PULONG)(B + Off), V);
}

static __inline ULONG Rd(PUCHAR B, ULONG Off)
{
    return READ_REGISTER_ULONG((PULONG)(B + Off));
}

static __inline void Rmw(PUCHAR B, ULONG Off, ULONG Clear, ULONG Set)
{
    Wr(B, Off, (Rd(B, Off) & ~Clear) | Set);
}

static void Us(ULONG U)
{
    KeStallExecutionProcessor(U);
}

static void Ms(ULONG M)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)M * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static PUCHAR MapOne(ULONG Pa, SIZE_T Len)
{
    PHYSICAL_ADDRESS p;
    p.QuadPart = Pa;
    return (PUCHAR)MmMapIoSpaceEx(p, Len, PAGE_READWRITE | PAGE_NOCACHE);
}

/* PD_VO1 up and the controller's bus clock ungated: anything else and a
 * register access is a synchronous external abort. H->Pmu and H->Cru are
 * hdmi.c's mappings. */
static BOOLEAN R88Powered(MW_ADAPTER *A);

static BOOLEAN Powered(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->Dp.R88)
        return R88Powered(A);
    if (H->Pmu == NULL || H->Cru == NULL)
        return FALSE;
    if (!(Rd(H->Pmu, PA_DP_PMU_REPAIR) & PD_VO1_ON))
        return FALSE;
    /* pclk_vo1_root (CON67 bit 3) and pclk_dp0 (CON68 bit 1): 1 is gated */
    return !(Rd(H->Cru, CRU_GATE67) & (1u << 3)) && !(Rd(H->Cru, CRU_GATE68) & (1u << 1));
}

/* ---- AUX ---- */

/* One AUX transaction (dw_dp_aux_transfer), polled: at most 16 bytes.
 * Reply: the sink's answer (0 ACK, 1 NACK, 2 DEFER, 4 I2C NACK, 8 I2C
 * DEFER). */
static NTSTATUS AuxOnce(MW_DP *D, ULONG Type, ULONG Addr, UCHAR *Buf, ULONG Len, ULONG *Reply)
{
    BOOLEAN read = (Type & 1) != 0;
    ULONG st, w;

    *Reply = 0xF;
    if (Len > 16)
        return STATUS_INVALID_PARAMETER;
    if (!read)
        for (ULONG i = 0; i < Len; i += 4) {
            w = 0;
            for (ULONG k = 0; k < 4 && i + k < Len; k++)
                w |= (ULONG)Buf[i + k] << (8 * k);
            Wr(D->Ctl, MW_DP_AUX_DATA0 + i, w);
        }
    Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_AUX_REPLY | MW_DP_GEN_INT_AUX_INVAL);
    Wr(D->Ctl, MW_DP_AUX_CMD, MwAuxCmd(Type, Addr, Len));
    for (w = 0; w < 1000; w++) {
        if (Rd(D->Ctl, MW_DP_GEN_INT) & (MW_DP_GEN_INT_AUX_REPLY | MW_DP_GEN_INT_AUX_INVAL))
            break;
        Us(10);
    }
    if (w == 1000) {
        /* No reply event at all: bit 31 and GENERAL_INTERRUPT as it was. */
        D->AuxLast = 0x80000000u | (Rd(D->Ctl, MW_DP_GEN_INT) & 0xFFFF);
        Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_AUX_REPLY | MW_DP_GEN_INT_AUX_INVAL);
        return STATUS_IO_TIMEOUT;
    }
    Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_AUX_REPLY | MW_DP_GEN_INT_AUX_INVAL);
    st = Rd(D->Ctl, MW_DP_AUX_STATUS);
    D->AuxLast = st;
    if (MW_AUX_TIMEOUT(st))
        return STATUS_IO_TIMEOUT;
    *Reply = MW_AUX_REPLY(st);
    if (read && Len != 0 && *Reply == 0) {
        if (MW_AUX_BYTES(st) == 0 || MW_AUX_BYTES(st) - 1 != Len)
            return STATUS_DEVICE_BUSY;
        for (ULONG i = 0; i < Len; i += 4) {
            w = Rd(D->Ctl, MW_DP_AUX_DATA0 + i);
            for (ULONG k = 0; k < 4 && i + k < Len; k++)
                Buf[i + k] = (UCHAR)(w >> (8 * k));
        }
    }
    return STATUS_SUCCESS;
}

/* The DRM core's retries: native up to 32 times 500 us apart (a timeout
 * retried at once), I2C NACK final, DEFER of either kind retried. Tries
 * 1 for a quick presence check. */
static NTSTATUS Aux(MW_DP *D, ULONG Type, ULONG Addr, UCHAR *Buf, ULONG Len, ULONG Tries)
{
    NTSTATUS st = STATUS_IO_TIMEOUT;
    ULONG reply;

    for (ULONG t = 0; t < Tries; t++) {
        st = AuxOnce(D, Type, Addr, Buf, Len, &reply);
        if (st == STATUS_IO_TIMEOUT)
            continue;
        if (NT_SUCCESS(st) && reply == 0)
            return STATUS_SUCCESS;
        if (NT_SUCCESS(st) && (reply == 1 || reply == 4))
            return STATUS_DEVICE_PROTOCOL_ERROR;
        Us(500);
    }
    D->AuxFails++;
    return NT_SUCCESS(st) ? STATUS_IO_DEVICE_ERROR : st;
}

static NTSTATUS DpcdRead(MW_DP *D, ULONG Addr, UCHAR *Buf, ULONG Len)
{
    for (ULONG o = 0; o < Len; o += 16) {
        NTSTATUS st = Aux(D, MW_AUX_NATIVE_READ, Addr + o, Buf + o, min(16, Len - o), 32);
        if (!NT_SUCCESS(st))
            return st;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DpcdWrite(MW_DP *D, ULONG Addr, const UCHAR *Buf, ULONG Len)
{
    UCHAR b[16];

    for (ULONG o = 0; o < Len; o += 16) {
        ULONG n = min(16, Len - o);
        NTSTATUS st;
        RtlCopyMemory(b, Buf + o, n);
        st = Aux(D, MW_AUX_NATIVE_WRITE, Addr + o, b, n, 32);
        if (!NT_SUCCESS(st))
            return st;
    }
    return STATUS_SUCCESS;
}

static NTSTATUS DpcdW1(MW_DP *D, ULONG Addr, UCHAR V)
{
    return DpcdWrite(D, Addr, &V, 1);
}

/* EDID block Block (128 bytes) over I2C-over-AUX: the segment pointer
 * (0x30) for blocks 2 and 3, the offset, 16-byte reads with MOT, an
 * address-only read to stop (drm_do_get_edid's transfers as
 * drm_dp_i2c_xfer splits them). */
static NTSTATUS EdidBlock(MW_DP *D, ULONG Block, UCHAR *Out)
{
    UCHAR seg = (UCHAR)(Block / 2), off = (UCHAR)((Block & 1) * 128);
    NTSTATUS st = STATUS_SUCCESS;

    if (seg != 0)
        st = Aux(D, MW_AUX_I2C_WRITE | MW_AUX_I2C_MOT, 0x30, &seg, 1, 8);
    if (NT_SUCCESS(st))
        st = Aux(D, MW_AUX_I2C_WRITE | MW_AUX_I2C_MOT, 0x50, &off, 1, 8);
    for (ULONG o = 0; NT_SUCCESS(st) && o < 128; o += 16)
        st = Aux(D, MW_AUX_I2C_READ | MW_AUX_I2C_MOT, 0x50, Out + o, 16, 8);
    (void)Aux(D, MW_AUX_I2C_READ, 0x50, NULL, 0, 2);
    return st;
}

static BOOLEAN EdidOk(const UCHAR *E)
{
    static const UCHAR hdr[8] = { 0, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0xFF, 0 };
    UCHAR sum = 0;

    for (ULONG i = 0; i < 128; i++)
        sum = (UCHAR)(sum + E[i]);
    return sum == 0 && RtlCompareMemory(E, hdr, 8) == 8;
}

/* ---- the PHY's DP half (phy-rockchip-usbdp.c rk_udphy_dp_phy_configure) ---- */

/* The link rate: DP_CMN_RSTN low, TX_LINK_BW, no SSC, DP_CMN_RSTN high,
 * the ROPLL's lock; with the controller's PHY interface in P3 around it
 * and the lanes and transmitters set after (dw_dp_phy_configure). */
static NTSTATUS PhyRate(MW_DP *D, ULONG Rate)
{
    ULONG bw = MwUdphyBw(Rate), v = 0;

    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, MW_DP_PHYIF_PD_MASK, MW_DP_PHYIF_PD(3));
    Rmw(D->Pma, MW_UDPHY_DP_RSTN, MW_UDPHY_DP_CMN_RSTN, 0);
    Rmw(D->Pma, MW_UDPHY_DP_LINK, 3u << 5, bw << 5);
    Rmw(D->Pma, MW_UDPHY_SSC_EN, 1u << 1, 0);
    Rmw(D->Pma, MW_UDPHY_DP_RSTN, 0, MW_UDPHY_DP_CMN_RSTN);
    for (ULONG i = 0; i < 100; i++) {
        v = Rd(D->Pma, MW_UDPHY_ROPLL_DONE);
        if ((v & 3) == 3)
            break;
        Us(10);
    }
    D->RopllDone = v;
    if ((v & 3) != 3)
        return STATUS_DEVICE_NOT_READY;
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 3u << 6, MW_DP_PHYIF_LANES(D->Lanes));
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, MW_DP_PHYIF_PD_MASK, MW_DP_PHYIF_PD(0));
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 0xFu << 8, MW_DP_PHYIF_XMIT(D->Lanes));
    return STATUS_SUCCESS;
}

/* Swing and pre-emphasis on every lane's pad, then the same to the sink
 * (dw_dp_link_train_update_vs_emph). */
static NTSTATUS UpdateDrive(MW_DP *D, ULONG Rate)
{
    ULONG bw = MwUdphyBw(Rate);
    UCHAR set[4];

    for (ULONG l = 0; l < D->Lanes; l++) {
        ULONG pad = D->Pad[l];
        UCHAR drv[4];
        Rmw(D->Pma, MW_UDPHY_TX_CLK(pad), 1u << 1, MwUdphyTxClkInv(bw) ? 1u << 1 : 0);
        MwUdphyDrive(bw, D->Train.Vs[l], D->Train.Pe[l], drv);
        for (ULONG i = 0; i < 4; i++)
            Wr(D->Pma, MW_UDPHY_TX_DRV(pad, i), drv[i]);
        set[l] = MwDpLaneSet(&D->Train, l);
    }
    return DpcdWrite(D, MW_DPCD_LANE0_SET, set, D->Lanes);
}

static NTSTATUS SetPattern(MW_DP *D, ULONG Tps)
{
    Rmw(D->Ctl, MW_DP_CCTL, MW_DP_CCTL_SCRAMBLE_DIS, (Tps != 0 && Tps != 4) ? MW_DP_CCTL_SCRAMBLE_DIS : 0);
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 0xF, MW_DP_PHYIF_TPS(Tps));
    return DpcdW1(D, MW_DPCD_TRAINING_PAT, MwDpPatternDpcd(Tps));
}

/* One full training at Rate (dw_dp_link_configure, _clock_recovery,
 * _channel_equalization). Trace: Dp_TrainStep (1 configure, 2 clock
 * recovery, 3 equalisation, 4 done) and Dp_TrainStatus (the last 0x202..
 * 0x205). */
static NTSTATUS TrainAt(MW_ADAPTER *A, MW_DP *D, ULONG Rate)
{
    UCHAR s[6] = { 0 }, b[2];
    NTSTATUS st;
    ULONG same = 0, it, eq;
    BOOLEAN cr = FALSE, ok = FALSE;

    MwLog(A, L"Dp_TrainStep", 1);
    st = PhyRate(D, Rate);
    if (!NT_SUCCESS(st)) {
        MwLog(A, L"Dp_Ropll", D->RopllDone);
        return st;
    }
    Rmw(D->Ctl, MW_DP_CCTL, MW_DP_CCTL_ENH_FRAME, D->Caps.Enhanced ? MW_DP_CCTL_ENH_FRAME : 0);
    b[0] = (UCHAR)MwDpBwOfRate(Rate);
    b[1] = (UCHAR)(D->Lanes | (D->Caps.Enhanced ? 0x80 : 0));
    st = DpcdWrite(D, MW_DPCD_LINK_BW_SET, b, 2);
    b[0] = 0;                                   /* no spread: the ROPLL's SSC is off */
    b[1] = D->Caps.Coding8b10b ? 1 : 0;
    if (NT_SUCCESS(st))
        st = DpcdWrite(D, MW_DPCD_DOWNSPREAD, b, 2);
    if (!NT_SUCCESS(st))
        return st;
    RtlZeroMemory(&D->Train, sizeof(D->Train));

    MwLog(A, L"Dp_TrainStep", 2);
    st = SetPattern(D, 1);
    for (it = 0; NT_SUCCESS(st) && it < 40; it++) {
        st = UpdateDrive(D, Rate);
        if (!NT_SUCCESS(st))
            break;
        Us(MwDpCrDelayUs(&D->Caps));
        st = DpcdRead(D, MW_DPCD_LANE01_STATUS, s, 6);
        if (!NT_SUCCESS(st))
            break;
        if (MwDpCrOk(s, D->Lanes)) {
            cr = TRUE;
            break;
        }
        if (!MwDpAdjust(s, D->Lanes, &D->Train)) {
            if (++same == 5)
                break;
        } else {
            same = 0;
        }
    }

    if (NT_SUCCESS(st) && cr) {
        MwLog(A, L"Dp_TrainStep", 3);
        eq = MwDpEqPattern(&D->Caps);
        st = SetPattern(D, eq);
        for (it = 1; NT_SUCCESS(st) && it < 5; it++) {
            st = UpdateDrive(D, Rate);
            if (!NT_SUCCESS(st))
                break;
            Us(MwDpEqDelayUs(&D->Caps));
            st = DpcdRead(D, MW_DPCD_LANE01_STATUS, s, 6);
            if (!NT_SUCCESS(st))
                break;
            if (!MwDpCrOk(s, D->Lanes))
                break;
            if (MwDpEqOk(s, D->Lanes)) {
                ok = TRUE;
                break;
            }
            (void)MwDpAdjust(s, D->Lanes, &D->Train);
        }
    }
    (void)SetPattern(D, 0);
    MwLog(A, L"Dp_TrainStatus", (ULONG)s[0] | (ULONG)s[1] << 8 | (ULONG)s[2] << 16 | (ULONG)s[3] << 24);
    MwLog(A, L"Dp_TrainDrive", (ULONG)D->Train.Vs[0] | (ULONG)D->Train.Pe[0] << 4 |
                               (ULONG)D->Train.Vs[1] << 8 | (ULONG)D->Train.Pe[1] << 12);
    if (D->Lanes == 4)
        MwLog(A, L"Dp_TrainDrive23", (ULONG)D->Train.Vs[2] | (ULONG)D->Train.Pe[2] << 4 |
                                     (ULONG)D->Train.Vs[3] << 8 | (ULONG)D->Train.Pe[3] << 12);
    if (!NT_SUCCESS(st))
        return st;
    if (!ok)
        return STATUS_LINK_FAILED;
    MwLog(A, L"Dp_TrainStep", 4);
    return STATUS_SUCCESS;
}

/* The fastest rate the sink takes (at most HBR2) that trains and carries
 * T, stepping down as dw_dp_link_downgrade does. */
static NTSTATUS Train(MW_ADAPTER *A, MW_DP *D, const MW_TIMING *T)
{
    NTSTATUS st = STATUS_LINK_FAILED;

    for (ULONG r = MwDpStartRate(&D->Caps); r != 0; r = MwDpLowerRate(r)) {
        if (!MwDpLinkCarries(T->Clock, r, D->Lanes))
            break;
        st = TrainAt(A, D, r);
        MwLog(A, L"Dp_TrainRate", r / 1000 | ((ULONG)st & 0xFFFF) << 16);
        if (NT_SUCCESS(st)) {
            D->Rate = r;
            return st;
        }
        D->TrainFails++;
    }
    D->Rate = 0;
    return st;
}

/* ---- start, presence ---- */

static const struct {
    SIZE_T Field;
    ULONG Pa;
    SIZE_T Len;
} DpRegions[] = {
    { FIELD_OFFSET(MW_DP, Ctl), MW_DP_PA, MW_DP_SIZE },
    { FIELD_OFFSET(MW_DP, Pma), MW_UDPHY_PMA_PA, MW_UDPHY_PMA_SIZE },
    { FIELD_OFFSET(MW_DP, Grf), MW_VO1_GRF_PA, PAGE_SIZE },
};

static const struct {
    SIZE_T Field;
    ULONG Pa;
    SIZE_T Len;
} R88DpRegions[] = {
    { FIELD_OFFSET(MW_DP, Ctl), R88D_PA_DP0, R88D_DP_SIZE },
    { FIELD_OFFSET(MW_DP, Pma), R88D_PA_PMA, R88D_PMA_SIZE },
    { FIELD_OFFSET(MW_DP, Grf), R88D_PA_VO0_GRF, PAGE_SIZE },
};

void MwDpUnmap(MW_ADAPTER *A)
{
    MW_DP *D = &A->Hdmi.Dp;

    for (ULONG i = 0; i < ARRAYSIZE(DpRegions); i++) {
        PUCHAR *va = (PUCHAR *)((PUCHAR)D + DpRegions[i].Field);
        SIZE_T len = D->R88 ? R88DpRegions[i].Len : DpRegions[i].Len;
        if (*va != NULL) {
            MmUnmapIoSpace(*va, len);
            *va = NULL;
        }
    }
}

static BOOLEAN R88DpStart(MW_ADAPTER *A);
static NTSTATUS R88DpModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch);
static void R88DpPark(MW_ADAPTER *A);

/* What the firmware left (Dp_Fw: LANE_MUX_EN << 16 | VO1_GRF_SOC_CON0's
 * low 16 bits), the lanes found (Dp_Pads), the controller's HPD state
 * (Dp_HpdStatus), the sink's DPCD (Dp_Caps*), the EDID and the modes.
 * TRUE: a DP sink to report. From MwHpdStart, before the children are
 * counted. */
BOOLEAN MwDpStart(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    UCHAR dpcd[16];
    ULONG mux, grf, n;
    NTSTATUS st;

    D->Present = FALSE;
    D->Lanes = MW_DP_LANES;
    D->R88 = H->R88;
    if (D->R88)
        return R88DpStart(A);
    if (!Powered(A)) {
        MwLog(A, L"Dp_Off", 1);                 /* the firmware did not power PD_VO1 */
        return FALSE;
    }
    for (ULONG i = 0; i < ARRAYSIZE(DpRegions); i++) {
        PUCHAR *va = (PUCHAR *)((PUCHAR)D + DpRegions[i].Field);
        if (*va == NULL)
            *va = MapOne(DpRegions[i].Pa, DpRegions[i].Len);
        if (*va == NULL) {
            MwLog(A, L"Dp_Off", 2);
            MwDpUnmap(A);
            return FALSE;
        }
    }
    mux = Rd(D->Pma, MW_UDPHY_LANE_MUX_EN) & 0xFF;
    grf = Rd(D->Grf, MW_VO1_GRF_SOC_CON0) & 0xFFFF;
    MwLog(A, L"Dp_Fw", mux << 16 | grf);
    n = MwDpLanePads(mux, grf, D->Pad);
    MwLog(A, L"Dp_Pads", n | (ULONG)D->Pad[0] << 8 | (ULONG)D->Pad[1] << 16);
    if (n != MW_DP_LANES || !(grf & MW_VO1_HPD_SEL) || !(grf & MW_VO1_HPD_CFG) ||
        !(Rd(D->Pma, MW_UDPHY_DP_RSTN) & MW_UDPHY_DP_INIT_RSTN)) {
        MwLog(A, L"Dp_Off", 3);                 /* no alt mode from the firmware */
        return FALSE;
    }

    /* dw_dp_init_hw: no automatic fast link training, AUX reply events. */
    Rmw(D->Ctl, MW_DP_CCTL, MW_DP_CCTL_FAST_LT, 0);
    Rmw(D->Ctl, MW_DP_GEN_INT_EN, 0, MW_DP_GEN_INT_AUX_REPLY);
    MwLog(A, L"Dp_HpdStatus", Rd(D->Ctl, MW_DP_HPD_STATUS));

    st = DpcdRead(D, MW_DPCD_REV, dpcd, 16);
    if (NT_SUCCESS(st) && (dpcd[0x0E] & 0x80)) {
        UCHAR ext[16];
        if (NT_SUCCESS(DpcdRead(D, MW_DPCD_EXT_CAPS, ext, 16)))
            RtlCopyMemory(dpcd, ext, 14);       /* the extended caps, keeping 0x00E/0x00F */
    }
    MwLog(A, L"Dp_CapsStatus", (ULONG)st);
    if (!NT_SUCCESS(st))
        return FALSE;
    RtlCopyMemory(D->Dpcd, dpcd, sizeof(D->Dpcd));
    MwDpCaps(dpcd, &D->Caps);
    MwLog(A, L"Dp_Caps0", (ULONG)dpcd[0] | (ULONG)dpcd[1] << 8 | (ULONG)dpcd[2] << 16 | (ULONG)dpcd[3] << 24);
    MwLog(A, L"Dp_Caps5", (ULONG)dpcd[5] | (ULONG)dpcd[6] << 8 | (ULONG)dpcd[0x0E] << 16);
    if (D->Caps.MaxLanes < MW_DP_LANES) {
        MwLog(A, L"Dp_Off", 4);                 /* a one-lane sink */
        return FALSE;
    }
    D->Present = TRUE;
    (void)MwDpReadEdid(A);
    return TRUE;
}

/* The EDID and the modes from it, at the fastest rate the sink takes. */
BOOLEAN MwDpReadEdid(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    UCHAR e[MW_EDID_MAX];
    ULONG len = 0, ext;
    NTSTATUS st;
    MW_TIMING m[MW_HDMI_MODES];
    ULONG n;

    st = EdidBlock(D, 0, e);
    if (NT_SUCCESS(st) && EdidOk(e)) {
        len = 128;
        ext = min((ULONG)e[126], MW_EDID_MAX / 128 - 1);
        for (ULONG b = 1; b <= ext; b++) {
            if (!NT_SUCCESS(EdidBlock(D, b, e + 128 * b)))
                break;
            len += 128;
        }
    }
    MwLog(A, L"Dp_EdidSize", len);
    MwLog(A, L"Dp_EdidStatus", (ULONG)st);
    if (D->R88)
        n = MwR88DpModes(len ? e : NULL, len, MwDpStartRate(&D->Caps), D->Lanes, (mwh_u32)(H->Dp.ResBytes / 4),
                         D->GpllKhz, D->CpllKhz, m, MW_HDMI_MODES);
    else
        n = MwDpModes(len ? e : NULL, len, MwDpStartRate(&D->Caps), (mwh_u32)(D->ResBytes / 4), m, MW_HDMI_MODES);
    if (H->Default60)
        MwHdmiDefaultFirst(m, n);
    KeWaitForSingleObject(&H->StateLock, Executive, KernelMode, FALSE, NULL);
    RtlCopyMemory(D->Edid, e, len);
    D->EdidSize = len;
    RtlCopyMemory(D->Modes, m, n * sizeof(MW_TIMING));
    D->ModeCount = n;
    KeReleaseMutex(&H->StateLock, FALSE);
    MwLog(A, L"Dp_Modes", n);
    if (n != 0)
        MwLog(A, L"Dp_Mode0", (ULONG)m[0].HDisplay << 16 | m[0].VDisplay);
    return len != 0;
}

/* Is a sink there: DPCD SINK_COUNT answers, and a branch device (an
 * adapter, DPCD 0x005 bit 0) has a sink behind it. One AUX attempt. */
BOOLEAN MwDpSinkThere(MW_ADAPTER *A)
{
    MW_DP *D = &A->Hdmi.Dp;
    UCHAR c = 0;
    NTSTATUS st;

    D->PollPow = D->R88 ? MwDpPowerBits(A) : 0;
    if (!D->Present || !Powered(A)) {
        D->PollNt = (ULONG)STATUS_DEVICE_NOT_READY;
        return FALSE;
    }
    st = Aux(D, MW_AUX_NATIVE_READ, MW_DPCD_SINK_COUNT, &c, 1, 2);
    D->PollNt = (ULONG)st;
    if (!NT_SUCCESS(st))
        return FALSE;
    return !(D->Dpcd[5] & 1) || (c & 0xBF) != 0;
}

/* RK3588: why Powered() says no, a bit each: 1 PD_VO0 off, 2 pclk_vo0_root
 * gated, 4 pclk_dp0 gated, 8 PHY0's PMA in reset; 0 all fine. */
ULONG MwDpPowerBits(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG v = 0;

    if (H->Pmu == NULL || H->Cru == NULL)
        return 0x80000000u;
    if (!(Rd(H->Pmu, R88H_PMU_REPAIR_STATUS) & R88D_PD_VO0))
        v |= 1;
    if (Rd(H->Cru, R88H_CRU_GATE(R88D_GATE_VO0)) & R88D_GATE_BUS_VO0)
        v |= 2;
    if (Rd(H->Cru, R88H_CRU_GATE(R88D_GATE_DP0)) & R88D_GATE_BUS_DP0)
        v |= 4;
    if (Rd(H->Cru, R88D_PMA_RST) & R88D_PMA_RST_BIT)
        v |= 8;
    return v;
}

/* RK3588, the sink gone, for the trace: VO0_GRF_CON0 (lanes, AUX polarity,
 * the forced HPD) and DP0's HPD_STATUS, 0xFFFFFFFF when they cannot be
 * read. HwLock held. */
ULONG MwDpGoneState(MW_ADAPTER *A, ULONG *Hpd)
{
    MW_DP *D = &A->Hdmi.Dp;

    *Hpd = 0xFFFFFFFFu;
    if (!D->R88 || !D->Present || !Powered(A))
        return 0xFFFFFFFFu;
    *Hpd = Rd(D->Ctl, MW_DP_HPD_STATUS);
    return Rd(D->Grf, R88D_VO0_GRF_CON0) & 0xFFFF;
}

/* RK3588, for a sink that stopped answering (the DP cable behind the
 * adapter pulled): DP0's gates opened again, then with DP parked the whole
 * controller reset (DW_DP_SOFT_RESET_CTRL CONTROLLER_RESET, as mainline's
 * dw_dp_reset), else only its AUX block; fast link training off and the
 * AUX reply event on again. The mode set programs the rest. HwLock held. */
void MwDpAuxRecover(MW_ADAPTER *A)
{
    MW_DP *D = &A->Hdmi.Dp;

    MW_HDMI *H = &A->Hdmi;
    ULONG bit;

    if (!D->R88 || !D->Present || H->Cru == NULL)
        return;
    /* Gates closed by someone since start: open them again. */
    Wr(H->Cru, R88H_CRU_GATE(R88D_GATE_VO0), R88D_GATE_VO0_MASK << 16);
    Wr(H->Cru, R88H_CRU_GATE(R88D_GATE_DP0), R88D_GATE_DP0_MASK << 16);
    if (!Powered(A))
        return;
    /* Parked (no stream): the whole controller, as mainline's dw_dp_reset
     * after a disable; while a stream runs only the AUX block. */
    bit = D->Live ? (1u << 4) : 1u;
    Rmw(D->Ctl, MW_DP_SOFT_RESET, bit, bit);
    Us(10);
    Rmw(D->Ctl, MW_DP_SOFT_RESET, bit, 0);
    Rmw(D->Ctl, MW_DP_CCTL, MW_DP_CCTL_FAST_LT, 0);
    Rmw(D->Ctl, MW_DP_GEN_INT_EN, 0, MW_DP_GEN_INT_AUX_REPLY);
    Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_AUX_REPLY | MW_DP_GEN_INT_AUX_INVAL);
    D->AuxResets++;
}

/* A sink that came back (maybe another monitor): its DPCD caps read again
 * and, on the RK3588, the lanes to train. TRUE if they answered. Trace:
 * Dp_Caps0, Dp_Lanes. HwLock held. */
BOOLEAN MwDpRefreshCaps(MW_ADAPTER *A)
{
    MW_DP *D = &A->Hdmi.Dp;
    UCHAR dpcd[16];

    if (!D->Present || !Powered(A) || !NT_SUCCESS(DpcdRead(D, MW_DPCD_REV, dpcd, 16)))
        return FALSE;
    if (dpcd[0x0E] & 0x80) {
        UCHAR ext[16];
        if (NT_SUCCESS(DpcdRead(D, MW_DPCD_EXT_CAPS, ext, 16)))
            RtlCopyMemory(dpcd, ext, 14);
    }
    RtlCopyMemory(D->Dpcd, dpcd, sizeof(D->Dpcd));
    MwDpCaps(dpcd, &D->Caps);
    MwLog(A, L"Dp_Caps0", (ULONG)dpcd[0] | (ULONG)dpcd[1] << 8 | (ULONG)dpcd[2] << 16 | (ULONG)dpcd[3] << 24);
    if (D->R88) {
        ULONG l = MwR88DpLanes(D->FwLanes, D->Caps.MaxLanes);
        if (l != 0)
            D->Lanes = l;
        MwLog(A, L"Dp_Lanes", D->Lanes);
    }
    return TRUE;
}

/* ---- VP1 ---- */

static BOOLEAN Vp1Standby(MW_HDMI *H)
{
    Wr(H->Vop, MW_VOP_VP1_INT_CLR, (1u << 6) << 16 | (1u << 6));        /* DSP_HOLD_VALID */
    Wr(H->Vop, MW_VP1_BASE + 0x00, MW_VP_DSP_STANDBY);
    Wr(H->Vop, MW_VOP_CFG_DONE, MwCfgDone(1));
    for (ULONG w = 0; w < 500; w++) {
        if (Rd(H->Vop, MW_VOP_VP1_INT_RAW) & (1u << 6)) {
            Wr(H->Vop, MW_VOP_VP1_INT_CLR, (1u << 6) << 16 | (1u << 6));
            return TRUE;
        }
        Us(100);
    }
    Wr(H->Vop, MW_VOP_VP1_INT_CLR, (1u << 6) << 16 | (1u << 6));
    return FALSE;
}

/* VPLL to V->Khz with dclk_vp1 gated, then dclk_vp1_src = VPLL / Div and
 * DCLK_VP1 on it (dual_calc.h MwDclkWrites). */
static NTSTATUS Vp1Clock(MW_ADAPTER *A, const MW_VPLL *V)
{
    MW_HDMI *H = &A->Hdmi;
    MW_REGW w[MW_VPLL_WRITES > MW_DCLK_WRITES ? MW_VPLL_WRITES : MW_DCLK_WRITES], nw;
    ULONG n, lock = 0;

    Wr(H->Cru, MW_CRU_GATE(62), (1u << 0) << 16 | 1u << 0);           /* DCLK_VP1 gated */
    n = MwVpllWrites(V, w);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Cru, w[i].Off, w[i].Val);
    for (ULONG i = 0; i < 1000; i++) {
        lock = Rd(H->Cru, MW_CRU_VPLL_CON(6));
        if (lock & MW_VPLL_LOCK)
            break;
        Us(10);
    }
    MwLog(A, L"Dp_VpllLock", lock);
    if (!(lock & MW_VPLL_LOCK))
        return STATUS_DEVICE_NOT_READY;
    nw = MwVpllNormal();
    Wr(H->Cru, nw.Off, nw.Val);
    n = MwDclkWrites(1, MW_DCLK_VPLL, V->Div, w);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Cru, w[i].Off, w[i].Val);
    Us(2000);
    return STATUS_SUCCESS;
}

/* DP off and VP1 let go of: the stream, the sink to D3 (best effort), the
 * transmitters, DP0 off its port, VP1 to standby, Esmart1 and VP1's layer
 * off. VPLL and the PHY stay as they are. */
void MwDpPark(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    MW_REGW w[MW_OVL_WRITES], en;
    ULONG n;

    if (!D->Present || !Powered(A) || !MwHdmiPowered(A))
        return;
    if (D->R88) {
        R88DpPark(A);
        return;
    }
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, MW_DP_VIDEO_STREAM_EN, 0);
    Wr(H->Vop, MW_VOP_DP0_IF_CTRL, MW_IF_CFG_DONE_IMD);
    (void)DpcdW1(D, MW_DPCD_SET_POWER, 2);
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 0xFu << 8, 0);
    MwLog(A, L"Dp_ParkHold", Vp1Standby(H));
    en = MwEsmartEnable(MW_DP_ESMART, FALSE);
    Wr(H->Vop, en.Off, en.Val);
    n = MwOvlWrites(1, 0xF, w);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Vop, w[i].Off, w[i].Val);
    Wr(H->Vop, MW_VOP_CFG_DONE, MwCfgDone(1));
    D->Live = FALSE;
    D->Rate = 0;
    RtlZeroMemory(&D->Wire, sizeof(D->Wire));
}

/* DP at T, VP1 scanning out FbAddr (Pitch bytes a line) through Esmart1.
 * Trace: Dp_Step (1 VP1 standby, 2 clock, 3 window, 4 timing, 5 link, 6
 * video, 7 released), Dp_Div, Dp_Vpll, Dp_Video5, Dp_Status. */
NTSTATUS MwDpModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    MW_VP_REGS r;
    MW_VPLL v;
    MW_DP_VIDEO vid;
    MW_REGW w[MW_ESMART_WRITES > MW_OVL_WRITES ? MW_ESMART_WRITES : MW_OVL_WRITES], en;
    ULONG n;
    NTSTATUS st;

    if (!D->Present || !Powered(A) || !MwHdmiPowered(A)) {
        MwLog(A, L"Dp_Status", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    if (D->R88)
        return R88DpModeSet(A, T, FbAddr, Pitch);
    if (!MwVpllFor(T->Clock, &v)) {
        MwLog(A, L"Dp_Status", (ULONG)STATUS_GRAPHICS_INVALID_VIDPN);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    D->ModeSets++;
    MwVpRegsPort(T, FALSE, 1, &r);
    MwLog(A, L"Dp_Vpll", v.M | v.P << 10 | v.S << 16 | v.Div << 20);

    /* The old stream off, the port off DP0, VP1 to standby. */
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, MW_DP_VIDEO_STREAM_EN, 0);
    Wr(H->Vop, MW_VOP_DP0_IF_CTRL, MW_IF_CFG_DONE_IMD);
    MwLog(A, L"Dp_Step", 1);
    MwLog(A, L"Dp_Hold", Vp1Standby(H));

    MwLog(A, L"Dp_Step", 2);
    st = Vp1Clock(A, &v);
    if (!NT_SUCCESS(st))
        goto fail;

    MwLog(A, L"Dp_Step", 3);
    n = MwOvlWrites(1, MwEsmartLayerId(MW_DP_ESMART, 1), w);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Vop, w[i].Off, w[i].Val);
    n = MwEsmartWrites(MW_DP_ESMART, 1, T->HDisplay, T->VDisplay, Pitch, FbAddr, w);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Vop, w[i].Off, w[i].Val);
    en = MwEsmartEnable(MW_DP_ESMART, TRUE);
    Wr(H->Vop, en.Off, en.Val);

    /* VP1's timing with STANDBY set, VP_DSP_CTRL written whole once
     * (memory: project_rk3576_vop2_single_write); DP0 on VP1 without EN. */
    MwLog(A, L"Dp_Step", 4);
    Wr(H->Vop, MW_VP1_BASE + 0x0C, r.ClkCtrl);
    Wr(H->Vop, MW_VP1_BASE + 0x00, r.DspCtrl | MW_VP_DSP_STANDBY);
    Wr(H->Vop, MW_VP1_BASE + 0x48, r.HTotalHsEnd);
    Wr(H->Vop, MW_VP1_BASE + 0x4C, r.HActStEnd);
    Wr(H->Vop, MW_VP1_BASE + 0x54, r.VActStEnd);
    Wr(H->Vop, MW_VP1_BASE + 0x50, r.VTotalVsEnd);
    Wr(H->Vop, MW_VP1_BASE + 0x34, r.PostHAct);
    Wr(H->Vop, MW_VP1_BASE + 0x38, r.PostVAct);
    Wr(H->Vop, MW_VP1_BASE + 0x3C, r.PostSclFactor);
    Wr(H->Vop, MW_VP1_BASE + 0x40, r.PostSclCtrl);
    Wr(H->Vop, MW_VP1_BASE + 0x30, r.PreScan);
    Wr(H->Vop, MW_VOP_LINE_FLAG1, r.LineFlag);
    Wr(H->Vop, MW_VOP_DP0_IF_CTRL, MwDp0IfStaged(r.IfCtrl));
    Wr(H->Vop, MW_VOP_CFG_DONE, MwCfgDone(1));

    /* The link: the sink to D0 (drm_dp_link_power_up waits 1 ms), trained. */
    MwLog(A, L"Dp_Step", 5);
    if (D->Caps.Rev >= 0x11) {
        (void)DpcdW1(D, MW_DPCD_SET_POWER, 1);
        Ms(1);
    }
    st = Train(A, D, T);
    if (!NT_SUCCESS(st))
        goto fail;

    /* The stream: timing, MSA, TU, then VP1 out of standby, DP0 enabled on
     * it and the stream on (vendor order: the encoder up, then the
     * interface's EN). */
    MwLog(A, L"Dp_Step", 6);
    MwDpVideo(T, D->Rate, MW_DP_LANES, &vid);
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, (3u << 21) | (0x1Fu << 16), vid.Vsample);
    Wr(D->Ctl, MW_DP_VINPUT_POL, vid.Pol);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG1, vid.Cfg1);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG2, vid.Cfg2);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG3, vid.Cfg3);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG4, vid.Cfg4);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG5, vid.Cfg5);
    Wr(D->Ctl, MW_DP_VIDEO_MSA1, vid.Msa1);
    Wr(D->Ctl, MW_DP_VIDEO_MSA2, vid.Msa2);
    Wr(D->Ctl, MW_DP_VIDEO_MSA3, vid.Msa3);
    Wr(D->Ctl, MW_DP_HBLANK_INTERVAL, vid.Hblank);
    MwLog(A, L"Dp_Video5", vid.Cfg5);

    MwLog(A, L"Dp_Step", 7);
    Wr(H->Vop, MW_VP1_BASE + 0x00, r.DspCtrl);
    Wr(H->Vop, MW_VOP_CFG_DONE, MwCfgDone(1));
    MwVxVpOn(A, 1, r.DspCtrl);          /* VopGamma's LUT and HwCursor's window back (vop2x.c) */
    Wr(H->Vop, MW_VOP_DP0_IF_CTRL, r.IfCtrl);
    MwLog(A, L"Dp_IfCtrl", r.IfCtrl);
    Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_VFIFO_OVF);
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, 0, MW_DP_VIDEO_STREAM_EN);
    Ms(40);
    /* A video FIFO overflow says the TU or the pixel clock is wrong. */
    MwLog(A, L"Dp_GenInt", Rd(D->Ctl, MW_DP_GEN_INT));
    D->Live = TRUE;
    D->Wire = *T;
    MwLog(A, L"Dp_Status", 0);
    return STATUS_SUCCESS;

fail:
    D->ModeSetFails++;
    MwLog(A, L"Dp_Status", (ULONG)st);
    MwDpPark(A);
    return st;
}

/* ---- the RK3588 (D->R88, rk3588_dp_calc.h) ----
 *
 * hdmi.c's RK3588 mappings are used for the shared blocks (H->Pmu, H->Cru,
 * H->Vop); DP0, PHY0's PMA and the VO0 GRF are this file's. VP1 is DP's
 * alone: nothing else on the RK3588 path drives it. DSP_IF_EN is shared
 * with hdmi.c through H->R88IfEn, which both keep up to date. */

/* PD_VO0 up, DP0's bus clocks open, PHY0's PMA out of reset (a PMA access
 * while it is held stalls the bus, UsbDpPhyDxe.c udphy_pma_accessible). */
static BOOLEAN R88Powered(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->Pmu == NULL || H->Cru == NULL)
        return FALSE;
    /* rkusbcpd is setting the PHY up (usbcport.c): the PMA may be in reset. */
    if (H->Dp.PhyHeld)
        return FALSE;
    if (!(Rd(H->Pmu, R88H_PMU_REPAIR_STATUS) & R88D_PD_VO0))
        return FALSE;
    if ((Rd(H->Cru, R88H_CRU_GATE(R88D_GATE_VO0)) & R88D_GATE_BUS_VO0) ||
        (Rd(H->Cru, R88H_CRU_GATE(R88D_GATE_DP0)) & R88D_GATE_BUS_DP0))
        return FALSE;
    return !(Rd(H->Cru, R88D_PMA_RST) & R88D_PMA_RST_BIT);
}

static ULONG R88Pll(MW_HDMI *H, ULONG Con0, ULONG Nominal)
{
    ULONG k = MwR88PllKhz(Rd(H->Cru, Con0), Rd(H->Cru, Con0 + 4), Rd(H->Cru, Con0 + 8));
    return k != 0 ? k : Nominal;
}

/* What the firmware left, as MwDpStart for the RK3576, plus what is the
 * RK3588's: DP0's gates opened and its reset released (hiword-masked
 * writes, as hdmi.c R88Clocks does for HDMI), clk_aux16m_0 at 16 MHz,
 * GPLL and CPLL read, the lanes (two or four), and the overlay that gives
 * VP1 Esmart1 as its bottom layer. Trace: Dp_Off (1 PD_VO0 off, 2 a
 * mapping failed, 3 no alt mode from the firmware, 4 no lane count the
 * sink and the firmware share, 5 PHY0's PMA held in reset, 6 no layer for
 * Esmart1 on VP1, Dp_MixOff why), Dp_Pmu, Dp_Gates, Dp_Aux16, Dp_Gpll,
 * Dp_Cpll, Dp_Fw, Dp_Pads, Dp_HpdStatus, Dp_Caps*, Dp_Lanes, Dp_Mix. */
static BOOLEAN R88DpStart(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    UCHAR dpcd[16];
    ULONG mux, grf, n, v, div, base0, base1;
    mwh_u32 nps = 0, nls = 0;
    NTSTATUS st;

    MwLog(A, L"Dp_Starts", ++D->Starts);
    if (H->Pmu == NULL || H->Cru == NULL || H->Vop == NULL) {
        MwLog(A, L"Dp_Off", 2);
        return FALSE;
    }
    v = Rd(H->Pmu, R88H_PMU_REPAIR_STATUS);
    MwLog(A, L"Dp_Pmu", v);
    if (!(v & R88D_PD_VO0)) {
        MwLog(A, L"Dp_Off", 1);                 /* the firmware did not power PD_VO0 */
        return FALSE;
    }
    MwLog(A, L"Dp_Gates", Rd(H->Cru, R88H_CRU_GATE(R88D_GATE_VO0)) << 16 |
                           (Rd(H->Cru, R88H_CRU_GATE(R88D_GATE_DP0)) & 0xFFFF));
    Wr(H->Cru, R88H_CRU_GATE(R88D_GATE_VO0), R88D_GATE_VO0_MASK << 16);
    Wr(H->Cru, R88H_CRU_GATE(R88D_GATE_DP0), R88D_GATE_DP0_MASK << 16);
    Wr(H->Cru, R88H_CRU_SOFTRST(R88D_SRST_DP0_CON), R88D_SRST_DP0_BIT << 16);
    D->GpllKhz = R88Pll(H, R88D_GPLL_CON(0), R88D_GPLL_KHZ);
    D->CpllKhz = R88Pll(H, R88D_CPLL_CON(0), R88D_CPLL_KHZ);
    MwLog(A, L"Dp_Gpll", D->GpllKhz);
    MwLog(A, L"Dp_Cpll", D->CpllKhz);
    v = Rd(H->Cru, R88H_CRU_CLKSEL(R88D_AUX16M_SEL)) & 0xFF;
    div = MwR88Aux16Div(D->GpllKhz);
    if (v != div)
        Wr(H->Cru, R88H_CRU_CLKSEL(R88D_AUX16M_SEL), 0xFFu << 16 | div);
    MwLog(A, L"Dp_Aux16", v | div << 8);
    Us(10);
    if (D->PhyHeld || (Rd(H->Cru, R88D_PMA_RST) & R88D_PMA_RST_BIT)) {
        MwLog(A, L"Dp_Off", 5);                 /* DP never powered in the PHY at ExitBootServices */
        return FALSE;
    }
    for (ULONG i = 0; i < ARRAYSIZE(R88DpRegions); i++) {
        PUCHAR *va = (PUCHAR *)((PUCHAR)D + R88DpRegions[i].Field);
        if (*va == NULL)
            *va = MapOne(R88DpRegions[i].Pa, R88DpRegions[i].Len);
        if (*va == NULL) {
            MwLog(A, L"Dp_Off", 2);
            MwDpUnmap(A);
            return FALSE;
        }
    }
    mux = Rd(D->Pma, MW_UDPHY_LANE_MUX_EN) & 0xFF;
    grf = Rd(D->Grf, R88D_VO0_GRF_CON0) & 0xFFFF;
    MwLog(A, L"Dp_Fw", mux << 16 | grf);
    D->FwLanes = MwR88DpLanePads(mux, grf, D->Pad);
    MwLog(A, L"Dp_Pads", D->FwLanes | (ULONG)D->Pad[0] << 8 | (ULONG)D->Pad[1] << 16 | (ULONG)D->Pad[2] << 24);
    if (D->FwLanes < 2 || !(grf & MW_VO1_HPD_SEL) || !(grf & MW_VO1_HPD_CFG) ||
        !(Rd(D->Pma, MW_UDPHY_DP_RSTN) & MW_UDPHY_DP_INIT_RSTN)) {
        MwLog(A, L"Dp_Off", 3);
        return FALSE;
    }

    Rmw(D->Ctl, MW_DP_CCTL, MW_DP_CCTL_FAST_LT, 0);
    Rmw(D->Ctl, MW_DP_GEN_INT_EN, 0, MW_DP_GEN_INT_AUX_REPLY);
    MwLog(A, L"Dp_HpdStatus", Rd(D->Ctl, MW_DP_HPD_STATUS));

    st = DpcdRead(D, MW_DPCD_REV, dpcd, 16);
    if (NT_SUCCESS(st) && (dpcd[0x0E] & 0x80)) {
        UCHAR ext[16];
        if (NT_SUCCESS(DpcdRead(D, MW_DPCD_EXT_CAPS, ext, 16)))
            RtlCopyMemory(dpcd, ext, 14);
    }
    MwLog(A, L"Dp_CapsStatus", (ULONG)st);
    if (!NT_SUCCESS(st))
        return FALSE;
    RtlCopyMemory(D->Dpcd, dpcd, sizeof(D->Dpcd));
    MwDpCaps(dpcd, &D->Caps);
    MwLog(A, L"Dp_Caps0", (ULONG)dpcd[0] | (ULONG)dpcd[1] << 8 | (ULONG)dpcd[2] << 16 | (ULONG)dpcd[3] << 24);
    MwLog(A, L"Dp_Caps5", (ULONG)dpcd[5] | (ULONG)dpcd[6] << 8 | (ULONG)dpcd[0x0E] << 16);
    D->Lanes = MwR88DpLanes(D->FwLanes, D->Caps.MaxLanes);
    MwLog(A, L"Dp_Lanes", D->Lanes);
    if (D->Lanes == 0) {
        MwLog(A, L"Dp_Off", 4);
        return FALSE;
    }

    /* The overlay: on top of HdmiExtend's (VP0's layer 0, MwR88DualMix)
     * when it runs, else on what the firmware left; HdmiExtend's overlay
     * write (hdmi.c R88Overlay) then carries both. */
    if (H->Dsi && H->Extend) {
        base0 = H->R88MixPortSel;
        base1 = H->R88MixLayerSel;
    } else {
        base0 = Rd(H->Vop, R88H_OVL_PORT_SEL);
        base1 = Rd(H->Vop, R88H_OVL_LAYER_SEL);
    }
    n = MwR88DpMix(base0, base1, R88D_ESMART, &nps, &nls);
    if (n != MW_R88DP_MIX_OK) {
        MwLog(A, L"Dp_MixOff", n);
        MwLog(A, L"Dp_Off", 6);
        return FALSE;
    }
    D->R88PortSel = nps;
    D->R88LayerSel = nls;
    if (H->Dsi && H->Extend) {
        H->R88MixPortSel = nps;
        H->R88MixLayerSel = nls;
        H->R88MixOn = Rd(H->Vop, R88H_OVL_PORT_SEL) == nps && Rd(H->Vop, R88H_OVL_LAYER_SEL) == nls;
    }
    MwLog(A, L"Dp_Mix", nls);
    MwLog(A, L"Dp_MixPort", nps);
    MwLog(A, L"Dp_Off", 0);                     /* a value left by an earlier start is stale */
    D->Present = TRUE;
    (void)MwDpReadEdid(A);
    return TRUE;
}

static BOOLEAN R88Vp1Standby(MW_HDMI *H)
{
    const ULONG clr = (1u << 6) << 16 | (1u << 6);      /* DSP_HOLD_VALID */

    Wr(H->Vop, R88H_VP_INT_CLR(R88D_VP), clr);
    Wr(H->Vop, R88H_VP(R88D_VP) + R88H_VP_DSP_CTRL, R88H_DSP_STANDBY);
    Wr(H->Vop, MW_VOP_CFG_DONE, MwCfgDone(R88D_VP));
    for (ULONG w = 0; w < 500; w++) {
        if (Rd(H->Vop, R88H_VP_INT_RAW(R88D_VP)) & (1u << 6)) {
            Wr(H->Vop, R88H_VP_INT_CLR(R88D_VP), clr);
            return TRUE;
        }
        Us(100);
    }
    Wr(H->Vop, R88H_VP_INT_CLR(R88D_VP), clr);
    return FALSE;
}

/* Does VP1 run: its frame-start bit (VP_INT_FS) cleared, 50 ms, read
 * again. 1 it started a frame, 0 not. */
static ULONG R88Vp1Frames(MW_HDMI *H)
{
    Wr(H->Vop, R88H_VP_INT_CLR(R88D_VP), 1u << 16 | 1u);
    Ms(50);
    return Rd(H->Vop, R88H_VP_INT_RAW(R88D_VP)) & 1u;
}

/* What the hardware has for DP, after a mode set (Prefix DpRb) and about
 * 2 s later from the poll thread (DpRb2): <Prefix>_<name>, kept in D->Rb
 * and written to the trace by MwDpReadbackLog once HwLock is released. VP1, the
 * interface and overlay registers, Esmart1, the clocks of dclk_vop1 and
 * DP0, DP0's video and PHY interface registers, the PHY's DP state, the
 * IOMMU, and the sink's link status over AUX. Reads only (VP1's
 * frame-start bit is cleared to see it set again). HwLock held. */
void MwDpReadback(MW_ADAPTER *A, PCWSTR Prefix)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    ULONG b = R88H_VP(R88D_VP), w = R88H_ESMART(R88D_ESMART), f = 0;
    MW_DP_RBV *v = D->Rb;
    ULONG k = 0;
    UCHAR ls[8] = { 0 }, pw = 0, bw[2] = { 0 };

    if (!D->R88 || !D->Present || !Powered(A) || !MwHdmiPowered(A))
        return;
#define RV(n, off) do { v[k].N = n; v[k].V = Rd(H->Vop, off); k++; } while (0)
#define RC(n, off) do { v[k].N = n; v[k].V = Rd(H->Cru, off); k++; } while (0)
#define RD(n, off) do { v[k].N = n; v[k].V = Rd(D->Ctl, off); k++; } while (0)
#define RP(n, off) do { v[k].N = n; v[k].V = Rd(D->Pma, off); k++; } while (0)
    RV(L"Vp1Ctrl", b + R88H_VP_DSP_CTRL);
    RV(L"Vp1Clk", b + R88H_VP_CLK_CTRL);
    RV(L"Vp1HTotal", b + R88H_VP_HTOTAL_HS_END);
    RV(L"Vp1HAct", b + R88H_VP_HACT_ST_END);
    RV(L"Vp1VTotal", b + R88H_VP_VTOTAL_VS_END);
    RV(L"Vp1VAct", b + R88H_VP_VACT_ST_END);
    RV(L"Vp1Pre", b + R88H_VP_PRE_SCAN);
    RV(L"Vp1Bg", b + R88H_VP_DSP_BG);
    RV(L"Vp1Raw", R88H_VP_INT_RAW(R88D_VP));
    RV(L"BgMix1", R88H_BG_MIX_CTRL(R88D_VP));
    RV(L"CfgDone", MW_VOP_CFG_DONE);
    RV(L"AutoGate", 0x008);
    RV(L"IfEn", R88H_DSP_IF_EN);
    RV(L"IfCtrl", R88H_DSP_IF_CTRL);
    RV(L"IfPol", R88D_DSP_IF_POL);
    RV(L"PdCtrl", 0x034);
    RV(L"SysSt0", 0x060);
    RV(L"OvlCtrl", R88H_OVL_CTRL);
    RV(L"OvlLayer", R88H_OVL_LAYER_SEL);
    RV(L"OvlPort", R88H_OVL_PORT_SEL);
    RV(L"WRegion0", w + R88H_WIN_REGION0_CTRL);
    RV(L"WMst", w + R88H_WIN_YRGB_MST);
    RV(L"WVir", w + R88H_WIN_VIR);
    RV(L"WAct", w + R88H_WIN_ACT_INFO);
    RV(L"WDsp", w + R88H_WIN_DSP_INFO);
    RV(L"WCtrl1", w + R88H_WIN_CTRL1);
    RV(L"WAxi", w + R88H_WIN_AXI_CTRL);
    RC(L"Cru111", R88H_CRU_CLKSEL(R88D_DCLK_VOP1_SRC_SEL));
    RC(L"Cru112", R88H_CRU_CLKSEL(R88H_DCLK_VOP2_SEL));
    RC(L"Cru117", R88H_CRU_CLKSEL(R88D_AUX16M_SEL));
    RC(L"Gate52", R88H_CRU_GATE(52));
    RC(L"Gate53", R88H_CRU_GATE(53));
    RC(L"Gate55", R88H_CRU_GATE(R88D_GATE_VO0));
    RC(L"Gate56", R88H_CRU_GATE(R88D_GATE_DP0));
    RC(L"Rst56", R88H_CRU_SOFTRST(R88D_SRST_DP0_CON));
    RD(L"Cctl", MW_DP_CCTL);
    RD(L"SoftRst", MW_DP_SOFT_RESET);
    RD(L"Vsample", MW_DP_VSAMPLE_CTRL);
    RD(L"Stuff1", 0x304);
    RD(L"Stuff2", 0x308);
    RD(L"VinPol", MW_DP_VINPUT_POL);
    RD(L"Vcfg1", MW_DP_VIDEO_CONFIG1);
    RD(L"Vcfg2", MW_DP_VIDEO_CONFIG2);
    RD(L"Vcfg3", MW_DP_VIDEO_CONFIG3);
    RD(L"Vcfg4", MW_DP_VIDEO_CONFIG4);
    RD(L"Vcfg5", MW_DP_VIDEO_CONFIG5);
    RD(L"Msa1", MW_DP_VIDEO_MSA1);
    RD(L"Msa2", MW_DP_VIDEO_MSA2);
    RD(L"Msa3", MW_DP_VIDEO_MSA3);
    RD(L"Hblank", MW_DP_HBLANK_INTERVAL);
    RD(L"SdpSt", 0x508);
    RD(L"PhyIf", MW_DP_PHYIF_CTRL);
    RD(L"PhyPwr", 0xA18);
    RD(L"GenInt", MW_DP_GEN_INT);
    RD(L"GenIntEn", MW_DP_GEN_INT_EN);
    RD(L"Hpd", MW_DP_HPD_STATUS);
    RD(L"Cfg1", 0x100);
    RD(L"Cfg2", 0x104);
    RP(L"PmaMux", MW_UDPHY_LANE_MUX_EN);
    RP(L"PmaLink", MW_UDPHY_DP_LINK);
    RP(L"PmaRopll", MW_UDPHY_ROPLL_DONE);
    RP(L"PmaRstn", MW_UDPHY_DP_RSTN);
    v[k].N = L"Grf"; v[k++].V = Rd(D->Grf, R88D_VO0_GRF_CON0);
    v[k].N = L"Mmu0St"; v[k++].V = MwScanMmuStatus(A, 0, &f);
    v[k].N = L"Mmu0Fault"; v[k++].V = f;
    v[k].N = L"Mmu1St"; v[k++].V = MwScanMmuStatus(A, 1, &f);
    v[k].N = L"Mmu1Fault"; v[k++].V = f;
    v[k].N = L"Vp1Fs"; v[k++].V = R88Vp1Frames(H);
#undef RV
#undef RC
#undef RD
#undef RP
    (void)DpcdRead(D, MW_DPCD_LANE01_STATUS - 2, ls, 8);        /* 0x200..0x207 */
    (void)DpcdRead(D, MW_DPCD_LINK_BW_SET, bw, 2);
    (void)DpcdRead(D, MW_DPCD_SET_POWER, &pw, 1);
    v[k].N = L"Dpcd200"; v[k++].V = (ULONG)ls[0] | (ULONG)ls[1] << 8 | (ULONG)ls[2] << 16 | (ULONG)ls[3] << 24;
    v[k].N = L"Dpcd204"; v[k++].V = (ULONG)ls[4] | (ULONG)ls[5] << 8 | (ULONG)ls[6] << 16 | (ULONG)ls[7] << 24;
    v[k].N = L"Dpcd100"; v[k++].V = (ULONG)bw[0] | (ULONG)bw[1] << 8;
    v[k].N = L"Dpcd600"; v[k++].V = pw;
    D->RbN = k;
    D->RbPrefix = Prefix;
}

/* The readback MwDpReadback took, written to the trace now, outside
 * HwLock: some 70 registry writes, which held off commits and (with Busy
 * set in a mode set) every source's flips while they ran under it. Taken
 * out under HwLock, so a readback taken meanwhile is either all of it or
 * left for the next call. PASSIVE_LEVEL, HwLock not held. */
void MwDpReadbackLog(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    MW_DP_RBV v[MW_DP_RB_MAX];
    ULONG k;
    PCWSTR prefix;
    WCHAR buf[48];
    UNICODE_STRING us;

    if (D->RbN == 0)
        return;
    KeWaitForSingleObject(&H->HwLock, Executive, KernelMode, FALSE, NULL);
    k = min(D->RbN, (ULONG)MW_DP_RB_MAX);
    prefix = D->RbPrefix;
    RtlCopyMemory(v, D->Rb, k * sizeof(v[0]));
    D->RbN = 0;
    KeReleaseMutex(&H->HwLock, FALSE);
    for (ULONG i = 0; i < k && prefix != NULL; i++) {
        RtlInitEmptyUnicodeString(&us, buf, sizeof(buf));
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&us, L"%ws_%ws", prefix, v[i].N)))
            MwLog(A, buf, v[i].V);
    }
}

static void R88IfEn(MW_ADAPTER *A, ULONG V)
{
    MW_HDMI *H = &A->Hdmi;

    H->R88IfEn = V;
    Wr(H->Vop, R88H_DSP_IF_EN, V);
    MwLog(A, L"Dp_IfEn", V);
}

/* DP off and VP1 let go of: the stream, DP0 off VP1, the sink to D3 (best
 * effort), the transmitters, VP1 to standby, Esmart1 off. The overlay,
 * the dclk and the PHY stay as they are. */
static void R88DpPark(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;

    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, MW_DP_VIDEO_STREAM_EN, 0);
    R88IfEn(A, MwR88IfEnDpOff(H->R88IfEn));
    (void)DpcdW1(D, MW_DPCD_SET_POWER, 2);
    Rmw(D->Ctl, MW_DP_PHYIF_CTRL, 0xFu << 8, 0);
    MwLog(A, L"Dp_ParkHold", R88Vp1Standby(H));
    Wr(H->Vop, R88H_ESMART(R88D_ESMART) + R88H_WIN_REGION0_CTRL, H->R88Snap.WinCtrl & ~1u);
    Wr(H->Vop, MW_VOP_CFG_DONE, MwCfgDone(R88D_VP));
    D->Live = FALSE;
    D->Rate = 0;
    RtlZeroMemory(&D->Wire, sizeof(D->Wire));
}

/* The stream on a trained link, for T (its clock the dclk VP1 runs at):
 * timing, MSA, TU, then the stream on (R88DpModeSet's steps 6 and 7). */
static void R88DpStream(MW_ADAPTER *A, const MW_TIMING *T)
{
    MW_DP *D = &A->Hdmi.Dp;
    MW_DP_VIDEO vid;

    MwLog(A, L"Dp_Step", 6);
    MwDpVideoPm(T, D->Rate, D->Lanes, 1, &vid);
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, (3u << 21) | (0x1Fu << 16), vid.Vsample);
    Wr(D->Ctl, MW_DP_VINPUT_POL, vid.Pol);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG1, vid.Cfg1);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG2, vid.Cfg2);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG3, vid.Cfg3);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG4, vid.Cfg4);
    Wr(D->Ctl, MW_DP_VIDEO_CONFIG5, vid.Cfg5);
    Wr(D->Ctl, MW_DP_VIDEO_MSA1, vid.Msa1);
    Wr(D->Ctl, MW_DP_VIDEO_MSA2, vid.Msa2);
    Wr(D->Ctl, MW_DP_VIDEO_MSA3, vid.Msa3);
    Wr(D->Ctl, MW_DP_HBLANK_INTERVAL, vid.Hblank);
    MwLog(A, L"Dp_Video5", vid.Cfg5);

    MwLog(A, L"Dp_Step", 7);
    Wr(D->Ctl, MW_DP_GEN_INT, MW_DP_GEN_INT_VFIFO_OVF);
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, 0, MW_DP_VIDEO_STREAM_EN);
    Ms(40);
    MwLog(A, L"Dp_GenInt", Rd(D->Ctl, MW_DP_GEN_INT));
}

/* DP at T on VP1, scanning out FbAddr through Esmart1. The order of the
 * RK3576's mode set: VP1 to standby, its clock, the window and overlay,
 * the timing (still in standby), the link, the video registers, then VP1
 * released, DP0 put on it in DSP_IF_EN and the stream started. Trace as
 * the RK3576's (Dp_Step, Dp_Hold, Dp_Train*, Dp_Video5, Dp_GenInt,
 * Dp_Status) plus Dp_Dclk (kHz), Dp_DclkSel (parent << 8 | divider),
 * Dp_IfEn, Dp_IfPol. */
static NTSTATUS R88DpModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    ULONG b = R88H_VP(R88D_VP), w = R88H_ESMART(R88D_ESMART), n;
    MW_R88DP_DCLK dc;
    MW_TIMING t = *T;
    MW_VP_REGS r;
    MW_REGW l[MW_R88_WIN_WRITES > MW_R88DP_DCLK_WRITES ? MW_R88_WIN_WRITES : MW_R88DP_DCLK_WRITES];
    NTSTATUS st;

    if (MwR88DpDclk(T->Clock, D->GpllKhz, D->CpllKhz, &dc) > MW_R88DP_CLK_TOL_PPM) {
        MwLog(A, L"Dp_Status", (ULONG)STATUS_GRAPHICS_INVALID_VIDPN);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    D->ModeSets++;
    t.Clock = dc.Khz;
    D->DclkKhz = dc.Khz;
    MwR88DpVpRegs(&t, H->R88Snap.DspCtrl, &r);
    MwLog(A, L"Dp_Dclk", dc.Khz);
    MwLog(A, L"Dp_DclkSel", dc.Sel << 8 | dc.Div);

    /* The old stream off, DP0 off VP1, VP1 to standby. */
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, MW_DP_VIDEO_STREAM_EN, 0);
    if (H->R88IfEn & R88D_IF_DP0)
        R88IfEn(A, MwR88IfEnDpOff(H->R88IfEn));
    MwLog(A, L"Dp_Step", 1);
    MwLog(A, L"Dp_Hold", R88Vp1Standby(H));

    MwLog(A, L"Dp_Step", 2);
    n = MwR88DpDclkWrites(&dc, l);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Cru, l[i].Off, l[i].Val);
    Us(2000);

    /* The overlay with Esmart1 at the bottom of VP1 (takes effect at once,
     * LAYERSEL_REGDONE_IMD), RGB overlay on VP1, its BG_DLY, a black
     * background; Esmart1 on DP's framebuffer. */
    MwLog(A, L"Dp_Step", 3);
    Wr(H->Vop, R88H_OVL_CTRL, (Rd(H->Vop, R88H_OVL_CTRL) | R88H_OVL_REGDONE_IMD) & ~R88H_OVL_YUV_MODE(R88D_VP));
    Wr(H->Vop, R88H_OVL_PORT_SEL, D->R88PortSel);
    Wr(H->Vop, R88H_OVL_LAYER_SEL, D->R88LayerSel);
    Wr(H->Vop, R88H_BG_MIX_CTRL(R88D_VP), R88H_BG_DLY_VP(R88D_VP) << 24);
    Wr(H->Vop, b + R88H_VP_DSP_BG, 0);
    n = MwR88EsmartWrites(R88D_ESMART, t.HDisplay, t.VDisplay, Pitch, FbAddr, Rd(H->Vop, w + R88H_WIN_CTRL1),
                          Rd(H->Vop, w + R88H_WIN_AXI_CTRL), l);
    for (ULONG i = 0; i < n; i++)
        Wr(H->Vop, l[i].Off, l[i].Val);
    Wr(H->Vop, w + R88H_WIN_REGION0_CTRL, H->R88Snap.WinCtrl | 1u);

    /* VP1's timing with STANDBY set, the interface's sync polarity. */
    MwLog(A, L"Dp_Step", 4);
    Wr(H->Vop, b + R88H_VP_MIPI_CTRL, 0);
    Wr(H->Vop, b + R88H_VP_CLK_CTRL, r.ClkCtrl);
    Wr(H->Vop, b + R88H_VP_DSP_CTRL, r.DspCtrl | R88H_DSP_STANDBY);
    Wr(H->Vop, b + R88H_VP_HTOTAL_HS_END, r.HTotalHsEnd);
    Wr(H->Vop, b + R88H_VP_HACT_ST_END, r.HActStEnd);
    Wr(H->Vop, b + R88H_VP_VACT_ST_END, r.VActStEnd);
    Wr(H->Vop, b + R88H_VP_VTOTAL_VS_END, r.VTotalVsEnd);
    Wr(H->Vop, b + R88H_VP_POST_HACT, r.PostHAct);
    Wr(H->Vop, b + R88H_VP_POST_VACT, r.PostVAct);
    Wr(H->Vop, b + R88H_VP_POST_SCL, r.PostSclFactor);
    Wr(H->Vop, b + R88H_VP_POST_SCL_CTRL, r.PostSclCtrl);
    Wr(H->Vop, b + R88H_VP_PRE_SCAN, r.PreScan);
    Wr(H->Vop, R88H_LINE_FLAG(R88D_VP), r.LineFlag);
    n = MwR88DpPol(Rd(H->Vop, R88D_DSP_IF_POL), &t);
    Wr(H->Vop, R88D_DSP_IF_POL, n);
    MwLog(A, L"Dp_IfPol", n);
    Wr(H->Vop, MW_VOP_CFG_DONE, MwCfgDone(R88D_VP));

    /* VP1 running and DP0 on it before the link comes up, in mainline's
     * order (the CRTC is enabled before the DP bridge): the controller
     * gets its pixel clock and pixels while it trains and when the stream
     * starts. The first board run (r88-dp ef98dcb), which released VP1
     * only after training, trained but the monitor saw no signal. */
    Wr(H->Vop, b + R88H_VP_DSP_CTRL, r.DspCtrl);
    R88IfEn(A, MwR88IfEnDpOn(H->R88IfEn, R88D_VP));
    Wr(H->Vop, MW_VOP_CFG_DONE, MwCfgDone(R88D_VP));
    Ms(20);
    MwVxVpOn(A, R88D_VP, r.DspCtrl);    /* VopGamma's LUT and HwCursor's window back (vop2x.c) */
    MwLog(A, L"Dp_Vp1Run", R88Vp1Frames(H));

    MwLog(A, L"Dp_Step", 5);
    if (D->Caps.Rev >= 0x11) {
        (void)DpcdW1(D, MW_DPCD_SET_POWER, 1);
        Ms(1);
    }
    st = Train(A, D, &t);
    if (!NT_SUCCESS(st))
        goto fail;

    R88DpStream(A, &t);
    D->Live = TRUE;
    D->Wire = *T;
    MwLog(A, L"Dp_Status", 0);
    MwDpReadback(A, L"DpRb");
    D->RbPending = 2;           /* again from the poll thread, about 2 s on (DpRb2) */
    return STATUS_SUCCESS;

fail:
    D->ModeSetFails++;
    MwLog(A, L"Dp_Status", (ULONG)st);
    R88DpPark(A);
    return st;
}

/* RK3588: a sink back while VP1 still runs (Windows kept the path, so no
 * commit may come to set the mode again): the link trained again for the
 * timing on the wire and the stream restarted. VP1, its window and its
 * clock are not touched. A failure parks DP (D->Wire cleared), so the next
 * commit sets the whole mode. HwLock held, flips held off. Trace:
 * Dp_Retrain (its status), and Train's. */
NTSTATUS MwDpRetrain(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    MW_TIMING t;
    NTSTATUS st;

    if (!D->R88 || !D->Live || !D->Present || !Powered(A) || !MwHdmiPowered(A) || D->DclkKhz == 0)
        return STATUS_DEVICE_NOT_READY;
    t = D->Wire;
    t.Clock = D->DclkKhz;
    Rmw(D->Ctl, MW_DP_VSAMPLE_CTRL, MW_DP_VIDEO_STREAM_EN, 0);
    if (D->Caps.Rev >= 0x11) {
        (void)DpcdW1(D, MW_DPCD_SET_POWER, 1);
        Ms(1);
    }
    st = Train(A, D, &t);
    if (NT_SUCCESS(st))
        R88DpStream(A, &t);
    else
        R88DpPark(A);
    MwLog(A, L"Dp_Retrain", (ULONG)st);
    return st;
}
