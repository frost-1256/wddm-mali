// SPDX-License-Identifier: GPL-2.0
/*
 * maliwddm on the Mali-G610 (M4, docs/G610-M4.md): the malicsf core under
 * the WDDM driver. struct csf_os over the WDK (the same as malicsf's
 * device.c, without KMDF), the interrupt lines, the firmware file, and a
 * worker thread that owns the core: it takes the DMA buffers SubmitCommand
 * queued (at DISPATCH_LEVEL, where the core's lock cannot be taken), puts
 * their jobs on the queue (csf_wddm.c), runs csf_service on every interrupt
 * and every millisecond while work is in flight, and tells maliwddm which
 * fence is done.
 *
 * Firmware contract as for malicsf: GPU0 is ACPI\RKCP7410, one
 * Memory32Fixed at 0xFB000000 (2 MiB) and three interrupts (job, mmu, gpu);
 * the firmware powers PD_GPU and ungates the GPU clocks; mali_csffw.bin
 * (arch10.8) is in System32\drivers.
 */
#include <ntddk.h>
#include <ntstrsafe.h>
#if defined(_M_ARM64)
#include <intrin.h>
#ifndef ARM64_SYSREG
#define ARM64_SYSREG(op0, op1, crn, crm, op2) \
    ((((op0) & 1) << 14) | (((op1) & 7) << 11) | (((crn) & 15) << 7) | (((crm) & 15) << 3) | ((op2) & 7))
#endif
#endif
#include "../malicsf/csf_wddm.h"
#include "maliwddm_abi.h"
#include "csfgpu.h"

#define CSF_TAG         'fcwM'
#define FW_MAX          (4u * 1024 * 1024)
#define MMIO_MIN        0x200000u       /* doorbells and the LATEST_FLUSH_ID page */
#define IN_DEPTH        CSF_WDDM_DEPTH  /* DMA buffers between SubmitCommand and the worker */
#define PREEMPT_RETRIES 20              /* worker rounds a suspend may be "not now" (G610Csg 2) */

/* cache.asm: DC CVAC / DC CIVAC by VA, then DSB SY. */
VOID MwDcClean(PVOID Va, SIZE_T Length);
VOID MwDcCleanInvalidate(PVOID Va, SIZE_T Length);

typedef struct {
    ULONG Fence, Count, Prio;
    const void *Owner;                  /* the WDDM device, NULL for paging */
    const void *Ctx;                    /* the WDDM context, NULL for paging */
    MW_CSF_COMMAND Cmds[MW_MAX_CSF_COMMANDS];
} MW_CSF_IN;

/* A registry value waiting for the trace writer. */
#define TRACE_DEPTH     128
#define TRACE_NAME      48
typedef struct {
    WCHAR Name[TRACE_NAME];
    ULONG Value;
} MW_TRACE_ENT;

struct _MW_CSF {
    MW_CSF_HOOKS Hooks;
    volatile UCHAR *Regs;
    SIZE_T RegsLength;

    /* What the ISR (or a poll of the raw status) saw, for the waits. */
    volatile LONG JobBits, GpuBits, MmuBits;
    volatile LONG MmuFaultStatus;
    volatile LONG64 MmuFaultAddr;
    volatile LONG Irqs;
    KEVENT JobEvent, GpuEvent;          /* synchronization: the core's waits */
    KEVENT WorkEvent;                   /* synchronization: the worker */
    KEVENT ProgressEvent;               /* notification: csf_os wait/wake */

    ERESOURCE Lock;                     /* the core's lock, PASSIVE or APC level */
    BOOLEAN LockReady;
    PUCHAR Fw;
    SIZE_T FwSize;
    PKTHREAD Worker;
    volatile LONG StopWorker;

    KSPIN_LOCK InLock;
    MW_CSF_IN In[IN_DEPTH];
    ULONG InHead, InCount;
    /* G610Csg 2 (MwCsfPreempt): In entries ever queued and taken (or
     * dropped by a reset), the request's serial and where it cuts; the
     * worker's last one served. Under InLock but PreemptServed. */
    ULONG64 InTotal, InTaken, PreemptAt;
    ULONG PreemptSerial, PreemptServed;
    ULONG PreemptRetries, PreemptAtIdle;
    volatile LONG Busy;                 /* DMA buffers submitted and not done */
    /* Busy time for the clock governor (r88dvfs.c), under InLock: from the
     * submission that made Busy 1 to the round that saw it 0 again
     * (panthor_devfreq.c's busy and idle accounting, at this driver's
     * grain: queued work counts as busy). Interrupt time, 100 ns. */
    BOOLEAN BusyOn;
    ULONG64 BusySince, BusyTotal;
    MW_CSF_IN WorkIn;                   /* the worker's copy of the one it takes */
    ULONG InRefused, BadCommands, Completions;
    volatile ULONG LastCompleted;
    ULONG64 PublishedAt;                /* interrupt time of the last live trace */
    ULONG PublishedJobs;
    ULONG64 OwnerPublishedAt;           /* interrupt time of the last Hooks.Publish */

    /* The trace writer (Tracer): every registry value the worker, the
     * core or the reset path wants written goes through it. */
    KSPIN_LOCK TraceLock;
    MW_TRACE_ENT Trace[TRACE_DEPTH];
    ULONG TraceCount, TraceDropped;
    KEVENT TraceEvent;                  /* synchronization */
    PKTHREAD Tracer;
    volatile LONG StopTracer, TraceRunning;
    volatile LONG WantPublish, WantOwnerPublish;
    ULONG WorkMaxMs;                    /* the longest Work() round */
    int LanesResult;                    /* csf_wddm_set_lanes at boot (G610Csg) */
    ULONG HighSubmits;                  /* DMA buffers from high-priority contexts */
    ULONG PublishRounds;                /* of the 5 s trace */

    struct csf_os Os;
    struct csf_dev Dev;
    struct csf_wddm W;
};

static MW_CSF *C(void *Ctx)
{
    return (MW_CSF *)Ctx;
}

/* ---------------------------------------------------------------- */
/* Log                                                               */
/* ---------------------------------------------------------------- */

/*
 * A registry value is written by the trace writer, never by the thread
 * that has it. Every value maliwddm writes is flushed to disk (ZwFlushKey
 * of the SYSTEM hive), which on the 4M's eMMC during logon takes long
 * enough to matter: until 2026-12-16 the worker wrote the core's values
 * under the core's lock, the counters and the present trace (some 80
 * values, every 5 s) itself. The board run of 6a04043 had the worker away
 * for 4.7 s and 11 s (DMA buffers still queued for it, fences of plain
 * presents never done, a preemption request unanswered, two TDRs), and a
 * laggy desktop: VidMm's maps wait for the same lock.
 *
 * Values queue here (the newest value of a name replaces the one waiting)
 * and the writer writes them; before it runs (MwCsfBoot) and after it
 * stops (MwCsfStop) they are written at once.
 */
static BOOLEAN SameName(PCWSTR A, PCWSTR B)
{
    for (ULONG i = 0; i < TRACE_NAME; i++) {
        if (A[i] != B[i])
            return FALSE;
        if (A[i] == 0)
            return TRUE;
    }
    return TRUE;
}

static void Defer(MW_CSF *c, PCWSTR Name, ULONG Value)
{
    KIRQL irql;
    ULONG i;

    KeAcquireSpinLock(&c->TraceLock, &irql);
    for (i = 0; i < c->TraceCount; i++)
        if (SameName(c->Trace[i].Name, Name))
            break;
    if (i == c->TraceCount) {
        if (c->TraceCount == TRACE_DEPTH) {
            c->TraceDropped++;
            KeReleaseSpinLock(&c->TraceLock, irql);
            return;
        }
        (void)RtlStringCchCopyW(c->Trace[i].Name, TRACE_NAME, Name);
        c->TraceCount++;
    }
    c->Trace[i].Value = Value;
    KeReleaseSpinLock(&c->TraceLock, irql);
    KeSetEvent(&c->TraceEvent, IO_NO_INCREMENT, FALSE);
}

/* Written by this thread now: before the writer runs, after it stopped,
 * and on the writer itself. */
static BOOLEAN WriteNow(MW_CSF *c)
{
    return !c->TraceRunning || KeGetCurrentThread() == c->Tracer;
}

static void Log(MW_CSF *c, PCWSTR Name, ULONG Value)
{
    if (c->Hooks.Log == NULL || KeGetCurrentIrql() > DISPATCH_LEVEL)
        return;
    if (WriteNow(c)) {
        if (KeGetCurrentIrql() == PASSIVE_LEVEL)
            c->Hooks.Log(c->Hooks.Owner, Name, Value);
        return;
    }
    Defer(c, Name, Value);
}

static void PlatLog(void *Ctx, const char *Name, u64 Val)
{
    MW_CSF *c = C(Ctx);
    WCHAR wname[TRACE_NAME];
    ULONG i;

    if (MwKdPrintOn)
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "maliwddm csf: %s = 0x%llx\n", Name,
                   (unsigned long long)Val);
    for (i = 0; Name[i] && i + 1 < ARRAYSIZE(wname); i++)
        wname[i] = (WCHAR)(UCHAR)Name[i];
    wname[i] = 0;
    Log(c, wname, (ULONG)(Val > 0xffffffffull ? 0xffffffffu : Val));
}

static void PlatMsg(void *Ctx, const char *Text)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (MwKdPrintOn)
        DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "maliwddm csf: %s\n", Text);
}

/* ---------------------------------------------------------------- */
/* g610_plat                                                         */
/* ---------------------------------------------------------------- */

static u32 Rd(MW_CSF *c, u32 Off)
{
    if (c->Regs == NULL || Off + 4 > c->RegsLength)
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(c->Regs + Off));
}

static void Wr(MW_CSF *c, u32 Off, u32 Val)
{
    if (c->Regs == NULL || Off + 4 > c->RegsLength)
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(c->Regs + Off), Val);
}

static u32 PlatRd(void *Ctx, u32 Off)
{
    return Rd(C(Ctx), Off);
}

static void PlatWr(void *Ctx, u32 Off, u32 Val)
{
    Wr(C(Ctx), Off, Val);
}

static void PlatUdelay(void *Ctx, u32 Us)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeStallExecutionProcessor(Us);
}

static u64 PlatNowUs(void *Ctx)
{
    LARGE_INTEGER f, t = KeQueryPerformanceCounter(&f);

    UNREFERENCED_PARAMETER(Ctx);
    if (f.QuadPart <= 0)
        return 0;
    return (u64)(t.QuadPart / f.QuadPart) * 1000000ull +
           (u64)(t.QuadPart % f.QuadPart) * 1000000ull / (u64)f.QuadPart;
}

/* Page tables and the firmware's sections: contiguous, uncached. */
static void *PlatAlloc(void *Ctx, usize Size, u64 PaLimit, u64 *Pa)
{
    PHYSICAL_ADDRESS low, high, skip;
    SIZE_T sz = ROUND_TO_PAGES(Size);
    PVOID va;

    UNREFERENCED_PARAMETER(Ctx);
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)PaLimit;
    skip.QuadPart = 0;
    va = MmAllocateContiguousMemorySpecifyCache(sz, low, high, skip, MmNonCached);
    if (!va)
        return NULL;
    RtlZeroMemory(va, sz);
    *Pa = (u64)MmGetPhysicalAddress(va).QuadPart;
    return va;
}

static void PlatFree(void *Ctx, void *Va, usize Size)
{
    UNREFERENCED_PARAMETER(Ctx);
    MmFreeContiguousMemorySpecifyCache(Va, ROUND_TO_PAGES(Size), MmNonCached);
}

static void PlatBarrier(void *Ctx)
{
    UNREFERENCED_PARAMETER(Ctx);
    KeMemoryBarrier();
#if defined(_M_ARM64)
    __dsb(_ARM64_BARRIER_SY);
#endif
}

/* The raw status of a line, taken and cleared here: the ISR is not
 * connected yet while StartDevice brings the MCU up, and interrupts are
 * not trusted on these boards (docs/M3.md). */
static u32 PollRaw(MW_CSF *c, u32 RawOff, u32 ClearOff, u32 Mask)
{
    u32 raw = Rd(c, RawOff) & Mask;

    if (raw)
        Wr(c, ClearOff, raw);
    return raw;
}

static u32 WaitBits(MW_CSF *c, volatile LONG *Bits, PKEVENT Ev, u32 RawOff, u32 ClearOff, u32 Mask, u32 Ms)
{
    u64 end = PlatNowUs(c) + (u64)Ms * 1000;
    u32 got = (u32)InterlockedExchange(Bits, 0) | PollRaw(c, RawOff, ClearOff, 0xffffffffu);

    while (Mask && !(got & Mask)) {
        LARGE_INTEGER to;
        u64 now = PlatNowUs(c);

        if (now >= end)
            break;
        to.QuadPart = -(LONGLONG)CSF_MIN(end - now, 1000ull) * 10;
        (void)KeWaitForSingleObject(Ev, Executive, KernelMode, FALSE, &to);
        got |= (u32)InterlockedExchange(Bits, 0) | PollRaw(c, RawOff, ClearOff, 0xffffffffu);
    }
    return got;
}

static u32 PlatWaitJob(void *Ctx, u32 Mask, u32 Ms)
{
    MW_CSF *c = C(Ctx);

    return WaitBits(c, &c->JobBits, &c->JobEvent, JOB_INT_RAWSTAT, JOB_INT_CLEAR, Mask, Ms);
}

static u32 PlatWaitGpu(void *Ctx, u32 Mask, u32 Ms)
{
    MW_CSF *c = C(Ctx);

    return WaitBits(c, &c->GpuBits, &c->GpuEvent, GPU_INT_RAWSTAT, GPU_INT_CLEAR, Mask, Ms);
}

static u32 TimerHz(void)
{
#if defined(_M_ARM64)
    return (u32)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 0));    /* CNTFRQ_EL0 */
#else
    return 0;
#endif
}

/* ---------------------------------------------------------------- */
/* csf_os: memory (malicsf device.c's)                               */
/* ---------------------------------------------------------------- */

typedef struct _CSF_MEM_OS {
    PMDL Mdl;
    MEMORY_CACHING_TYPE Cache;
} CSF_MEM_OS;

static int OsMemAlloc(void *Ctx, u64 Size, u32 Flags, struct csf_mem *M)
{
    PHYSICAL_ADDRESS low, high, skip;
    CSF_MEM_OS *o;
    PPFN_NUMBER pfn;
    SIZE_T i, n = (SIZE_T)(Size >> PAGE_SHIFT);

    UNREFERENCED_PARAMETER(Ctx);
    RtlZeroMemory(M, sizeof(*M));
    o = (CSF_MEM_OS *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*o), CSF_TAG);
    M->pa = (u64 *)ExAllocatePool2(POOL_FLAG_NON_PAGED, n * sizeof(u64), CSF_TAG);
    if (!o || !M->pa)
        goto fail;
    o->Cache = (Flags & CSF_MEM_CACHED) ? MmCached : MmWriteCombined;
    low.QuadPart = 0;
    high.QuadPart = 0xFFFFFFFFFFLL;
    skip.QuadPart = 0;
    o->Mdl = MmAllocatePagesForMdlEx(low, high, skip, (SIZE_T)Size, o->Cache,
                                     MM_ALLOCATE_FULLY_REQUIRED | MM_DONT_ZERO_ALLOCATION);
    if (!o->Mdl)
        goto fail;
    if (MmGetMdlByteCount(o->Mdl) != Size) {
        MmFreePagesFromMdl(o->Mdl);
        ExFreePool(o->Mdl);
        goto fail;
    }
    M->kva = MmMapLockedPagesSpecifyCache(o->Mdl, KernelMode, o->Cache, NULL, FALSE,
                                          (ULONG)NormalPagePriority | MdlMappingNoExecute);
    if (!M->kva) {
        MmFreePagesFromMdl(o->Mdl);
        ExFreePool(o->Mdl);
        goto fail;
    }
    RtlZeroMemory(M->kva, (SIZE_T)Size);
    if (Flags & CSF_MEM_CACHED)
        MwDcCleanInvalidate(M->kva, (SIZE_T)Size);
    pfn = MmGetMdlPfnArray(o->Mdl);
    for (i = 0; i < n; i++)
        M->pa[i] = (u64)pfn[i] << PAGE_SHIFT;
    M->size = Size;
    M->flags = Flags;
    M->os = o;
    return 0;

fail:
    if (M->pa)
        ExFreePoolWithTag(M->pa, CSF_TAG);
    if (o)
        ExFreePoolWithTag(o, CSF_TAG);
    RtlZeroMemory(M, sizeof(*M));
    return -MK_ENOMEM;
}

static void OsMemFree(void *Ctx, struct csf_mem *M)
{
    CSF_MEM_OS *o = (CSF_MEM_OS *)M->os;

    UNREFERENCED_PARAMETER(Ctx);
    if (o) {
        if (M->kva)
            MmUnmapLockedPages(M->kva, o->Mdl);
        MmFreePagesFromMdl(o->Mdl);
        ExFreePool(o->Mdl);
        ExFreePoolWithTag(o, CSF_TAG);
    }
    if (M->pa)
        ExFreePoolWithTag(M->pa, CSF_TAG);
    RtlZeroMemory(M, sizeof(*M));
}

/* No process maps the core's objects under WDDM: buffers are allocations,
 * mapped by VidMm's Lock. These are never called (csf_map is not used). */
static int OsMemMapUser(void *Ctx, struct csf_mem *M, u64 Size, u64 *Uva, void **Cookie)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(M);
    UNREFERENCED_PARAMETER(Size);
    *Uva = 0;
    *Cookie = NULL;
    return -MK_ENOSYS;
}

static void OsMemUnmapUser(void *Ctx, struct csf_mem *M, void *Cookie)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(M);
    UNREFERENCED_PARAMETER(Cookie);
}

static void OsMemSync(void *Ctx, struct csf_mem *M, u64 Off, u64 Size, int Invalidate)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Invalidate)
        MwDcCleanInvalidate((PUCHAR)M->kva + Off, (SIZE_T)Size);
    else
        MwDcClean((PUCHAR)M->kva + Off, (SIZE_T)Size);
}

static int OsMmioMapUser(void *Ctx, u64 *Uva, void **Cookie)
{
    UNREFERENCED_PARAMETER(Ctx);
    *Uva = 0;
    *Cookie = NULL;
    return -MK_ENOSYS;
}

static void OsMmioUnmapUser(void *Ctx, void *Cookie)
{
    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Cookie);
}

static void *OsZalloc(void *Ctx, usize Size)
{
    UNREFERENCED_PARAMETER(Ctx);
    return ExAllocatePool2(POOL_FLAG_NON_PAGED, Size ? Size : 1, CSF_TAG);     /* zeroed */
}

static void OsKfree(void *Ctx, void *P)
{
    UNREFERENCED_PARAMETER(Ctx);
    ExFreePoolWithTag(P, CSF_TAG);
}

static void OsLock(void *Ctx)
{
    KeEnterCriticalRegion();
    (void)ExAcquireResourceExclusiveLite(&C(Ctx)->Lock, TRUE);
}

static void OsUnlock(void *Ctx)
{
    ExReleaseResourceLite(&C(Ctx)->Lock);
    KeLeaveCriticalRegion();
}

static void OsWait(void *Ctx, u32 Us)
{
    MW_CSF *c = C(Ctx);
    LARGE_INTEGER to;

    to.QuadPart = -(LONGLONG)Us * 10;
    (void)KeWaitForSingleObject(&c->ProgressEvent, Executive, KernelMode, FALSE, &to);
    KeClearEvent(&c->ProgressEvent);
}

static void OsWake(void *Ctx)
{
    KeSetEvent(&C(Ctx)->ProgressEvent, IO_NO_INCREMENT, FALSE);
}

/* The fault registers of the lowest faulting AS, as the ISR or this poll
 * read them before clearing. */
static void TakeMmuFault(MW_CSF *c, u32 St)
{
    u32 as;

    for (as = 0; as < 8; as++)
        if (St & MMU_IRQ_AS(as)) {
            c->MmuFaultStatus = (LONG)Rd(c, AS_BASE(as) + AS_FAULTSTATUS);
            c->MmuFaultAddr = (LONG64)(Rd(c, AS_BASE(as) + AS_FAULTADDRESS) |
                                       ((u64)Rd(c, AS_BASE(as) + AS_FAULTADDRESS + 4) << 32));
            break;
        }
}

static u32 OsTakeMmuIrq(void *Ctx, u32 *Status, u64 *Addr)
{
    MW_CSF *c = C(Ctx);
    u32 raw = Rd(c, MMU_INT_RAWSTAT) & 0xffffu;     /* faults only; 16 to 31 are REQ_COMPLETE */
    u32 bits;

    if (raw) {
        TakeMmuFault(c, raw);
        Wr(c, MMU_INT_CLEAR, raw);
        InterlockedOr(&c->MmuBits, (LONG)raw);
    }
    bits = (u32)InterlockedExchange(&c->MmuBits, 0);
    *Status = (u32)c->MmuFaultStatus;
    *Addr = (u64)c->MmuFaultAddr;
    return bits;
}

static void OsInit(MW_CSF *c)
{
    struct csf_os *o = &c->Os;

    RtlZeroMemory(o, sizeof(*o));
    o->p.ctx = c;
    o->p.rd = PlatRd;
    o->p.wr = PlatWr;
    o->p.udelay = PlatUdelay;
    o->p.alloc = PlatAlloc;
    o->p.free = PlatFree;
    o->p.barrier = PlatBarrier;
    o->p.wait_job_irq = PlatWaitJob;
    o->p.wait_gpu_irq = PlatWaitGpu;
    o->p.now_us = PlatNowUs;
    o->p.timer_hz = TimerHz();
    o->p.log = PlatLog;
    o->p.msg = PlatMsg;
    o->mem_alloc = OsMemAlloc;
    o->mem_free = OsMemFree;
    o->mem_map_user = OsMemMapUser;
    o->mem_unmap_user = OsMemUnmapUser;
    o->mem_sync = OsMemSync;
    o->mmio_map_user = OsMmioMapUser;
    o->mmio_unmap_user = OsMmioUnmapUser;
    o->zalloc = OsZalloc;
    o->kfree = OsKfree;
    o->lock = OsLock;
    o->unlock = OsUnlock;
    o->wait = OsWait;
    o->wake = OsWake;
    o->take_mmu_irq = OsTakeMmuIrq;
}

/* ---------------------------------------------------------------- */
/* Interrupts                                                        */
/* ---------------------------------------------------------------- */

BOOLEAN MwCsfIsr(MW_CSF *c)
{
    u32 job, mmu, gpu;

    if (c == NULL || c->Regs == NULL)
        return FALSE;
    job = Rd(c, JOB_INT_STAT);
    mmu = Rd(c, MMU_INT_STAT);
    gpu = Rd(c, GPU_INT_STAT);
    if (!job && !mmu && !gpu)
        return FALSE;
    if (job) {
        Wr(c, JOB_INT_CLEAR, job);
        InterlockedOr(&c->JobBits, (LONG)job);
    }
    if (mmu) {
        TakeMmuFault(c, mmu & 0xffffu);
        Wr(c, MMU_INT_CLEAR, mmu);
        InterlockedOr(&c->MmuBits, (LONG)mmu);
    }
    if (gpu) {
        Wr(c, GPU_INT_CLEAR, gpu);
        InterlockedOr(&c->GpuBits, (LONG)gpu);
    }
    InterlockedIncrement(&c->Irqs);
    return TRUE;
}

void MwCsfDpc(MW_CSF *c)
{
    if (c == NULL)
        return;
    KeSetEvent(&c->JobEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&c->GpuEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&c->WorkEvent, IO_NO_INCREMENT, FALSE);
}

/* ---------------------------------------------------------------- */
/* The worker                                                        */
/* ---------------------------------------------------------------- */

/* Under InLock: the busy interval, if one is open, ends now. */
static void BusyClose(MW_CSF *c)
{
    if (c->BusyOn) {
        c->BusyTotal += KeQueryInterruptTime() - c->BusySince;
        c->BusyOn = FALSE;
    }
}

ULONG64 MwCsfBusyTime(MW_CSF *c)
{
    KIRQL irql;
    ULONG64 t;

    if (c == NULL)
        return 0;
    KeAcquireSpinLock(&c->InLock, &irql);
    t = c->BusyTotal;
    if (c->BusyOn)
        t += KeQueryInterruptTime() - c->BusySince;
    KeReleaseSpinLock(&c->InLock, irql);
    return t;
}

/* The oldest DMA buffer SubmitCommand queued, copied out; none past the
 * Limit'th ever queued (a preemption's cut). */
static BOOLEAN TakeIn(MW_CSF *c, MW_CSF_IN *Out, ULONG64 Limit)
{
    KIRQL irql;
    BOOLEAN got = FALSE;

    KeAcquireSpinLock(&c->InLock, &irql);
    if (c->InCount != 0 && c->InTaken < Limit) {
        *Out = c->In[c->InHead];
        c->InHead = (c->InHead + 1) % IN_DEPTH;
        c->InCount--;
        c->InTaken++;
        got = TRUE;
    }
    KeReleaseSpinLock(&c->InLock, irql);
    return got;
}

static void Work(MW_CSF *c)
{
    MW_CSF_IN *in = &c->WorkIn;
    struct csf_wddm_cmd cmds[CSF_WDDM_MAX_CMDS];
    u32 fence = 0, before, popped;
    int done;
    BOOLEAN idle, recovered = FALSE, preempt;
    ULONG serial;
    ULONG64 limit = ~0ull;
    KIRQL irql;

    /* A preemption request: everything queued before it goes on the
     * groups' queues, then it is handed back; what came after waits for the
     * next round. */
    KeAcquireSpinLock(&c->InLock, &irql);
    serial = c->PreemptSerial;
    preempt = serial != c->PreemptServed;
    if (preempt)
        limit = c->PreemptAt;
    KeReleaseSpinLock(&c->InLock, irql);

    OsLock(c);
    while (TakeIn(c, in, limit)) {
        u32 n = in->Count <= CSF_WDDM_MAX_CMDS ? in->Count : 0;
        int r;

        for (u32 i = 0; i < n; i++) {
            cmds[i].stream_addr = in->Cmds[i].StreamAddr;
            cmds[i].stream_size = in->Cmds[i].StreamSize;
            cmds[i].queue = in->Cmds[i].Queue;
            cmds[i].gen = in->Cmds[i].Gen;
        }
        if ((c->Hooks.FlushMode & 2) && n)
            (void)csf_gpu_flush(&c->Dev);
        r = csf_wddm_submit_full(&c->W, in->Fence, in->Prio, in->Owner, in->Ctx, cmds, n);
        if (r == -MK_EINVAL) {
            /* Render checked them; still, the fence must come in order. */
            c->BadCommands++;
            r = csf_wddm_submit_full(&c->W, in->Fence, in->Prio, in->Owner, in->Ctx, NULL, 0);
        }
        if (r) {
            /* Cannot happen: Busy keeps the total under the depth. */
            c->InRefused++;
        }
    }
    before = csf_wddm_busy(&c->W);
    done = csf_wddm_poll(&c->W, &fence);
    /* The group ended by itself (CS fatal, MMU fault): until 2026-12-16 its
     * fences waited for dxgkrnl's TDR, 2 s with the 3D node stalled and a
     * preemption request that could not be answered (it waits for the
     * queue to drain), then a TDR; on the board, a TDR every 3 s. The group
     * is replaced now and the queued fences complete. */
    if (c->Hooks.Recover && (c->W.state & CSF_WDDM_HUNG)) {
        u32 f = 0;

        if (csf_wddm_recover(&c->W, &f)) {
            fence = f;
            done = 1;
        }
        recovered = TRUE;
    }
    if (preempt) {
        int r = csf_wddm_preempt(&c->W);   /* counts what it handed back */

        if (r == -MK_EBUSY && ++c->PreemptRetries < PREEMPT_RETRIES) {
            preempt = FALSE;            /* again next round, 1 ms on */
        } else {
            c->PreemptRetries = 0;
            c->PreemptServed = serial;
            /* Nothing handed back, the buffers still queued: the request
             * is answered once they are done (CsfIdle), as with G610Csg 0. */
            if (r < 0) {
                c->PreemptAtIdle++;
                preempt = FALSE;
            }
        }
    }
    popped = before - csf_wddm_busy(&c->W);
    /* Under the lock: a reset (which zeroes Busy) is either before or after. */
    if (popped)
        InterlockedAdd(&c->Busy, -(LONG)popped);
    if (c->BusyOn && c->Busy == 0) {
        KeAcquireSpinLock(&c->InLock, &irql);   /* Work's own irql */
        if (c->Busy == 0)
            BusyClose(c);
        KeReleaseSpinLock(&c->InLock, irql);
    }
    /* The clock governor's round (r88dvfs.c): under the core's lock, so
     * never across a reset, a recovery or the MCU's boot, nor while a CSG
     * SUSPEND or RESUME waits for its ack (csf_wddm_preempt above and the
     * resumes in csf_wddm_submit_full and _poll are made under this lock
     * and done before it is let go). Busy, and so the busy time, counts
     * the DMA buffers of every lane; buffers a preemption handed back
     * count again once they are submitted again. */
    if (c->Hooks.Tick != NULL)
        c->Hooks.Tick(c->Hooks.Owner, MwCsfBusyTime(c));
    /* Said under the lock too: a reset takes it before it reads the last
     * completed fence for dxgkrnl. A fence popped here and said only after
     * that reset would be one dxgkrnl has already submitted again under
     * another number. The hook only goes to interrupt level and back. */
    if (done) {
        c->Completions++;
        c->LastCompleted = fence;
        c->Hooks.Completed(c->Hooks.Owner, fence);
    }
    OsUnlock(c);
    /* After the completions: DMA_PREEMPTED names the last one. */
    if (preempt && c->Hooks.Preempted != NULL)
        c->Hooks.Preempted(c->Hooks.Owner, serial);
    if (recovered)
        MwCsfPublish(c);        /* by the trace writer */
    idle = c->Busy == 0;
    if (idle && c->Hooks.Idle != NULL)
        c->Hooks.Idle(c->Hooks.Owner);
    /* A few values every 5 s while jobs run, for a look from outside
     * (every registry write is flushed: not more often). */
    if (c->W.jobs != c->PublishedJobs && KeQueryInterruptTime() - c->PublishedAt > 5ull * 10000000) {
        c->PublishedAt = KeQueryInterruptTime();
        c->PublishedJobs = c->W.jobs;
        /* All the counters, by the trace writer (MwCsfPublish). Until
         * 2026-12-16 only these six went out between resets, so a run with
         * no TDR had no CsfCsFatals, CsfSubmits, ... at all (the trace of
         * the previous start is deleted at StartDevice). The first time
         * and every 30 s: each value is a flush of the SYSTEM hive. */
        if (c->PublishRounds++ % 6 == 0)
            MwCsfPublish(c);
        else
            Log(c, L"CsfJobs", c->W.jobs);
    }
    /* The owner's trace (the present trace), every 5 s whether jobs ran or
     * not: a black screen with no GPU work is a case too. */
    if (c->Hooks.Publish != NULL && KeQueryInterruptTime() - c->OwnerPublishedAt > 5ull * 10000000) {
        c->OwnerPublishedAt = KeQueryInterruptTime();
        if (WriteNow(c)) {
            c->Hooks.Publish(c->Hooks.Owner);
        } else {
            InterlockedExchange(&c->WantOwnerPublish, 1);
            KeSetEvent(&c->TraceEvent, IO_NO_INCREMENT, FALSE);
        }
    }
}

void MwCsfProbe(MW_CSF *c, ULONG64 Va, ULONG Value, MW_CSF_PROBE_OUT *Out)
{
    struct csf_wddm_probe p;
    LARGE_INTEGER ms;

    RtlZeroMemory(Out, sizeof(*Out));
    OsLock(c);
    Out->Result = csf_wddm_probe(&c->W, Va, Value, &p);
    OsUnlock(c);
    Out->Pte = p.pte;
    Out->RecPa = p.rec_pa;
    Log(c, L"CsfProbeResult", (ULONG)Out->Result);
    if (Out->Result != 0)
        return;
    KeSetEvent(&c->WorkEvent, IO_NO_INCREMENT, FALSE);
    ms.QuadPart = -10LL * 1000;
    for (ULONG i = 0; i < 500; i++) {
        BOOLEAN done;

        OsLock(c);
        csf_service(&c->Dev);     /* the queue only: the worker pops the fences */
        done = (BOOLEAN)(csf_wddm_probe_done(&c->W, &p) != 0);
        if (done)
            (void)csf_gpu_flush(&c->Dev);
        OsUnlock(c);
        if (done)
            break;
        (void)KeDelayExecutionThread(KernelMode, FALSE, &ms);
    }
    Out->Control = p.control;
    Out->Done = (ULONG)p.done;
}

NTSTATUS MwCsfFlushCaches(MW_CSF *c)
{
    int r;

    if (c == NULL || !c->LockReady)
        return STATUS_DEVICE_NOT_READY;
    OsLock(c);
    r = csf_gpu_flush(&c->Dev);
    OsUnlock(c);
    return r == 0 ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

static VOID Worker(PVOID Ctx)
{
    MW_CSF *c = C(Ctx);

    while (!c->StopWorker) {
        LARGE_INTEGER to;

        /* 1 ms while work is in flight (a lost interrupt costs that much),
         * 20 ms when idle: the core's timeouts and the MMU's faults. */
        to.QuadPart = -10LL * 1000 * (c->Busy != 0 ? 1 : 20);
        (void)KeWaitForSingleObject(&c->WorkEvent, Executive, KernelMode, FALSE, &to);
        if (c->StopWorker)
            break;
        {
            ULONG64 t0 = KeQueryInterruptTime();
            ULONG ms;

            Work(c);
            /* A round should take well under a millisecond: what it was
             * kept from by (a lock, a registry flush) shows here. */
            ms = (ULONG)((KeQueryInterruptTime() - t0) / 10000);
            if (ms > c->WorkMaxMs) {
                c->WorkMaxMs = ms;
                if (ms >= 100)
                    Log(c, L"CsfWorkMaxMs", ms);
            }
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static void PublishNow(MW_CSF *c);

static VOID Tracer(PVOID Ctx)
{
    MW_CSF *c = C(Ctx);

    for (;;) {
        LARGE_INTEGER to;
        BOOLEAN stop = c->StopTracer != 0;

        for (;;) {
            MW_TRACE_ENT e = {0};
            KIRQL irql;
            BOOLEAN got = FALSE;

            KeAcquireSpinLock(&c->TraceLock, &irql);
            if (c->TraceCount != 0) {
                e = c->Trace[0];
                c->TraceCount--;
                if (c->TraceCount != 0)
                    RtlMoveMemory(&c->Trace[0], &c->Trace[1], c->TraceCount * sizeof(c->Trace[0]));
                got = TRUE;
            }
            KeReleaseSpinLock(&c->TraceLock, irql);
            if (!got)
                break;
            if (c->Hooks.Log != NULL)
                c->Hooks.Log(c->Hooks.Owner, e.Name, e.Value);
        }
        if (InterlockedExchange(&c->WantPublish, 0))
            PublishNow(c);
        if (InterlockedExchange(&c->WantOwnerPublish, 0) && c->Hooks.Publish != NULL)
            c->Hooks.Publish(c->Hooks.Owner);
        if (stop)
            break;
        to.QuadPart = -10LL * 1000 * 1000;      /* 1 s */
        (void)KeWaitForSingleObject(&c->TraceEvent, Executive, KernelMode, FALSE, &to);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* The trace writer, at a priority below the worker's. */
static NTSTATUS TracerStart(MW_CSF *c)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    NTSTATUS st;

    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, Tracer, c);
    if (!NT_SUCCESS(st))
        return st;
    st = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&c->Tracer, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(st)) {
        /* Running, with nothing to wait for it with: told to stop (it holds
         * nothing between rounds) and given time to. */
        LARGE_INTEGER d;

        c->Tracer = NULL;
        InterlockedExchange(&c->StopTracer, 1);
        KeSetEvent(&c->TraceEvent, IO_NO_INCREMENT, FALSE);
        d.QuadPart = -10LL * 1000 * 200;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        return st;
    }
    (void)KeSetPriorityThread(c->Tracer, LOW_REALTIME_PRIORITY - 10);
    InterlockedExchange(&c->TraceRunning, 1);
    return STATUS_SUCCESS;
}

/* Everything still queued is written, then the writer ends; values after
 * this are written at once. */
static void TracerStop(MW_CSF *c)
{
    if (c->Tracer == NULL)
        return;
    InterlockedExchange(&c->StopTracer, 1);
    KeSetEvent(&c->TraceEvent, IO_NO_INCREMENT, FALSE);
    (void)KeWaitForSingleObject(c->Tracer, Executive, KernelMode, FALSE, NULL);
    InterlockedExchange(&c->TraceRunning, 0);
    ObDereferenceObject(c->Tracer);
    c->Tracer = NULL;
    if (c->TraceDropped != 0)
        Log(c, L"CsfTraceDropped", c->TraceDropped);
}

/* ---------------------------------------------------------------- */
/* Firmware                                                          */
/* ---------------------------------------------------------------- */

static NTSTATUS ReadFile(PCWSTR Path, PUCHAR *Out, SIZE_T *OutSize)
{
    UNICODE_STRING p;
    OBJECT_ATTRIBUTES oa;
    IO_STATUS_BLOCK iosb;
    FILE_STANDARD_INFORMATION info;
    LARGE_INTEGER off;
    HANDLE h;
    PUCHAR buf;
    NTSTATUS st;
    ULONG size;

    RtlInitUnicodeString(&p, Path);
    InitializeObjectAttributes(&oa, &p, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    st = ZwCreateFile(&h, GENERIC_READ | SYNCHRONIZE, &oa, &iosb, NULL, FILE_ATTRIBUTE_NORMAL,
                      FILE_SHARE_READ, FILE_OPEN, FILE_SYNCHRONOUS_IO_NONALERT | FILE_NON_DIRECTORY_FILE,
                      NULL, 0);
    if (!NT_SUCCESS(st))
        return st;
    st = ZwQueryInformationFile(h, &iosb, &info, sizeof(info), FileStandardInformation);
    if (!NT_SUCCESS(st))
        goto out;
    if (info.EndOfFile.QuadPart <= 0 || info.EndOfFile.QuadPart > FW_MAX) {
        st = STATUS_FILE_TOO_LARGE;
        goto out;
    }
    size = (ULONG)info.EndOfFile.QuadPart;
    buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, size, CSF_TAG);
    if (!buf) {
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    off.QuadPart = 0;
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, size, &off, NULL);
    if (NT_SUCCESS(st) && iosb.Information != size)
        st = STATUS_END_OF_FILE;
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(buf, CSF_TAG);
        goto out;
    }
    *Out = buf;
    *OutSize = size;
out:
    ZwClose(h);
    return st;
}

/* ---------------------------------------------------------------- */
/* Entry points                                                      */
/* ---------------------------------------------------------------- */

static void Free(MW_CSF *c)
{
    if (c->Fw != NULL)
        ExFreePoolWithTag(c->Fw, CSF_TAG);
    if (c->LockReady)
        (void)ExDeleteResourceLite(&c->Lock);
    ExFreePoolWithTag(c, CSF_TAG);
}

NTSTATUS MwCsfCreate(volatile ULONG *Regs, SIZE_T RegsLength, const MW_CSF_HOOKS *Hooks, MW_CSF **Out)
{
    MW_CSF *c;
    NTSTATUS st;

    *Out = NULL;
    if (Regs == NULL || RegsLength < MMIO_MIN || Hooks == NULL || Hooks->Completed == NULL)
        return STATUS_INVALID_PARAMETER;
    c = (MW_CSF *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*c), CSF_TAG);
    if (c == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    c->Hooks = *Hooks;
    c->Regs = (volatile UCHAR *)Regs;
    c->RegsLength = RegsLength;
    KeInitializeEvent(&c->JobEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->GpuEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->WorkEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->ProgressEvent, NotificationEvent, FALSE);
    KeInitializeSpinLock(&c->InLock);
    KeInitializeSpinLock(&c->TraceLock);
    KeInitializeEvent(&c->TraceEvent, SynchronizationEvent, FALSE);
    st = ExInitializeResourceLite(&c->Lock);
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(c, CSF_TAG);
        return st;
    }
    c->LockReady = TRUE;
    OsInit(c);
    *Out = c;
    return STATUS_SUCCESS;
}

NTSTATUS MwCsfBoot(MW_CSF *c)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    NTSTATUS st;
    int r;

    st = ReadFile(L"\\SystemRoot\\System32\\drivers\\mali_csffw.bin", &c->Fw, &c->FwSize);
    Log(c, L"CsfFirmwareOpen", (ULONG)st);
    if (!NT_SUCCESS(st)) {
        PlatMsg(c, "mali_csffw.bin (arch10.8) not found: copy it to C:\\Windows\\System32\\drivers");
        return st;
    }
    Log(c, L"CsfFirmwareSize", (ULONG)c->FwSize);

    OsLock(c);
    r = csf_wddm_init(&c->W, &c->Dev, &c->Os, c->Fw, c->FwSize);
    c->W.flush_mode = (c->Hooks.FlushMode & 1) ? CSF_WDDM_FLUSH_NO_SKIP : 0;
    c->W.isolate = c->Hooks.Isolate ? 1 : 0;
    /* G610Csg: the high-priority lane's group. Without it (no slot, no
     * memory) everything stays on the one group. */
    if (!r && c->Hooks.Csg >= 1)
        c->LanesResult = csf_wddm_set_lanes(&c->W, 2);
    c->W.preempt = c->Hooks.Csg >= 2;
    OsUnlock(c);
    Log(c, L"CsfFlushMode", c->Hooks.FlushMode);
    Log(c, L"CsfIsolate", c->W.isolate);
    Log(c, L"G610Csg", c->Hooks.Csg);
    if (c->Hooks.Csg >= 1)
        Log(c, L"CsfLanesResult", (ULONG)c->LanesResult);
    Log(c, L"CsfInitResult", (ULONG)r);
    if (r) {
        MwCsfQuiesce(c);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }

    /* No registry writes on the worker from here on (Defer). Without the
     * writer they are written where they come from, as before. */
    Log(c, L"CsfTracerStart", (ULONG)TracerStart(c));

    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, Worker, c);
    if (!NT_SUCCESS(st)) {
        MwCsfQuiesce(c);
        return st;
    }
    st = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&c->Worker, NULL);
    ZwClose(h);
    if (!NT_SUCCESS(st)) {
        /* It runs, and there is no handle to wait for it with: it is told to
         * stop and given time to (it holds nothing between rounds). */
        LARGE_INTEGER d;

        c->Worker = NULL;
        InterlockedExchange(&c->StopWorker, 1);
        KeSetEvent(&c->WorkEvent, IO_NO_INCREMENT, FALSE);
        d.QuadPart = -10LL * 1000 * 200;
        KeDelayExecutionThread(KernelMode, FALSE, &d);
        MwCsfQuiesce(c);
        return st;
    }
    Log(c, L"CsfUp", 1);
    return STATUS_SUCCESS;
}

/* No more interrupts from the GPU: before the ISR stops claiming them. */
void MwCsfQuiesce(MW_CSF *c)
{
    if (c == NULL)
        return;
    Wr(c, GPU_INT_MASK, 0);
    Wr(c, JOB_INT_MASK, 0);
    Wr(c, MMU_INT_MASK, 0);
    Wr(c, GPU_INT_CLEAR, 0xffffffffu);
    Wr(c, JOB_INT_CLEAR, 0xffffffffu);
    Wr(c, MMU_INT_CLEAR, 0xffffffffu);
}

void MwCsfStop(MW_CSF *c)
{
    if (c == NULL)
        return;
    if (c->Worker != NULL) {
        InterlockedExchange(&c->StopWorker, 1);
        KeSetEvent(&c->WorkEvent, IO_NO_INCREMENT, FALSE);
        (void)KeWaitForSingleObject(c->Worker, Executive, KernelMode, FALSE, NULL);
        ObDereferenceObject(c->Worker);
        c->Worker = NULL;
    }
    TracerStop(c);
    if (c->W.d != NULL) {
        MwCsfPublish(c);
        OsLock(c);
        csf_wddm_fini(&c->W);
        OsUnlock(c);
    }
    MwCsfQuiesce(c);
    Log(c, L"CsfUp", 0);
    Free(c);
}

ULONG MwCsfGpuId(const MW_CSF *c)
{
    return c != NULL ? c->Dev.info.gpu_id : 0;
}

ULONG64 MwCsfShaderPresent(const MW_CSF *c)
{
    return c != NULL ? c->Dev.info.shader_present : 0;
}

NTSTATUS MwCsfSubmit(MW_CSF *c, ULONG Fence, const void *Owner, ULONG Prio, const void *Ctx, const void *Cmds,
                     ULONG Count)
{
    KIRQL irql;
    MW_CSF_IN *e;

    if (Count > MW_MAX_CSF_COMMANDS)
        return STATUS_INVALID_PARAMETER;
    if (InterlockedIncrement(&c->Busy) > IN_DEPTH) {
        InterlockedDecrement(&c->Busy);
        return STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
    }
    KeAcquireSpinLock(&c->InLock, &irql);
    if (!c->BusyOn) {
        c->BusyOn = TRUE;
        c->BusySince = KeQueryInterruptTime();
    }
    e = &c->In[(c->InHead + c->InCount) % IN_DEPTH];
    e->Fence = Fence;
    e->Count = Count;
    e->Owner = Owner;
    e->Prio = Prio != 0 ? 1u : 0u;
    e->Ctx = Ctx;
    if (Prio != 0)
        c->HighSubmits++;
    c->InTotal++;
    if (Count != 0)
        RtlCopyMemory(e->Cmds, Cmds, Count * sizeof(MW_CSF_COMMAND));
    c->InCount++;
    KeReleaseSpinLock(&c->InLock, irql);
    KeSetEvent(&c->WorkEvent, IO_NO_INCREMENT, FALSE);
    return STATUS_SUCCESS;
}

ULONG MwCsfPreempt(MW_CSF *c)
{
    KIRQL irql;
    ULONG serial;

    KeAcquireSpinLock(&c->InLock, &irql);
    c->PreemptAt = c->InTotal;
    serial = ++c->PreemptSerial;
    KeReleaseSpinLock(&c->InLock, irql);
    KeSetEvent(&c->WorkEvent, IO_NO_INCREMENT, FALSE);
    return serial;
}

void MwCsfContextGone(MW_CSF *c, const void *Ctx)
{
    if (c == NULL || !c->LockReady)
        return;
    OsLock(c);
    csf_wddm_context_gone(&c->W, Ctx);
    OsUnlock(c);
}

ULONG MwCsfBusy(MW_CSF *c)
{
    return c != NULL && c->Busy > 0 ? (ULONG)c->Busy : 0;
}

NTSTATUS MwCsfMap(MW_CSF *c, ULONG64 Va, const PFN_NUMBER *Pfn, ULONG Pages)
{
    u64 *pa;
    int r;

    if (Pages == 0)
        return STATUS_INVALID_PARAMETER;
    pa = (u64 *)ExAllocatePool2(POOL_FLAG_NON_PAGED, (SIZE_T)Pages * sizeof(u64), CSF_TAG);
    if (pa == NULL)
        return STATUS_INSUFFICIENT_RESOURCES;
    for (ULONG i = 0; i < Pages; i++)
        pa[i] = (u64)Pfn[i] << PAGE_SHIFT;
    OsLock(c);
    r = csf_wddm_map(&c->W, Va, pa, Pages, 0);     /* read, write, execute, GPU-cached */
    if (c->Hooks.FlushMode & 4)
        (void)csf_gpu_flush(&c->Dev);
    OsUnlock(c);
    ExFreePoolWithTag(pa, CSF_TAG);
    if (r == -MK_ENOMEM)
        return STATUS_INSUFFICIENT_RESOURCES;
    return r ? STATUS_INVALID_PARAMETER : STATUS_SUCCESS;
}

void MwCsfUnmap(MW_CSF *c, ULONG64 Va)
{
    OsLock(c);
    csf_wddm_unmap(&c->W, Va);
    if (c->Hooks.FlushMode & 4)
        (void)csf_gpu_flush(&c->Dev);
    OsUnlock(c);
}

ULONG MwCsfReset(MW_CSF *c)
{
    KIRQL irql;
    ULONG gen;
    int r;

    OsLock(c);
    KeAcquireSpinLock(&c->InLock, &irql);
    c->InCount = 0;
    c->InHead = 0;
    c->InTaken = c->InTotal;
    InterlockedExchange(&c->Busy, 0);
    BusyClose(c);
    KeReleaseSpinLock(&c->InLock, irql);
    r = csf_wddm_reset(&c->W);
    gen = c->W.reset_gen;
    OsUnlock(c);
    Log(c, L"CsfResetResult", (ULONG)r);
    MwCsfPublish(c);
    return gen;
}

NTSTATUS MwCsfResetEngine(MW_CSF *c, ULONG *AbortedFence)
{
    KIRQL irql;
    u32 aborted = 0;
    int r;

    OsLock(c);
    KeAcquireSpinLock(&c->InLock, &irql);
    c->InCount = 0;
    c->InHead = 0;
    c->InTaken = c->InTotal;
    InterlockedExchange(&c->Busy, 0);
    BusyClose(c);
    KeReleaseSpinLock(&c->InLock, irql);
    r = csf_wddm_reset_engine(&c->W, &aborted);
    OsUnlock(c);
    *AbortedFence = aborted;
    Log(c, L"CsfEngineResetResult", (ULONG)r);
    Log(c, L"CsfEngineResetAborted", aborted);
    MwCsfPublish(c);
    return r == 0 ? STATUS_SUCCESS : STATUS_UNSUCCESSFUL;
}

BOOLEAN MwCsfIsolate(const MW_CSF *c)
{
    return c != NULL && c->W.isolate != 0;
}

NTSTATUS MwCsfEscape(MW_CSF *c, const void *Owner, void *Data, ULONG Size)
{
    MW_ESCAPE_CSF_DATA *d = (MW_ESCAPE_CSF_DATA *)Data;

    if (Size < sizeof(*d))
        return STATUS_INVALID_PARAMETER;
    d->GpuId = c->Dev.info.gpu_id;
    /* The device's own generation: with CsfIsolate a reset another device
     * caused leaves it where it was. */
    d->ResetGen = csf_wddm_gen(&c->W, Owner);
    d->State = ((c->W.state & CSF_WDDM_UP) ? MW_CSF_STATE_UP : 0) |
               ((c->W.state & CSF_WDDM_HUNG) ? MW_CSF_STATE_HUNG : 0);
    switch (d->Op) {
    case MW_CSF_OP_INFO:
        d->Result = 0;
        return STATUS_SUCCESS;
    case MW_CSF_OP_DRM:
        if (d->Size > Size - sizeof(*d))
            return STATUS_INVALID_PARAMETER;
        OsLock(c);
        d->Result = csf_wddm_drm(&c->W, Owner, d->Nr, (u8 *)(d + 1), d->Size);
        OsUnlock(c);
        return STATUS_SUCCESS;
    case MW_CSF_OP_HANG:
        /* maliwddm checked CsfHangTest. */
        OsLock(c);
        d->Result = csf_wddm_hang(&c->W);
        if (d->Result == 0)
            c->W.hang_owner = Owner;    /* the device the reset blames */
        OsUnlock(c);
        Log(c, L"CsfHangTestResult", (ULONG)d->Result);
        return STATUS_SUCCESS;
    default:
        return STATUS_INVALID_PARAMETER;
    }
}

void MwCsfOwnerGone(MW_CSF *c, const void *Owner)
{
    if (c == NULL)
        return;
    OsLock(c);
    csf_wddm_owner_gone(&c->W, Owner);
    OsUnlock(c);
}

void MwCsfPublish(MW_CSF *c)
{
    if (WriteNow(c)) {
        PublishNow(c);
        return;
    }
    InterlockedExchange(&c->WantPublish, 1);
    KeSetEvent(&c->TraceEvent, IO_NO_INCREMENT, FALSE);
}

static void PublishNow(MW_CSF *c)
{
    const struct csf_wddm *w = &c->W;
    const struct csf_dev *d = &c->Dev;

    Log(c, L"CsfState", w->state);
    Log(c, L"CsfResetGen", w->reset_gen);
    Log(c, L"CsfResetsGroup", w->resets_group);
    Log(c, L"CsfResetsFull", w->resets_full);
    Log(c, L"CsfResetFailures", w->reset_failures);
    Log(c, L"CsfSubmits", w->submits);
    Log(c, L"CsfJobs", w->jobs);
    Log(c, L"CsfCompletions", w->completions);
    Log(c, L"CsfRefused", w->refused);
    Log(c, L"CsfHungSeen", w->hung_seen);
    Log(c, L"CsfMaps", w->nmaps);
    Log(c, L"CsfLastSubmitted", w->last_submitted);
    Log(c, L"CsfLastCompleted", w->last_completed);
    Log(c, L"CsfJobsDone", d->jobs_done);
    Log(c, L"CsfJobsFailed", d->jobs_failed);
    Log(c, L"CsfJobsTimedOut", d->jobs_timed_out);
    Log(c, L"CsfCsFaults", d->cs_faults);
    Log(c, L"CsfCsFatals", d->cs_fatals);
    Log(c, L"CsfMmuFaults", d->mmu_faults);
    Log(c, L"CsfOomEvents", d->oom_events);
    Log(c, L"CsfIrqs", (ULONG)c->Irqs);
    Log(c, L"CsfBadCommands", c->BadCommands);
    Log(c, L"CsfInRefused", c->InRefused);
    Log(c, L"CsfStale", w->stale);
    Log(c, L"CsfRecoveries", w->recoveries);
    Log(c, L"CsfResetsEngine", w->resets_engine);
    Log(c, L"CsfIsolated", w->isolated);
    Log(c, L"CsfReplayed", w->replayed);
    Log(c, L"CsfSuspendOomWaits", d->suspend_oom_waits);
    Log(c, L"CsfOomGrown", d->oom_grown);
    Log(c, L"CsfOomRefused", d->oom_refused);
    Log(c, L"CsfWorkMaxMs", c->WorkMaxMs);
    Log(c, L"CsfTraceDropped", c->TraceDropped);
    Log(c, L"CsfLanes", w->lanes);
    Log(c, L"CsfHighSubmits", c->HighSubmits);
    Log(c, L"CsfLaneJobsHigh", w->lane_jobs[CSF_WDDM_LANE_HIGH]);
    if (w->preempt) {
        Log(c, L"CsfPreempts", w->preempts);
        Log(c, L"CsfPreemptHandedBack", w->preempt_handed_back);
        Log(c, L"CsfPreemptResubmits", w->preempt_resubmits);
        Log(c, L"CsfPreemptOrphans", w->preempt_orphans);
        Log(c, L"CsfPreemptSuspends", w->preempt_suspends);
        Log(c, L"CsfPreemptSuspendFails", w->preempt_suspend_fails);
        Log(c, L"CsfPreemptResumes", w->preempt_resumes);
        Log(c, L"CsfPreemptMaxUs", w->preempt_max_us);
        Log(c, L"CsfPreemptAtIdle", c->PreemptAtIdle);
        Log(c, L"CsfPreemptGiveUpTimeout", w->preempt_giveup[CSF_WDDM_GIVEUP_TIMEOUT]);
        Log(c, L"CsfPreemptGiveUpMismatch", w->preempt_giveup[CSF_WDDM_GIVEUP_MISMATCH]);
        Log(c, L"CsfPreemptGiveUpGone", w->preempt_giveup[CSF_WDDM_GIVEUP_GONE]);
        Log(c, L"CsfPreemptGiveUpOverflow", w->preempt_giveup[CSF_WDDM_GIVEUP_OVERFLOW]);
        Log(c, L"CsfPreemptExpiredDone", w->preempt_expired_done);
        Log(c, L"CsfPreemptDropped", w->preempt_dropped);
        Log(c, L"CsfPreemptLaneEnds", w->preempt_lane_ends);
        Log(c, L"CsfPreemptJobless", w->preempt_jobless);
        Log(c, L"CsfPreemptResubmitMaxUs", w->preempt_resubmit_max_us);
        Log(c, L"CsfPreemptParked", w->npre);
    }
}

void MwCsfDescribe(MW_CSF *c, PCHAR Buf, SIZE_T Size)
{
    (void)RtlStringCbPrintfA(Buf, Size,
                             "maliwddm csf: state 0x%x submitted %u completed %u busy %ld jobs %u done %u "
                             "failed %u timedout %u csfault %u mmufault %u resets %u/%u irqs %ld "
                             "hung %u fault 0x%x@0x%llx fatal %u 0x%x@0x%llx",
                             c->W.state, c->W.last_submitted, c->W.last_completed, c->Busy, c->W.jobs,
                             c->Dev.jobs_done, c->Dev.jobs_failed, c->Dev.jobs_timed_out, c->Dev.cs_faults,
                             c->Dev.mmu_faults, c->W.resets_group, c->W.resets_full, c->Irqs, c->W.hung_seen,
                             c->Dev.last_cs_fault, (ULONG64)c->Dev.last_cs_fault_info, c->Dev.cs_fatals,
                             c->Dev.last_cs_fatal, (ULONG64)c->Dev.last_cs_fatal_info);
}
