/* The VOP2's hardware cursor and gamma LUT (docs/CURSOR-GAMMA.md), on the
 * RK3576 (TaishanPi 3M, ROCK 4D, CM5-IO) and the RK3588 (TaishanPi 4M).
 * Both are off unless set: HwCursor and VopGamma (Device Parameters,
 * docs/SETTINGS.md). With them off nothing here touches the hardware and
 * the pointer and gamma DDIs answer as they always did.
 *
 * The cursor. Each port that shows a source can get a second Esmart
 * window above its primary, reading a 64 x 64 premultiplied ARGB buffer
 * (vop2x_calc.h has which window, the blend words and the clipping). The
 * buffers are contiguous, below 4 GB, and entered in the VOP2 IOMMU at
 * their own address by MwScanStart, so they read the same with
 * translation on or off. A new shape goes into the buffer the window is
 * not reading and the window is switched to it at the port's next config
 * done. Where a port has no free window, the source is rotated, scaled or
 * cloned, or a shape needs the screen inverted, SetPointerShape fails and
 * DWM draws the cursor itself (Microsoft Learn: DxgkDdiSetPointerShape;
 * failing it is how a driver asks for the software cursor).
 *
 * Gamma. A ramp from UpdateActiveVidPnPresentPath (RGB256x3x16 or DXGI_1)
 * becomes the port's 1024-entry LUT, written as mainline's
 * vop2_crtc_atomic_set_gamma_seamless writes it (both SoCs are past the
 * RK3568 and have one LUT per port). An identity ramp switches the LUT
 * off. VP_DSP_CTRL is written whole: on the RK3588 from what it reads, on
 * the RK3576, whose VOP2 registers the driver never reads (scanout.c),
 * from the value the driver's own mode set last wrote (MwVxVpOn). A port
 * the firmware set up and the driver never did has no known value on the
 * RK3576, and gets no LUT.
 *
 * When. SetPointerShape and SetPointerPosition run at PASSIVE_LEVEL, not
 * at the same time as each other but at any time against everything else
 * (Microsoft Learn). The registers they write are the cursor window's and
 * the port's config done, which a mode set must not have land in the
 * middle of its own writes: with the driver's mode sets (HdmiHpd 3) they
 * take Hdmi.HwLock without waiting, and when a mode set holds it the new
 * state waits for the next call, the end of that mode set (MwVxVpOn,
 * MwVxCommitted) or the HPD thread's next round (MwVxRetry): that thread
 * holds HwLock too, for an EDID or a link check, with no commit after it.
 * Everything takes effect at the port's next frame start,
 * as a flip does.
 */

#include "maliwddm.h"

#define VX_NONE         0xFFu

/* The DXGI ramp is read as its floats' bits (vop2x_calc.h MwGamFromDxgi). */
C_ASSERT(sizeof(D3DDDI_GAMMA_RAMP_DXGI_1) == MW_GAM_DXGI_FLOATS * 4);
C_ASSERT(sizeof(D3DDDI_GAMMA_RAMP_RGB256x3x16) == 3 * 256 * 2);

static __inline void VxW(MW_ADAPTER *A, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((PULONG)(A->VopVa + Off), V);
}

static __inline ULONG VxR(MW_ADAPTER *A, ULONG Off)
{
    return READ_REGISTER_ULONG((PULONG)(A->VopVa + Off));
}

static void VxWrites(MW_ADAPTER *A, const MW_REGW *W, unsigned N)
{
    for (unsigned i = 0; i < N; i++)
        VxW(A, W[i].Off, W[i].Val);
}

static BOOLEAN Is88(const MW_ADAPTER *A)
{
    return A->Gpu.Soc != NULL && A->Gpu.Soc->Id == MK_SOC_RK3588;
}

/* The VOP2 mapped and ours to write. */
static BOOLEAN HwUsable(MW_ADAPTER *A)
{
    return A->Vx.Soc && A->ScanReady && A->VopVa != NULL && A->VopMapSize >= MW_GAM_LUT_OFF + MW_GAM_LEN * 4;
}

static PUCHAR BufVa(MW_ADAPTER *A, ULONG Src, ULONG Buf)
{
    return A->Vx.BufVa + (SIZE_T)(Src * 2 + Buf) * MW_CUR_BYTES;
}

static ULONG BufPa(MW_ADAPTER *A, ULONG Src, ULONG Buf)
{
    return A->Vx.BufPa.LowPart + (Src * 2 + Buf) * MW_CUR_BYTES;
}

/* ---- start and stop ---- */

/* From MwDisplayStart after MwHpdSettings and MwHpdReserve, before
 * MwScanStart, which enters the buffers in the IOMMU. Trace: Vx_Cursor,
 * Vx_Gamma (the settings as used, 0 on a SoC without this), Vx_BufPa. */
void MwVxStart(MW_ADAPTER *A)
{
    MW_VX *X = &A->Vx;
    PHYSICAL_ADDRESS lo, hi, none = { 0 };

    RtlZeroMemory(X, sizeof(*X));
    KeInitializeMutex(&X->Lock, 0);
    for (ULONG i = 0; i < MW_VX_SOURCES; i++) {
        X->C[i].Vp = VX_NONE;
        X->C[i].Esmart = 4;
        X->G[i].Vp = VX_NONE;
    }
    X->Soc = Is88(A) || (MwSocHas(A, MK_SOC_CAP_RK3576_DISPLAY) && !A->Hdmi.R68);
    X->CurSetting = X->Soc ? MwSetting(A, L"HwCursor", 0) : 0;
    X->GamSetting = X->Soc ? MwSetting(A, L"VopGamma", 0) : 0;
    MwLog(A, L"Vx_Cursor", X->CurSetting);
    MwLog(A, L"Vx_Gamma", X->GamSetting);
    if (!(X->CurSetting & 1))
        return;
    lo.QuadPart = Is88(A) ? 0 : 0x40000000ll;   /* RK3576 DRAM starts at 1 GB (scanout.c) */
    hi.QuadPart = 0xFFFFFFFFll;
    /* One more than is used: a flip's config done can latch a move half
     * written, the new start line with the old height, and the window then
     * reads up to one buffer past its own. After the last one that would be
     * an IOMMU fault, which turns scan-out off (MwScanCheck). */
    X->BufBytes = (MW_VX_SOURCES * 2 + 1) * MW_CUR_BYTES;
    X->BufVa = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(X->BufBytes, lo, hi, none, MmNonCached);
    if (X->BufVa == NULL) {
        MwLog(A, L"Vx_BufPa", 0);
        return;
    }
    RtlZeroMemory(X->BufVa, X->BufBytes);
    X->BufPa = MmGetPhysicalAddress(X->BufVa);
    MwLog(A, L"Vx_BufPa", X->BufPa.LowPart);
}

/* The window off, nothing touched on the overlay (a layer that selects a
 * window that is off shows nothing). */
static void CurOff(MW_ADAPTER *A, MW_VX_CUR *C)
{
    if (C->On && HwUsable(A)) {
        VxW(A, MW_ESMART_BASE(C->Esmart) + MW_ESMART_REGION0_CTRL, 0);
        VxW(A, MW_VOP_CFG_DONE, MwCfgDone(C->Vp));
    }
    C->On = FALSE;
}

static void CurUnbind(MW_ADAPTER *A, MW_VX_CUR *C)
{
    CurOff(A, C);
    if (C->Vp != VX_NONE && C->Esmart < 4)
        A->Vx.WinOwner[C->Esmart] = 0;
    C->Vp = VX_NONE;
    C->Esmart = 4;
}

static void GamOff(MW_ADAPTER *A, MW_VX_GAM *G);

/* MwDisplayStop, before MwScanStop: every cursor window off and every LUT
 * off. MwVxFree after it frees the buffers. Also the adapter leaving D0. */
void MwVxStop(MW_ADAPTER *A)
{
    MW_VX *X = &A->Vx;

    /* With both off nothing is ever on. HwLock: when the adapter leaves D0
     * the HPD thread still runs, and GamOff writes VP_DSP_CTRL, which a
     * mode set also writes (STANDBY in it). */
    if (!X->Soc || (!(X->CurSetting & 1) && !(X->GamSetting & 1)))
        return;
    if (A->Hdmi.Switch)
        KeWaitForSingleObject(&A->Hdmi.HwLock, Executive, KernelMode, FALSE, NULL);
    KeWaitForSingleObject(&X->Lock, Executive, KernelMode, FALSE, NULL);
    for (ULONG i = 0; i < MW_VX_SOURCES; i++) {
        CurUnbind(A, &X->C[i]);
        GamOff(A, &X->G[i]);
    }
    KeReleaseMutex(&X->Lock, FALSE);
    if (A->Hdmi.Switch)
        KeReleaseMutex(&A->Hdmi.HwLock, FALSE);
}

void MwVxFree(MW_ADAPTER *A)
{
    MW_VX *X = &A->Vx;

    /* The tables stay entered when translation would not go off
     * (MwScanStop): then the VOP2 could still read them. */
    if (X->BufVa != NULL && A->ScanTables == NULL) {
        MmFreeContiguousMemorySpecifyCache(X->BufVa, X->BufBytes, MmNonCached);
        X->BufVa = NULL;
        X->BufMapped = FALSE;
    }
}

/* ---- caps ---- */

void MwVxDriverCaps(MW_ADAPTER *A, DXGK_DRIVERCAPS *Caps)
{
    if ((A->Vx.CurSetting & 1) && A->Vx.BufVa != NULL) {
        Caps->MaxPointerWidth = MW_CUR_SIZE;
        Caps->MaxPointerHeight = MW_CUR_SIZE;
        Caps->PointerCaps.Monochrome = 1;
        Caps->PointerCaps.Color = 1;
        Caps->PointerCaps.MaskedColor = 1;
    }
    if (A->Vx.GamSetting & 1)
        Caps->GammaRampCaps.Gamma_Rgb256x3x16 = 1;
}

/* ---- which port shows a source ---- */

#define VX_WHY_OK       0u
#define VX_WHY_NOPATH   1u      /* not committed, or no window */
#define VX_WHY_ROTATED  2u
#define VX_WHY_SCALED   3u
#define VX_WHY_CLONE    4u
#define VX_WHY_NOHW     5u      /* the VOP2 is not mapped (no scan-out) */
#define VX_WHY_NOWIN    6u      /* no free window on the port */
#define VX_WHY_SHAPE    7u      /* MwCurConvert refused the shape */
#define VX_WHY_BUSY     8u      /* a mode set holds the hardware: later */
#define VX_WHY_NOBASE   9u      /* RK3576: the port's VP_DSP_CTRL is not known */

/* The driver's source Src: its primary's Esmart, its port, the size of
 * what it shows. ForCursor adds the cursor's limits. */
static ULONG SrcPort(MW_ADAPTER *A, ULONG Src, BOOLEAN ForCursor, unsigned *Esm, unsigned *Vp, UINT *W, UINT *H)
{
    ULONG mst, cfg;

    if (!HwUsable(A))
        return VX_WHY_NOHW;
    if (Src == 0) {
        if (!A->PathActive)
            return VX_WHY_NOPATH;
        mst = A->Win0Mst;
        cfg = A->Win0Cfg;
        *W = A->SrcWidth;
        *H = A->SrcHeight;
        if (ForCursor && A->RotDeg != 0)
            return VX_WHY_ROTATED;
        if (ForCursor && A->Scaled)
            return VX_WHY_SCALED;
    } else {
        const MW_SRC2 *s = Src == 1 ? &A->Hdmi.S2 : &A->Hdmi.S3;
        if (!MwDualSrcOk(A, Src) || !s->Active || s->WinMst == 0)
            return VX_WHY_NOPATH;
        mst = s->WinMst;
        cfg = s->WinCfg;
        *W = s->Width;
        *H = s->Height;
    }
    if (ForCursor && A->Hdmi.Clone)
        return VX_WHY_CLONE;
    if (!MwVxWinOf(mst, cfg, Esm, Vp) || *W == 0 || *H == 0)
        return VX_WHY_NOPATH;
    return VX_WHY_OK;
}

/* ---- the cursor ---- */

/* A window for the cursor on Vp next to the primary Esmart Prim, set up
 * as the port's top layer. RK3576: Esmart2 on VP0, Esmart3 on VP1/VP2,
 * the port's layer 1 and its mixer 0. RK3588: the port's top layer if a
 * free Esmart is there already (MwR88CurTop), the mixer below it; the
 * overlay itself is not changed. */
static ULONG CurBind(MW_ADAPTER *A, ULONG Src, MW_VX_CUR *C, unsigned Prim, unsigned Vp)
{
    MW_VX *X = &A->Vx;
    MW_REGW w[MW_ESMART_WRITES > MW_R88_WIN_WRITES ? MW_ESMART_WRITES : MW_R88_WIN_WRITES];
    MW_REGW m[MW_MIX_WRITES];
    unsigned e = 4, layer = 0, n;
    ULONG addr = BufPa(A, Src, C->Buf);

    if (Is88(A)) {
        ULONG ps = VxR(A, R88H_OVL_PORT_SEL), ls = VxR(A, R88H_OVL_LAYER_SEL), why;
        why = (VxR(A, MW_R88_SYS_PD_CTRL) & MW_R88_PD_ESMART) ? 0x10 : MwR88CurTop(ps, ls, Vp, Prim, &e, &layer);
        if (why == MW_R88_CUR_OK && layer == 0)
            why = MW_R88_CUR_NO_LAYERS;
        /* On, and never ours: someone else's. */
        if (why == MW_R88_CUR_OK && !(X->WinUsed & (1u << e)) && (VxR(A, R88H_ESMART(e) + R88H_WIN_REGION0_CTRL) & 1))
            why = 0x20;
        if (why != MW_R88_CUR_OK || (X->WinOwner[e] != 0 && X->WinOwner[e] != Src + 1)) {
            if (why != X->LastNoWin) {
                X->LastNoWin = why;
                MwLog(A, L"Vx_R88NoWin", why | Vp << 8);
                MwLog(A, L"Vx_R88PortSel", ps);
                MwLog(A, L"Vx_R88LayerSel", ls);
            }
            return VX_WHY_NOWIN;
        }
        n = MwR88EsmartWrites(e, MW_CUR_SIZE, MW_CUR_SIZE, MW_CUR_PITCH, addr, VxR(A, R88H_ESMART(e) + R88H_WIN_CTRL1),
                              VxR(A, R88H_ESMART(e) + R88H_WIN_AXI_CTRL), w);
        VxWrites(A, w, n);
        VxWrites(A, m, MwMixWrites(MW_R88_MIX0 + (layer - 1) * 0x10u, MwCurAlpha(), m));
        /* The primary's REGION0_CTRL is ARGB8888 with the firmware's other
         * bits; the cursor's the same, its own enable. */
        C->Ctrl = (VxR(A, R88H_ESMART(Prim) + R88H_WIN_REGION0_CTRL) & ~1u);
    } else {
        if (!MwCur76Win(Vp, Prim, &e) || (X->WinOwner[e] != 0 && X->WinOwner[e] != Src + 1))
            return VX_WHY_NOWIN;
        n = MwEsmartWrites(e, Vp, MW_CUR_SIZE, MW_CUR_SIZE, MW_CUR_PITCH, addr, w);
        VxWrites(A, w, n);
        VxW(A, MW_ESMART_BASE(e) + R88H_WIN_COLOR_KEY, 0);
        VxWrites(A, m, MwMixWrites(MW_OVL_MIX0(Vp), MwCurAlpha(), m));
        VxW(A, MW_OVL_LAYER_SEL(Vp), MwCur76LayerSel(Vp, Prim, e));
        layer = 1;
        C->Ctrl = 0;                    /* ARGB8888 (MwEsmartEnable) */
    }
    X->WinOwner[e] = Src + 1;
    X->WinUsed |= 1u << e;
    C->Vp = Vp;
    C->Esmart = e;
    C->Prim = Prim;
    C->Layer = layer;
    C->On = FALSE;
    C->Placed.Visible = 0;
    X->Binds++;
    MwLog(A, L"Vx_CurBind", Src | Vp << 4 | e << 8 | Prim << 12 | layer << 16);
    return VX_WHY_OK;
}

/* Source Src's cursor as its state says: bound where its source is shown,
 * placed, on or off. Vx.Lock held, and the hardware ours (no mode set in
 * the middle). Rebind: set the window up again even if bound (the port
 * was just set up again). */
static ULONG CurApply(MW_ADAPTER *A, ULONG Src, BOOLEAN Rebind)
{
    MW_VX *X = &A->Vx;
    MW_VX_CUR *C = &X->C[Src];
    MW_CUR_PLACE p;
    MW_REGW w[MW_CUR_PLACE_WRITES];
    unsigned e = 4, vp = 0;
    UINT sw = 0, sh = 0;
    ULONG why;

    if (!C->Shape) {
        CurOff(A, C);
        return VX_WHY_OK;
    }
    why = SrcPort(A, Src, TRUE, &e, &vp, &sw, &sh);
    if (why != VX_WHY_OK) {
        CurUnbind(A, C);
        return why;
    }
    if (C->Vp != vp || C->Prim != e || Rebind) {
        CurUnbind(A, C);
        why = CurBind(A, Src, C, e, vp);
        if (why != VX_WHY_OK)
            return why;
    }
    C->ScrW = sw;
    C->ScrH = sh;
    MwCurPlace(C->X, C->Y, sw, sh, &p);
    if (!C->Visible || !p.Visible) {
        CurOff(A, C);
        return VX_WHY_OK;
    }
    if (!C->On || C->Shown != C->Buf || RtlCompareMemory(&p, &C->Placed, sizeof(p)) != sizeof(p)) {
        VxWrites(A, w, MwCurPlaceWrites(MW_ESMART_BASE(C->Esmart), BufPa(A, Src, C->Buf), &p, w));
        if (!C->On)
            VxW(A, MW_ESMART_BASE(C->Esmart) + MW_ESMART_REGION0_CTRL, C->Ctrl | 1u);
        VxW(A, MW_VOP_CFG_DONE, MwCfgDone(C->Vp));
        C->Placed = p;
        C->Shown = C->Buf;
        C->On = TRUE;
        X->Moves++;
    }
    return VX_WHY_OK;
}

/* The hardware for the pointer DDIs: Hdmi.HwLock when the driver sets
 * modes, taken only if free. */
static BOOLEAN HwTry(MW_ADAPTER *A)
{
    LARGE_INTEGER zero;

    if (!A->Hdmi.Switch)
        return TRUE;
    zero.QuadPart = 0;
    if (KeWaitForSingleObject(&A->Hdmi.HwLock, Executive, KernelMode, FALSE, &zero) != STATUS_SUCCESS)
        return FALSE;
    if (A->Hdmi.Busy || A->Hdmi.Hold) {
        KeReleaseMutex(&A->Hdmi.HwLock, FALSE);
        return FALSE;
    }
    return TRUE;
}

static void HwDone(MW_ADAPTER *A)
{
    if (A->Hdmi.Switch)
        KeReleaseMutex(&A->Hdmi.HwLock, FALSE);
}

static void LogWhy(MW_ADAPTER *A, ULONG Src, ULONG Why)
{
    ULONG v = Why | Src << 8;

    if (v != A->Vx.LastWhy) {
        A->Vx.LastWhy = v;
        MwLog(A, L"Vx_CurWhy", v);
    }
}

NTSTATUS MwVxSetPointerShape(MW_ADAPTER *A, const DXGKARG_SETPOINTERSHAPE *Arg)
{
    MW_VX *X = &A->Vx;
    ULONG src, why, kind, opt, next;
    MW_VX_CUR *C;
    unsigned e, vp;
    UINT sw, sh;

    if (!(X->CurSetting & 1) || X->BufVa == NULL || !X->BufMapped)
        return STATUS_NOT_SUPPORTED;
    src = MwSrcIn(A, Arg->VidPnSourceId);
    if (src >= MW_VX_SOURCES)
        return STATUS_NOT_SUPPORTED;
    C = &X->C[src];
    kind = Arg->Flags.Value & 7u;
    opt = ((X->CurSetting & 2) ? MW_CUR_OPT_PREMUL : 0) | ((X->CurSetting & 8) ? MW_CUR_OPT_BOTTOM_UP : 0);
    KeWaitForSingleObject(&X->Lock, Executive, KernelMode, FALSE, NULL);
    X->Shapes++;
    next = MwCurNextBuf(C->On, C->Shown, C->Buf);
    /* The source must be one the cursor can be on at all; the shape goes
     * into the buffer the window does not read. */
    why = SrcPort(A, src, TRUE, &e, &vp, &sw, &sh);
    if (why == VX_WHY_OK &&
        MwCurConvert(kind, Arg->Width, Arg->Height, Arg->Pitch, (const mwh_u8 *)Arg->pPixels, opt,
                     (mwh_u32 *)BufVa(A, src, next)) != MW_CUR_OK)
        why = VX_WHY_SHAPE;
    if (why != VX_WHY_OK) {
        /* The software cursor from now on: ours off. */
        C->Shape = FALSE;
        if (HwTry(A)) {
            CurOff(A, C);
            HwDone(A);
        } else {
            C->Pending = TRUE;
        }
        X->Refused++;
        LogWhy(A, src, why | (why == VX_WHY_SHAPE ? kind << 4 : 0));
        KeReleaseMutex(&X->Lock, FALSE);
        return STATUS_NOT_SUPPORTED;
    }
    KeMemoryBarrier();
    C->Buf = next;
    C->Shape = TRUE;
    C->XHot = (LONG)Arg->XHot;
    C->YHot = (LONG)Arg->YHot;
    if (HwTry(A)) {
        why = CurApply(A, src, FALSE);
        C->Pending = FALSE;
        HwDone(A);
    } else {
        why = VX_WHY_OK;
        C->Pending = TRUE;
    }
    if (why != VX_WHY_OK) {
        C->Shape = FALSE;
        X->Refused++;
        LogWhy(A, src, why);
        KeReleaseMutex(&X->Lock, FALSE);
        return STATUS_NOT_SUPPORTED;
    }
    LogWhy(A, src, VX_WHY_OK);
    KeReleaseMutex(&X->Lock, FALSE);
    return STATUS_SUCCESS;
}

NTSTATUS MwVxSetPointerPosition(MW_ADAPTER *A, const DXGKARG_SETPOINTERPOSITION *Arg)
{
    MW_VX *X = &A->Vx;
    ULONG src;
    MW_VX_CUR *C;

    if (!(X->CurSetting & 1) || X->BufVa == NULL || !X->BufMapped)
        return STATUS_SUCCESS;
    src = MwSrcIn(A, Arg->VidPnSourceId);
    if (src >= MW_VX_SOURCES)
        return STATUS_SUCCESS;
    C = &X->C[src];
    KeWaitForSingleObject(&X->Lock, Executive, KernelMode, FALSE, NULL);
    C->Visible = Arg->Flags.Visible != 0;
    if (C->Visible) {
        /* X and Y are the bitmap's top left (Microsoft Learn: XHot and YHot
         * "can be ignored by drivers that control hardware"); HwCursor bit
         * 2 takes them as the hot spot instead. */
        C->X = Arg->X - ((X->CurSetting & 4) ? C->XHot : 0);
        C->Y = Arg->Y - ((X->CurSetting & 4) ? C->YHot : 0);
    }
    if (HwTry(A)) {
        ULONG why = CurApply(A, src, FALSE);
        C->Pending = FALSE;
        HwDone(A);
        if (why != VX_WHY_OK)
            LogWhy(A, src, why | 0x80);
    } else {
        C->Pending = TRUE;
        X->Deferred++;
    }
    KeReleaseMutex(&X->Lock, FALSE);
    return STATUS_SUCCESS;
}

/* ---- gamma ---- */

/* The port's VP_DSP_CTRL without the LUT bits, or FALSE when it is not
 * known (RK3576: the driver has not set the port up itself). */
static BOOLEAN DspBase(MW_ADAPTER *A, unsigned Vp, ULONG *Base)
{
    if (Vp > 2)
        return FALSE;
    if (Is88(A)) {
        *Base = MwGamDspCtrl(VxR(A, R88H_VP(Vp) + R88H_VP_DSP_CTRL), 0, 0);
        return TRUE;
    }
    if (!A->Vx.BaseKnown[Vp]) {
        /* VopGamma bit 1: VP0 as the firmware left it is taken to hold what
         * the driver's own mode set writes there (hdmi_calc.h MwVpRegs: the
         * output mode alone, P888 for the panel, AAAA for HDMI, which the
         * firmware's Vop2Init computes too). */
        if (Vp != 0 || (A->Vx.GamSetting & 3) != 3)
            return FALSE;
        *Base = (A->Hdmi.Dsi || A->BlVa != NULL) ? MW_VP_OUT_MODE_P888 : MW_VP_OUT_MODE_AAAA;
        return TRUE;
    }
    *Base = MwGamDspCtrl(A->Vx.Base[Vp], 0, 0);
    return TRUE;
}

static void GamOff(MW_ADAPTER *A, MW_VX_GAM *G)
{
    ULONG base;

    if (G->Vp != VX_NONE && HwUsable(A) && DspBase(A, G->Vp, &base)) {
        VxW(A, R88H_VP(G->Vp) + R88H_VP_DSP_CTRL, base);
        VxW(A, MW_VOP_CFG_DONE, MwCfgDone(G->Vp));
    }
    G->Vp = VX_NONE;
}

/* Source Src's ramp onto its port (vop2_crtc_atomic_set_gamma_seamless:
 * the AHB write select, DSP_LUT_EN, the words, GAMMA_UPDATE_EN; the
 * port's config done applies it at its next frame). Vx.Lock held, the
 * hardware ours. */
static ULONG GamApply(MW_ADAPTER *A, ULONG Src)
{
    MW_VX_GAM *G = &A->Vx.G[Src];
    unsigned e = 4, vp = 0;
    UINT w, h;
    ULONG base, why;
    PULONG lut;

    why = SrcPort(A, Src, FALSE, &e, &vp, &w, &h);
    if (why != VX_WHY_OK || !G->Want) {
        GamOff(A, G);
        return why;
    }
    if (G->Vp != VX_NONE && G->Vp != vp)
        GamOff(A, G);
    if (!DspBase(A, vp, &base))
        return VX_WHY_NOBASE;
    lut = (PULONG)(A->VopVa + MW_GAM_LUT_OFF);
    VxW(A, MW_GAM_LUT_PORT_SEL, MW_GAM_AHB_SEL(vp));
    VxW(A, R88H_VP(vp) + R88H_VP_DSP_CTRL, MwGamDspCtrl(base, 1, 0));
    for (ULONG i = 0; i < MW_GAM_LEN; i++)
        WRITE_REGISTER_ULONG(lut + i, G->Lut[i]);
    VxW(A, R88H_VP(vp) + R88H_VP_DSP_CTRL, MwGamDspCtrl(base, 1, 1));
    VxW(A, MW_VOP_CFG_DONE, MwCfgDone(vp));
    G->Vp = vp;
    A->Vx.GamLoads++;
    return VX_WHY_OK;
}

/* From MwUpdateActiveVidPnPresentPath, before anything else there: the
 * path's gamma ramp, if it carries one. Types other than these two (the
 * WDDM 2.3 matrix) are left as before: accepted and ignored. */
void MwVxGammaPath(MW_ADAPTER *A, const D3DKMDT_VIDPN_PRESENT_PATH *P)
{
    MW_VX *X = &A->Vx;
    const D3DKMDT_GAMMA_RAMP *g = &P->GammaRamp;
    ULONG src = MwSrcIn(A, P->VidPnSourceId), why;
    MW_VX_GAM *G;
    BOOLEAN want;

    if (!(X->GamSetting & 1) || src >= MW_VX_SOURCES)
        return;
    G = &X->G[src];
    /* HwLock before Vx.Lock, as a mode set calling MwVxVpOn holds them. */
    if (A->Hdmi.Switch)
        KeWaitForSingleObject(&A->Hdmi.HwLock, Executive, KernelMode, FALSE, NULL);
    KeWaitForSingleObject(&X->Lock, Executive, KernelMode, FALSE, NULL);
    switch (g->Type) {
    case D3DDDI_GAMMARAMP_DEFAULT:
        want = FALSE;
        break;
    case D3DDDI_GAMMARAMP_RGB256x3x16:
        if (g->Data.pRgb256x3x16 == NULL || g->DataSize < sizeof(D3DDDI_GAMMA_RAMP_RGB256x3x16))
            goto out;
        MwGamFromRgb256(g->Data.pRgb256x3x16->Red, g->Data.pRgb256x3x16->Green, g->Data.pRgb256x3x16->Blue,
                        (mwh_u32 *)G->Lut);
        want = !MwGamIsIdentity((const mwh_u32 *)G->Lut);
        break;
    case D3DDDI_GAMMARAMP_DXGI_1:
        if (g->Data.pDxgi1 == NULL || g->DataSize < sizeof(D3DDDI_GAMMA_RAMP_DXGI_1))
            goto out;
        X->DxgiPoints = MwGamFromDxgi((const mwh_u32 *)g->Data.pDxgi1, (mwh_u32 *)G->Lut);
        want = !MwGamIsIdentity((const mwh_u32 *)G->Lut);
        break;
    default:
        goto out;
    }
    G->Want = want;
    G->Type = (ULONG)g->Type;
    X->Ramps++;
    if (A->Hdmi.Busy || A->Hdmi.Hold) {
        why = VX_WHY_BUSY;
        G->Pending = TRUE;
    } else {
        why = GamApply(A, src);
        G->Pending = why != VX_WHY_OK && want;
    }
    {
        ULONG v = src | (ULONG)g->Type << 4 | (want ? 1u : 0) << 8 | why << 12 | G->Vp << 16;
        if (v != X->LastGam) {
            X->LastGam = v;
            MwLog(A, L"Vx_Ramp", v);
        }
    }
out:
    KeReleaseMutex(&X->Lock, FALSE);
    HwDone(A);
}

/* ---- after the driver set a port up again ---- */

/* A mode set has just written port Vp's VP_DSP_CTRL whole (STANDBY
 * clear) as DspCtrl, which put the LUT off; on the RK3576 also its
 * overlay may have been written again. HwLock held, from hdmi.c and
 * dp.c. The port's value is kept (the RK3576's only way to know it), and
 * whatever of ours is on that port goes back on. */
void MwVxVpOn(MW_ADAPTER *A, ULONG Vp, ULONG DspCtrl)
{
    MW_VX *X = &A->Vx;

    if (!X->Soc || Vp > 2)
        return;
    X->Base[Vp] = DspCtrl;
    X->BaseKnown[Vp] = TRUE;
    if (!(X->CurSetting & 1) && !(X->GamSetting & 1))
        return;
    KeWaitForSingleObject(&X->Lock, Executive, KernelMode, FALSE, NULL);
    X->VpOns++;
    for (ULONG s = 0; s < MW_VX_SOURCES; s++) {
        unsigned e, vp;
        UINT w, h;
        if (SrcPort(A, s, FALSE, &e, &vp, &w, &h) != VX_WHY_OK || vp != Vp)
            continue;
        if (X->G[s].Want || X->G[s].Vp == Vp) {
            X->G[s].Vp = VX_NONE;       /* off now, whatever it was */
            (void)GamApply(A, s);
        }
        if (X->C[s].Shape)
            (void)CurApply(A, s, TRUE);
    }
    KeReleaseMutex(&X->Lock, FALSE);
}

/* What the DDIs left Pending because HwLock was taken, from the HPD thread
 * (hpd.c) every HdmiHpdPollMs: the last pointer call may be the one that
 * hides it, and no other comes to repeat it. PASSIVE_LEVEL, nothing held. */
void MwVxRetry(MW_ADAPTER *A)
{
    MW_VX *X = &A->Vx;
    BOOLEAN any = FALSE;

    if (!X->Soc || (!(X->CurSetting & 1) && !(X->GamSetting & 1)))
        return;
    for (ULONG s = 0; s < MW_VX_SOURCES; s++)
        any = any || X->C[s].Pending || X->G[s].Pending;
    if (!any)
        return;
    if (A->Hdmi.Switch)
        KeWaitForSingleObject(&A->Hdmi.HwLock, Executive, KernelMode, FALSE, NULL);
    KeWaitForSingleObject(&X->Lock, Executive, KernelMode, FALSE, NULL);
    if (!A->Hdmi.Busy && !A->Hdmi.Hold) {
        for (ULONG s = 0; s < MW_VX_SOURCES; s++) {
            /* Once: a source with no port now is applied by its commit. */
            if (X->G[s].Pending)
                (void)GamApply(A, s);
            if (X->C[s].Pending)
                (void)CurApply(A, s, FALSE);
            X->G[s].Pending = FALSE;
            X->C[s].Pending = FALSE;
        }
    }
    KeReleaseMutex(&X->Lock, FALSE);
    HwDone(A);
}

/* After every CommitVidPn (display.c), and the adapter back in D0: the
 * sources may be on other ports now. Everything applied again where it
 * changed. PASSIVE_LEVEL, nothing held. */
void MwVxCommitted(MW_ADAPTER *A)
{
    MW_VX *X = &A->Vx;

    if (!X->Soc || (!(X->CurSetting & 1) && !(X->GamSetting & 1)))
        return;
    if (A->Hdmi.Switch)
        KeWaitForSingleObject(&A->Hdmi.HwLock, Executive, KernelMode, FALSE, NULL);
    KeWaitForSingleObject(&X->Lock, Executive, KernelMode, FALSE, NULL);
    if (!A->Hdmi.Busy && !A->Hdmi.Hold) {
        for (ULONG s = 0; s < MW_VX_SOURCES; s++) {
            if (X->G[s].Want || X->G[s].Vp != VX_NONE)
                X->G[s].Pending = GamApply(A, s) != VX_WHY_OK && X->G[s].Want;
            if (X->C[s].Shape || X->C[s].On)
                (void)CurApply(A, s, FALSE);
            X->C[s].Pending = FALSE;
        }
    }
    KeReleaseMutex(&X->Lock, FALSE);
    HwDone(A);
    if (X->Commits++ < 8 || X->Commits % 64 == 0) {
        MwLog(A, L"Vx_Commits", X->Commits);
        MwLog(A, L"Vx_Counts", (X->Binds & 0xFF) | (X->GamLoads & 0xFF) << 8 | (X->Refused & 0xFF) << 16 |
                                   (X->Deferred & 0xFF) << 24);
    }
}
