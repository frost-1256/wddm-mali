// SPDX-License-Identifier: GPL-2.0
/*
 * HDMI hot-plug as Windows sees it: a thread that polls HPD and reads the
 * EDID when a monitor appears, the children and their status, and (at
 * level 3) the VidPN of an output whose mode the driver sets itself.
 * hdmi.c does the hardware. The HdmiHpd setting (maliwddm.h) decides what
 * runs; at 0 none of this does, and display.c's DDIs are what they were.
 *
 * The children. An HDMI boot has one, the HDMI output, as before; from
 * level 2 it is hot-plug aware (HpdAwarenessInterruptible: the driver says
 * when it changes, DxgkCbIndicateChildStatus). A boot on the TaishanPi 3M's
 * DSI panel has, at level 3, a second child: child 0 is the panel as
 * before, child 1 the HDMI output. There is one VidPN source, so Windows
 * shows one of them at a time ("PC screen only" / "Second screen only",
 * Win+P); a clone or extend topology is refused in IsSupportedVidPn.
 * With HdmiExtend 1 there are two sources and both outputs can be used at
 * once (extend); see the end of this file and docs/DUAL-DISPLAY.md.
 *
 * Mode sets. VP0 is the only video port used, by the panel and by HDMI
 * alike, as in the firmware. Committing the HDMI target with a timing that
 * is not what VP0 drives runs hdmi.c's mode set and moves the scan-out to a
 * framebuffer of the driver's own (MwHpdReserve) of the new size; committing
 * the panel again puts VP0 back on MIPI0 at the panel's timing and the
 * firmware's framebuffer. Flips are held off while the VOP2 is written
 * (Hdmi.Busy, scanout.c).
 *
 * HPD is polled, every HdmiHpdPollMs (200 by default), and a level is acted
 * on only once it has held for HdmiHpdDebounceMs (1000 by default). Linux
 * on this board (Armbian 7.3.5, mainline dw-hdmi-qp, drm.debug) logged a
 * replug as connected, disconnected 464 ms later, connected again 200 ms
 * after that: 0.66 s of contact bounce. Mainline debounces 150 ms after each
 * HPD interrupt (HOTPLUG_DEBOUNCE_MS) and only then reads the level; a poll
 * cannot see every edge, so it waits longer. Unplugging is believed only after HPD has
 * been seen high once since the driver started: a sink without HPD that the
 * firmware lit anyway (its 5 s timeout, DwHdmiQpConnectorPreInit) is never
 * reported gone.
 *
 * Every stage leaves a value in the registry trace (Device Parameters,
 * maliwddm), flushed as it is written: Hpd_*, Edid_*, Mset_*, Dsi_*, Aud_*,
 * Scan_*. docs/HDMI-HPD.md says what each means.
 */
#include "maliwddm.h"
#include "wddm2.h"

/* The TaishanPi 3M's panel, as Tspi3mDsiPanel.c's NativeMode has it:
 * 800x1280, 71 MHz, HFP 52 HSYNC 8 HBP 48, VFP 15 VSYNC 6 VBP 16, both syncs
 * negative. Only what VP0 is programmed with on the way back from HDMI;
 * Windows keeps seeing the panel's mode as display.c reports it. */
static void TspiPanel(MW_TIMING *T)
{
    RtlZeroMemory(T, sizeof(*T));
    T->Clock = 71000;
    T->HDisplay = 800;
    T->HSyncStart = 852;
    T->HSyncEnd = 860;
    T->HTotal = 908;
    T->VDisplay = 1280;
    T->VSyncStart = 1295;
    T->VSyncEnd = 1301;
    T->VTotal = 1317;
}

static void Lock(PKMUTEX M)
{
    KeWaitForSingleObject(M, Executive, KernelMode, FALSE, NULL);
}

static void Unlock(PKMUTEX M)
{
    KeReleaseMutex(M, FALSE);
}

/* ---- settings and the reserved framebuffer, from MwDisplayStart ---- */

void MwHpdSettings(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    /* An explicit HdmiHpd wins (0 or 1 to go back); without one, 3 on an
     * HDMI boot and 0 when the firmware handed over a DSI panel (hdmi_calc.h
     * MwHpdLevelFor). The panel is known by GPU0's second memory resource,
     * which the firmware adds only for a lit DSI panel (backlight.c);
     * MwBacklightStart, which maps it, runs later. Trace: Hpd_LevelFrom 0
     * from the setting, 1 the HDMI boot's default, 2 the panel's, 3 a SoC
     * without the RK3576's display hardware (malisoc.h), where whatever
     * HdmiHpd says the level is 0 and nothing here runs. */
    /* The RK3566's display path (rk356x.c) decides here whether it runs
     * (Rk356xDisplay, on by default). It makes the driver's own mode sets
     * the default on both kinds of boot, and with a panel two sources
     * (HdmiExtend 1): the panel never leaves its port, so there is nothing
     * of the RK3576's panel move to stay away from. */
    /* The RK3588 (hdmi.c "the RK3588"): level 3 unless HdmiHpd says
     * otherwise (board-tested on the TaishanPi 4M: DSI and HDMI boots,
     * both ports, panel restore). Hpd_LevelFrom 6 for that default, 0 from
     * the setting, 3 for HdmiHpd 0, or 5 when the firmware's output or
     * window is not one this path knows (R88_Off says which). */
    if (A->Gpu.Soc != NULL && A->Gpu.Soc->Id == MK_SOC_RK3588) {
        ULONG set = MwSetting(A, L"HdmiHpd", MW_HPD_UNSET);
        ULONG lvl = (set == MW_HPD_UNSET) ? 3 : (set > 3 ? 3 : set);
        if (lvl == 0 || !MwR88Settings(A, lvl)) {
            H->Level = 0;
            MwLog(A, L"Hpd_LevelFrom", lvl == 0 ? 3u : 5u);
            return;
        }
        H->Level = lvl;
        MwLog(A, L"Hpd_LevelFrom", set == MW_HPD_UNSET ? 6u : 0u);
    } else if (!MwSocHas(A, MK_SOC_CAP_RK3576_DISPLAY) && !MwR68Settings(A)) {
        H->Level = 0;
        MwLog(A, L"Hpd_LevelFrom", 3);
        return;
    } else {
        ULONG set = MwSetting(A, L"HdmiHpd", MW_HPD_UNSET);
        BOOLEAN panel = set == MW_HPD_UNSET && MwBacklightPresent(A);
        H->Level = MwHpdLevelFor(set, panel);
        if (H->R68 && set == MW_HPD_UNSET)
            H->Level = 3;
        MwLog(A, L"Hpd_LevelFrom", set != MW_HPD_UNSET ? 0u : H->R68 ? 4u : (panel ? 2u : 1u));
    }
    if (H->Level == 0)
        return;
    H->Source = MwSetting(A, L"HdmiHpdSource", 0);
    H->PollMs = MwSetting(A, L"HdmiHpdPollMs", 200);
    if (H->PollMs < 50)
        H->PollMs = 50;
    if (H->PollMs > 2000)
        H->PollMs = 2000;
    H->DebounceMs = MwSetting(A, L"HdmiHpdDebounceMs", 1000);
    if (H->DebounceMs < 300)
        H->DebounceMs = 300;
    if (H->DebounceMs > 10000)
        H->DebounceMs = 10000;
    H->Audio = !H->R68 && MwSetting(A, L"HdmiAudio", 1) != 0;   /* no HDMI audio on the RK3566 yet */
    H->Diag = MwSetting(A, L"HdmiDiag", 0);
    /* On by default since the board run of c435f07: with one VidPN source
     * and both displays connected the session keeps the HDMI desktop black;
     * reported one at a time it works (docs/HDMI-HPD.md). 0 to try the
     * two-display arrangement anyway. */
    H->Exclusive = MwSetting(A, L"HdmiExclusive", 1) != 0;
    /* The default mode: the largest size at 60 Hz (hdmi_calc.h,
     * MwHdmiDefaultFirst). 0: the monitor's (or the firmware's) preferred
     * timing first, as before. */
    H->Default60 = MwSetting(A, L"HdmiDefault60", 1) != 0;
    /* HdmiExtend (docs/DUAL-DISPLAY.md), off by default: on a DSI boot two
     * VidPN sources, the panel and HDMI at once. It replaces HdmiExclusive,
     * which exists only because there was one source. */
    /* RK3588: on by default (HDMI on VP0 next to the panel on VP2,
     * board-tested on the TaishanPi 4M 2026-12-20; the touchscreen stays
     * on the panel). HdmiExtend 0 goes back to exclusive. */
    H->ExtendSetting = MwSetting(A, L"HdmiExtend", (H->R68 || H->R88) ? 1 : 0) != 0;
    if (H->ExtendSetting)
        H->Exclusive = FALSE;
    /* HdmiDuplicate (RK3588, off until board-tested): Duplicate with the
     * panel, the second display scaled (the end of this file). */
    H->DupSetting = H->R88 && MwSetting(A, L"HdmiDuplicate", 0) != 0;
    MwLog(A, L"Dup_Setting", H->DupSetting);
    H->LastSup = H->LastEnum = 0xFFFFFFFFu;
    /* UsbcDp (dp.c, docs/USBC-DP.md), off by default: on an HDMI boot whose
     * firmware entered DisplayPort Alt Mode, DP on VP1 as a second source;
     * on the RK3588 also a third one next to HdmiExtend's two. Like
     * HdmiExtend it needs the driver's own mode sets (level 3). */
    H->Dp.Setting = !H->R68 && MwSetting(A, L"UsbcDp", 0) != 0;
    /* UsbcDp 2 (RK3588, usbcport.c): hot-plug with woa-rockchip's rkusbcpd,
     * the DP child kept even when nothing was plugged in at start. */
    H->Dp.HotPlug = H->Dp.Setting && H->R88 && MwSetting(A, L"UsbcDp", 0) == 2;
    MwLog(A, L"Dp_Setting", H->Dp.Setting | (ULONG)H->Dp.HotPlug << 1);
    /* HdmiScrambling (default 1): TMDS above 340 MHz with scrambling, for a
     * sink whose EDID says it takes it (hdmi_calc.h MwEdidLimitsHf). */
    H->ScrambleSetting = !H->R68 && MwSetting(A, L"HdmiScrambling", 1) != 0;    /* RK3566: up to 340 MHz */
    MwLog(A, L"Hpd_Scrambling", H->ScrambleSetting);
    /* 3840x2160 by default: a 33 MB framebuffer, which MwHpdReserve
     * lowers to 2560x1600 when that much contiguous memory is not there. */
    /* RK3566: without the IOMMU (the default) every HDMI frame is a CPU
     * copy into the reserved framebuffer: 1920x1080 at most unless set. */
    H->R68Iommu = H->R68 && MwSetting(A, L"Rk356xIommu", 0) != 0;
    MwLog(A, L"R68_Iommu", H->R68Iommu);
    H->ResMaxPixels = MwSetting(A, L"HdmiMaxPixels",
                                H->R68 ? (H->R68Iommu ? 2560 * 1440 : 1920 * 1080) : 3840 * 2160);
    if (H->ResMaxPixels > MW_VP0_MAX_W * MW_VP0_MAX_H)
        H->ResMaxPixels = MW_VP0_MAX_W * MW_VP0_MAX_H;
    if (H->ResMaxPixels < 1280 * 720)
        H->ResMaxPixels = 1280 * 720;
    KeInitializeMutex(&H->HwLock, 0);
    KeInitializeMutex(&H->StateLock, 0);
    KeInitializeEvent(&H->Wake, SynchronizationEvent, FALSE);
    MwLog(A, L"Hpd_Level", H->Level);
    MwLog(A, L"Hpd_Source", H->Source);
    MwLog(A, L"Hpd_Diag", H->Diag);
    MwLog(A, L"Hpd_Exclusive", H->Exclusive);
    MwLog(A, L"Hpd_Default60", H->Default60);
    MwLog(A, L"Hpd_ExtendSetting", H->ExtendSetting);
}

/* Level 3: the framebuffer of the driver's own mode sets, allocated now,
 * while memory is not yet fragmented, and entered in the VOP2 IOMMU by
 * MwScanStart at its own address as the firmware's is. Trace: Hpd_Reserve
 * (its size, 0 if it could not be had), Hpd_ReservePa. */
NTSTATUS MwHpdReserve(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    PHYSICAL_ADDRESS lo, hi, none;
    SIZE_T n = (SIZE_T)H->ResMaxPixels * 4;

    H->FwFb = A->Fb;
    H->FwFbVa = A->FbVa;
    H->FwFbSize = A->FbSize;
    n = (n + PAGE_SIZE - 1) & ~((SIZE_T)PAGE_SIZE - 1);
    /* RK3576: DRAM starts at 1 GB, the IOMMU's IO addresses are below. The
     * RK3566's starts at 0, and scanout.c puts the IO addresses around it. */
    lo.QuadPart = (H->R68 || H->R88) ? 0 : 0x40000000ll;
    hi.QuadPart = 0xFFFFFFFFll;
    none.QuadPart = 0;
    H->ResVa = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(n, lo, hi, none, MmWriteCombined);
    if (H->ResVa == NULL && H->ResMaxPixels > 2560 * 1600) {
        /* What it always was before 3840x2160 became the default. */
        H->ResMaxPixels = 2560 * 1600;
        n = ((SIZE_T)H->ResMaxPixels * 4 + PAGE_SIZE - 1) & ~((SIZE_T)PAGE_SIZE - 1);
        H->ResVa = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(n, lo, hi, none, MmWriteCombined);
        MwLog(A, L"Hpd_ReserveFellBack", 1);
    }
    if (H->ResVa != NULL) {
        H->ResPa = MmGetPhysicalAddress(H->ResVa);
        H->ResBytes = n;
        RtlZeroMemory(H->ResVa, n);
    }
    MwLog(A, L"Hpd_Reserve", (ULONG)H->ResBytes);
    MwLog(A, L"Hpd_ReservePa", H->ResPa.LowPart);
    /* UsbcDp: DP's own, for VP1's largest mode, entered in the IOMMU the
     * same way. */
    if (H->Dp.Setting) {
        /* RK3588: up to 3840x2160 (four lanes of HBR2 carry 2160p60),
         * 2560x1600 when that much is not there. */
        SIZE_T d = H->R88 ? (SIZE_T)3840 * 2160 * 4 : (SIZE_T)MW_VP1_MAX_W * MW_VP1_MAX_H * 4;
        d = (d + PAGE_SIZE - 1) & ~((SIZE_T)PAGE_SIZE - 1);
        H->Dp.ResVa = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(d, lo, hi, none, MmWriteCombined);
        if (H->Dp.ResVa == NULL && H->R88) {
            d = (SIZE_T)2560 * 1600 * 4;
            H->Dp.ResVa = (PUCHAR)MmAllocateContiguousMemorySpecifyCache(d, lo, hi, none, MmWriteCombined);
        }
        if (H->Dp.ResVa != NULL) {
            H->Dp.ResPa = MmGetPhysicalAddress(H->Dp.ResVa);
            H->Dp.ResBytes = d;
            RtlZeroMemory(H->Dp.ResVa, d);
        }
        MwLog(A, L"Dp_Reserve", (ULONG)H->Dp.ResBytes);
        MwLog(A, L"Dp_ReservePa", H->Dp.ResPa.LowPart);
    }
    return H->ResVa != NULL ? STATUS_SUCCESS : STATUS_INSUFFICIENT_RESOURCES;
}

/* ---- the EDID and the modes it gives ---- */

static void LogEdid(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    const UCHAR *e = H->Edid;

    MwLog(A, L"Edid_Bytes", H->EdidSize);
    MwLog(A, L"Edid_Id", H->EdidSize ? ((ULONG)e[8] << 24 | (ULONG)e[9] << 16 | (ULONG)e[10] << 8 | e[11]) : 0);
    MwLog(A, L"Edid_Sink", H->Sink.IsHdmi | H->Sink.Scdc << 1 | H->Sink.BasicAudio << 2 | H->Sink.RgbQs << 3);
    MwLog(A, L"Edid_Modes", H->ModeCount);
    if (H->ModeCount != 0) {
        MwLog(A, L"Edid_Mode0", (ULONG)H->Modes[0].HDisplay << 16 | H->Modes[0].VDisplay);
        MwLog(A, L"Edid_Mode0Clock", H->Modes[0].Clock | (H->Modes[0].Fw ? 0x80000000u : 0));
    }
    /* Every mode offered: Edid_M<i> is width << 16 | height, Edid_R<i> the
     * refresh rate in 1/100 Hz (5999 for 59.99 Hz), Edid_C<i> the clock in
     * kHz. Up to 24 of them. */
    for (ULONG i = 0; i < H->ModeCount && i < 24; i++) {
        static PCWSTR const fmt[3] = { L"Edid_M%02u", L"Edid_R%02u", L"Edid_C%02u" };
        ULONG v[3];
        v[0] = (ULONG)H->Modes[i].HDisplay << 16 | H->Modes[i].VDisplay;
        v[1] = (MwTimingMilliHz(&H->Modes[i]) + 5) / 10;
        v[2] = H->Modes[i].Clock;
        for (ULONG j = 0; j < 3; j++) {
            WCHAR buf[16];
            UNICODE_STRING us;
            RtlInitEmptyUnicodeString(&us, buf, sizeof(buf));
            if (NT_SUCCESS(RtlUnicodeStringPrintf(&us, fmt[j], i)))
                MwLog(A, buf, v[j]);
        }
    }
}

/* A new EDID (or none, Len 0). StateLock taken here. The HDMI modes:
 * - on an HDMI boot, for the monitor the firmware lit (the EDID read first,
 *   or none at all), the firmware's timing first. If one of the EDID's
 *   detailed timings is that timing it stands in for it, since it can be
 *   programmed again later; and the wire is then known to be that timing.
 * - at level 3, every mode the EDID lists that the driver can drive, at
 *   every refresh rate it lists, and the safe set (hdmi_calc.h
 *   MwHdmiModes); later entries that are the same mode as an earlier one
 *   (size, and refresh within 0.05%) are left out.
 * - at level 3 with nothing at all, the safe set.
 * The firmware's timing, when no detailed timing is it, is taken from the
 * CEA-861 and DMT tables if it is one of theirs (MwKnownTiming), so that it
 * can be programmed again: a revert to it, or a restore after a failed mode
 * set. Only an unknown timing stays Fw (never programmed). */
static void UpdateEdid(MW_ADAPTER *A, const UCHAR *E, ULONG Len)
{
    MW_HDMI *H = &A->Hdmi;
    MW_TIMING m[MW_HDMI_MODES];
    ULONG n = 0, k = 0;
    BOOLEAN same;

    Lock(&H->StateLock);
    RtlZeroMemory(H->Edid, sizeof(H->Edid));
    H->EdidSize = 0;
    RtlZeroMemory(&H->Sink, sizeof(H->Sink));
    if (Len >= 128) {
        RtlCopyMemory(H->Edid, E, min(Len, (ULONG)sizeof(H->Edid)));
        H->EdidSize = min(Len, (ULONG)sizeof(H->Edid));
        MwEdidSink(H->Edid, H->EdidSize, &H->Sink);
    } else {
        H->Sink.IsHdmi = 1;                     /* the firmware's fallback marks the sink HDMI too */
    }
    if (!H->HaveBootEdid && !H->Dsi && H->EdidSize >= 128) {
        RtlCopyMemory(H->BootEdid, H->Edid, 128);
        H->HaveBootEdid = TRUE;
    }
    same = !H->Dsi && (H->EdidSize == 0 ||
                       (H->HaveBootEdid && RtlCompareMemory(H->BootEdid, H->Edid, 128) == 128));
    if (H->Switch)
        n = MwHdmiModesHf(H->Edid, H->EdidSize, H->ResMaxPixels, m, MW_HDMI_MODES, H->ScrambleSetting);
    if (H->R68)
        n = MwR68Filter(m, n);              /* what the HPLL and dw-hdmi can drive */
    H->ModeCount = 0;
    if (same) {
        MW_TIMING fw = H->FwTiming, known;
        BOOLEAN found = FALSE;
        for (ULONG i = 0; i < n; i++)
            if (MwTimingEqual(&m[i], &fw)) {
                fw = m[i];
                found = TRUE;
                break;
            }
        if (!found && H->Switch && MwKnownTiming(&fw, &known))
            fw = known;
        if (!fw.Fw && H->WireKind == MW_WIRE_HDMI && H->Wire.Fw && MwTimingEqual(&H->Wire, &fw))
            H->Wire = fw;
        H->Modes[H->ModeCount++] = fw;
    }
    for (k = 0; k < n && H->ModeCount < MW_HDMI_MODES; k++) {
        BOOLEAN dup = FALSE;
        for (ULONG i = 0; i < H->ModeCount; i++)
            if (MwTimingEqual(&H->Modes[i], &m[k]) || MwTimingSameMode(&H->Modes[i], &m[k]))
                dup = TRUE;
        if (!dup)
            H->Modes[H->ModeCount++] = m[k];
    }
    /* The preferred mode, the one Windows takes for a monitor it has no
     * saved arrangement for: the largest size at 60 Hz. */
    if (H->Default60 && !H->Dsi)
        MwHdmiDefaultFirst(H->Modes, H->ModeCount);
    Unlock(&H->StateLock);
    LogEdid(A);
}

/* PASSIVE_LEVEL. HwLock taken here. */
static void ReadEdid(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    UCHAR *buf;
    ULONG len = 0;
    NTSTATUS st;

    buf = (UCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, MW_EDID_MAX, MW_TAG);
    if (buf == NULL)
        return;
    Lock(&H->HwLock);
    st = MwHdmiReadEdid(A, buf, MW_EDID_MAX, &len);
    Unlock(&H->HwLock);
    UpdateEdid(A, buf, NT_SUCCESS(st) ? len : 0);
    ExFreePoolWithTag(buf, MW_TAG);
}

/* ---- the poll thread ---- */

static void IndicateOne(MW_ADAPTER *A, ULONG Child, BOOLEAN Connected, PCWSTR Name)
{
    static const PCWSTR ind[4] = { L"Ind_Child0", L"Ind_Child1", L"Ind_Child2", L"Ind_Child3" };
    MW_HDMI *H = &A->Hdmi;
    ULONG k = Child < 4 ? Child : 3;
    DXGK_CHILD_STATUS cs;
    NTSTATUS st;

    RtlZeroMemory(&cs, sizeof(cs));
    cs.Type = StatusConnection;
    cs.ChildUid = Child;
    cs.HotPlug.Connected = Connected;
    st = A->Dxgk.DxgkCbIndicateChildStatus(A->Dxgk.DeviceHandle, &cs);
    MwLog(A, Name, (ULONG)st);
    /* Every connection change Windows is told of, per child: Ind_Child<n>
     * (connects | disconnects << 16), Ind_Last (child | connected << 8),
     * Ind_LastMs (ms since boot). Each one makes Windows build its
     * topologies again. */
    if (Connected)
        H->IndConn[k]++;
    else
        H->IndDisc[k]++;
    MwLog(A, ind[k], (H->IndConn[k] & 0xFFFF) | H->IndDisc[k] << 16);
    MwLog(A, L"Ind_Last", (Child & 0xFF) | (Connected ? 1u : 0) << 8);
    MwLog(A, L"Ind_LastMs", (ULONG)(KeQueryInterruptTime() / 10000));
    MwBc("DxgkCbIndicateChildStatus child %u connected %u: 0x%08x", Child, (ULONG)Connected, (ULONG)st);
}

/* HdmiExclusive (DSI boot): the panel is reported disconnected while a
 * monitor is on HDMI, so that Windows never has two displays to arrange on
 * one VidPN source. Plugged: HDMI there first, then the panel gone;
 * unplugged: the panel back first, then HDMI gone, so that Windows always
 * has a display to move to. */
static void Indicate(MW_ADAPTER *A, BOOLEAN Connected)
{
    MW_HDMI *H = &A->Hdmi;
    BOOLEAN excl = H->Exclusive && H->Dsi && H->Children == 2;

    if (!H->Expose)
        return;
    if (excl && !Connected)
        IndicateOne(A, 0, TRUE, L"Hpd_IndicatePanel");
    IndicateOne(A, H->HdmiChild, Connected, L"Hpd_Indicate");
    if (excl && Connected)
        IndicateOne(A, 0, FALSE, L"Hpd_IndicatePanel");
}

/* RK3588 with HdmiExtend: SetPowerState on a child. Only the panel's
 * child (0) drives the backlight; the HDMI child's power (Windows powers
 * a monitor down and up around "Second screen only" and back) used to
 * switch the panel's backlight as well, which left the panel dark after
 * Extend on the board. The panel is lit only while it has a port (not
 * HDMI alone). Trace: R88_ChildPower (child << 8 | on). */
void MwHpdChildPower(MW_ADAPTER *A, ULONG Uid, BOOLEAN On)
{
    MW_HDMI *H = &A->Hdmi;

    MwLog(A, L"R88_ChildPower", (Uid & 0xFFFFFF) << 8 | (On ? 1u : 0u));
    if (Uid != MW_DUAL_PANEL)
        return;
    H->R88PanelD3 = !On;
    MwBacklightPower(A, On && H->PanelVp != MW_PANEL_OFF);
}

/* Something that can leave the screen black, stamped once after each mode
 * set: 1 SetVidPnSourceVisibility(FALSE), 2 the window moved off a primary
 * onto A->Fb (MwScanToFb), 3 a commit with no path. Any IRQL; the poll
 * thread logs it (Blk_*) with a snapshot of the state at that moment. */
void MwHpdBlackEvent(MW_ADAPTER *A, LONG Why)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->MsetTick == 0)
        return;
    if (InterlockedCompareExchange64(&H->BlackTick, (LONG64)KeQueryInterruptTime(), 0) == 0)
        InterlockedExchange(&H->BlackWhy, Why);
}

/* The state of the HDMI scan-out, as registry values Prefix_<name>.
 * Deltas since the last mode set: Flips (SetVidPnSourceAddress calls),
 * Scanned, Copied, NotMapped, Invisible, Mismatch, Maps (primaries entered
 * in the IOMMU), Vsyncs (vsync interrupts the driver sent dxgkrnl, all for
 * target VsyncTgt), Presents and PresentFlips (DxgkDdiPresent, all and
 * flips), Creates and Destroys (allocations), VisOff (visibility-off
 * calls). Refused: the last primary refused at map time, W << 16 | H.
 * Showing: bit 0 window on a primary, 1 scan-out on, 2 IOMMU paging, 3
 * source visible, 4 path active, 5 our framebuffer, 6 Hold, 7 vsync
 * interrupt on, 15:8 rotation. ScanAddr: the last flip's address. Fb:
 * A->Fb. LastFlip: that flip's primary, LastWhy: 0 scanned, 1 scan-out
 * off, 2 not entered, 3 rotated, 4 another size, 9 source invisible.
 * VisOn: visibility-on calls since start. IsSup, Enum, RecFunc, Status,
 * Desc: DDI calls since start. Sup0..Sup5: IsSupportedVidPn answers by
 * reason since start (0 supported). IntOn, IntOff: vsync interrupt
 * switches since start. Mmu0, Mmu1, Fault: the IOMMU registers
 * MwScanCheck reads; Faults, PagingOffs: the faults it took, and (RK3566)
 * how often it then turned translation off; Fixes: pages it entered at a
 * fault; Fault0, Fault0St, Fault0Pte: the first fault's address, status
 * (instance in bit 31) and our own entry for that page (0: none);
 * FaultPte: the same for the last. Ms: ms since boot. */
static void Snapshot(MW_ADAPTER *A, PCWSTR Prefix)
{
    MW_HDMI *H = &A->Hdmi;
    static PCWSTR const names[] = {
        L"Flips", L"Scanned", L"Copied", L"NotMapped", L"Invisible", L"Mismatch", L"Refused", L"Maps",
        L"Vsyncs", L"VsyncTgt", L"Presents", L"PresentFlips", L"Creates", L"Destroys", L"VisOff",
        L"Showing", L"ScanAddr", L"Fb", L"LastFlip", L"LastWhy", L"VisOn",
        L"IsSup", L"Enum", L"RecFunc", L"Status", L"Desc",
        L"Sup0", L"Sup1", L"Sup2", L"Sup3", L"Sup4", L"Sup5", L"IntOn", L"IntOff",
        L"PrimCreates", L"LastPrim", L"LastPrimPitch", L"Describes", L"LastDesc", L"LastDescRef",
        L"Blts", L"Fills", L"LastPresent", L"LastPresentSrc", L"LastPresentDst", L"Ref", L"SharedRef",
        L"ToFbFrom", L"FbSkips", L"VisOff1Ms", L"VisOff2Ms", L"VisOff3Ms", L"VisOff4Ms", L"VisOffN",
        L"Mmu0", L"Mmu1", L"Fault", L"Faults", L"PagingOffs",
        L"Fixes", L"Fault0", L"Fault0St", L"Fault0Pte", L"FaultPte", L"DescRefFix", L"Ms" };
    ULONG v[ARRAYSIZE(names)], fault = 0, k = 0;
    WCHAR buf[48];
    UNICODE_STRING us;

    v[k++] = A->Flips - H->BaseFlips;
    v[k++] = A->ScanFlips - H->BaseScanFlips;
    v[k++] = A->FlipCopies - H->BaseCopies;
    v[k++] = A->WhyNotMapped - H->BaseNotMapped;
    v[k++] = A->WhyInvisible - H->BaseInvisible;
    v[k++] = A->ScanMismatch - H->BaseMismatch;
    v[k++] = A->ScanLastW << 16 | (A->ScanLastH & 0xFFFF);
    v[k++] = A->ScanMaps - H->BaseMaps;
    v[k++] = A->Vsyncs - H->BaseVsyncs;
    v[k++] = H->ActiveTarget;
    v[k++] = A->Presents - H->BasePresents;
    v[k++] = A->PresentFlips - H->BasePresentFlips;
    v[k++] = (ULONG)A->MemCreates - H->BaseCreates;
    v[k++] = (ULONG)A->MemDestroys - H->BaseDestroys;
    v[k++] = (ULONG)H->VisOff - H->BaseVisOff;
    v[k++] = (A->ScanShowing ? 1u : 0) | (A->ScanOn ? 2u : 0) | (A->ScanPaging ? 4u : 0) |
             (A->SourceVisible ? 8u : 0) | (A->PathActive ? 16u : 0) | (H->OnRes ? 32u : 0) |
             (H->Hold ? 64u : 0) | (A->VsyncOn ? 128u : 0) | A->RotDeg << 8;
    v[k++] = A->ScanAddr.LowPart;
    v[k++] = A->Fb.Width << 16 | (A->Fb.Height & 0xFFFF);
    v[k++] = (ULONG)H->LastFlipWH;
    v[k++] = (ULONG)H->LastFlipWhy;
    v[k++] = (ULONG)H->VisOn;
    v[k++] = (ULONG)H->IsSupCalls;
    v[k++] = (ULONG)H->EnumCalls;
    v[k++] = (ULONG)H->RecFunc;
    v[k++] = (ULONG)H->StatusCalls;
    v[k++] = (ULONG)H->DescCalls;
    for (ULONG r = 0; r < 6; r++)
        v[k++] = (ULONG)H->SupBy[r];
    v[k++] = (ULONG)H->IntOn;
    v[k++] = (ULONG)H->IntOff;
    v[k++] = (ULONG)H->PrimCreates;
    v[k++] = (ULONG)H->LastPrimWH;
    v[k++] = (ULONG)H->LastPrimPitch;
    v[k++] = (ULONG)H->Describes;
    v[k++] = (ULONG)H->LastDescWH;
    v[k++] = (ULONG)H->LastDescRef;
    v[k++] = (ULONG)H->PresentBltsH;
    v[k++] = (ULONG)H->PresentFillsH;
    v[k++] = (ULONG)H->LastPresentFlags;
    v[k++] = (ULONG)H->LastPresentSrcWH;
    v[k++] = (ULONG)H->LastPresentDstWH;
    v[k++] = H->RefDen ? (ULONG)(H->RefNum * 100ull / H->RefDen) : 0;
    v[k++] = H->SharedPrimRefDen ? (ULONG)(H->SharedPrimRefNum * 100ull / H->SharedPrimRefDen) : 0;
    v[k++] = (ULONG)H->ToFbFrom;
    v[k++] = (ULONG)H->FbSkips;
    for (ULONG i = 0; i < 4; i++)
        v[k++] = H->VisOffMs[i];
    v[k++] = (ULONG)H->VisOffN;
    v[k++] = MwScanMmuStatus(A, 0, &fault);
    v[k++] = MwScanMmuStatus(A, 1, &fault);
    v[k++] = fault;
    v[k++] = A->ScanFaults;
    v[k++] = A->ScanPagingOffs;
    v[k++] = A->ScanFixes;
    v[k++] = A->ScanFault0Addr;
    v[k++] = A->ScanFault0Status;
    v[k++] = A->ScanFault0Pte;
    v[k++] = A->ScanFaultPte;
    v[k++] = (ULONG)H->DescRefFixes;
    v[k++] = (ULONG)(KeQueryInterruptTime() / 10000);
    for (ULONG i = 0; i < k; i++) {
        RtlInitEmptyUnicodeString(&us, buf, sizeof(buf));
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&us, L"%ws_%ws", Prefix, names[i])))
            MwLog(A, buf, v[i]);
    }
}

static void DualSnapshot(MW_ADAPTER *A);

/* From the poll thread: Chk1_* and the one VOP2 read 3 s after a mode set;
 * Per_* every 5 s for 2 minutes, then every 30 s (Per_N counts them); Blk_*
 * once, at the first poll after a blanking event, with Blk_Why and
 * Blk_EventMs (ms since boot) and Blk_AfterMs (ms after the mode set). */
static void Periodic(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG64 now = KeQueryInterruptTime();

    if (H->MsetTick == 0)
        return;
    if (H->CheckStage == 1 && now >= H->MsetTick + 3000ull * 10000) {
        Snapshot(A, L"Chk1");
        MwLog(A, L"Chk1_VpRaw", MwHdmiVpRawStatus(A));
        MwR68Readback(A, L"Chk1Rb");
        MwR88Readback(A, L"R88Rb");
        H->CheckStage = 2;
    }
    if (!H->BlackLogged && H->BlackTick != 0) {
        H->BlackLogged = TRUE;
        MwLog(A, L"Blk_VisOff1Ms", H->VisOffMs[0]);
        MwLog(A, L"Blk_VisOff2Ms", H->VisOffMs[1]);
        MwLog(A, L"Blk_VisOff3Ms", H->VisOffMs[2]);
        MwLog(A, L"Blk_VisOff4Ms", H->VisOffMs[3]);
        MwLog(A, L"Blk_Why", (ULONG)H->BlackWhy);
        MwLog(A, L"Blk_EventMs", (ULONG)((ULONG64)H->BlackTick / 10000));
        MwLog(A, L"Blk_AfterMs", (ULONG)(((ULONG64)H->BlackTick - H->MsetTick) / 10000));
        Snapshot(A, L"Blk");
        MwR88Readback(A, L"R88BlkRb");
    }
    if (now >= H->NextPer) {
        Snapshot(A, L"Per");
        MwLog(A, L"Per_Sup2Path", (ULONG)H->Sup2Path);
        if (H->Extend)
            DualSnapshot(A);
        if (H->Clone) {
            MwLog(A, L"Dup_Copies", (ULONG)H->CloneCopies);
            MwLog(A, L"Dup_Skips", (ULONG)H->CloneSkips);
            MwLog(A, L"Dup_Vsyncs", H->CloneVsyncs);
        }
        MwR68Readback(A, L"PerRb");
        MwLog(A, L"Per_N", ++H->PerN);
        H->NextPer = now + (now - H->MsetTick < 120000ull * 10000 ? 5000ull : 30000ull) * 10000;
    }
}

/* UsbcDp: about once a second, is a DP sink there (dp.c MwDpSinkThere:
 * AUX answers, and an adapter has a monitor behind it). The firmware
 * forced the controller's HPD high and nobody hears the partner's HPD
 * Attentions under Windows, so AUX is what is trusted. Two readings in a
 * row decide; a new sink's EDID is read again first. Trace: Dp_Changes,
 * Dp_Connected, Dp_Misses. */
static void DpPoll(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    ULONG every = H->PollMs >= 1000 ? 1 : 1000 / H->PollMs;
    BOOLEAN there;

    /* UsbcDp 2: what rkusbcpd said, at once (usbcport.c). */
    if (MwUsbcPortPoll(A) == MW_USBC_GONE && D->Connected) {
        D->Misses = 0;
        D->Connected = FALSE;
        D->Changes++;
        MwLog(A, L"Dp_Changes", D->Changes);
        MwLog(A, L"Dp_Connected", 0);
        IndicateOne(A, D->Child, FALSE, L"Dp_Indicate");
        return;
    }
    if (++D->PollN % every != 0)
        return;
    Lock(&H->HwLock);
    there = MwDpSinkThere(A);
    /* RK3588: the hardware's DP state again about 2 s after a mode set. */
    if (D->RbPending != 0 && --D->RbPending == 0 && D->Live && !H->Busy)
        MwDpReadback(A, L"DpRb2");
    Unlock(&H->HwLock);
    MwDpReadbackLog(A);         /* the trace written outside HwLock */
    if (there == D->Connected) {
        D->Misses = 0;
        /* RK3588, the sink gone: every 5 s without an AUX answer DP0 is
         * reset (MwDpAuxRecover), in case it, not the sink, stopped
         * answering. A pulled adapter (no alt mode any more) just stays
         * gone. Trace, each when it changes: Dp_GoneAux (AuxLast),
         * Dp_GoneNt (the poll's status), Dp_GonePow (MwDpPowerBits),
         * Dp_GoneGrf (VO0_GRF_CON0), Dp_GoneHpd (HPD_STATUS); every 10th
         * poll Dp_GonePolls; Dp_AuxResets at each reset. */
        if (!there && D->R88) {
            ULONG grf, hpd;
            ++D->GoneMisses;
            Lock(&H->HwLock);
            grf = MwDpGoneState(A, &hpd);
            /* Not while rkusbcpd has the PHY (UsbcDp 2). */
            if (D->GoneMisses % 5 == 0 && !H->Busy && !D->PhyHeld)
                MwDpAuxRecover(A);
            Unlock(&H->HwLock);
            if (D->AuxLast != D->LastGoneAux)
                MwLog(A, L"Dp_GoneAux", D->LastGoneAux = D->AuxLast);
            if (D->PollNt != D->LastGoneNt)
                MwLog(A, L"Dp_GoneNt", D->LastGoneNt = D->PollNt);
            if (D->PollPow != D->LastGonePow)
                MwLog(A, L"Dp_GonePow", D->LastGonePow = D->PollPow);
            if (grf != D->LastGoneGrf)
                MwLog(A, L"Dp_GoneGrf", D->LastGoneGrf = grf);
            if (hpd != D->LastGoneHpd)
                MwLog(A, L"Dp_GoneHpd", D->LastGoneHpd = hpd);
            if (D->GoneMisses % 10 == 0)
                MwLog(A, L"Dp_GonePolls", D->GoneMisses);
            if (D->GoneMisses % 5 == 0)
                MwLog(A, L"Dp_AuxResets", D->AuxResets);
        }
        return;
    }
    if (++D->Misses < 2)
        return;
    D->Misses = 0;
    if (there) {
        /* Back (the DP cable behind the adapter replugged, the monitor on
         * again, or another one): its caps and EDID again; Windows then
         * commits a path to it and ApplyDp retrains and sets the mode. */
        Lock(&H->HwLock);
        (void)MwDpRefreshCaps(A);
        (void)MwDpReadEdid(A);
        /* RK3588: VP1 still running for a path Windows kept (no commit
         * need follow, and ApplyDp would find the timing already on the
         * wire): the new sink's link trained now (dp.c MwDpRetrain). */
        if (D->R88 && D->Live && !H->Busy) {
            InterlockedExchange(&H->Busy, 1);
            (void)MwDpRetrain(A);
            InterlockedExchange(&H->Busy, 0);
        }
        Unlock(&H->HwLock);
        MwLog(A, L"Dp_AuxResets", D->AuxResets);
        D->GoneMisses = 0;
    }
    if (!there) {
        /* Gone: the per-poll trace above starts again from here. */
        D->GoneMisses = 0;
        D->LastGoneAux = D->LastGoneNt = D->LastGonePow = D->LastGoneGrf = D->LastGoneHpd = 0xFFFFFFFEu;
        MwLog(A, L"Dp_AuxResets", D->AuxResets);
        MwLog(A, L"Dp_GoneAux", D->AuxLast);
        MwLog(A, L"Dp_GoneNt", D->PollNt);
    }
    D->Connected = there;
    D->Changes++;
    MwLog(A, L"Dp_Changes", D->Changes);
    MwLog(A, L"Dp_Connected", there);
    IndicateOne(A, D->Child, there, L"Dp_Indicate");
}

/* A scrambled mode: once every 2 s, does the sink still descramble (SCDC
 * Scrambler_Status)? A sink that lost it (a power cycle of the monitor, a
 * replug the HPD debounce did not see) is told again. Trace: Scr_Checks,
 * Scr_Lost, Scr_Rewrites. */
static void ScrambleCheck(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG64 now = KeQueryInterruptTime();
    ULONG r;

    if (now < H->NextScrCheck)
        return;
    H->NextScrCheck = now + 2000ull * 10000;
    if (H->Busy)
        return;
    Lock(&H->HwLock);
    r = H->Scrambling && !H->Busy ? MwHdmiScrambleCheck(A) : 0;
    Unlock(&H->HwLock);
    H->ScrChecks++;
    if (r == 1) {
        H->ScrLost++;
        MwLog(A, L"Scr_Lost", H->ScrLost);
    } else if (r == 2) {
        H->ScrRewrites++;
        MwLog(A, L"Scr_Rewrites", H->ScrRewrites);
    }
    if ((H->ScrChecks & 31) == 1)
        MwLog(A, L"Scr_Checks", H->ScrChecks);
}

/* RK3588, nothing connected: when the HDMI port in use has no monitor and
 * the other has one, move to the other (hdmi.c MwR88PortWanted). Its level
 * then counts as an edge and goes through the debounce like a plug; the
 * timing on the wire is forgotten, so that the next commit sets a mode on
 * the new port. Trace: R88_Port, R88_Switches. */
static void R88Select(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG want;

    if (H->Connected || H->Busy)
        return;
    want = MwR88PortWanted(A);
    if (want == H->R88Port)
        return;
    Lock(&H->HwLock);
    if (!H->Busy) {
        MwR88UsePort(A, want);
        if (H->WireKind == MW_WIRE_HDMI)
            RtlZeroMemory(&H->Wire, sizeof(H->Wire));
        H->R88Switches++;
        MwLog(A, L"R88_Switches", H->R88Switches);
    }
    Unlock(&H->HwLock);
}

static VOID HpdThread(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    MW_HDMI *H = &a->Hdmi;

    for (;;) {
        LARGE_INTEGER t;
        ULONG raw;
        BOOLEAN hpd;

        t.QuadPart = -(LONGLONG)H->PollMs * 10000;
        KeWaitForSingleObject(&H->Wake, Executive, KernelMode, FALSE, &t);
        if (H->Stop)
            break;
        Periodic(a);
        if (H->Scrambling && H->Connected)
            ScrambleCheck(a);
        if (H->Dp.On)
            DpPoll(a);
        if (H->R88)
            R88Select(a);
        MwVxRetry(a);               /* a pointer or gamma change HwLock kept out (vop2x.c) */
        hpd = MwHdmiReadHpd(a, &raw);
        H->Polls++;
        if (raw != H->LastRaw) {
            H->LastRaw = raw;
            MwLog(a, L"Hpd_Raw", raw);
        }
        if (hpd != H->Last) {
            /* An edge: start the debounce again. */
            H->Last = hpd;
            H->LastEdge = KeQueryInterruptTime();
            H->Edges++;
            continue;
        }
        if (KeQueryInterruptTime() - H->LastEdge < (ULONG64)H->DebounceMs * 10000)
            continue;
        if (hpd)
            H->SeenHigh = TRUE;
        if (hpd == H->Connected || (!hpd && !H->SeenHigh))
            continue;
        H->Changes++;
        MwLog(a, L"Hpd_Changes", H->Changes);
        MwLog(a, L"Hpd_Edges", H->Edges);       /* raw edges seen so far: bounce shows as more than Changes */
        MwLog(a, L"Hpd_State", hpd);
        if (hpd)
            ReadEdid(a);
        H->Connected = hpd;
        Indicate(a, hpd);
    }
    MwLog(a, L"Hpd_Polls", H->Polls);
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* From StartDevice, after the backlight is known (it says whether the
 * firmware's screen is the panel), before the children are counted. */
void MwHpdStart(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    HANDLE h;
    OBJECT_ATTRIBUTES oa;
    ULONG raw = 0;
    BOOLEAN hpd;

    H->Children = 1;
    if (H->Level == 0)
        return;
    InterlockedExchange(&H->Stop, 0);           /* a restart of the adapter */
    H->Dsi = H->R88 ? H->R88Dsi : (A->BlVa != NULL || (H->R68 && H->R68Dsi));
    if (!NT_SUCCESS(MwHdmiMap(A))) {
        /* Nothing is reported or set; MwHpdDisplayStop still frees. */
        MwLog(A, L"Hpd_Off", 1);
        MwHdmiUnmap(A);
        return;
    }
    MwLog(A, L"Hpd_Powered", MwHdmiPowered(A));

    /* The firmware's timing, as display.c reports it. */
    RtlZeroMemory(&H->FwTiming, sizeof(H->FwTiming));
    H->FwTiming.Clock = A->TimingPixelRate / 1000;
    H->FwTiming.HDisplay = (mwh_u16)A->Fb.Width;
    H->FwTiming.VDisplay = (mwh_u16)A->Fb.Height;
    H->FwTiming.HTotal = (mwh_u16)A->TimingTotalW;
    H->FwTiming.VTotal = (mwh_u16)A->TimingTotalH;
    H->FwTiming.Fw = 1;
    if (H->R68) {
        /* The panel's timing as its port runs it; only for the trace and
         * the dual decisions: the panel is never programmed. */
        H->HavePanel = MwR68PanelTiming(A, &H->Panel);
        MwLog(A, L"R68_Panel", (ULONG)H->Panel.HDisplay << 16 | H->Panel.VDisplay);
    } else if (H->R88) {
        /* RK3588: the same, from what VP2 ran at start; the way back to
         * the panel writes back what the firmware left (hdmi.c). */
        H->HavePanel = MwR88PanelTiming(A, &H->Panel);
        MwLog(A, L"R88_Panel", (ULONG)H->Panel.HDisplay << 16 | H->Panel.VDisplay);
    } else if (H->Dsi && A->Fb.Width == 800 && A->Fb.Height == 1280) {
        TspiPanel(&H->Panel);
        H->HavePanel = TRUE;
    }
    H->Switch = H->Level >= 3 && H->ResVa != NULL && (!H->Dsi || H->HavePanel);
    H->Expose = H->Level >= 2 && (!H->Dsi || H->Switch);
    H->HdmiChild = H->Dsi ? 1 : 0;
    H->Children = (H->Expose && H->Dsi) ? 2 : 1;
    H->WireKind = H->Dsi ? MW_WIRE_DSI : MW_WIRE_HDMI;
    H->Wire = H->FwTiming;
    H->ActiveTarget = 0;
    /* HdmiExtend: two sources only where there are two outputs to give
     * them, the panel's timing to put on VP2, and the driver's own mode
     * sets. The panel starts where the firmware left it, on VP0. */
    H->Extend = H->ExtendSetting && H->Dsi && H->Switch && H->HavePanel && H->Children == 2;
    if (H->R88) {
        /* RK3588: only with VP0 to give HDMI (hdmi.c R88_DualOff 0);
         * HDMI then on VP0 for good. Without it, HdmiExclusive as it was
         * set, as without HdmiExtend. */
        if (H->Extend && H->R88DualWhy != MW_R88_DUAL_OK)
            H->Extend = FALSE;
        if (!H->Extend && H->ExtendSetting)
            H->Exclusive = MwSetting(A, L"HdmiExclusive", 1) != 0;
        H->R88HdmiVp = H->Extend ? R88H_EXT_VP : R88H_FW_VP;
        MwLog(A, L"R88_HdmiVp", H->R88HdmiVp);
    }
    /* UsbcDp: on an HDMI boot (not next to HdmiExtend, which has Esmart1
     * on VP2 for the panel), DP as child 1 and VP1 as source 1, when the
     * firmware entered the alt mode and the sink's DPCD answers. Two
     * sources then, with the dual-source machinery HdmiExtend uses. */
    H->Dp.On = FALSE;
    H->Dp.Child = MW_DPX_DP;
    H->Sources3 = FALSE;
    if (H->R88) {
        /* RK3588 (dp.c, rk3588_dp_calc.h): DP on VP1 as the last child.
         * An HDMI boot: child 1 and source 1 next to HDMI on VP2. A DSI
         * boot with HdmiExtend: child 2 and a third source next to the
         * panel (VP2) and HDMI (VP0). */
        if (H->Dp.Setting && H->Switch && H->Dp.ResVa != NULL && (!H->Dsi || H->Extend) &&
            (MwDpStart(A) || H->Dp.HotPlug)) {
            H->Dp.On = TRUE;
            H->Dp.Child = H->Children;
            H->Dp.Connected = MwDpSinkThere(A);
            H->Children++;
            if (H->Extend)
                H->Sources3 = TRUE;
            H->Extend = TRUE;
        }
        MwLog(A, L"Dp_Child", H->Dp.Child);
        MwLog(A, L"Dp_Sources3", H->Sources3);
        if (H->Dp.On && H->Dp.HotPlug)
            MwUsbcPortOpen(A);
    } else if (H->Dp.Setting && !H->Dsi && H->Switch && !H->Extend && H->Dp.ResVa != NULL && MwDpStart(A)) {
        H->Dp.On = TRUE;
        H->Dp.Connected = MwDpSinkThere(A);
        H->Children = 2;
        H->Extend = TRUE;
    }
    MwLog(A, L"Dp_On", H->Dp.On);
    MwLog(A, L"Dp_Connected", H->Dp.Connected);
    /* PanelEdid (RK3588 default 1, else 0): with a second display the
     * panel child reports an EDID of its own timing, so that dxgkrnl's
     * anchor target, which "PC screen only" lights alone, is the panel
     * and not HDMI (dual_calc.h MwPanelEdid). PanelSizeMm (width << 16 |
     * height) or PanelDiagonal (tenths of an inch, default 101, the 10.1in
     * kit panel) give its size. Panel_Edid: width << 16 | height in mm, 0
     * none. */
    H->PanelEdidSize = 0;
    if (H->Dsi && H->Expose && H->Children >= 2 && MwSetting(A, L"PanelEdid", H->R88 ? 1 : 0) != 0) {
        const MW_TIMING *pt = H->HavePanel ? &H->Panel : &H->FwTiming;
        mwh_u32 wmm, hmm;
        MwPanelSizeMm(MwSetting(A, L"PanelSizeMm", 0), MwSetting(A, L"PanelDiagonal", 101), pt->HDisplay,
                      pt->VDisplay, &wmm, &hmm);
        if (MwPanelEdid(H->PanelEdid, pt, wmm, hmm))
            H->PanelEdidSize = MW_PANEL_EDID_SIZE;
        MwLog(A, L"Panel_Edid", H->PanelEdidSize ? wmm << 16 | (hmm & 0xFFFF) : 0);
    }
    H->PanelVp = H->Dsi ? MW_PANEL_VP0 : MW_PANEL_OFF;
    RtlZeroMemory(&H->S2, sizeof(H->S2));
    H->S2.Visible = TRUE;
    H->S2.Target = MW_DUAL_NONE;
    RtlZeroMemory(&H->S3, sizeof(H->S3));
    H->S3.Visible = TRUE;
    H->S3.Target = MW_DUAL_NONE;
    H->LastDualSup = 0xFFFFFFFFu;
    H->LastDualSup3 = 0xFFFFFFFFu;
    H->LastSup3W = H->LastSup3X = 0xFFFFFFFFu;
    H->LastSupRing = 0xFFFFFFFFu;

    /* The state at start: two readings 10 ms apart. An HDMI boot's output
     * is connected whatever they say (the firmware lit it). */
    (void)MwHdmiReadHpd(A, &raw);
    {
        LARGE_INTEGER t;
        t.QuadPart = -100000;
        KeDelayExecutionThread(KernelMode, FALSE, &t);
    }
    hpd = MwHdmiReadHpd(A, &raw);
    H->LastRaw = raw;
    H->Last = hpd;
    H->LastEdge = KeQueryInterruptTime();
    H->SeenHigh = hpd;
    H->Connected = H->Dsi ? hpd : TRUE;
    MwLog(A, L"Hpd_Raw", raw);
    MwLog(A, L"Hpd_State", hpd);
    if (hpd)
        ReadEdid(A);
    else
        UpdateEdid(A, NULL, 0);
    MwLog(A, L"Hpd_Dsi", H->Dsi);
    MwLog(A, L"Hpd_Expose", H->Expose);
    MwLog(A, L"Hpd_Switch", H->Switch);
    MwLog(A, L"Hpd_Children", H->Children);
    MwLog(A, L"Dual_On", H->Extend);

    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, HpdThread, A))) {
        if (!NT_SUCCESS(ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                                  (PVOID *)&H->Thread, NULL)))
            H->Thread = NULL;
        ZwClose(h);
    }
    H->Started = TRUE;
    MwLog(A, L"Hpd_Thread", H->Thread != NULL);
}

void MwHpdStop(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (!H->Started)
        return;
    InterlockedExchange(&H->Stop, 1);
    KeSetEvent(&H->Wake, IO_NO_INCREMENT, FALSE);
    if (H->Thread != NULL) {
        KeWaitForSingleObject(H->Thread, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(H->Thread);
        H->Thread = NULL;
    }
    MwLog(A, L"Hpd_ModeSets", H->ModeSets);
    MwLog(A, L"Hpd_ModeSetFails", H->ModeSetFails);
    MwLog(A, L"Hpd_Restores", H->Restores);
    H->Started = FALSE;
    /* At level 3 the registers stay mapped until MwHpdDisplayStop, since
     * MwScanStop runs between the two; below it nothing needs them. */
    if (H->Level < 3)
        MwHdmiUnmap(A);
}

/* From MwDisplayStop, after MwScanStop has put the window on A->Fb and
 * turned translation off. The firmware's framebuffer is unmapped. Ours is
 * freed unless it is the one on the screen: a hand-back gives it to the
 * next driver (MwStopDeviceAndReleasePostDisplayOwnership), which then
 * draws in it, so it is left allocated. */
void MwHpdDisplayStop(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    MwUsbcPortClose(A);

    if (H->FwFbVa != NULL) {
        MmUnmapIoSpace(H->FwFbVa, H->FwFbSize);
        H->FwFbVa = NULL;
    }
    if (H->ResVa != NULL && !H->OnRes && !H->S2.OnRes && !H->S3.OnRes && !A->ScanPaging &&
        !(H->Clone && H->CloneTgt == MW_DUAL_HDMI)) {   /* HdmiDuplicate: HDMI still reads it */
        MmFreeContiguousMemorySpecifyCache(H->ResVa, H->ResBytes, MmWriteCombined);
        H->ResVa = NULL;
    }
    if (H->Dp.ResVa != NULL && !H->Dp.OnRes0 && !H->S2.OnDpRes && !H->S3.OnDpRes && !A->ScanPaging &&
        !(H->Clone && H->CloneTgt != MW_DUAL_HDMI)) {
        MmFreeContiguousMemorySpecifyCache(H->Dp.ResVa, H->Dp.ResBytes, MmWriteCombined);
        H->Dp.ResVa = NULL;
    }
    MwDpUnmap(A);
    A->FbVa = NULL;
    MwHdmiUnmap(A);
}

/* ---- children ---- */

NTSTATUS MwHpdQueryChildRelations(MW_ADAPTER *A, PDXGK_CHILD_DESCRIPTOR C, ULONG Size)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG n = H->Children;

    if (Size < (n + 1) * sizeof(DXGK_CHILD_DESCRIPTOR))
        return STATUS_BUFFER_TOO_SMALL;
    RtlZeroMemory(C, (n + 1) * sizeof(DXGK_CHILD_DESCRIPTOR));
    for (ULONG i = 0; i < n; i++) {
        BOOLEAN panel = H->Dsi && i == 0;
        BOOLEAN dp = H->Dp.On && i == H->Dp.Child;
        C[i].ChildDeviceType = TypeVideoOutput;
        C[i].ChildCapabilities.Type.VideoOutput.InterfaceTechnology =
            panel ? D3DKMDT_VOT_INTERNAL : dp ? D3DKMDT_VOT_DISPLAYPORT_EXTERNAL : D3DKMDT_VOT_HDMI;
        C[i].ChildCapabilities.Type.VideoOutput.MonitorOrientationAwareness = D3DKMDT_MOA_NONE;
        C[i].ChildCapabilities.Type.VideoOutput.SupportsSdtvModes = FALSE;
        C[i].ChildCapabilities.HpdAwareness = (panel && !H->Exclusive) ? HpdAwarenessAlwaysConnected
                                                                       : HpdAwarenessInterruptible;
        C[i].AcpiUid = 0;
        C[i].ChildUid = i;
    }
    MwLog(A, L"Hpd_ChildRelations", n);
    return STATUS_SUCCESS;
}

NTSTATUS MwHpdQueryChildStatus(MW_ADAPTER *A, PDXGK_CHILD_STATUS S)
{
    MW_HDMI *H = &A->Hdmi;

    InterlockedIncrement(&H->StatusCalls);
    switch (S->Type) {
    case StatusConnection:
        if (H->Dp.On && S->ChildUid == H->Dp.Child)
            S->HotPlug.Connected = H->Dp.Connected;
        else if (S->ChildUid == H->HdmiChild)
            S->HotPlug.Connected = H->Connected;
        else
            S->HotPlug.Connected = !(H->Exclusive && H->Dsi && H->Children == 2 && H->Connected);
        return STATUS_SUCCESS;
    case StatusRotation:
        S->Rotation.Angle = 0;
        return STATUS_SUCCESS;
    default:
        return STATUS_NOT_SUPPORTED;
    }
}

/* The HDMI child's EDID: the one DDC returned, else (an HDMI boot) the
 * firmware's from the DSDT, as display.c serves it. */
NTSTATUS MwHpdQueryDeviceDescriptor(MW_ADAPTER *A, ULONG ChildUid, PDXGK_DEVICE_DESCRIPTOR D)
{
    MW_HDMI *H = &A->Hdmi;
    const UCHAR *e = NULL;
    ULONG size = 0, off, len, n;
    NTSTATUS st = STATUS_SUCCESS;

    if (H->Dp.On && ChildUid == H->Dp.Child) {
        /* DP's EDID, as dp.c read it over AUX. */
        Lock(&H->StateLock);
        e = H->Dp.Edid;
        size = H->Dp.EdidSize;
    } else if (ChildUid != H->HdmiChild) {
        return STATUS_MONITOR_NO_DESCRIPTOR;
    } else {
        Lock(&H->StateLock);
    }
    if (e != NULL) {
        ;                       /* DP's, taken above */
    } else if (H->EdidSize != 0) {
        e = H->Edid;
        size = H->EdidSize;
    } else if (!H->Dsi && A->EdidSize != 0) {
        e = A->Edid;
        size = A->EdidSize;
    }
    off = D->DescriptorOffset;
    len = D->DescriptorLength;
    if (size == 0) {
        st = STATUS_MONITOR_NO_DESCRIPTOR;
    } else if (off >= size) {
        st = STATUS_MONITOR_NO_MORE_DESCRIPTOR_DATA;
    } else if (D->DescriptorBuffer == NULL || len == 0) {
        st = STATUS_INVALID_PARAMETER;
    } else {
        n = min(len, size - off);
        RtlCopyMemory(D->DescriptorBuffer, e + off, n);
        if (n < len)
            RtlZeroMemory((PUCHAR)D->DescriptorBuffer + n, len - n);
    }
    Unlock(&H->StateLock);
    return st;
}

/* ---- level 3: the VidPN ---- */

/* The timings a target offers. The panel: the firmware's, as display.c
 * reports it. HDMI: UpdateEdid's, else the safe set. */
static ULONG TargetModes(MW_ADAPTER *A, ULONG Target, MW_TIMING *Out)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG n = 0;

    if (H->Dsi && Target == 0) {
        Out[0] = H->FwTiming;
        return 1;
    }
    if (H->Dp.On && Target == H->Dp.Child) {
        Lock(&H->StateLock);
        n = H->Dp.ModeCount;
        RtlCopyMemory(Out, H->Dp.Modes, n * sizeof(MW_TIMING));
        Unlock(&H->StateLock);
        return n;
    }
    if (Target != H->HdmiChild)
        return 0;
    Lock(&H->StateLock);
    n = H->ModeCount;
    RtlCopyMemory(Out, H->Modes, n * sizeof(MW_TIMING));
    Unlock(&H->StateLock);
    if (n == 0) {
        n = MwHdmiModes(NULL, 0, H->ResMaxPixels, Out, MW_HDMI_MODES);
        if (H->R68)
            n = MwR68Filter(Out, n);
    }
    return n;
}

static ULONG PixelRate(MW_ADAPTER *A, const MW_TIMING *T)
{
    return T->Fw ? A->TimingPixelRate : T->Clock * 1000;
}

static void Signal(MW_ADAPTER *A, const MW_TIMING *T, D3DKMDT_VIDEO_SIGNAL_INFO *S)
{
    ULONG rate = PixelRate(A, T);

    S->VideoStandard = D3DKMDT_VSS_OTHER;
    S->TotalSize.cx = T->HTotal;
    S->TotalSize.cy = T->VTotal;
    S->ActiveSize.cx = T->HDisplay;
    S->ActiveSize.cy = T->VDisplay;
    S->PixelRate = rate;
    S->HSyncFreq.Numerator = rate;
    S->HSyncFreq.Denominator = T->HTotal;
    S->VSyncFreq.Numerator = rate;
    S->VSyncFreq.Denominator = (ULONG)T->HTotal * T->VTotal;
    S->ScanLineOrdering = D3DDDI_VSSLO_PROGRESSIVE;
}

static BOOLEAN SignalIs(MW_ADAPTER *A, const MW_TIMING *T, const D3DKMDT_VIDEO_SIGNAL_INFO *S)
{
    return S->ActiveSize.cx == T->HDisplay && S->ActiveSize.cy == T->VDisplay &&
           S->TotalSize.cx == T->HTotal && S->TotalSize.cy == T->VTotal && S->PixelRate == PixelRate(A, T);
}

static UINT StrideFor(MW_ADAPTER *A, UINT W, UINT H2)
{
    MW_HDMI *H = &A->Hdmi;
    return (W == H->FwFb.Width && H2 == H->FwFb.Height) ? H->FwFb.Pitch : W * 4;
}

static BOOLEAN PinnedSource(const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp, D3DDDI_VIDEO_PRESENT_SOURCE_ID Src,
                            UINT *W, UINT *H2)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
    const D3DKMDT_VIDPN_SOURCE_MODE *p = NULL;
    BOOLEAN found = FALSE;

    if (!NT_SUCCESS(V->pfnAcquireSourceModeSet(Vp, Src, &set, &si)))
        return FALSE;
    if (NT_SUCCESS(si->pfnAcquirePinnedModeInfo(set, &p)) && p != NULL) {
        if (p->Type == D3DKMDT_RMT_GRAPHICS) {
            *W = p->Format.Graphics.PrimSurfSize.cx;
            *H2 = p->Format.Graphics.PrimSurfSize.cy;
            found = TRUE;
        }
        si->pfnReleaseModeInfo(set, p);
    }
    V->pfnReleaseSourceModeSet(Vp, set);
    return found;
}

/* The timing pinned on a target, by index into its list; -1 none or not ours. */
static LONG PinnedTarget(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp,
                         D3DDDI_VIDEO_PRESENT_TARGET_ID Tgt, const MW_TIMING *M, ULONG N, BOOLEAN *Any)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ti;
    const D3DKMDT_VIDPN_TARGET_MODE *p = NULL;
    LONG idx = -1;

    *Any = FALSE;
    if (!NT_SUCCESS(V->pfnAcquireTargetModeSet(Vp, Tgt, &set, &ti)))
        return -1;
    if (NT_SUCCESS(ti->pfnAcquirePinnedModeInfo(set, &p)) && p != NULL) {
        *Any = TRUE;
        for (ULONG i = 0; i < N; i++)
            if (SignalIs(A, &M[i], &p->VideoSignalInfo)) {
                idx = (LONG)i;
                break;
            }
        ti->pfnReleaseModeInfo(set, p);
    }
    V->pfnReleaseTargetModeSet(Vp, set);
    return idx;
}

static NTSTATUS AddSourceModes(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp,
                               D3DDDI_VIDEO_PRESENT_SOURCE_ID Src, const MW_TIMING *M, ULONG N, LONG Only)
{
    D3DKMDT_HVIDPNSOURCEMODESET set;
    const DXGK_VIDPNSOURCEMODESET_INTERFACE *si;
    NTSTATUS st;

    st = V->pfnCreateNewSourceModeSet(Vp, Src, &set, &si);
    if (!NT_SUCCESS(st))
        return st;
    for (ULONG i = 0; i < N && NT_SUCCESS(st); i++) {
        D3DKMDT_VIDPN_SOURCE_MODE *mode;
        BOOLEAN dup = FALSE;
        if (Only >= 0 && (M[i].HDisplay != M[Only].HDisplay || M[i].VDisplay != M[Only].VDisplay))
            continue;
        for (ULONG k = 0; k < i; k++)
            if (M[k].HDisplay == M[i].HDisplay && M[k].VDisplay == M[i].VDisplay)
                dup = TRUE;
        if (dup)
            continue;
        st = si->pfnCreateNewModeInfo(set, &mode);
        if (!NT_SUCCESS(st))
            break;
        mode->Type = D3DKMDT_RMT_GRAPHICS;
        mode->Format.Graphics.PrimSurfSize.cx = M[i].HDisplay;
        mode->Format.Graphics.PrimSurfSize.cy = M[i].VDisplay;
        mode->Format.Graphics.VisibleRegionSize = mode->Format.Graphics.PrimSurfSize;
        mode->Format.Graphics.Stride = StrideFor(A, M[i].HDisplay, M[i].VDisplay);
        mode->Format.Graphics.PixelFormat = D3DDDIFMT_A8R8G8B8;
        mode->Format.Graphics.ColorBasis = D3DKMDT_CB_SRGB;
        mode->Format.Graphics.PixelValueAccessMode = D3DKMDT_PVAM_DIRECT;
        st = si->pfnAddMode(set, mode);
        if (!NT_SUCCESS(st)) {
            si->pfnReleaseModeInfo(set, mode);
            if (st == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
                st = STATUS_SUCCESS;
        }
    }
    if (NT_SUCCESS(st))
        st = V->pfnAssignSourceModeSet(Vp, Src, set);
    if (!NT_SUCCESS(st))
        V->pfnReleaseSourceModeSet(Vp, set);
    return st;
}

static NTSTATUS AddTargetModes(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp,
                               D3DDDI_VIDEO_PRESENT_TARGET_ID Tgt, const MW_TIMING *M, ULONG N,
                               BOOLEAN SizePinned, UINT W, UINT H2)
{
    D3DKMDT_HVIDPNTARGETMODESET set;
    const DXGK_VIDPNTARGETMODESET_INTERFACE *ti;
    NTSTATUS st;

    st = V->pfnCreateNewTargetModeSet(Vp, Tgt, &set, &ti);
    if (!NT_SUCCESS(st))
        return st;
    for (ULONG i = 0; i < N && NT_SUCCESS(st); i++) {
        D3DKMDT_VIDPN_TARGET_MODE *mode;
        if (SizePinned && (M[i].HDisplay != W || M[i].VDisplay != H2))
            continue;
        st = ti->pfnCreateNewModeInfo(set, &mode);
        if (!NT_SUCCESS(st))
            break;
        /* One target mode per timing: a size at several refresh rates is
         * several target modes with one source mode (AddSourceModes), which
         * is what Settings > Display > Advanced display lists as refresh
         * rates. Preferred: the monitor's preferred mode (the list's first)
         * alone, also when the source size pinned leaves it out. */
        Signal(A, &M[i], &mode->VideoSignalInfo);
        mode->Preference = i == 0 ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
        st = ti->pfnAddMode(set, mode);
        if (!NT_SUCCESS(st)) {
            ti->pfnReleaseModeInfo(set, mode);
            if (st == STATUS_GRAPHICS_MODE_ALREADY_IN_MODESET)
                st = STATUS_SUCCESS;
        }
    }
    if (NT_SUCCESS(st))
        st = V->pfnAssignTargetModeSet(Vp, Tgt, set);
    if (!NT_SUCCESS(st))
        V->pfnReleaseTargetModeSet(Vp, set);
    return st;
}

/* A VidPN decision for the trace, written only when it differs from the
 * last one (dxgkrnl asks many times). */
static void LogOnChange(MW_ADAPTER *A, PCWSTR Name, ULONG *Last, ULONG V)
{
    if (*Last == V)
        return;
    *Last = V;
    MwLog(A, Name, V);
}

/* HdmiExtend's VidPN (the end of this file). */
static NTSTATUS DualIsSupported(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, DXGKARG_ISSUPPORTEDVIDPN *Arg);
static NTSTATUS DualCommit(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, const DXGKARG_COMMITVIDPN *Arg);
static NTSTATUS DpDualCommit(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, const DXGKARG_COMMITVIDPN *Arg);
/* HdmiDuplicate (the end of this file). */
#define MW_CLONE_NONE   0xFFu
#define MW_CLONE_SRC    0xFEu           /* ApplyHdmi's Src for a clone: no source is bound */
static ULONG CloneSource(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp);
static ULONG CloneModes(MW_ADAPTER *A, MW_TIMING *M, ULONG N);
static BOOLEAN CloneFits(MW_ADAPTER *A, ULONG Tgt, UINT PW, UINT PH, UINT Deg, const MW_TIMING *T, MW_R88_SCL *S);
static void CloneSet(MW_ADAPTER *A, BOOLEAN On);
static void CloneUnscale(MW_ADAPTER *A, ULONG Tgt, const MW_TIMING *T);
static void CloneBlack(MW_ADAPTER *A, ULONG Tgt, const MW_TIMING *T);
static void CloneStart(MW_ADAPTER *A, ULONG Tgt, const MW_TIMING *T, UINT PW, UINT PH, const MW_R88_SCL *S);

/* Hpd_IsSup: target | reason << 8 | supported << 16 | paths << 24. Reason:
 * 0 fine, 1 not source 0 or more than one path (clone/extend), 2 the target
 * has no modes, 3 the pinned source size is none of the target's (then
 * Hpd_IsSupSize is that size), 4 the pinned target mode is not ours, 5 the
 * pinned source and target sizes differ. */
NTSTATUS MwHpdIsSupportedVidPn(MW_ADAPTER *A, DXGKARG_ISSUPPORTEDVIDPN *Arg)
{
    MW_HDMI *H = &A->Hdmi;
    const DXGK_VIDPN_INTERFACE *v;
    D3DKMDT_HVIDPNTOPOLOGY topo;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    MW_TIMING m[MW_HDMI_MODES];
    ULONG paths = 0, reason = 0, target = 0xFF, twoPath = 0;
    UINT w = 0, h = 0;
    NTSTATUS st;

    InterlockedIncrement(&H->IsSupCalls);
    Arg->IsVidPnSupported = FALSE;
    if (Arg->hDesiredVidPn == 0) {
        Arg->IsVidPnSupported = TRUE;
        return STATUS_SUCCESS;
    }
    st = A->Dxgk.DxgkCbQueryVidPnInterface(Arg->hDesiredVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(st))
        return st;
    if (H->Extend)
        return DualIsSupported(A, v, Arg);
    st = v->pfnGetTopology(Arg->hDesiredVidPn, &topo, &ti);
    if (!NT_SUCCESS(st))
        return st;
    st = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        ULONG n = TargetModes(A, path->VidPnTargetId, m);
        BOOLEAN any;
        LONG t;

        paths++;
        target = path->VidPnTargetId;
        if (paths <= 2)
            twoPath |= ((path->VidPnSourceId & 0xFF) << 8 | (path->VidPnTargetId & 0xFF)) << (paths == 1 ? 16 : 0);
        if (reason == 0 && (path->VidPnSourceId != 0 || paths > 1))
            reason = 1;
        if (reason == 0 && n == 0)
            reason = 2;
        if (reason == 0 && PinnedSource(v, Arg->hDesiredVidPn, 0, &w, &h)) {
            BOOLEAN size = FALSE;
            for (ULONG i = 0; i < n; i++)
                if (m[i].HDisplay == w && m[i].VDisplay == h)
                    size = TRUE;
            if (!size) {
                reason = 3;
                MwLog(A, L"Hpd_IsSupSize", w << 16 | (h & 0xFFFF));
            }
        }
        if (reason == 0) {
            t = PinnedTarget(A, v, Arg->hDesiredVidPn, path->VidPnTargetId, m, n, &any);
            if (any && t < 0)
                reason = 4;
            else if (any && w != 0 && (m[t].HDisplay != w || m[t].VDisplay != h))
                reason = 5;
        }
        st = ti->pfnAcquireNextPathInfo(topo, path, &next);
        ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    Arg->IsVidPnSupported = reason == 0;
    InterlockedIncrement(&H->SupBy[reason]);
    if (paths >= 2)
        InterlockedExchange(&H->Sup2Path, (LONG)twoPath);
    LogOnChange(A, L"Hpd_IsSup", &H->LastSup, (target & 0xFF) | reason << 8 | (reason == 0 ? 1u : 0) << 16 | paths << 24);
    return STATUS_SUCCESS;
}


/* RK3588 Dual_RotOffer (the panel's path, target 0) and Dual_RotOffer1
 * (any other target's), when they change: target | source << 8 | rotation
 * offered << 16 | the clone's second display << 17 | the path's rotation
 * as Windows gave it (D3DKMDT_VPPR_*: 1..4 identity to 270, 0xFE
 * unpinned) << 20 | a transformation of the path was the enumeration pivot
 * << 28 | which (1 scaling, 2 rotation) << 29.
 * What Settings can turn a Duplicate by is what was offered on both. */
static void RotOffer(MW_ADAPTER *A, const D3DKMDT_VIDPN_PRESENT_PATH *Path, BOOLEAN Offered, BOOLEAN Scaled,
                     ULONG Pivot)
{
    ULONG v = (Path->VidPnTargetId & 0xFF) | (Path->VidPnSourceId & 0xFF) << 8 | (Offered ? 1u : 0) << 16 |
              (Scaled ? 1u : 0) << 17 | ((ULONG)Path->ContentTransformation.Rotation & 0xFF) << 20 |
              (Pivot != 0 ? 1u : 0) << 28 | (Pivot & 3) << 29;

    if (Path->VidPnTargetId == MW_DUAL_PANEL)
        LogOnChange(A, L"Dual_RotOffer", &A->Hdmi.LastRotOffer, v);
    else
        LogOnChange(A, L"Dual_RotOffer1", &A->Hdmi.LastRotOffer1, v);
}

NTSTATUS MwHpdEnumVidPnCofuncModality(MW_ADAPTER *A, const DXGKARG_ENUMVIDPNCOFUNCMODALITY *Arg)
{
    const DXGK_VIDPN_INTERFACE *v;
    D3DKMDT_HVIDPNTOPOLOGY topo;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    D3DKMDT_HVIDPN vp = Arg->hConstrainingVidPn;
    MW_TIMING m[MW_HDMI_MODES];
    ULONG cs;
    NTSTATUS st;

    InterlockedIncrement(&A->Hdmi.EnumCalls);
    st = A->Dxgk.DxgkCbQueryVidPnInterface(vp, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(st))
        return st;
    st = v->pfnGetTopology(vp, &topo, &ti);
    if (!NT_SUCCESS(st))
        return st;
    cs = CloneSource(A, v, vp);
    st = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        D3DKMDT_ENUMCOFUNCMODALITY_PIVOT_TYPE pt = Arg->EnumPivotType;
        BOOLEAN srcPivot = pt == D3DKMDT_EPT_VIDPNSOURCE && Arg->EnumPivot.VidPnSourceId == path->VidPnSourceId;
        BOOLEAN tgtPivot = pt == D3DKMDT_EPT_VIDPNTARGET && Arg->EnumPivot.VidPnTargetId == path->VidPnTargetId;
        BOOLEAN xfPath = Arg->EnumPivot.VidPnSourceId == path->VidPnSourceId &&
                         Arg->EnumPivot.VidPnTargetId == path->VidPnTargetId;
        BOOLEAN scPivot = pt == D3DKMDT_EPT_SCALING && xfPath, rotPivot = pt == D3DKMDT_EPT_ROTATION && xfPath;
        ULONG pivotKind = scPivot ? 1u : rotPivot ? 2u : 0u;
        unsigned updSup;
        ULONG n = TargetModes(A, path->VidPnTargetId, m);
        UINT w = 0, h = 0;
        /* HdmiDuplicate: the second display of a clone shows the panel's
         * source mode scaled: none of its sizes for the source, every
         * timing its window can scale the panel's desktop to. */
        BOOLEAN scaled = cs != MW_CLONE_NONE && path->VidPnSourceId == cs && path->VidPnTargetId != MW_DUAL_PANEL;
        BOOLEAN srcPinned = PinnedSource(v, vp, path->VidPnSourceId, &w, &h), any;
        LONG tgt;
        NTSTATUS r = STATUS_SUCCESS;

        if (scaled)
            n = CloneModes(A, m, n);
        tgt = PinnedTarget(A, v, vp, path->VidPnTargetId, m, n, &any);

        /* Hpd_Enum: target | source pinned << 8 | target pinned << 9 |
         * pinned target is ours << 10 | modes << 16 | pinned source W/8 << 20. */
        LogOnChange(A, L"Hpd_Enum", &A->Hdmi.LastEnum,
                    (path->VidPnTargetId & 0xFF) | (srcPinned ? 1u << 8 : 0) | (any ? 1u << 9 : 0) |
                    (tgt >= 0 ? 1u << 10 : 0) | (n & 0xF) << 16 | ((w / 8) & 0xFFF) << 20);

        if (!srcPivot && !srcPinned && n != 0 && !scaled) {
            r = AddSourceModes(A, v, vp, path->VidPnSourceId, m, n, any ? tgt : -1);
            if (!NT_SUCCESS(r))
                MwLog(A, L"Fail_HpdAddSourceMode", (ULONG)r);
        }
        if (NT_SUCCESS(r) && !tgtPivot && !any && n != 0) {
            r = AddTargetModes(A, v, vp, path->VidPnTargetId, m, n, srcPinned && !scaled, w, h);
            if (!NT_SUCCESS(r))
                MwLog(A, L"Fail_HpdAddTargetMode", (ULONG)r);
        }
        /* Identity scaling only; rotation as display.c offers it. A
         * clone's paths come with the rotation pinned, and dxgkrnl checks
         * the next pin against what the path holds, refusing it before any
         * call here: their rotation support is restated pinned or not
         * (MwDualSupportUpdate). */
        updSup = MwDualSupportUpdate(path->ContentTransformation.Scaling == D3DKMDT_VPPS_UNPINNED,
                                     (unsigned)path->ContentTransformation.Rotation, scPivot, rotPivot,
                                     cs != MW_CLONE_NONE && path->VidPnSourceId == cs);
        if (NT_SUCCESS(r) && updSup != 0) {
            D3DKMDT_VIDPN_PRESENT_PATH upd = *path;
            if (updSup & MW_DUAL_UPD_SCALING) {
                RtlZeroMemory(&upd.ContentTransformation.ScalingSupport, sizeof(upd.ContentTransformation.ScalingSupport));
                if (scaled)
                    upd.ContentTransformation.ScalingSupport.AspectRatioCenteredMax = 1;   /* letterboxed */
                else
                    upd.ContentTransformation.ScalingSupport.Identity = 1;
            }
            if (updSup & MW_DUAL_UPD_ROTATION) {
                RtlZeroMemory(&upd.ContentTransformation.RotationSupport, sizeof(upd.ContentTransformation.RotationSupport));
                upd.ContentTransformation.RotationSupport.Identity = 1;
                /* HdmiExtend: rotation is the adapter's (A->RotDeg), so
                 * source 0's alone; source 1 is offered identity. */
                /* The clone's second display shows the desktop upright
                 * whatever its path says (the copy turns it); offering every
                 * rotation lets Windows rotate the duplicated desktop. */
                if (scaled || (A->Hdmi.R88 && A->Hdmi.Dsi && A->Hdmi.Extend
                        ? path->VidPnTargetId == MW_DUAL_PANEL  /* RK3588: the panel, on any source */
                        : !(A->Hdmi.Extend && path->VidPnSourceId != 0))) {
                    upd.ContentTransformation.RotationSupport.Rotate90 = 1;
                    upd.ContentTransformation.RotationSupport.Rotate180 = 1;
                    upd.ContentTransformation.RotationSupport.Rotate270 = 1;
                }
                if (A->Hdmi.R88 && A->Hdmi.Extend)
                    RotOffer(A, path, upd.ContentTransformation.RotationSupport.Rotate90 != 0, scaled, pivotKind);
                Mw2xRotationSupport(&upd.ContentTransformation.RotationSupport);
            }
            r = ti->pfnUpdatePathSupportInfo(topo, &upd);
        } else if (NT_SUCCESS(r) && A->Hdmi.R88 && A->Hdmi.Extend) {
            RotOffer(A, path, FALSE, scaled, pivotKind);  /* nothing offered: pinned, or the pivot */
        }
        if (!NT_SUCCESS(r)) {
            /* Dual_EnumFails, Dual_EnumFail (the status), Dual_EnumFailPath
             * (source << 8 | target | the pivot type << 16). */
            MwLog(A, L"Dual_EnumFails", ++A->Hdmi.EnumFails);
            MwLog(A, L"Dual_EnumFail", (ULONG)r);
            MwLog(A, L"Dual_EnumFailPath", (path->VidPnSourceId & 0xFF) << 8 | (path->VidPnTargetId & 0xFF) |
                                               ((ULONG)pt & 0xFF) << 16);
            ti->pfnReleasePathInfo(topo, path);
            return r;
        }
        st = ti->pfnAcquireNextPathInfo(topo, path, &next);
        ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    return st == STATUS_GRAPHICS_NO_MORE_ELEMENTS_IN_DATASET ? STATUS_SUCCESS : st;
}

/* The CPU writers of A->FbVa that do not hold CopyLock: in while no switch
 * is under way. At level 0 to 2 the framebuffer never moves and this is
 * always TRUE with nothing counted. Any IRQL. */
BOOLEAN MwHpdFbEnter(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (!H->Switch)
        return TRUE;
    InterlockedIncrement(&H->FbUsers);
    if (H->FbSwitch) {
        InterlockedDecrement(&H->FbUsers);
        InterlockedIncrement(&H->FbSkips);
        return FALSE;
    }
    return TRUE;
}

void MwHpdFbLeave(MW_ADAPTER *A)
{
    if (A->Hdmi.Switch)
        InterlockedDecrement(&A->Hdmi.FbUsers);
}

/* Which framebuffer A->Fb is: ours at W x H, or the firmware's. Under
 * CopyLock, which the copy thread holds while it writes A->FbVa, and with
 * the other writers (MwHpdFbEnter) drained first: a blt present or the
 * clear at visibility off that read the new FbVa with the old size would
 * write past the end of the firmware's 4 MB mapping. PASSIVE_LEVEL. */
/* Which framebuffer: MW_FB_FW the firmware's, MW_FB_RES the driver's
 * (HDMI mode sets), MW_FB_DP UsbcDp's (DP mode sets). TRUE and FALSE are
 * the first two, as callers before UsbcDp pass them. */
#define MW_FB_FW    0u
#define MW_FB_RES   1u
#define MW_FB_DP    2u

static void UseFb(MW_ADAPTER *A, ULONG Res, UINT W, UINT H2)
{
    MW_HDMI *H = &A->Hdmi;

    InterlockedExchange(&H->FbSwitch, 1);
    for (ULONG i = 0; i < 5000 && H->FbUsers != 0; i++)
        KeStallExecutionProcessor(10);      /* a blt is at most a frame's copy */
    ExAcquireFastMutex(&A->CopyLock);
    if (Res == MW_FB_RES || Res == MW_FB_DP) {
        A->Fb.PhysicAddress = Res == MW_FB_DP ? H->Dp.ResPa : H->ResPa;
        A->Fb.Width = W;
        A->Fb.Height = H2;
        A->Fb.Pitch = W * 4;
        A->FbVa = Res == MW_FB_DP ? H->Dp.ResVa : H->ResVa;
        A->FbSize = (SIZE_T)W * 4 * H2;
    } else {
        A->Fb = H->FwFb;
        A->FbVa = H->FwFbVa;
        A->FbSize = H->FwFbSize;
    }
    H->OnRes = Res == MW_FB_RES;
    H->Dp.OnRes0 = Res == MW_FB_DP;
    A->ScanShowing = FALSE;     /* the window is on A->Fb now */
    KeMemoryBarrier();
    ExReleaseFastMutex(&A->CopyLock);
    InterlockedExchange(&H->FbSwitch, 0);
}

/* An extra source's state: source 1's, or source 2's (RK3588 UsbcDp next
 * to HdmiExtend). */
MW_SRC2 *MwDualSrc(MW_ADAPTER *A, ULONG Src)
{
    return Src == 2 ? &A->Hdmi.S3 : &A->Hdmi.S2;
}

/* HdmiExtend: UseFb for source 1 (or 2), the same way. */
static void BindX(MW_ADAPTER *A, MW_SRC2 *s, ULONG Res, UINT W, UINT H2)
{
    MW_HDMI *H = &A->Hdmi;

    InterlockedExchange(&H->FbSwitch, 1);
    for (ULONG i = 0; i < 5000 && H->FbUsers != 0; i++)
        KeStallExecutionProcessor(10);
    ExAcquireFastMutex(&A->CopyLock);
    if (Res == MW_FB_RES || Res == MW_FB_DP) {
        s->FbPa = Res == MW_FB_DP ? H->Dp.ResPa : H->ResPa;
        s->FbVa = Res == MW_FB_DP ? H->Dp.ResVa : H->ResVa;
        s->FbW = W;
        s->FbH = H2;
        s->FbPitch = W * 4;
        s->FbSize = (SIZE_T)W * 4 * H2;
    } else {
        s->FbPa = H->FwFb.PhysicAddress;
        s->FbVa = H->FwFbVa;
        s->FbW = H->FwFb.Width;
        s->FbH = H->FwFb.Height;
        s->FbPitch = H->FwFb.Pitch;
        s->FbSize = H->FwFbSize;
    }
    s->OnRes = Res == MW_FB_RES;
    s->OnDpRes = Res == MW_FB_DP;
    s->Showing = FALSE;
    KeMemoryBarrier();
    ExReleaseFastMutex(&A->CopyLock);
    InterlockedExchange(&H->FbSwitch, 0);
}

/* The framebuffer of source Src (0, 1 or 2). Source 0 is UseFb, as always. */
static void BindFb(MW_ADAPTER *A, ULONG Src, ULONG Res, UINT W, UINT H2)
{
    if (Src != 0)
        BindX(A, MwDualSrc(A, Src), Res, W, H2);
    else
        UseFb(A, Res, W, H2);
}

/* HdmiDiag 2: eight vertical bars (white, yellow, cyan, green, magenta,
 * red, blue, black) and a white 8-pixel frame, in our framebuffer before
 * the window is pointed at it. On the monitor: the window, its address,
 * stride and size and the IOMMU entries of our framebuffer are right. */
static void Pattern(PUCHAR Va, UINT W, UINT H2)
{
    static const ULONG bar[8] = { 0xFFFFFFFF, 0xFFFFFF00, 0xFF00FFFF, 0xFF00FF00,
                                  0xFFFF00FF, 0xFFFF0000, 0xFF0000FF, 0xFF000000 };
    for (UINT y = 0; y < H2; y++) {
        PULONG row = (PULONG)(Va + (SIZE_T)y * W * 4);
        for (UINT x = 0; x < W; x++)
            row[x] = (x < 8 || y < 8 || x >= W - 8 || y >= H2 - 8) ? 0xFFFFFFFF : bar[x * 8 / W];
    }
}

/* The counters the checkpoints compare against, and when to take them. */
static void Baseline(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    H->BaseFlips = A->Flips;
    H->BaseScanFlips = A->ScanFlips;
    H->BaseCopies = A->FlipCopies;
    H->BaseNotMapped = A->WhyNotMapped;
    H->BaseInvisible = A->WhyInvisible;
    H->BaseMismatch = A->ScanMismatch;
    H->BaseMaps = A->ScanMaps;
    H->BaseVsyncs = A->Vsyncs;
    H->BasePresents = A->Presents;
    H->BasePresentFlips = A->PresentFlips;
    H->BaseCreates = (ULONG)A->MemCreates;
    H->BaseDestroys = (ULONG)A->MemDestroys;
    H->BaseVisOff = (ULONG)H->VisOff;
    InterlockedExchange(&H->VisOffN, 0);
    RtlZeroMemory(H->VisOffMs, sizeof(H->VisOffMs));
    H->MsetTick = KeQueryInterruptTime();
    H->CheckStage = 1;
    H->NextPer = H->MsetTick + 5000ull * 10000;
    H->PerN = 0;
    InterlockedExchange64(&H->BlackTick, 0);
    H->BlackLogged = FALSE;
}

/* After a failed mode set: the timing that was on the wire before, again,
 * with the window on the framebuffer it had (ours at that size, or the
 * firmware's). Prev may be the firmware's timing (Fw, syncs unknown): then
 * the list's own entry for it if one has its syncs, else the CEA-861 or DMT
 * timing it is (MwKnownTiming). Under HwLock, Busy set. Trace: Mset_Restore
 * (its status, 0xFFFFFFFF when there was nothing to restore),
 * Mset_RestoreMode, Hpd_RestoreOk. */
static void Restore(MW_ADAPTER *A, const MW_TIMING *Prev, BOOLEAN PrevRes, ULONG Src)
{
    MW_HDMI *H = &A->Hdmi;
    MW_TIMING back = *Prev;
    NTSTATUS st;
    BOOLEAN ok = Prev->Clock != 0;

    if (ok && back.Fw) {
        ok = FALSE;
        Lock(&H->StateLock);
        for (ULONG i = 0; i < H->ModeCount && !ok; i++)
            if (!H->Modes[i].Fw && MwTimingEqual(&H->Modes[i], Prev)) {
                back = H->Modes[i];
                ok = TRUE;
            }
        Unlock(&H->StateLock);
        if (!ok)
            ok = MwKnownTiming(Prev, &back) != 0;
    }
    if (!ok || (PrevRes && (H->ResVa == NULL || (SIZE_T)back.HDisplay * 4 * back.VDisplay > H->ResBytes)) ||
        (!PrevRes && H->FwFbVa == NULL)) {
        MwLog(A, L"Mset_Restore", 0xFFFFFFFFu);
        return;
    }
    MwLog(A, L"Mset_RestoreMode", (ULONG)back.HDisplay << 16 | back.VDisplay);
    if (PrevRes) {
        st = MwHdmiModeSet(A, &back, H->ResPa.LowPart, (ULONG)back.HDisplay * 4);
        if (Src != MW_CLONE_SRC)
            BindFb(A, Src, TRUE, back.HDisplay, back.VDisplay);
    } else {
        st = MwHdmiModeSet(A, &back, H->FwFb.PhysicAddress.LowPart, H->FwFb.Pitch);
        if (Src != MW_CLONE_SRC)
            BindFb(A, Src, FALSE, 0, 0);
    }
    MwLog(A, L"Mset_Restore", (ULONG)st);
    if (NT_SUCCESS(st)) {
        H->WireKind = MW_WIRE_HDMI;
        /* The previous entry as Windows knows it (Fw included), so that a
         * commit of it again finds it already on the wire. */
        H->Wire = *Prev;
        H->RestoreOks++;
        MwLog(A, L"Hpd_RestoreOk", H->RestoreOks);
    }
}

/* Make VP0 drive Target at T. PASSIVE_LEVEL, from CommitVidPn. */
static NTSTATUS ApplyHdmi(MW_ADAPTER *A, const MW_TIMING *T, ULONG Src, BOOLEAN KeepPanel);

static NTSTATUS Apply(MW_ADAPTER *A, ULONG Target, const MW_TIMING *T)
{
    MW_HDMI *H = &A->Hdmi;
    NTSTATUS st = STATUS_SUCCESS;

    if (H->Dsi && Target == 0) {
        if (H->WireKind == MW_WIRE_DSI)
            return STATUS_SUCCESS;
        Lock(&H->HwLock);
        InterlockedExchange(&H->Busy, 1);
        st = MwHdmiDsiRestore(A, H->FwFb.PhysicAddress.LowPart, H->FwFb.Pitch);
        if (NT_SUCCESS(st)) {
            UseFb(A, FALSE, 0, 0);
            H->WireKind = MW_WIRE_DSI;
            H->Restores++;
        }
        InterlockedExchange(&H->Busy, 0);
        InterlockedExchange(&H->Hold, 0);
        Unlock(&H->HwLock);
        if (NT_SUCCESS(st))
            MwBacklightPower(A, TRUE);
        Baseline(A);
        MwLog(A, L"Scan_Switch", NT_SUCCESS(st) ? 1 : (ULONG)st);
        return st;
    }
    return ApplyHdmi(A, T, 0, FALSE);
}

/* HDMI on VP0 at T, its framebuffer bound to source Src. KeepPanel
 * (HdmiExtend): the panel's backlight is the caller's business, the panel
 * may be on VP2 and is to stay lit. Apply's is Src 0 without KeepPanel. */
static NTSTATUS ApplyHdmi(MW_ADAPTER *A, const MW_TIMING *T, ULONG Src, BOOLEAN KeepPanel)
{
    MW_HDMI *H = &A->Hdmi;
    NTSTATUS st = STATUS_SUCCESS;
    MW_TIMING prev;
    ULONG prevKind = 0;
    BOOLEAN prevRes = FALSE;

    RtlZeroMemory(&prev, sizeof(prev));
    if (H->WireKind == MW_WIRE_HDMI && MwTimingEqual(&H->Wire, T))
        return STATUS_SUCCESS;
    if (T->Fw)                  /* the firmware's timing cannot be set again: its syncs are unknown */
        return STATUS_GRAPHICS_INVALID_VIDPN;
    /* What is on the wire now, for a restore if this mode set fails. */
    prevKind = H->WireKind;
    prev = H->Wire;
    prevRes = Src == MW_CLONE_SRC ? TRUE : Src != 0 ? MwDualSrc(A, Src)->OnRes : H->OnRes;
    if (H->ResVa == NULL || (SIZE_T)T->HDisplay * 4 * T->VDisplay > H->ResBytes)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    if (H->Dsi && !KeepPanel)
        MwBacklightPower(A, FALSE);
    RtlZeroMemory(H->ResVa, (SIZE_T)T->HDisplay * 4 * T->VDisplay);
    if (H->Diag == 2) {
        Pattern(H->ResVa, T->HDisplay, T->VDisplay);
        InterlockedExchange(&H->Hold, 1);
    }
    Lock(&H->HwLock);
    InterlockedExchange(&H->Busy, 1);
    H->ModeSets++;
    st = MwHdmiModeSet(A, T, H->ResPa.LowPart, (ULONG)T->HDisplay * 4);
    /* Once VP0 was touched the window is on our framebuffer, whatever the
     * outcome; STATUS_DEVICE_NOT_READY is a refusal before any write. */
    if (st != STATUS_DEVICE_NOT_READY && Src != MW_CLONE_SRC)
        BindFb(A, Src, TRUE, T->HDisplay, T->VDisplay);
    if (NT_SUCCESS(st)) {
        H->WireKind = MW_WIRE_HDMI;
        H->Wire = *T;
    } else {
        H->ModeSetFails++;
        if (st != STATUS_DEVICE_NOT_READY) {
            H->WireKind = MW_WIRE_HDMI;
            RtlZeroMemory(&H->Wire, sizeof(H->Wire));
            /* The new timing failed (the PHY did not lock, the lanes did
             * not come up) after VP0 and the PHY were touched: nothing
             * usable on the wire. The commit fails, so Windows keeps the
             * old mode and its primaries; put the old timing back for them,
             * on the framebuffer it had. HDMI to HDMI only: a DSI boot's
             * panel path is left as it was. */
            if (prevKind == MW_WIRE_HDMI)
                Restore(A, &prev, prevRes, Src);
        }
    }
    InterlockedExchange(&H->Busy, 0);
    Unlock(&H->HwLock);
    if (st == STATUS_DEVICE_NOT_READY && H->Dsi && !KeepPanel)
        MwBacklightPower(A, TRUE);
    Baseline(A);
    MwLog(A, L"Scan_Switch", NT_SUCCESS(st) ? 2 : (ULONG)st);
    MwLog(A, L"Scan_FbPa", A->Fb.PhysicAddress.LowPart);
    return st;
}

/* The path from source 0: its target and rotation. */
static BOOLEAN PathOf(const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp, ULONG *Target, UINT *Deg)
{
    D3DKMDT_HVIDPNTOPOLOGY topo;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    NTSTATUS st;

    if (!NT_SUCCESS(V->pfnGetTopology(Vp, &topo, &ti)))
        return FALSE;
    st = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        if (path->VidPnSourceId == 0) {
            *Target = path->VidPnTargetId;
            *Deg = MwPathDegrees(path->ContentTransformation.Rotation);
            ti->pfnReleasePathInfo(topo, path);
            return TRUE;
        }
        st = ti->pfnAcquireNextPathInfo(topo, path, &next);
        ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    return FALSE;
}

/* CommitVidPn at level 3: display.c's, with the mode set first. */
NTSTATUS MwHpdCommitVidPn(MW_ADAPTER *A, const DXGKARG_COMMITVIDPN *Arg)
{
    MW_HDMI *H = &A->Hdmi;
    const DXGK_VIDPN_INTERFACE *v;
    MW_TIMING m[MW_HDMI_MODES];
    ULONG target = 0, n;
    UINT w = 0, h = 0, deg = ~0u;
    BOOLEAN any;
    LONG t;
    NTSTATUS st;

    MwLog(A, L"Hpd_Commits", ++H->Commits);
    st = A->Dxgk.DxgkCbQueryVidPnInterface(Arg->hFunctionalVidPn, DXGK_VIDPN_INTERFACE_VERSION_V1, &v);
    if (!NT_SUCCESS(st))
        return st;
    if (H->Extend)
        return DualCommit(A, v, Arg);
    if (!PathOf(v, Arg->hFunctionalVidPn, &target, &deg) || !PinnedSource(v, Arg->hFunctionalVidPn, 0, &w, &h)) {
        /* No path for our source, or nothing pinned: it is being turned off. */
        MwHpdBlackEvent(A, 3);
        A->PathActive = FALSE;
        A->CommitsNoPath++;
        MwLog(A, L"CommitNoPath", 0);
        return STATUS_SUCCESS;
    }
    n = TargetModes(A, target, m);
    t = PinnedTarget(A, v, Arg->hFunctionalVidPn, target, m, n, &any);
    if (!any)
        for (ULONG i = 0; i < n && t < 0; i++)
            if (m[i].HDisplay == w && m[i].VDisplay == h)
                t = (LONG)i;
    MwLog(A, L"Hpd_CommitAsk", target << 28 | (w & 0x3FFF) << 14 | (h & 0x3FFF));
    MwLog(A, L"Hpd_CommitRot", deg);
    if (t < 0 || m[t].HDisplay != w || m[t].VDisplay != h) {
        A->CommitsNotOurs++;
        MwLog(A, L"CommitStatus", (ULONG)STATUS_GRAPHICS_INVALID_VIDPN);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    MwLog(A, L"Hpd_CommitTarget", target);
    MwLog(A, L"Hpd_CommitMode", (ULONG)w << 16 | h);
    st = Apply(A, target, &m[t]);
    if (!NT_SUCCESS(st)) {
        MwLog(A, L"CommitStatus", (ULONG)st);
        return st;
    }
    H->ActiveTarget = target;
    {
        /* What primaries report from now on (memory.c MwDescribeAllocation). */
        D3DKMDT_VIDEO_SIGNAL_INFO sig;
        RtlZeroMemory(&sig, sizeof(sig));
        Signal(A, &m[t], &sig);
        H->RefNum = sig.VSyncFreq.Numerator;
        H->RefDen = sig.VSyncFreq.Denominator;
        MwLog(A, L"Hpd_Refresh", H->RefDen ? (ULONG)(H->RefNum * 100ull / H->RefDen) : 0);
    }
    A->PathActive = TRUE;
    A->CommitsPinned++;
    if (w != A->SrcWidth || h != A->SrcHeight) {
        A->SrcWidth = w;
        A->SrcHeight = h;
        MwLog(A, L"CommitSourceWidth", w);
        MwLog(A, L"CommitSourceHeight", h);
    }
    MwSetRotation(A, deg, L"CommitRotation");
    MwLog(A, L"CommitStatus", 0);
    return STATUS_SUCCESS;
}

NTSTATUS MwHpdRecommendMonitorModes(MW_ADAPTER *A, const DXGKARG_RECOMMENDMONITORMODES *Arg)
{
    MW_TIMING m[MW_HDMI_MODES];
    ULONG n = TargetModes(A, Arg->VideoPresentTargetId, m);

    for (ULONG i = 0; i < n; i++) {
        D3DKMDT_MONITOR_SOURCE_MODE *mode;
        NTSTATUS st = Arg->pMonitorSourceModeSetInterface->pfnCreateNewModeInfo(Arg->hMonitorSourceModeSet, &mode);
        if (!NT_SUCCESS(st))
            return st;
        Signal(A, &m[i], &mode->VideoSignalInfo);
        mode->ColorBasis = D3DKMDT_CB_SRGB;
        mode->ColorCoeffDynamicRanges.FirstChannel = 8;
        mode->ColorCoeffDynamicRanges.SecondChannel = 8;
        mode->ColorCoeffDynamicRanges.ThirdChannel = 8;
        mode->ColorCoeffDynamicRanges.FourthChannel = 0;
        mode->Origin = D3DKMDT_MCO_DRIVER;
        mode->Preference = i == 0 ? D3DKMDT_MP_PREFERRED : D3DKMDT_MP_NOTPREFERRED;
        st = Arg->pMonitorSourceModeSetInterface->pfnAddMode(Arg->hMonitorSourceModeSet, mode);
        if (!NT_SUCCESS(st))
            Arg->pMonitorSourceModeSetInterface->pfnReleaseModeInfo(Arg->hMonitorSourceModeSet, mode);
    }
    MwLog(A, L"Hpd_MonitorModes", Arg->VideoPresentTargetId << 16 | n);
    return STATUS_SUCCESS;
}

/* ---- HdmiExtend: two sources (dual_calc.h, docs/DUAL-DISPLAY.md) ----
 *
 * A DSI boot at level 3 with HdmiExtend 1 reports two VidPN sources. Any
 * source may drive any target, one path per source and per target
 * (MwDualCheck): extend in either order, either output alone from either
 * source. Clone is refused, as it is with one source. Rotation is source
 * 0's only (A->RotDeg is the adapter's); source 1 is offered identity.
 *
 * The hardware follows the outputs in use, not the sources: the panel
 * alone is on VP0 exactly as without HdmiExtend; HDMI is always on VP0;
 * the panel moves to VP2 only while both are in use (MwDualPanelVpFor,
 * MwDualSteps). A source is then given its target's framebuffer (the
 * firmware's for the panel, the reserved one for HDMI) and its window
 * (MwDualWin): source 0 through A->Fb and A->Win0Mst, source 1 through
 * Hdmi.S2. */

/* The VidPN source the panel is on in Vp, with a source mode pinned (in
 * use); 0 when it is on none, or not the RK3588 with the panel. */
static ULONG PanelSource(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp)
{
    D3DKMDT_HVIDPNTOPOLOGY topo;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    ULONG k = 0;
    UINT w, h;
    NTSTATUS st;

    if (!A->Hdmi.R88 || !A->Hdmi.Dsi || !NT_SUCCESS(V->pfnGetTopology(Vp, &topo, &ti)))
        return 0;
    st = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        if (path->VidPnTargetId == MW_DUAL_PANEL && path->VidPnSourceId < 0xFF &&
            PinnedSource(V, Vp, path->VidPnSourceId, &w, &h))
            k = path->VidPnSourceId;
        st = ti->pfnAcquireNextPathInfo(topo, path, &next);
        ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    return k;
}

/* A path's rotation is identity, or nothing is pinned yet. */
static BOOLEAN RotIdentity(D3DKMDT_VIDPN_PRESENT_PATH_ROTATION R)
{
    return R == D3DKMDT_VPPR_IDENTITY || R == D3DKMDT_VPPR_UNPINNED || R == D3DKMDT_VPPR_UNINITIALIZED ||
           R == D3DKMDT_VPPR_NOTSPECIFIED;
}

/* The checks MwHpdIsSupportedVidPn makes of its one path, for any source:
 * 0 fine, 2 the target has no modes, 3 the pinned source size is none of
 * the target's, 4 the pinned target mode is not ours, 5 the pinned source
 * and target sizes differ. */
static ULONG DualPathReason(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp,
                            const D3DKMDT_VIDPN_PRESENT_PATH *Path, BOOLEAN Scaled)
{
    MW_TIMING m[MW_HDMI_MODES];
    ULONG n = TargetModes(A, Path->VidPnTargetId, m);
    UINT w = 0, h = 0;
    BOOLEAN any;
    LONG t;

    if (Scaled) {
        /* HdmiDuplicate's second display: any timing its window can scale
         * the panel's desktop to; the source size is the panel's. */
        n = CloneModes(A, m, n);
        if (n == 0)
            return 2;
        t = PinnedTarget(A, V, Vp, Path->VidPnTargetId, m, n, &any);
        return (any && t < 0) ? 4 : 0;
    }
    if (n == 0)
        return 2;
    if (PinnedSource(V, Vp, Path->VidPnSourceId, &w, &h)) {
        BOOLEAN size = FALSE;
        for (ULONG i = 0; i < n; i++)
            if (m[i].HDisplay == w && m[i].VDisplay == h)
                size = TRUE;
        if (!size) {
            MwLog(A, L"Hpd_IsSupSize", w << 16 | (h & 0xFFFF));
            return 3;
        }
    }
    t = PinnedTarget(A, V, Vp, Path->VidPnTargetId, m, n, &any);
    if (any && t < 0)
        return 4;
    if (any && w != 0 && (m[t].HDisplay != w || m[t].VDisplay != h))
        return 5;
    return 0;
}

/* The last topologies Windows asked about (dual_calc.h MwDualSupWord), a
 * ring of registry values: Dual_SupRing0..7 for IsSupportedVidPn (a query
 * equal to the one before it is not written again), Dual_ComRing0..3 for
 * CommitVidPn; Dual_SupRingN / Dual_ComRingN count the words written, so
 * the newest is (N - 1) % 8 or % 4. Dual_SupRingX* / Dual_ComRingX* of the
 * same index hold the paths past the second (MwDualSupWordX, 0 for two or
 * fewer); Dual_ComEnd* of the same index how that commit ended
 * (MwDualComEnd) and Dual_ComMs* when it started (ms since boot). */
static void SupRing(MW_ADAPTER *A, BOOLEAN Commit, ULONG V, ULONG X)
{
    static const PCWSTR sup[8] = { L"Dual_SupRing0", L"Dual_SupRing1", L"Dual_SupRing2", L"Dual_SupRing3",
                                   L"Dual_SupRing4", L"Dual_SupRing5", L"Dual_SupRing6", L"Dual_SupRing7" };
    static const PCWSTR supx[8] = { L"Dual_SupRingX0", L"Dual_SupRingX1", L"Dual_SupRingX2", L"Dual_SupRingX3",
                                    L"Dual_SupRingX4", L"Dual_SupRingX5", L"Dual_SupRingX6", L"Dual_SupRingX7" };
    static const PCWSTR com[4] = { L"Dual_ComRing0", L"Dual_ComRing1", L"Dual_ComRing2", L"Dual_ComRing3" };
    static const PCWSTR comx[4] = { L"Dual_ComRingX0", L"Dual_ComRingX1", L"Dual_ComRingX2", L"Dual_ComRingX3" };
    static const PCWSTR comMs[4] = { L"Dual_ComMs0", L"Dual_ComMs1", L"Dual_ComMs2", L"Dual_ComMs3" };
    MW_HDMI *H = &A->Hdmi;

    if (Commit) {
        MwLog(A, com[H->ComRingN % 4], V);
        MwLog(A, comx[H->ComRingN % 4], X);
        MwLog(A, comMs[H->ComRingN % 4], (ULONG)(KeQueryInterruptTime() / 10000));
        MwLog(A, L"Dual_ComRingN", ++H->ComRingN);
        return;
    }
    if (V == H->LastSupRing && X == H->LastSupRingX)
        return;
    H->LastSupRing = V;
    H->LastSupRingX = X;
    MwLog(A, sup[H->SupRingN % 8], V);
    MwLog(A, supx[H->SupRingN % 8], X);
    MwLog(A, L"Dual_SupRingN", ++H->SupRingN);
}

/* How the commit Dual_ComRing has last (Dual_ComEnd*, MwDualComEnd). */
static void ComEnd(MW_ADAPTER *A, ULONG Stage, NTSTATUS St)
{
    static const PCWSTR end[4] = { L"Dual_ComEnd0", L"Dual_ComEnd1", L"Dual_ComEnd2", L"Dual_ComEnd3" };
    MW_HDMI *H = &A->Hdmi;

    if (H->ComRingN != 0)
        MwLog(A, end[(H->ComRingN - 1) % 4], MwDualComEnd(Stage, (ULONG)St));
}

/* A path as the trace has it (MW_DUAL_SUPPATH). */
static void SupPath(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp,
                    const D3DKMDT_VIDPN_PRESENT_PATH *Path, MW_DUAL_SUPPATH *P)
{
    UINT w, h;
    BOOLEAN any;

    P->Src = (mwh_u8)min(Path->VidPnSourceId, 0xFFu);
    P->Tgt = (mwh_u8)min(Path->VidPnTargetId, 0xFFu);
    P->Rotated = RotIdentity(Path->ContentTransformation.Rotation) ? 0 : 1;
    P->SrcPinned = PinnedSource(V, Vp, Path->VidPnSourceId, &w, &h) ? 1 : 0;
    (void)PinnedTarget(A, V, Vp, Path->VidPnTargetId, NULL, 0, &any);
    P->TgtPinned = any ? 1 : 0;
}

/* Dual_IsSup (logged when it changes): paths | MwDualCheck's reason << 4 |
 * the first path reason that failed << 8 | supported << 12 | source 0's
 * target << 16 | source 1's << 24 (0xFF: none). */
static NTSTATUS DualIsSupported(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, DXGKARG_ISSUPPORTEDVIDPN *Arg)
{
    MW_HDMI *H = &A->Hdmi;
    D3DKMDT_HVIDPNTOPOLOGY topo;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    MW_DUAL_PATH p[3];
    MW_DUAL_SUPPATH tp[4] = { 0 };
    mwh_u8 map[MW_DUAL_SOURCES_MAX];
    ULONG paths = 0, reason = 0, dual, nsrc = H->Sources3 ? 3u : MW_DUAL_SOURCES, cs, failPath = 3;
    NTSTATUS st;

    st = V->pfnGetTopology(Arg->hDesiredVidPn, &topo, &ti);
    if (!NT_SUCCESS(st))
        return st;
    cs = CloneSource(A, V, Arg->hDesiredVidPn);
    st = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        if (paths < ARRAYSIZE(p)) {
            p[paths].Src = (mwh_u8)min(path->VidPnSourceId, 0xFFu);
            p[paths].Tgt = (mwh_u8)min(path->VidPnTargetId, 0xFFu);
            /* HdmiDuplicate: the clone's second display shows the desktop
             * upright whatever rotation Windows gives its path (the copy
             * turns it), so any is accepted there. */
            p[paths].RotIdentity = (MwDualRotAccepted(path->VidPnTargetId, RotIdentity(path->ContentTransformation.Rotation),
                                                      A->Hdmi.R88 && A->Hdmi.Dsi) ||
                                    (cs != MW_CLONE_NONE && path->VidPnSourceId == cs &&
                                     path->VidPnTargetId != MW_DUAL_PANEL)) ? 1 : 0;
        }
        if (paths < ARRAYSIZE(tp))
            SupPath(A, V, Arg->hDesiredVidPn, path, &tp[paths]);
        if (reason == 0 && path->VidPnSourceId < nsrc && path->VidPnTargetId < H->Children) {
            reason = DualPathReason(A, V, Arg->hDesiredVidPn, path,
                                    cs != MW_CLONE_NONE && path->VidPnSourceId == cs &&
                                        path->VidPnTargetId != MW_DUAL_PANEL);
            if (reason != 0)
                failPath = paths;
        }
        paths++;
        st = ti->pfnAcquireNextPathInfo(topo, path, &next);
        ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    dual = MwDualCheckN(p, min(paths, (ULONG)ARRAYSIZE(p)), H->Children, nsrc);
    if (paths > ARRAYSIZE(p))
        dual = MW_DUAL_TOO_MANY;
    /* HdmiDuplicate: the panel and one more on one source (Dual_IsSup's
     * topology reason stays 1 for any other clone). */
    if (dual == MW_DUAL_CLONE && cs != MW_CLONE_NONE && MwDualCloneOk(p, paths))
        dual = MW_DUAL_OK;
    MwDualMapN(p, dual == MW_DUAL_OK ? paths : 0, map, nsrc);
    Arg->IsVidPnSupported = dual == MW_DUAL_OK && reason == 0;
    /* By the single source's reasons: a topology refused counts as 1. */
    InterlockedIncrement(&H->SupBy[dual != MW_DUAL_OK ? 1 : reason]);
    if (paths >= 2)
        InterlockedExchange(&H->Sup2Path, (LONG)((ULONG)p[0].Src << 24 | (ULONG)p[0].Tgt << 16 |
                                                 (ULONG)p[1].Src << 8 | p[1].Tgt));
    LogOnChange(A, L"Dual_IsSup", &H->LastDualSup,
                (paths & 0xF) | (dual & 0xF) << 4 | (reason & 0xF) << 8 | (Arg->IsVidPnSupported ? 1u : 0) << 12 |
                    (ULONG)map[0] << 16 | (ULONG)map[1] << 24);
    SupRing(A, FALSE, MwDualSupWord(paths, Arg->IsVidPnSupported, dual, reason, failPath, tp),
            MwDualSupWordX(paths, tp));
    /* Three paths or more, kept apart from the ring (the two-path queries
     * Windows makes many of a second would push them out): Dual_Sup3N,
     * Dual_Sup3Last and Dual_Sup3LastX (MwDualSupWord, MwDualSupWordX). */
    if (paths >= 3) {
        MwLog(A, L"Dual_Sup3N", ++H->Sup3N);
        LogOnChange(A, L"Dual_Sup3Last", &H->LastSup3W,
                    MwDualSupWord(paths, Arg->IsVidPnSupported, dual, reason, failPath, tp));
        LogOnChange(A, L"Dual_Sup3LastX", &H->LastSup3X, MwDualSupWordX(paths, tp));
    }
    /* Source 2's target (RK3588 UsbcDp next to HdmiExtend). */
    if (H->Sources3)
        LogOnChange(A, L"Dual_IsSup3", &H->LastDualSup3, (ULONG)map[2] | (Arg->IsVidPnSupported ? 1u : 0) << 8);
    return STATUS_SUCCESS;
}

/* One of MwDualSteps' steps. PASSIVE_LEVEL. Trace: Dual_Step (step << 28 |
 * status low bits), and what each step's hdmi.c function logs. */
static NTSTATUS DualStep(MW_ADAPTER *A, ULONG Step, const MW_TIMING *Hdmi, ULONG HdmiSrc)
{
    MW_HDMI *H = &A->Hdmi;
    NTSTATUS st = STATUS_SUCCESS;

    switch (Step) {
    case MW_DSTEP_BL_OFF:
        MwBacklightPower(A, FALSE);
        /* RK3566: no backlight of ours; the panel's window off instead.
         * RK3588: both. */
        Lock(&H->HwLock);
        MwR68PanelWindow(A, FALSE);
        MwR88PanelWindow(A, FALSE);
        Unlock(&H->HwLock);
        break;
    case MW_DSTEP_BL_ON:
        Lock(&H->HwLock);
        MwR68PanelWindow(A, TRUE);
        MwR88PanelWindow(A, TRUE);
        Unlock(&H->HwLock);
        MwBacklightPower(A, TRUE);
        break;
    case MW_DSTEP_PARK:
        Lock(&H->HwLock);
        InterlockedExchange(&H->Busy, 1);
        MwHdmiVp2Park(A);
        H->PanelVp = MW_PANEL_OFF;
        InterlockedExchange(&H->Busy, 0);
        Unlock(&H->HwLock);
        break;
    case MW_DSTEP_PANEL_VP0:
        /* Apply's panel restore, without UseFb: the sources are bound
         * after the last step. */
        Lock(&H->HwLock);
        InterlockedExchange(&H->Busy, 1);
        st = MwHdmiDsiRestore(A, H->FwFb.PhysicAddress.LowPart, H->FwFb.Pitch);
        if (NT_SUCCESS(st)) {
            H->WireKind = MW_WIRE_DSI;
            H->PanelVp = MW_PANEL_VP0;
            H->Restores++;
        }
        InterlockedExchange(&H->Busy, 0);
        Unlock(&H->HwLock);
        break;
    case MW_DSTEP_PANEL_VP2: {
        BOOLEAN fromVp0 = H->PanelVp == MW_PANEL_VP0;
        Lock(&H->HwLock);
        InterlockedExchange(&H->Busy, 1);
        st = MwHdmiPanelToVp2(A, H->FwFb.PhysicAddress.LowPart, H->FwFb.Pitch, fromVp0);
        if (NT_SUCCESS(st)) {
            H->PanelVp = MW_PANEL_VP2;
            /* VP0 was the panel's and is in standby now: nobody's. */
            if (fromVp0) {
                H->WireKind = 0;
                RtlZeroMemory(&H->Wire, sizeof(H->Wire));
            }
        }
        InterlockedExchange(&H->Busy, 0);
        Unlock(&H->HwLock);
        break;
    }
    case MW_DSTEP_HDMI:
        st = ApplyHdmi(A, Hdmi, HdmiSrc, TRUE);
        break;
    default:
        st = STATUS_INVALID_PARAMETER;
        break;
    }
    MwLog(A, L"Dual_Step", Step << 28 | ((ULONG)st & 0x0FFFFFFF));
    return st;
}

/* Every step from the panel's port now to Next; the first failure stops
 * them. */
static NTSTATUS DualSteps(MW_ADAPTER *A, ULONG Next, BOOLEAN HdmiOn, const MW_TIMING *Hdmi, ULONG HdmiSrc)
{
    mwh_u8 steps[8];
    ULONG n = MwDualSteps(A->Hdmi.PanelVp, Next, HdmiOn, steps);
    NTSTATUS st = STATUS_SUCCESS;

    MwLog(A, L"Dual_Steps", MwDualStepsPacked(steps, n));
    for (ULONG i = 0; i < n && NT_SUCCESS(st); i++)
        st = DualStep(A, steps[i], Hdmi, HdmiSrc);
    return st;
}

/* The framebuffer a source shows Target from. HdmiExtend: HDMI the
 * driver's, the panel the firmware's. UsbcDp: DP its own; HDMI the
 * driver's, except while HDMI still has the firmware's mode at the
 * firmware's size on a source that has not left the firmware's
 * framebuffer (no HDMI mode set yet), which stays where it is. */
static ULONG DualFbOf(MW_ADAPTER *A, ULONG Src, ULONG Target, UINT W, UINT H2)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->Dp.On && Target == H->Dp.Child)
        return MW_FB_DP;
    if (!H->Dp.On || H->Dsi)
        return Target == MW_DUAL_HDMI ? MW_FB_RES : MW_FB_FW;
    if (W == H->FwFb.Width && H2 == H->FwFb.Height && H->WireKind == MW_WIRE_HDMI && H->ModeSets == 0 &&
        !(Src == 0 ? (H->OnRes || H->Dp.OnRes0) : (MwDualSrc(A, Src)->OnRes || MwDualSrc(A, Src)->OnDpRes)))
        return MW_FB_FW;
    return MW_FB_RES;
}

/* Is source Src on that framebuffer already, at W x H2. */
static BOOLEAN FbIs(MW_ADAPTER *A, ULONG Src, ULONG Fbk, UINT W, UINT H2)
{
    MW_HDMI *H = &A->Hdmi;
    const MW_SRC2 *x = MwDualSrc(A, Src);
    BOOLEAN onRes = Src == 0 ? H->OnRes : x->OnRes;
    BOOLEAN onDp = Src == 0 ? H->Dp.OnRes0 : x->OnDpRes;
    UINT w = Src == 0 ? A->Fb.Width : x->FbW, h = Src == 0 ? A->Fb.Height : x->FbH;

    if (Fbk == MW_FB_FW)
        return !onRes && !onDp;
    if (Fbk == MW_FB_RES)
        return onRes && w == W && h == H2;
    return onDp && w == W && h == H2;
}

/* Source Src on Target with source mode W x H2 at timing T (refresh rate),
 * rotated Deg (source 0 only), or off (Target MW_DUAL_NONE). Flips are held
 * off while its window and framebuffer change. */
static void DualBind(MW_ADAPTER *A, ULONG Src, ULONG Target, UINT W, UINT H2, const MW_TIMING *T, UINT Deg)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DUAL_WIN win = { 0 };
    D3DKMDT_VIDEO_SIGNAL_INFO sig;
    ULONG fbk = DualFbOf(A, Src, Target, W, H2);
    BOOLEAN have;
    MW_SRC2 *x = MwDualSrc(A, Src);

    if (Target == MW_DUAL_NONE) {
        if (Src == 0) {
            A->PathActive = FALSE;
            A->CommitsNoPath++;
        } else {
            /* Its window is let go of too. First back on the source's own
             * framebuffer (entered at its own address), if it shows a
             * primary: the window may stay as it is (everything switched
             * off) and must not be left on an IO address at a stop or D3.
             * Pathless sources are unbound before any other is bound
             * (MwDualBindOrder), so the window is still this source's.
             * Then WinMst 0 stops MwScanXFlip (MwScanXWhy says off) and
             * MwScanXToFb, which would otherwise still write this
             * source's addresses into a window another source is given. */
            MwScanXToFb(A, x);
            x->Active = FALSE;
            x->WinMst = 0;
            x->WinCfg = 0;
            KeMemoryBarrier();
            x->Showing = FALSE;
            x->Target = MW_DUAL_NONE;
        }
        return;
    }
    if (H->Dp.On && H->R88) {
        /* RK3588: DP through Esmart1 on VP1; on an HDMI boot HDMI through
         * the firmware's window on VP2; next to the panel as HdmiExtend. */
        if (Target == H->Dp.Child) {
            MwR88DpWin(&win);
            have = TRUE;
        } else if (!H->Dsi) {
            win.Esmart = H->R88Win;
            win.Vp = R88H_FW_VP;
            win.Mst = R88H_ESMART(H->R88Win) + R88H_WIN_YRGB_MST;
            win.Vir = R88H_ESMART(H->R88Win) + R88H_WIN_VIR;
            win.CfgDone = MwCfgDone(R88H_FW_VP);
            have = TRUE;
        } else {
            have = MwR88Win(A, Target, &win) != 0;
        }
    } else {
        have = (H->Dp.On ? MwDpDualWin(Target, &win)
                : H->R68 ? MwR68Win(A, Target, &win)
                : H->R88 ? MwR88Win(A, Target, &win)
                         : MwDualWin(Target, H->PanelVp, &win)) != 0;
    }
    RtlZeroMemory(&sig, sizeof(sig));
    Signal(A, T, &sig);
    /* Already so (the first commit after boot, with the panel where the
     * firmware put it; a mode change on the same output): nothing is
     * written, as a commit without HdmiExtend writes nothing then. */
    {
        ULONG mst = have ? win.Mst : 0;
        BOOLEAN same;
        if (Src == 0)
            same = A->PathActive && H->ActiveTarget == Target && A->Win0Mst == (have ? mst : A->Win0Mst) &&
                   FbIs(A, 0, fbk, W, H2);
        else
            same = x->Active && x->Target == Target && x->WinMst == mst && FbIs(A, Src, fbk, W, H2);
        if (same) {
            if (Src == 0) {
                H->RefNum = sig.VSyncFreq.Numerator;
                H->RefDen = sig.VSyncFreq.Denominator;
                A->CommitsPinned++;
                MwSetRotation(A, Deg, L"CommitRotation");
            } else {
                x->Width = W;
                x->Height = H2;
                x->RefNum = sig.VSyncFreq.Numerator;
                x->RefDen = sig.VSyncFreq.Denominator;
            }
            MwLog(A, Src == 0 ? L"Dual_Same0" : Src == 1 ? L"Dual_Same1" : L"Dual_Same2", Target);
            return;
        }
    }
    BindFb(A, Src, fbk, W, H2);
    Lock(&H->HwLock);
    InterlockedExchange(&H->Busy, 1);
    if (Src == 0) {
        if (have) {
            A->Win0Mst = win.Mst;
            A->Win0Cfg = win.CfgDone;
        } else if (!H->R68 && !H->R88) {
            A->Win0Mst = MW_ESMART_BASE(0) + MW_ESMART_YRGB_MST;
            A->Win0Cfg = MwCfgDone(0);
        }
        if (have)
            MwScanWinToFb(A, win.Mst, win.CfgDone, A->Fb.PhysicAddress.LowPart);
        A->ScanShowing = FALSE;
        H->ActiveTarget = Target;
        H->RefNum = sig.VSyncFreq.Numerator;
        H->RefDen = sig.VSyncFreq.Denominator;
    } else {
        MW_SRC2 *s = x;
        s->WinMst = have ? win.Mst : 0;
        s->WinCfg = have ? win.CfgDone : 0;
        if (have)
            MwScanWinToFb(A, win.Mst, win.CfgDone, s->FbPa.LowPart);
        s->Showing = FALSE;
        s->Target = Target;
        s->Width = W;
        s->Height = H2;
        s->RefNum = sig.VSyncFreq.Numerator;
        s->RefDen = sig.VSyncFreq.Denominator;
        s->Active = TRUE;
        /* Copy the current primary again at the next vsync, onto the
         * framebuffer just given. */
        InterlockedExchange(&s->ShownSeq, s->FlipSeq - 1);
    }
    InterlockedExchange(&H->Busy, 0);
    Unlock(&H->HwLock);
    if (Src == 0) {
        A->PathActive = TRUE;
        A->CommitsPinned++;
        if (W != A->SrcWidth || H2 != A->SrcHeight) {
            A->SrcWidth = W;
            A->SrcHeight = H2;
            MwLog(A, L"CommitSourceWidth", W);
            MwLog(A, L"CommitSourceHeight", H2);
        }
        MwSetRotation(A, Deg, L"CommitRotation");
        InterlockedExchange(&A->ShownSeq, A->FlipSeq - 1);
    }
    MwLog(A, Src == 0 ? L"Dual_Bind0" : Src == 1 ? L"Dual_Bind1" : L"Dual_Bind2",
          Target << 28 | (have ? win.Esmart << 24 | win.Vp << 20 : 0xFu << 20) | (W & 0x3FF) << 10 | (H2 & 0x3FF));
}

/* DP on VP1 at T, on DP's own framebuffer (cleared first). Under HwLock,
 * flips held off. Trace: dp.c's Dp_*, Dp_ModeSet. */
static NTSTATUS ApplyDp(MW_ADAPTER *A, const MW_TIMING *T)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    SIZE_T bytes = (SIZE_T)T->HDisplay * 4 * T->VDisplay;
    NTSTATUS st;

    if (D->Live && MwTimingEqual(&D->Wire, T))
        return STATUS_SUCCESS;
    if (T->Fw || D->ResVa == NULL || bytes > D->ResBytes)
        return STATUS_GRAPHICS_INVALID_VIDPN;
    if (!(D->Live && D->Wire.HDisplay == T->HDisplay && D->Wire.VDisplay == T->VDisplay))
        RtlZeroMemory(D->ResVa, bytes);
    Lock(&H->HwLock);
    InterlockedExchange(&H->Busy, 1);
    st = MwDpModeSet(A, T, D->ResPa.LowPart, (ULONG)T->HDisplay * 4);
    InterlockedExchange(&H->Busy, 0);
    Unlock(&H->HwLock);
    MwDpReadbackLog(A);         /* RK3588: the mode set's readback (DpRb), outside HwLock */
    MwLog(A, L"Dp_ModeSet", (ULONG)T->HDisplay << 16 | T->VDisplay);
    return st;
}

/* RK3588: DP's part of a commit, done before the panel's and HDMI's (VP1
 * shares nothing with VP0 and VP2 here), so that a DP failure returns
 * with them still as the old VidPN has them. DpT NULL: DP parked if it
 * runs. A failed DP mode set leaves DP parked; the timing it had is set
 * again if it had one (best effort), since Windows keeps the old VidPN.
 * Trace: Dp_Restore (its status). */
static NTSTATUS DualDp(MW_ADAPTER *A, const MW_TIMING *DpT)
{
    MW_HDMI *H = &A->Hdmi;
    MW_DP *D = &H->Dp;
    MW_TIMING prev = D->Wire;
    BOOLEAN live = D->Live;
    NTSTATUS st;

    if (DpT == NULL) {
        if (D->Live) {
            Lock(&H->HwLock);
            InterlockedExchange(&H->Busy, 1);
            MwDpPark(A);
            InterlockedExchange(&H->Busy, 0);
            Unlock(&H->HwLock);
        }
        return STATUS_SUCCESS;
    }
    st = ApplyDp(A, DpT);
    if (!NT_SUCCESS(st) && live && prev.Clock != 0 && !D->Live && !MwTimingEqual(&prev, DpT))
        MwLog(A, L"Dp_Restore", (ULONG)ApplyDp(A, &prev));
    return st;
}

/* CommitVidPn with UsbcDp: targets HDMI (0, VP0) and DP (1, VP1), each
 * from either source, as HdmiExtend's DualCommit has them but without the
 * panel's steps: HDMI is set as the single display sets it (ApplyHdmi),
 * DP by ApplyDp, a DP target without a path is parked. Trace: Dp_Commits,
 * Dp_Commit (source 0's target << 24 | source 1's << 16), Dp_CommitStatus,
 * and DualBind's Dual_Bind0/1. */
static NTSTATUS DpDualCommit(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, const DXGKARG_COMMITVIDPN *Arg)
{
    MW_HDMI *H = &A->Hdmi;
    D3DKMDT_HVIDPNTOPOLOGY topo;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    struct {
        ULONG Src, Tgt;
        UINT W, H, Deg;
        MW_TIMING T;
    } use[2];
    MW_DUAL_PATH p[2];
    mwh_u8 order[MW_DUAL_SOURCES];
    MW_TIMING m[MW_HDMI_MODES];
    ULONG n = 0, hdmiSrc = 0;
    const MW_TIMING *hdmiT = NULL, *dpT = NULL;
    BOOLEAN bad = FALSE;
    NTSTATUS st;

    MwLog(A, L"Dp_Commits", ++H->DualCommits);
    st = V->pfnGetTopology(Arg->hFunctionalVidPn, &topo, &ti);
    if (!NT_SUCCESS(st))
        return st;
    st = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        UINT w = 0, h = 0;
        if (PinnedSource(V, Arg->hFunctionalVidPn, path->VidPnSourceId, &w, &h)) {
            if (n >= 2) {
                bad = TRUE;
            } else {
                ULONG k = TargetModes(A, path->VidPnTargetId, m);
                BOOLEAN any;
                LONG t = PinnedTarget(A, V, Arg->hFunctionalVidPn, path->VidPnTargetId, m, k, &any);
                if (!any)
                    for (ULONG i = 0; i < k && t < 0; i++)
                        if (m[i].HDisplay == w && m[i].VDisplay == h)
                            t = (LONG)i;
                if (t < 0 || m[t].HDisplay != w || m[t].VDisplay != h) {
                    bad = TRUE;
                } else {
                    use[n].Src = path->VidPnSourceId;
                    use[n].Tgt = path->VidPnTargetId;
                    use[n].W = w;
                    use[n].H = h;
                    use[n].Deg = MwPathDegrees(path->ContentTransformation.Rotation);
                    use[n].T = m[t];
                    p[n].Src = (mwh_u8)min(use[n].Src, 0xFFu);
                    p[n].Tgt = (mwh_u8)min(use[n].Tgt, 0xFFu);
                    p[n].RotIdentity = RotIdentity(path->ContentTransformation.Rotation) ? 1 : 0;
                    n++;
                }
            }
        }
        st = ti->pfnAcquireNextPathInfo(topo, path, &next);
        ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    if (bad || MwDualCheck(p, n, H->Children) != MW_DUAL_OK) {
        A->CommitsNotOurs++;
        H->DualFails++;
        MwLog(A, L"Dp_CommitStatus", (ULONG)STATUS_GRAPHICS_INVALID_VIDPN);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    for (ULONG i = 0; i < n; i++) {
        if (use[i].Tgt == MW_DPX_HDMI) {
            hdmiT = &use[i].T;
            hdmiSrc = use[i].Src;
        } else if (use[i].Tgt == H->Dp.Child) {
            dpT = &use[i].T;
        }
    }
    {
        mwh_u8 map[MW_DUAL_SOURCES];
        MwDualMap(p, n, map);
        MwLog(A, L"Dp_Commit", (ULONG)map[0] << 24 | (ULONG)map[1] << 16);
    }
    if (n == 0) {
        MwHpdBlackEvent(A, 3);
        DualBind(A, 0, MW_DUAL_NONE, 0, 0, NULL, 0);
        DualBind(A, 1, MW_DUAL_NONE, 0, 0, NULL, 0);
        MwLog(A, L"CommitNoPath", 0);
        return STATUS_SUCCESS;
    }
    /* RK3588: DP first (DualDp), so that its failure leaves HDMI as the
     * old VidPN has it. The RK3576 keeps its order: HDMI, then DP. */
    if (H->R88) {
        st = DualDp(A, dpT);
        if (!NT_SUCCESS(st)) {
            H->DualFails++;
            MwLog(A, L"Dp_CommitStatus", (ULONG)st);
            return st;
        }
    }
    if (hdmiT != NULL) {
        st = ApplyHdmi(A, hdmiT, hdmiSrc, TRUE);
        if (!NT_SUCCESS(st)) {
            H->DualFails++;
            MwLog(A, L"Dp_CommitStatus", (ULONG)st);
            return st;
        }
    }
    if (!H->R88 && dpT != NULL) {
        st = ApplyDp(A, dpT);
        if (!NT_SUCCESS(st)) {
            H->DualFails++;
            MwLog(A, L"Dp_CommitStatus", (ULONG)st);
            return st;
        }
    } else if (!H->R88 && H->Dp.Live) {
        Lock(&H->HwLock);
        InterlockedExchange(&H->Busy, 1);
        MwDpPark(A);
        InterlockedExchange(&H->Busy, 0);
        Unlock(&H->HwLock);
    }
    /* Pathless sources first (dual_calc.h MwDualBindOrder). */
    {
        mwh_u8 map[MW_DUAL_SOURCES];
        MwDualMap(p, n, map);
        MwDualBindOrder(map, MW_DUAL_SOURCES, order);
    }
    for (ULONG k = 0; k < MW_DUAL_SOURCES; k++) {
        ULONG s = order[k], i = 0;
        while (i < n && use[i].Src != s)
            i++;
        if (i == n)
            DualBind(A, s, MW_DUAL_NONE, 0, 0, NULL, 0);
        else
            DualBind(A, s, use[i].Tgt, use[i].W, use[i].H, &use[i].T, use[i].Deg);
    }
    Baseline(A);
    MwLog(A, L"Dp_CommitStatus", 0);
    MwLog(A, L"CommitStatus", 0);
    return STATUS_SUCCESS;
}

/* A timing's refresh rate in Hz * 100, as the snapshots' Per_Ref. */
static ULONG RefHz100(MW_ADAPTER *A, const MW_TIMING *T)
{
    D3DKMDT_VIDEO_SIGNAL_INFO sig;

    if (T == NULL)
        return 0;
    RtlZeroMemory(&sig, sizeof(sig));
    Signal(A, T, &sig);
    return sig.VSyncFreq.Denominator ? (ULONG)(sig.VSyncFreq.Numerator * 100ull / sig.VSyncFreq.Denominator) : 0;
}

/* CommitVidPn with HdmiExtend. Trace: Dual_Commits, Dual_Commit (source 0's
 * target << 24 | source 1's << 16 | panel's port before << 8 | after),
 * Dual_Steps (dual_calc.h's steps, a nibble each), Dual_Step, Dual_Bind0/1,
 * Dual_PanelVp, Dual_Fails, Dual_CommitStatus. */
static NTSTATUS DualCommit(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, const DXGKARG_COMMITVIDPN *Arg)
{
    MW_HDMI *H = &A->Hdmi;
    D3DKMDT_HVIDPNTOPOLOGY topo;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    struct {
        ULONG Src, Tgt;
        UINT W, H, Deg;
        MW_TIMING T;
        BOOLEAN Clone;          /* HdmiDuplicate: the second display of a clone, no source of its own */
        ULONG Imp;              /* the path's ImportanceOrdinal (Dup_Primary) */
    } use[MW_DUAL_SOURCES_MAX];
    MW_DUAL_PATH p[MW_DUAL_SOURCES_MAX];
    mwh_u8 order[MW_DUAL_SOURCES_MAX];
    MW_TIMING m[MW_HDMI_MODES];
    ULONG n = 0, before = H->PanelVp, after, hdmiSrc = 0, nsrc = H->Sources3 ? 3u : MW_DUAL_SOURCES, dual;
    ULONG cs, cloneTgt = MW_DUAL_NONE, prevClone = H->CloneWinOn ? H->CloneTgt : MW_DUAL_NONE;
    BOOLEAN panelOn = FALSE, hdmiOn = FALSE, bad = FALSE, clone = FALSE;
    const MW_TIMING *hdmiT = NULL, *dpT = NULL, *cloneT = NULL, *clonePanelT = NULL;
    ULONG cloneImp = 0, all = 0;
    UINT panelW = 0, panelH = 0, panelDeg = 0;
    MW_R88_SCL scl = { 0 };
    MW_DUAL_SUPPATH tp[4] = { 0 };
    NTSTATUS st;

    /* UsbcDp on an HDMI boot; next to a panel (RK3588) DP is the third
     * target here. */
    if (H->Dp.On && !H->Dsi)
        return DpDualCommit(A, V, Arg);
    MwLog(A, L"Dual_Commits", ++H->DualCommits);
    st = V->pfnGetTopology(Arg->hFunctionalVidPn, &topo, &ti);
    if (!NT_SUCCESS(st))
        return st;
    /* RK3588 with the panel: its VidPN source becomes the driver's 0 (and
     * 0 that one), from here on in this commit and for good once it binds. */
    H->SrcSwapNext = PanelSource(A, V, Arg->hFunctionalVidPn);
    cs = CloneSource(A, V, Arg->hFunctionalVidPn);
    st = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        UINT w = 0, h = 0;
        if (all < ARRAYSIZE(tp))
            SupPath(A, V, Arg->hFunctionalVidPn, path, &tp[all]);
        all++;
        /* A path with no source mode pinned is being switched off. */
        if (PinnedSource(V, Arg->hFunctionalVidPn, path->VidPnSourceId, &w, &h)) {
            if (n >= nsrc) {
                bad = TRUE;
            } else {
                BOOLEAN scaled = cs != MW_CLONE_NONE && path->VidPnSourceId == cs &&
                                 path->VidPnTargetId != MW_DUAL_PANEL;
                ULONG k = TargetModes(A, path->VidPnTargetId, m);
                BOOLEAN any;
                LONG t;
                if (scaled)
                    k = CloneModes(A, m, k);
                t = PinnedTarget(A, V, Arg->hFunctionalVidPn, path->VidPnTargetId, m, k, &any);
                if (!any && scaled && k != 0)
                    t = 0;                          /* the monitor's preferred */
                if (!any && !scaled)
                    for (ULONG i = 0; i < k && t < 0; i++)
                        if (m[i].HDisplay == w && m[i].VDisplay == h)
                            t = (LONG)i;
                if (t < 0 || (!scaled && (m[t].HDisplay != w || m[t].VDisplay != h))) {
                    bad = TRUE;
                } else {
                    use[n].Src = MwDualSwapSrc(H->SrcSwapNext, path->VidPnSourceId);
                    use[n].Tgt = path->VidPnTargetId;
                    use[n].Clone = scaled;
                    use[n].Imp = (ULONG)path->ImportanceOrdinal;
                    use[n].W = scaled ? m[t].HDisplay : w;
                    use[n].H = scaled ? m[t].VDisplay : h;
                    use[n].Deg = MwPathDegrees(path->ContentTransformation.Rotation);
                    use[n].T = m[t];
                    p[n].Src = (mwh_u8)min(use[n].Src, 0xFFu);
                    p[n].Tgt = (mwh_u8)min(use[n].Tgt, 0xFFu);
                    p[n].RotIdentity = (scaled || RotIdentity(path->ContentTransformation.Rotation)) ? 1 : 0;   /* the clone's: upright anyway */
                    n++;
                }
            }
        }
        st = ti->pfnAcquireNextPathInfo(topo, path, &next);
        ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    dual = MwDualCheckN(p, n, H->Children, nsrc);
    if (dual == MW_DUAL_CLONE && cs != MW_CLONE_NONE && MwDualCloneOk(p, n)) {
        dual = MW_DUAL_OK;
        clone = TRUE;
    }
    for (ULONG i = 0; clone && i < n; i++) {
        if (use[i].Clone) {
            cloneTgt = use[i].Tgt;
            cloneT = &use[i].T;
            cloneImp |= (use[i].Imp & 0xFF) << 8;
        } else {
            clonePanelT = &use[i].T;
            cloneImp |= use[i].Imp & 0xFF;
            panelW = use[i].W;
            panelH = use[i].H;
            panelDeg = use[i].Deg;
        }
    }
    /* HdmiDuplicate: refused before anything is touched when the window
     * cannot scale the panel's desktop to that timing. */
    if (clone && (cloneT == NULL || !CloneFits(A, cloneTgt, panelW, panelH, panelDeg, cloneT, &scl)))
        bad = TRUE;
    /* Every path of the functional VidPN, in Windows' source ids, those
     * being switched off too (source mode not pinned). */
    SupRing(A, TRUE, MwDualSupWord(all, !bad && dual == MW_DUAL_OK, dual, H->SrcSwapNext, 3, tp),
            MwDualSupWordX(all, tp));
    if (bad || dual != MW_DUAL_OK) {
        A->CommitsNotOurs++;
        H->DualFails++;
        MwLog(A, L"Dual_Fails", H->DualFails);
        MwLog(A, L"Dual_CommitStatus", (ULONG)STATUS_GRAPHICS_INVALID_VIDPN);
        ComEnd(A, MW_DCOM_REFUSED, STATUS_GRAPHICS_INVALID_VIDPN);
        return STATUS_GRAPHICS_INVALID_VIDPN;
    }
    for (ULONG i = 0; i < n; i++) {
        if (use[i].Tgt == MW_DUAL_PANEL)
            panelOn = TRUE;
        if (use[i].Tgt == MW_DUAL_HDMI) {
            hdmiOn = TRUE;
            hdmiT = &use[i].T;
            hdmiSrc = use[i].Clone ? MW_CLONE_SRC : use[i].Src;
        }
        /* RK3588 UsbcDp: the third target, DP on VP1 (the panel's steps
         * do not touch it). */
        if (H->Dp.On && use[i].Tgt == H->Dp.Child)
            dpT = &use[i].T;
    }
    after = MwDualPanelVpFor(panelOn, hdmiOn, before);
    {
        mwh_u8 map[MW_DUAL_SOURCES_MAX];
        MwDualMapN(p, n, map, nsrc);
        MwLog(A, L"Dual_Commit", (ULONG)map[0] << 24 | (ULONG)map[1] << 16 | (before & 0xFF) << 8 | (after & 0xFF));
        /* Dual_Commit3: source 2's target | paths in use << 8 | DP in
         * use << 12 | HDMI << 13 | the panel << 14 | HDMI's driver source
         * (0xFE the clone's) << 16 | the clone's target << 24. */
        if (H->Sources3)
            MwLog(A, L"Dual_Commit3", (ULONG)map[2] | (n & 0xF) << 8 | (dpT != NULL ? 1u : 0) << 12 |
                                          (hdmiOn ? 1u : 0) << 13 | (panelOn ? 1u : 0) << 14 |
                                          (hdmiSrc & 0xFF) << 16 | (cloneTgt & 0xFF) << 24);
    }
    MwLog(A, L"Dup_Commit", clone ? cloneTgt : MW_CLONE_NONE);
    /* HdmiDuplicate: the copies stop until the new arrangement is set. */
    CloneSet(A, FALSE);
    if (n == 0) {
        /* Everything being switched off: the hardware stays as it is. */
        MwHpdBlackEvent(A, 3);
        for (ULONG s = 0; s < nsrc; s++)
            DualBind(A, s, MW_DUAL_NONE, 0, 0, NULL, 0);
        MwLog(A, L"CommitNoPath", 0);
        ComEnd(A, MW_DCOM_NOPATH, STATUS_SUCCESS);
        return STATUS_SUCCESS;
    }
    /* RK3588 UsbcDp: DP on VP1 at its timing, or parked without a path,
     * before the panel's steps and HDMI (DualDp): a DP failure then
     * returns with those as the old VidPN has them. */
    if (H->Dp.On) {
        st = DualDp(A, dpT);
        if (!NT_SUCCESS(st)) {
            H->DualFails++;
            MwLog(A, L"Dual_Fails", H->DualFails);
            MwLog(A, L"Dual_CommitStatus", (ULONG)st);
            ComEnd(A, MW_DCOM_DP, st);
            return st;
        }
    }
    st = DualSteps(A, after, hdmiOn, hdmiT, hdmiSrc);
    if (!NT_SUCCESS(st)) {
        /* Windows keeps the VidPN it had. If the panel was on VP0 and is not
         * now, put it back there: that is the arrangement the old VidPN's
         * sources were bound to whenever the panel was in it. */
        H->DualFails++;
        MwLog(A, L"Dual_Fails", H->DualFails);
        if (before == MW_PANEL_VP0 && H->PanelVp != MW_PANEL_VP0)
            (void)DualSteps(A, MW_PANEL_VP0, FALSE, NULL, 0);
        MwLog(A, L"Dual_PanelVp", H->PanelVp);
        MwLog(A, L"Dual_CommitStatus", (ULONG)st);
        ComEnd(A, MW_DCOM_STEPS, st);
        return st;
    }
    MwLog(A, L"Dual_PanelVp", H->PanelVp);
    /* RK3588: the panel in use is lit, window and backlight, whatever the
     * steps were (a panel that stayed on its port runs none), unless
     * Windows has its child powered down. Trace: R88_PanelLit. */
    if (H->R88 && panelOn && H->PanelVp != MW_PANEL_OFF) {
        Lock(&H->HwLock);
        MwR88PanelWindow(A, TRUE);
        Unlock(&H->HwLock);
        if (!H->R88PanelD3)
            MwBacklightPower(A, TRUE);
        MwLog(A, L"R88_PanelLit", H->R88PanelD3 ? 0u : 1u);
    }
    if (H->SrcSwap != H->SrcSwapNext) {
        H->SrcSwap = H->SrcSwapNext;        /* Dual_SrcSwap: the panel's VidPN source, the driver's 0 */
        MwLog(A, L"Dual_SrcSwap", H->SrcSwap);
    }
    /* HdmiDuplicate: a display that was the clone's and is in use now
     * another way gets its window back unscaled; a parked one is set whole
     * by its next mode set. */
    if (prevClone != MW_DUAL_NONE && prevClone != cloneTgt) {
        BOOLEAN inUse = FALSE;
        for (ULONG i = 0; i < n; i++)
            if (use[i].Tgt == prevClone) {
                CloneUnscale(A, prevClone, &use[i].T);
                inUse = TRUE;
            }
        /* Not in use any more (Duplicate to the panel alone): nothing
         * else sets its window, which would go on scaling the clone's
         * buffer at the clone's pitch. Black, unscaled, at the timing it
         * still runs. Trace: Dup_Parked. */
        if (!inUse) {
            CloneBlack(A, prevClone, &H->CloneT);
            MwLog(A, L"Dup_Parked", prevClone);
        }
        /* Windows commits with no path in between (the copies stopped,
         * H->Clone FALSE): CloneWinOn, not Clone, says the window is
         * still the clone's. */
        H->CloneWinOn = FALSE;
    }

    /* The sources onto their targets: a source without a path is off (the
     * clone's second display has none). Pathless sources first
     * (dual_calc.h MwDualBindOrder). */
    {
        mwh_u8 map[MW_DUAL_SOURCES_MAX];
        MwDualMapN(p, n, map, nsrc);
        MwDualBindOrder(map, nsrc, order);
    }
    for (ULONG k = 0; k < nsrc; k++) {
        ULONG s = order[k], i = 0;
        while (i < n && (use[i].Src != s || use[i].Clone))
            i++;
        if (i == n)
            DualBind(A, s, MW_DUAL_NONE, 0, 0, NULL, 0);
        else
            DualBind(A, s, use[i].Tgt, use[i].W, use[i].H, &use[i].T, use[i].Deg);
    }
    if (clone) {
        CloneStart(A, cloneTgt, cloneT, panelW, panelH, &scl);
        /* The clone's two refresh rates (Hz * 100: the second display's
         * << 16 | the panel's) and its paths' importance (the second
         * display's << 8 | the panel's, 1 D3DKMDT_VPPI_PRIMARY): dxgkrnl's
         * rate for the source is one of the two (memory.c
         * MwDescribeAllocation, Per_SharedRef). */
        MwLog(A, L"Dup_Ref", RefHz100(A, cloneT) << 16 | (RefHz100(A, clonePanelT) & 0xFFFF));
        MwLog(A, L"Dup_Primary", cloneImp);
    }
    Baseline(A);
    MwLog(A, L"Dual_CommitStatus", 0);
    MwLog(A, L"CommitStatus", 0);
    ComEnd(A, MW_DCOM_OK, STATUS_SUCCESS);
    return STATUS_SUCCESS;
}

/* ---- source 1's (and 2's) flips, visibility and copies ---- */

/* SetVidPnSourceAddress for source 1 (or 2, RK3588 UsbcDp): scanned out at
 * once if it can be, else left to the copy thread at the next vsync. Any
 * IRQL. */
NTSTATUS MwDualSetAddress(MW_ADAPTER *A, const DXGKARG_SETVIDPNSOURCEADDRESS *Arg)
{
    MW_SRC2 *s = MwDualSrc(A, Arg->VidPnSourceId);
    MW_ALLOCATION *p = (MW_ALLOCATION *)Arg->hAllocation;
    LONG seq;

    s->ScanAddr = Arg->PrimaryAddress;
    s->ScanAlloc = p;
    s->Flips++;
    seq = InterlockedIncrement(&s->FlipSeq);
    if (!s->Visible) {
        s->Invisible++;
    } else if (MwScanXFlip(A, s, p)) {
        s->ShownAddr = Arg->PrimaryAddress;
        InterlockedExchange(&s->ShownSeq, seq);
    } else {
        s->NotMapped++;
    }
    return STATUS_SUCCESS;
}

/* SetVidPnSourceVisibility for source 1 or 2, as display.c does it for
 * source 0: invisible clears its framebuffer once and shows it; visible
 * puts the current primary back. PASSIVE_LEVEL. */
NTSTATUS MwDualVisibility(MW_ADAPTER *A, ULONG Src, BOOLEAN Visible)
{
    MW_SRC2 *s = MwDualSrc(A, Src);

    s->Visible = Visible;
    if (!Visible) {
        s->VisOffs++;
        if (MwHpdFbEnter(A)) {
            /* Only while it has a path: a pathless source's framebuffer
             * is still its last target's, which may be the clone's now
             * (HdmiDuplicate: CloneFb), and nothing shows it otherwise. */
            if (s->Active && s->FbVa != NULL && !A->Hdmi.Hold)
                RtlZeroMemory(s->FbVa, s->FbSize);
            MwScanXToFb(A, s);
            MwHpdFbLeave(A);
        }
        return STATUS_SUCCESS;
    }
    ExAcquireFastMutex(&A->CopyLock);
    if (MwScanXWhy(A, s, s->ScanAlloc) == 0)
        (void)MwScanXFlip(A, s, s->ScanAlloc);
    else if (s->ScanAlloc != NULL)
        InterlockedExchange(&s->ShownSeq, s->FlipSeq - 1);
    ExReleaseFastMutex(&A->CopyLock);
    return STATUS_SUCCESS;
}

/* Which source a primary is for: the one the runtime created it for
 * (MW_ALLOC_SRC_*, memory.c), else by its size (dual_calc.h
 * MwDualSourceOfId). 0 without HdmiExtend. Any IRQL. */
ULONG MwDualSourceOfAlloc(MW_ADAPTER *A, const MW_ALLOCATION *P)
{
    MW_DUAL_SRCSIZE s[MW_DUAL_SOURCES_MAX];
    mwh_u32 num[MW_DUAL_SOURCES_MAX], den[MW_DUAL_SOURCES_MAX];
    ULONG id, src;
    int ambig = 0;

    if (!A->Hdmi.Extend || P == NULL)
        return 0;
    s[0].Active = A->PathActive;
    s[0].W = A->SrcWidth;
    s[0].H = A->SrcHeight;
    s[1].Active = A->Hdmi.S2.Active;
    s[1].W = A->Hdmi.S2.Width;
    s[1].H = A->Hdmi.S2.Height;
    s[2].Active = A->Hdmi.Sources3 && A->Hdmi.S3.Active;
    s[2].W = A->Hdmi.S3.Width;
    s[2].H = A->Hdmi.S3.Height;
    /* The source memory.c noted at creation (the VidPN's, so through the
     * swap as it stands now, MwSrcIn), else by size. */
    id = (P->Flags & MW_ALLOC_SRC_MASK) >> MW_ALLOC_SRC_SHIFT;
    if (id != 0)
        id = MwSrcIn(A, id - 1) + 1;
    num[0] = A->Hdmi.RefNum;
    den[0] = A->Hdmi.RefDen;
    num[1] = A->Hdmi.S2.RefNum;
    den[1] = A->Hdmi.S2.RefDen;
    num[2] = A->Hdmi.S3.RefNum;
    den[2] = A->Hdmi.S3.RefDen;
    src = MwDualSourceOfIdRef(id, P->Width, P->Height, s, A->Hdmi.Sources3 ? 3u : MW_DUAL_SOURCES, num, den, &ambig);
    /* Per_SrcOfNoId: lookups (describe, present) of primaries without
     * their source; Per_SrcOfAmbig: of those, more than one extra source
     * had their size; Per_SrcOf0..2: the answers. */
    if (id == 0)
        InterlockedIncrement(&A->Hdmi.DescNoId);
    if (ambig)
        InterlockedIncrement(&A->Hdmi.DescAmbig);
    if (src < MW_DUAL_SOURCES_MAX)
        InterlockedIncrement(&A->Hdmi.DescBySrc[src]);
    return src;
}

/* One extra source's copy, CopyLock held: the current primary scanned out
 * if it can be now, else copied into the source's framebuffer and the
 * window put on that; then the flip is shown. */
static void DualCopyOne(MW_ADAPTER *A, MW_SRC2 *s)
{
    LONG seq = s->FlipSeq;
    MW_ALLOCATION *p = s->ScanAlloc;
    PHYSICAL_ADDRESS addr = s->ScanAddr;

    if (MwScanXWhy(A, s, p) == 0) {
        if (!s->Showing)
            (void)MwScanXFlip(A, s, p);
    } else if (p != NULL && p->Mdl != NULL && s->Visible && s->FbVa != NULL && !A->Hdmi.Hold && !A->Stopping) {
        /* CopyLock held and Mdl not NULL: the pages are still mapped. */
        PUCHAR src = MwAllocKva(p, p->Mdl);
        if (src != NULL) {
            ULONG w = min(p->Width ? p->Width : s->FbW, s->FbW);
            ULONG h = min(p->Height ? p->Height : s->FbH, s->FbH);
            ULONG pitch = p->Pitch ? p->Pitch : w * 4;
            if ((SIZE_T)pitch * h <= p->Size) {
                for (ULONG y = 0; y < h; y++)
                    RtlCopyMemory(s->FbVa + (SIZE_T)y * s->FbPitch, src + (SIZE_T)y * pitch, (SIZE_T)w * 4);
                s->Copies++;
            } else {
                s->CopySkips++;
            }
            MwScanXToFb(A, s);
        } else {
            s->CopySkips++;
        }
    } else if (p != NULL) {
        s->CopySkips++;
    }
    s->ShownAddr = addr;
    InterlockedExchange(&s->ShownSeq, seq);
}

/* The copy thread's work for the extra sources (command.c), CopyLock held:
 * each one the vsync DPC asked for. */
void MwDualCopy(MW_ADAPTER *A)
{
    if (A->Hdmi.S2.CopyBusy)
        DualCopyOne(A, &A->Hdmi.S2);
    if (A->Hdmi.Sources3 && A->Hdmi.S3.CopyBusy)
        DualCopyOne(A, &A->Hdmi.S3);
}

/* Per2_* (source 1) and Per3_* (source 2, RK3588 UsbcDp), with Per_*:
 * counters since start. Active | Visible << 1 | Showing << 2 in
 * PerN_State; PerN_Fb W << 16 | H; PerN_Target. */
static void DualSnapshotOne(MW_ADAPTER *A, const MW_SRC2 *s, PCWSTR Prefix)
{
    struct { PCWSTR N; ULONG V; } v[13];
    ULONG k = 0;
    WCHAR buf[40];
    UNICODE_STRING us;

    v[k].N = L"Flips"; v[k++].V = s->Flips;
    v[k].N = L"Scanned"; v[k++].V = s->ScanFlips;
    v[k].N = L"Copied"; v[k++].V = s->Copies;
    v[k].N = L"CopySkips"; v[k++].V = s->CopySkips;
    v[k].N = L"NotMapped"; v[k++].V = s->NotMapped;
    v[k].N = L"Invisible"; v[k++].V = s->Invisible;
    v[k].N = L"Vsyncs"; v[k++].V = s->Vsyncs;
    v[k].N = L"ToFbs"; v[k++].V = s->ToFbs;
    v[k].N = L"Blts"; v[k++].V = s->Blts;
    v[k].N = L"Target"; v[k++].V = s->Target;
    v[k].N = L"State"; v[k++].V = (s->Active ? 1u : 0) | (s->Visible ? 2u : 0) | (s->Showing ? 4u : 0);
    v[k].N = L"Fb"; v[k++].V = s->FbW << 16 | (s->FbH & 0xFFFF);
    v[k].N = L"VisOff"; v[k++].V = s->VisOffs;
    for (ULONG i = 0; i < k; i++) {
        RtlInitEmptyUnicodeString(&us, buf, sizeof(buf));
        if (NT_SUCCESS(RtlUnicodeStringPrintf(&us, L"%ws_%ws", Prefix, v[i].N)))
            MwLog(A, buf, v[i].V);
    }
}

static void DualSnapshot(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    DualSnapshotOne(A, &H->S2, L"Per2");
    MwLog(A, L"Per2_PanelVp", H->PanelVp);
    MwLog(A, L"Per2_Src0Target", A->PathActive ? H->ActiveTarget : 0xFFu);
    if (H->Sources3)
        DualSnapshotOne(A, &H->S3, L"Per3");
    MwLog(A, L"Per_SrcOfNoId", (ULONG)H->DescNoId);
    MwLog(A, L"Per_SrcOfAmbig", (ULONG)H->DescAmbig);
    MwLog(A, L"Per_SrcOf0", (ULONG)H->DescBySrc[0]);
    MwLog(A, L"Per_SrcOf1", (ULONG)H->DescBySrc[1]);
    MwLog(A, L"Per_SrcOf2", (ULONG)H->DescBySrc[2]);
}

/* ---- HdmiDuplicate: Duplicate with the panel (RK3588) ----
 *
 * With HdmiDuplicate 1 a clone of the panel and one more display (HDMI or
 * DP) on one VidPN source is accepted. The source is the panel's: its
 * modes, its rotation, the driver's source 0 (MwDualSwapSrc). The second
 * display keeps its own timing (any its window can scale the panel's
 * desktop to, CloneModes) and shows the desktop upright, letterboxed: the
 * copy thread, which now copies every flip of source 0 (scan-out is off
 * for it, scanout.c MwScanWhy), also writes the desktop unrotated into the
 * second display's framebuffer (MwHpdCloneCopy), and its window scales
 * that (rk3588_hdmi_calc.h MwR88CloneScale, hdmi.c MwR88CloneWin). The
 * window cannot read the panel's buffer, which holds the desktop turned
 * for the panel, and cannot rotate. Presents that blt into the panel's
 * framebuffer without a flip reach the second display at the next flip.
 * Trace: Dup_Setting, Dup_Commit (the clone's second target, 0xFF none),
 * Dup_Size (desktop W << 16 | H), Dup_Win (the window's DSP_INFO),
 * Dup_Copies, Dup_Skips and Dup_Vsyncs (vsyncs reported on the second
 * display's target, command.c SyncVsync; with Per_*), R88_CloneWin. */

/* The source a clone of the panel and one more display is on in Vp;
 * MW_CLONE_NONE when there is none or HdmiDuplicate is off. */
static ULONG CloneSource(MW_ADAPTER *A, const DXGK_VIDPN_INTERFACE *V, D3DKMDT_HVIDPN Vp)
{
    MW_HDMI *H = &A->Hdmi;
    D3DKMDT_HVIDPNTOPOLOGY topo;
    const DXGK_VIDPNTOPOLOGY_INTERFACE *ti;
    const D3DKMDT_VIDPN_PRESENT_PATH *path = NULL, *next;
    ULONG src[4] = { 0 }, tgt[4] = { 0 }, n = 0, ps = MW_CLONE_NONE;
    NTSTATUS st;

    if (!H->DupSetting || !H->R88 || !H->Dsi || !H->Extend || !NT_SUCCESS(V->pfnGetTopology(Vp, &topo, &ti)))
        return MW_CLONE_NONE;
    st = ti->pfnAcquireFirstPathInfo(topo, &path);
    while (st == STATUS_SUCCESS && path != NULL) {
        if (n < ARRAYSIZE(src)) {
            src[n] = path->VidPnSourceId;
            tgt[n] = path->VidPnTargetId;
        }
        n++;
        st = ti->pfnAcquireNextPathInfo(topo, path, &next);
        ti->pfnReleasePathInfo(topo, path);
        path = next;
    }
    if (n != 2 || src[0] != src[1] || tgt[0] == tgt[1])
        return MW_CLONE_NONE;
    for (ULONG i = 0; i < 2; i++)
        if (tgt[i] == MW_DUAL_PANEL)
            ps = src[i];
    return ps;
}

/* Of a second display's timings, those its window can show the panel's
 * desktop on in every orientation. In place; the count left. */
static ULONG CloneModes(MW_ADAPTER *A, MW_TIMING *M, ULONG N)
{
    UINT pw = A->Hdmi.FwTiming.HDisplay, ph = A->Hdmi.FwTiming.VDisplay;
    ULONG k = 0;
    MW_R88_SCL s;

    for (ULONG i = 0; i < N; i++)
        if (!M[i].Fw && MwR88CloneScale(pw, ph, M[i].HDisplay, M[i].VDisplay, &s) &&
            MwR88CloneScale(ph, pw, M[i].HDisplay, M[i].VDisplay, &s))
            M[k++] = M[i];
    return k;
}

/* The second display's framebuffer: HDMI's reserved one, or DP's. */
static BOOLEAN CloneFb(MW_ADAPTER *A, ULONG Tgt, PUCHAR *Va, ULONG *Pa, SIZE_T *Bytes)
{
    MW_HDMI *H = &A->Hdmi;

    if (Tgt == MW_DUAL_HDMI && H->ResVa != NULL) {
        *Va = H->ResVa;
        *Pa = H->ResPa.LowPart;
        *Bytes = H->ResBytes;
        return TRUE;
    }
    if (H->Dp.On && Tgt == H->Dp.Child && H->Dp.ResVa != NULL) {
        *Va = H->Dp.ResVa;
        *Pa = H->Dp.ResPa.LowPart;
        *Bytes = H->Dp.ResBytes;
        return TRUE;
    }
    return FALSE;
}

/* Can Tgt at T show the panel's PW x PH desktop turned Deg; its window in S. */
static BOOLEAN CloneFits(MW_ADAPTER *A, ULONG Tgt, UINT PW, UINT PH, UINT Deg, const MW_TIMING *T, MW_R88_SCL *S)
{
    PUCHAR va;
    ULONG pa;
    SIZE_T bytes;
    unsigned w, h;

    if (!CloneFb(A, Tgt, &va, &pa, &bytes))
        return FALSE;
    MwR88CloneSize(PW, PH, Deg, &w, &h);
    return (SIZE_T)T->HDisplay * 4 * T->VDisplay <= bytes && (SIZE_T)w * 4 * h <= bytes &&
           MwR88CloneScale(w, h, T->HDisplay, T->VDisplay, S);
}

/* The copies on or off, between two copies of the copy thread. PASSIVE_LEVEL. */
static void CloneSet(MW_ADAPTER *A, BOOLEAN On)
{
    if (!On && !A->Hdmi.Clone)
        return;
    ExAcquireFastMutex(&A->CopyLock);
    A->Hdmi.Clone = On;
    KeMemoryBarrier();
    ExReleaseFastMutex(&A->CopyLock);
}

/* A former clone's display in use another way: its window unscaled on its
 * framebuffer at T, as a mode set leaves it. */
static void CloneUnscale(MW_ADAPTER *A, ULONG Tgt, const MW_TIMING *T)
{
    MW_HDMI *H = &A->Hdmi;
    PUCHAR va;
    ULONG pa;
    SIZE_T bytes;

    if (!CloneFb(A, Tgt, &va, &pa, &bytes))
        return;
    Lock(&H->HwLock);
    InterlockedExchange(&H->Busy, 1);
    MwR88CloneWin(A, Tgt, NULL, T->HDisplay, T->VDisplay, pa, (ULONG)T->HDisplay * 4);
    InterlockedExchange(&H->Busy, 0);
    Unlock(&H->HwLock);
}

/* A former clone's display left without a path: its framebuffer black
 * and its window unscaled on it at T. PASSIVE_LEVEL. */
static void CloneBlack(MW_ADAPTER *A, ULONG Tgt, const MW_TIMING *T)
{
    PUCHAR va;
    ULONG pa;
    SIZE_T bytes, need = (SIZE_T)T->HDisplay * 4 * T->VDisplay;

    if (!CloneFb(A, Tgt, &va, &pa, &bytes))
        return;
    RtlZeroMemory(va, need <= bytes ? need : bytes);
    KeMemoryBarrier();
    CloneUnscale(A, Tgt, T);
}

/* The clone set up: the desktop's size, the second display's framebuffer
 * cleared and its window scaled, then the copies on, the current flip
 * copied again at the next vsync. PASSIVE_LEVEL. */
static void CloneStart(MW_ADAPTER *A, ULONG Tgt, const MW_TIMING *T, UINT PW, UINT PH, const MW_R88_SCL *S)
{
    MW_HDMI *H = &A->Hdmi;
    PUCHAR va;
    ULONG pa;
    SIZE_T bytes;
    unsigned w, h;

    if (!CloneFb(A, Tgt, &va, &pa, &bytes))
        return;
    MwR88CloneSize(PW, PH, A->RotDeg, &w, &h);
    H->CloneTgt = Tgt;
    H->CloneT = *T;
    H->ClonePanelW = PW;
    H->ClonePanelH = PH;
    H->CloneW = w;
    H->CloneH = h;
    H->CloneVa = va;
    H->ClonePa = pa;
    H->CloneFbPitch = w * 4;
    H->CloneBytes = (SIZE_T)w * 4 * h;
    H->CloneScl = *S;
    RtlZeroMemory(va, H->CloneBytes);
    Lock(&H->HwLock);
    InterlockedExchange(&H->Busy, 1);
    MwR88CloneWin(A, Tgt, S, 0, 0, pa, w * 4);
    InterlockedExchange(&H->Busy, 0);
    Unlock(&H->HwLock);
    H->CloneWinOn = TRUE;
    CloneSet(A, TRUE);
    InterlockedExchange(&A->ShownSeq, A->FlipSeq - 1);
    MwLog(A, L"Dup_Size", (ULONG)w << 16 | h);
    MwLog(A, L"Dup_Win", S->DspInfo);
}

/* The panel's rotation changed without a commit (display.c): the second
 * display's picture turns with it, its window scaled again. PASSIVE_LEVEL. */
void MwHpdCloneRotated(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    MW_R88_SCL s;
    unsigned w, h;

    if (!H->Clone)
        return;
    MwR88CloneSize(H->ClonePanelW, H->ClonePanelH, A->RotDeg, &w, &h);
    if (w == H->CloneW && h == H->CloneH)
        return;                             /* 0 and 180, 90 and 270: the copy turns it */
    CloneSet(A, FALSE);
    if (!CloneFits(A, H->CloneTgt, H->ClonePanelW, H->ClonePanelH, A->RotDeg, &H->CloneT, &s)) {
        MwLog(A, L"Dup_Win", 0);
        return;
    }
    CloneStart(A, H->CloneTgt, &H->CloneT, H->ClonePanelW, H->ClonePanelH, &s);
}

/* A flip of source 0 just copied for the panel (command.c ShowPrimary,
 * CopyLock held): the desktop upright into the second display's
 * framebuffer. A primary of the desktop's own size is the desktop as it
 * is; one of the panel's size holds it turned for the panel (DWM draws it
 * so, command.c MwFlipDegrees) and is turned back. */
void MwHpdCloneCopy(MW_ADAPTER *A, struct _MW_ALLOCATION *P, const UCHAR *Src)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG pw, ph, pitch;
    UINT deg = A->RotDeg;

    if (!H->Clone || H->Busy || H->Hold || P == NULL || Src == NULL || H->CloneVa == NULL)
        return;
    pw = P->Width;
    ph = P->Height;
    pitch = P->Pitch ? P->Pitch : pw * 4;
    if (pw == 0 || ph == 0 || pitch < pw * 4 || (SIZE_T)pitch * ph > P->Size) {
        InterlockedIncrement(&H->CloneSkips);
        return;
    }
    if (deg == 0 || MwFlipDegrees(A, P) != 0) {
        if (pw != H->CloneW || ph != H->CloneH) {
            InterlockedIncrement(&H->CloneSkips);
            return;
        }
        for (ULONG y = 0; y < ph; y++)
            RtlCopyMemory(H->CloneVa + (SIZE_T)y * H->CloneFbPitch, Src + (SIZE_T)y * pitch, (SIZE_T)pw * 4);
    } else {
        UINT inv = (360 - deg) % 360, lw, lh;
        MW_ROT_RECT l;
        MwRotLogicalSize(inv, H->CloneW, H->CloneH, &lw, &lh);
        if (lw != pw || lh != ph) {
            InterlockedIncrement(&H->CloneSkips);
            return;
        }
        l.Left = 0;
        l.Top = 0;
        l.Right = (long)pw;
        l.Bottom = (long)ph;
        MwRotCopy(inv, H->CloneVa, (long)H->CloneFbPitch, H->CloneW, H->CloneH, Src, (long)pitch, 0, 0, &l);
    }
    InterlockedIncrement(&H->CloneCopies);
}
