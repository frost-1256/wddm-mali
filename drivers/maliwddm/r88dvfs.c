// SPDX-License-Identifier: GPL-2.0
/*
 * The RK3588's GPU clock at run time: the setting GpuDvfs (Device
 * Parameters, default 0). The decisions are r88dvfs_calc.h's.
 *
 *   0  as before: R88GpuClock (adapter.c) sets GpuClkR88 (750 MHz) before
 *      the MCU boots, the thermal monitor drops it to 594 at 85 C once.
 *   1  load governor: every 50 ms the busy share since the last sample
 *      picks a step (panthor_devfreq.c, simple_ondemand), under the
 *      temperature cap, Windows' passive-cooling cap and stable power.
 *   2  no load governor: the start clock, under the same caps.
 *
 * Where the switch is made. Mainline sets the GPU clock while the MCU runs
 * (panthor_devfreq_target, dev_pm_opp_set_rate: no stop, no gate), so this
 * does too, but from the CSF worker's round under the core's lock: never
 * across a TDR reset, a group recovery or the MCU's boot (csfgpu.c Work,
 * MwCsfReset), and never while the adapter is out of D0. The writes are
 * clk-composite.c's order, one field at a time (MwClkSteps: the halfway
 * rate is never above the faster end), and read back: a register that does
 * not read what was written, or a clock found on a path this module did
 * not set (the PVTPLL, another mux), ends the switching for this start and
 * leaves the clock as it is (GpuDvfsOff).
 *
 * Windows' passive cooling. DxgkDdiQueryInterface answers
 * GUID_THERMAL_COOLING_INTERFACE (poclass.h, version 1; Microsoft Learn,
 * "Thermal management in Windows", "Device-level thermal management")
 * when GpuDvfs is on. The callback only stores the percentage (100 no
 * limit) at the adapter: it can come before StartDevice and at any IRQL up
 * to DISPATCH_LEVEL; the next round applies it. The thermal zone has to
 * name GPU0 for Windows to call it (docs/G610-M4.md, the firmware's
 * Thermal.asl); without that nothing calls, and GpuDvfsCoolingCalls stays
 * absent.
 */
#include "maliwddm.h"
#include <poclass.h>

#define DV_CRU_PA           0xFD7C0000u     /* adapter.c R88_CRU_PA */
#define DV_CLKSEL158        0x578u
#define DV_PVTPLL_SEL       (1u << 14)
#define DV_MS               10000ull        /* interrupt time per ms */

/* GpuDvfsOff */
#define DV_OFF_SETTING      1u      /* GpuDvfs 0 */
#define DV_OFF_NOT_RK3588   2u
#define DV_OFF_NO_GPU       3u
#define DV_OFF_PVTPLL       4u      /* the start left the firmware's PVTPLL */
#define DV_OFF_NO_STEPS     5u      /* GPLL not sane, or nothing the rail covers */
#define DV_OFF_START_SEL    6u      /* the start clock is none of the steps */
#define DV_OFF_MAP          7u
#define DV_OFF_FOREIGN      8u      /* the clock changed under this module */
#define DV_OFF_READBACK     9u      /* a write did not read back */
#define DV_OFF_NO_TEMP      10u     /* no GPU temperature: no governor (r88dvfs_calc.h) */

/* {ecbe47a8-c498-4bb9-bd70-e867e0940d22}, wdmguid.h */
static const GUID DvCoolingGuid = { 0xecbe47a8, 0xc498, 0x4bb9, { 0xbd, 0x70, 0xe8, 0x67, 0xe0, 0x94, 0x0d, 0x22 } };

static ULONG DvSel(MW_R88DVFS *D)
{
    return READ_REGISTER_ULONG((volatile ULONG *)(D->Cru + DV_CLKSEL158));
}

/* The one-shot 85 C drop back to the thermal monitor (ThermMonDpc), when
 * the start left the clock on CPLL: a module that stops switching does not
 * also leave the clock unguarded. */
static void DvGiveBack(MW_ADAPTER *A)
{
    /* Only from above the rate it drops to: a module that stops at 198 MHz
     * would otherwise have the drop raise the clock at 85 C. */
    if (A->R88Cru != NULL && A->R88HotHz != 0 && A->R88HotDrops == 0 && A->Dvfs.Cru != NULL &&
        MwDvLowers(DvSel(&A->Dvfs), A->Dvfs.Pll, A->R88HotHz))
        InterlockedExchange(&A->R88High, 1);
}

static void DvOff(MW_ADAPTER *A, ULONG Reason)
{
    A->Dvfs.OffReason = Reason;
    A->Dvfs.TraceDirty = TRUE;
    InterlockedExchange(&A->Dvfs.On, 0);
    DvGiveBack(A);
}

ULONG MwR88DvfsTopHz(MW_ADAPTER *A)
{
    return A->Dvfs.N != 0 ? (ULONG)A->Dvfs.Steps[A->Dvfs.N - 1].Hz : 0;
}

void MwR88DvfsStart(MW_ADAPTER *A)
{
    MW_R88DVFS *D = &A->Dvfs;
    PHYSICAL_ADDRESS pa;
    ULONG sel;
    int cur;

    /* Kept: the cooling percentage (it may come before the start) and
     * whether the interface was handed out. */
    D->On = 0;
    D->N = 0;
    D->Cur = 0;
    D->CurHz = 0;
    D->TracedSwitches = 0;
    D->Switches = D->Ups = D->Downs = D->Foreign = D->ReadbackErrors = 0;
    D->Stable = 0;
    D->NotD0 = 0;
    if (A->Gpu.Soc == NULL || A->Gpu.Soc->Id != MK_SOC_RK3588) {
        D->OffReason = DV_OFF_NOT_RK3588;
        return;                 /* nothing in the RK3588's trace to say */
    }
    D->Mode = MwSetting(A, L"GpuDvfs", MW_DV_MODE_OFF);
    if (D->Mode > MW_DV_MODE_CAPS)
        D->Mode = MW_DV_MODE_OFF;
    MwLog(A, L"GpuDvfs", D->Mode);
    if (D->Mode == MW_DV_MODE_OFF) {
        D->OffReason = DV_OFF_SETTING;
        goto off;
    }
    if (!A->GpuUp || A->Csf == NULL) {
        D->OffReason = DV_OFF_NO_GPU;
        goto off;
    }
    {
        long mc = 0;

        if (A->TsadcVa == NULL || !MwGpuTempMilliC(A, &mc)) {
            D->OffReason = DV_OFF_NO_TEMP;
            goto off;
        }
    }
    pa.QuadPart = DV_CRU_PA;
    D->Cru = (PUCHAR)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (D->Cru == NULL) {
        D->OffReason = DV_OFF_MAP;
        goto off;
    }
    RtlZeroMemory(D->Pll, sizeof(D->Pll));
    D->Pll[0] = A->R88GpllHz;
    D->Pll[1] = A->R88CpllHz;
    /* The one-shot 85 C drop (ThermMonDpc) is this module's job now; no
     * DPC of it may still be writing. */
    InterlockedExchange(&A->R88High, 0);
    KeFlushQueuedDpcs();
    sel = DvSel(D);
    if (sel & DV_PVTPLL_SEL) {
        D->OffReason = DV_OFF_PVTPLL;
        goto off;
    }
    /* The top is the clock the start set (GpuClkR88), and what the rail
     * the firmware set covers (r88dvfs_calc.h). */
    D->N = MwDvBuildSteps(D->Pll[0], D->Pll[1], (unsigned long)MwClkRate(sel & 0xFFu, D->Pll),
                          MW_DV_FW_RAIL_UV, D->Steps);
    MwDvThermInit(&D->Therm, D->N);
    MwLog(A, L"GpuDvfsSteps", D->N);
    for (ULONG i = 0; i < D->N; i++) {
        static const PCWSTR names[MW_DV_MAX_STEPS] = {
            L"GpuDvfsStep0MHz", L"GpuDvfsStep1MHz", L"GpuDvfsStep2MHz", L"GpuDvfsStep3MHz", L"GpuDvfsStep4MHz",
        };
        MwLog(A, names[i], (ULONG)((D->Steps[i].Hz + 500000u) / 1000000u));
    }
    if (D->N == 0) {
        D->OffReason = DV_OFF_NO_STEPS;
        goto off;
    }
    cur = MwDvFindSel(D->Steps, D->N, sel);
    if (cur < 0) {
        D->OffReason = DV_OFF_START_SEL;
        goto off;
    }
    D->Cur = (ULONG)cur;
    D->CurHz = (ULONG)D->Steps[cur].Hz;
    D->Governor = D->Cur;
    D->Guarded = A->TsadcVa != NULL;
    D->LastTick = D->LastTherm = D->LastTrace = KeQueryInterruptTime();
    D->LastBusy = MwCsfBusyTime(A->Csf);
    D->OffReason = 0;
    MwLog(A, L"GpuDvfsGuarded", D->Guarded ? 1 : 0);
    MwLog(A, L"GpuDvfsOff", 0);
    KeMemoryBarrier();
    InterlockedExchange(&D->On, 1);
    return;
off:
    MwLog(A, L"GpuDvfsOff", D->OffReason);
    if (D->Cru != NULL) {
        DvGiveBack(A);
        MmUnmapIoSpace(D->Cru, PAGE_SIZE);
        D->Cru = NULL;
    }
}

/* After the worker has stopped (CsfDetach): nothing can be in Tick. */
void MwR88DvfsStop(MW_ADAPTER *A)
{
    MW_R88DVFS *D = &A->Dvfs;

    InterlockedExchange(&D->On, 0);
    if (D->Cru != NULL) {
        MmUnmapIoSpace(D->Cru, PAGE_SIZE);
        D->Cru = NULL;
    }
}

/* Cur to Next: mainline's order, then the read-back. FALSE: stopped. */
static BOOLEAN DvSwitch(MW_ADAPTER *A, ULONG Next)
{
    MW_R88DVFS *D = &A->Dvfs;
    unsigned long steps[2];
    unsigned n = MwClkSteps(D->Steps[D->Cur].Sel, D->Steps[Next].Sel, D->Pll, steps);
    ULONG after;

    for (unsigned i = 0; i < n; i++)
        WRITE_REGISTER_ULONG((volatile ULONG *)(D->Cru + DV_CLKSEL158), steps[i]);
    after = DvSel(D);
    if ((after & DV_PVTPLL_SEL) || (after & 0xFFu) != D->Steps[Next].Sel) {
        D->ReadbackErrors++;
        D->LastReadback = after;
        DvOff(A, DV_OFF_READBACK);
        return FALSE;
    }
    if (Next > D->Cur)
        D->Ups++;
    else
        D->Downs++;
    D->Switches++;
    D->Cur = Next;
    D->CurHz = (ULONG)D->Steps[Next].Hz;
    return TRUE;
}

/* The worker's round (csfgpu.c Work), under the core's lock, PASSIVE_LEVEL.
 * No registry write here: the trace goes through the clock trace's work
 * item (adapter.c ClkLogWork). */
void MwR88DvfsTick(void *Owner, ULONG64 BusyTime)
{
    MW_ADAPTER *A = (MW_ADAPTER *)Owner;
    MW_R88DVFS *D = &A->Dvfs;
    ULONG64 now = KeQueryInterruptTime(), total, busy;
    ULONG sel, next, pct;
    int hw;

    if (!D->On)
        return;
    if (D->NotD0) {
        /* The next sample starts afresh once back in D0. */
        D->LastTick = now;
        D->LastBusy = BusyTime;
        return;
    }
    if (now - D->LastTick < MW_DV_PERIOD_MS * DV_MS)
        return;
    total = now - D->LastTick;
    busy = BusyTime >= D->LastBusy ? BusyTime - D->LastBusy : 0;
    D->LastTick = now;
    D->LastBusy = BusyTime;
    D->BusyPct = total != 0 ? (ULONG)((busy > total ? total : busy) * 100 / total) : 0;

    /* The temperature, once a second. */
    D->Guarded = A->TsadcVa != NULL;
    if (now - D->LastTherm >= MW_DV_THERM_PERIOD_MS * DV_MS) {
        long mc = 0;
        int valid = D->Guarded ? MwGpuTempMilliC(A, &mc) : 0;

        D->LastTherm = now;
        if (D->Guarded && MwDvThermStep(&D->Therm, D->N, valid, mc) != 0)
            D->TraceDirty = TRUE;
    }

    /* The clock is still where this module left it. */
    sel = DvSel(D);
    hw = (sel & DV_PVTPLL_SEL) ? -1 : MwDvFindSel(D->Steps, D->N, sel);
    if (hw < 0) {
        D->Foreign++;
        D->LastReadback = sel;
        DvOff(A, DV_OFF_FOREIGN);
        MwTdrLogQueue(A);
        return;
    }
    if ((ULONG)hw != D->Cur) {
        D->Foreign++;           /* moved to another step: taken as it is */
        D->Cur = (ULONG)hw;
        D->CurHz = (ULONG)D->Steps[hw].Hz;
    }

    pct = D->CoolPctPlus1 != 0 ? (ULONG)D->CoolPctPlus1 - 1u : 100u;
    D->Governor = MwDvOndemand(D->Steps, D->N, busy, total, D->CurHz);
    next = MwDvChoose(D->Steps, D->N, D->Mode, D->Governor, D->Stable != 0, D->Therm.Cap,
                      MwDvOsCap(D->Steps, D->N, pct), D->Guarded);
    if (next != D->Cur && !DvSwitch(A, next)) {
        MwTdrLogQueue(A);
        return;
    }
    if (MwDvTraceDue(D->TraceDirty, D->Switches, D->TracedSwitches, (now - D->LastTrace) / DV_MS)) {
        D->LastTrace = now;
        D->TracedSwitches = D->Switches;
        MwTdrLogQueue(A);
    }
}

/* From the clock trace's work item (adapter.c ClkLogWork), PASSIVE_LEVEL. */
void MwR88DvfsTrace(MW_ADAPTER *A)
{
    MW_R88DVFS *D = &A->Dvfs;

    if (A->Gpu.Soc == NULL || A->Gpu.Soc->Id != MK_SOC_RK3588)
        return;
    if (D->CoolCalls != 0) {
        MwLog(A, L"GpuDvfsCoolingCalls", (ULONG)D->CoolCalls);
        MwLog(A, L"GpuDvfsCoolingPercent", D->CoolPctPlus1 != 0 ? (ULONG)D->CoolPctPlus1 - 1u : 100u);
    }
    if (D->N == 0)
        return;
    D->TraceDirty = FALSE;
    MwLog(A, L"GpuDvfsOff", D->On ? 0 : D->OffReason);
    MwLog(A, L"GpuDvfsMHz", (D->CurHz + 500000u) / 1000000u);
    MwLog(A, L"GpuDvfsSwitches", D->Switches);
    MwLog(A, L"GpuDvfsBusyPct", D->BusyPct);
    MwLog(A, L"GpuDvfsThermCapMHz", (ULONG)((D->Steps[D->Therm.Cap].Hz + 500000u) / 1000000u));
    MwLog(A, L"GpuDvfsThermDowns", D->Therm.Downs);
    MwLog(A, L"GpuDvfsThermUps", D->Therm.Ups);
    if (D->Foreign != 0 || D->ReadbackErrors != 0) {
        MwLog(A, L"GpuDvfsForeign", D->Foreign);
        MwLog(A, L"GpuDvfsReadbackErrors", D->ReadbackErrors);
        MwLog(A, L"GpuDvfsLastSel", D->LastReadback);
    }
}

/* The adapter leaving D0 (and back): no switch in between. */
void MwR88DvfsPower(MW_ADAPTER *A, BOOLEAN D0)
{
    InterlockedExchange(&A->Dvfs.NotD0, D0 ? 0 : 1);
}

void MwR88DvfsStable(MW_ADAPTER *A, BOOLEAN Enabled)
{
    if (A != NULL)
        InterlockedExchange(&A->Dvfs.Stable, Enabled ? 1 : 0);
}

/* ---- GUID_THERMAL_COOLING_INTERFACE ---- */

static DEVICE_PASSIVE_COOLING DvPassiveCooling;
static DEVICE_ACTIVE_COOLING DvActiveCooling;

static VOID DvReference(PVOID Context)
{
    UNREFERENCED_PARAMETER(Context);
}

/* Percentage: 0 fully throttled to 100 unthrottled (Microsoft Learn,
 * "Thermal design guide", the passive cooling algorithm). Stored only. */
static VOID DvPassiveCooling(PVOID Context, ULONG Percentage)
{
    MW_ADAPTER *A = (MW_ADAPTER *)Context;

    if (A == NULL)
        return;
    if (Percentage > 100)
        Percentage = 100;
    InterlockedExchange(&A->Dvfs.CoolPctPlus1, (LONG)Percentage + 1);
    InterlockedIncrement(&A->Dvfs.CoolCalls);
    A->Dvfs.TraceDirty = TRUE;
}

/* No fan of the GPU's own: counted, nothing else. */
static VOID DvActiveCooling(PVOID Context, BOOLEAN Engaged)
{
    MW_ADAPTER *A = (MW_ADAPTER *)Context;
    UNREFERENCED_PARAMETER(Engaged);

    if (A != NULL)
        InterlockedIncrement(&A->Dvfs.ActiveCalls);
}

/* PASSIVE_LEVEL (IRP_MN_QUERY_INTERFACE), any time after AddDevice. */
NTSTATUS MwR88DvfsQueryInterface(MW_ADAPTER *A, PQUERY_INTERFACE Qi)
{
    THERMAL_COOLING_INTERFACE *t;

    if (A == NULL || Qi == NULL || Qi->InterfaceType == NULL || Qi->Interface == NULL ||
        RtlCompareMemory(Qi->InterfaceType, &DvCoolingGuid, sizeof(GUID)) != sizeof(GUID))
        return STATUS_NOT_SUPPORTED;
    if (A->Gpu.Soc == NULL || A->Gpu.Soc->Id != MK_SOC_RK3588 ||
        MwSetting(A, L"GpuDvfs", MW_DV_MODE_OFF) == MW_DV_MODE_OFF) {
        MwLog(A, L"GpuDvfsCoolingRefused", 1);
        return STATUS_NOT_SUPPORTED;
    }
    if (Qi->Version < THERMAL_COOLING_INTERFACE_VERSION || Qi->Size < sizeof(*t)) {
        MwLog(A, L"GpuDvfsCoolingRefused", 2);
        return STATUS_NOT_SUPPORTED;
    }
    t = (THERMAL_COOLING_INTERFACE *)Qi->Interface;
    RtlZeroMemory(t, sizeof(*t));
    t->Size = sizeof(*t);
    t->Version = THERMAL_COOLING_INTERFACE_VERSION;
    t->Context = A;
    t->InterfaceReference = DvReference;
    t->InterfaceDereference = DvReference;
    /* Windows-driver-samples thermal/thermalclient sets the flags of the
     * callbacks it has; this one cools passively only. */
    t->Flags = ThermalDeviceFlagPassiveCooling;
    t->ActiveCooling = DvActiveCooling;
    t->PassiveCooling = DvPassiveCooling;
    InterlockedIncrement(&A->Dvfs.CoolingGiven);
    MwLog(A, L"GpuDvfsCoolingGiven", (ULONG)A->Dvfs.CoolingGiven);
    return STATUS_SUCCESS;
}
