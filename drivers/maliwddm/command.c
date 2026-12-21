// SPDX-License-Identifier: GPL-2.0
/*
 * maliwddm's command path (docs/M5.2-PLAN.md): Render copies the UMD's
 * MW_COMMANDs into the DMA buffer's private data, SubmitCommand queues them
 * with their fence, and the hardware works through the queue one job chain
 * at a time. When a submission's last chain finishes, its fence is reported
 * DMA_COMPLETED.
 *
 * The queue is shared with the ISR, so every change to it happens at the
 * device's interrupt level: inside DxgkCbSynchronizeExecution or the ISR.
 * Whether dxgkrnl connects the Mali's interrupts on this ACPI device is not
 * yet known, so a timer also polls the job status while work is in flight;
 * with working interrupts it only costs latency.
 *
 * Preemption (setting TimeSlice, off by default). The scheduler asks for it
 * with DxgkDdiPreemptCommand when a context of higher priority (dwm) has
 * work. The INF's EnablePreemption 0 only stops the policy from asking:
 * dxgkrnl still forces a preemption when a context holds the node past its
 * switch deadline (MwPreemptCommand). With TimeSlice 0 such a request is
 * answered once the queue has drained; with TimeSlice set (and
 * EnablePreemption 1 for the policy requests) a request is answered with
 * DMA_PREEMPTED once nothing of the submissions before it is on the GPU:
 * those not started are handed
 * back, a fragment chain that has run for at least TimeSlice ms is
 * soft-stopped (the Job Manager stops it between tiles and JS_TAIL says
 * where it stopped), and a vertex/tiler chain is let finish. The scheduler
 * resubmits what was handed back with new fences. A submission that was
 * stopped part way is remembered in its context, and its resubmission, the
 * next submission of that context with the same commands, continues from
 * there: running it again from the start would repeat tiler work and blend
 * finished tiles twice. Linux panfrost resumes a soft-stopped chain the same
 * way (panfrost_job_handle_err: job->jc = JS_TAIL), and Arm's kbase too
 * (kbase_gpu_complete_hw).
 */
#include "maliwddm.h"
#include "wddm2.h"
#include "vsync_calc.h"

#define MW_DMA_MAGIC            0x4D57444Du /* 'MWDM' in the private data */
#define MW_DMA_BUFFER_SIZE      (16 * 1024)
#define MW_LIST_SIZE            256     /* Panfrost submits reference many BOs */
#define MW_JOB_TIMEOUT_MS       2000
#define MW_POLL_MS              1       /* the default of the setting PollMs */
#define MW_POLL_MAX_MS          50
#define MW_STOP_SLOW_MS         100     /* a soft-stop not taken by then is counted */
#define MW_SLICE_MAX_MS         1000

/* ---- settings ---- */

/* TimeSlice, once: at passive level, from StartDevice or the DRIVERCAPS
 * query, whichever comes first. Changing it takes a restart of the adapter. */
void MwCommandSettings(MW_ADAPTER *A)
{
    ULONG v;

    if (A->SliceRead)
        return;
    v = MwSetting(A, L"TimeSlice", 0);
    A->Slice = v > MW_SLICE_MAX_MS ? MW_SLICE_MAX_MS : v;
    /* A CSF Mali has no soft-stop: TimeSlice does not apply. G610Csg 2
     * preempts by suspending CSGs instead (below). */
    if (MwSocHas(A, MK_SOC_CAP_CSF))
        A->Slice = 0;
    /* PollMs: how often the timer looks at the job status while work is in
     * flight. It finds chains whose interrupt never came, times them out
     * and takes a preemption's soft-stop. With interrupts working it only
     * runs; 1 is what the driver always did. m5test prof says who
     * collected the chains (ReapIsr against ReapPoll) before this is
     * raised. */
    v = MwSetting(A, L"PollMs", MW_POLL_MS);
    A->PollMs = v < 1 ? 1 : v > MW_POLL_MAX_MS ? MW_POLL_MAX_MS : v;
    /* PreemptAnswer (default 1): see MwPreemptCommand. */
    A->PreemptAnswer = MwSetting(A, L"PreemptAnswer", 1) != 0;
    /* VsyncTimer (default 1): the emulated vsync at the mode's own rate on
     * a high-resolution timer. 0: the 16 ms KTIMER it always was. */
    A->VsyncMode = MwSetting(A, L"VsyncTimer", 1) != 0 ? 1 : 0;
    /* PresentGpuFlush (default 0): on a CSF Mali, clean the GPU's caches
     * before every flip copy (ShowPrimary; docs/G610-M4.md). */
    A->PresentGpuFlush = MwSetting(A, L"PresentGpuFlush", 0) != 0;
    /* G610Csg (default 0): on a CSF Mali, 1 gives dwm's contexts a CSG of
     * their own at a higher priority, 2 also preempts by suspending CSGs
     * (docs/G610-M4.md). Changing it takes a restart of the adapter. */
    v = MwSocHas(A, MK_SOC_CAP_CSF) ? MwSetting(A, L"G610Csg", 0) : 0;
    A->CsfCsg = v > 2 ? 2 : v;
    A->SliceRead = TRUE;
}

/* ---- timing (MW_ESCAPE_PERF) ---- */

/* The histogram bucket of a duration: 2^b to 2^(b+1) - 1 us. */
static ULONG Bucket(const MW_ADAPTER *A, ULONG64 Ticks)
{
    ULONG64 us = A->PerfHz != 0 ? Ticks * 1000000ULL / A->PerfHz : 0;
    ULONG b = 0;

    while (us > 1 && b < MW_PERF_BUCKETS - 1) {
        us >>= 1;
        b++;
    }
    return b;
}

static void Sample(const MW_ADAPTER *A, ULONG64 D, ULONG64 *Count, ULONG64 *Sum, ULONG64 *Max, ULONG *Hist)
{
    (*Count)++;
    *Sum += D;
    if (D > *Max)
        *Max = D;
    Hist[Bucket(A, D)]++;
}

/* The running chain has been collected: Flags are MW_PERF_JOB_* and the
 * slot's status. Interrupt level, before the queue moves on. */
static void JobEnded(MW_ADAPTER *A, ULONG Flags, BOOLEAN ByPoll)
{
    ULONG64 now = MwTick(), d = now - A->JobStartTick;
    const MW_SUBMISSION *s = &A->Queue[A->QHead];

    A->LastChainEndTick = now;
    ULONG slot = A->RunningSlot & 1;
    MW_PERF_JOB *r = &A->Ring[A->RingNext % MW_PERF_RING];

    A->SlotJobs[slot]++;
    A->SlotTicks[slot] += d;
    if (d > A->SlotMaxTicks[slot])
        A->SlotMaxTicks[slot] = d;
    A->SlotHist[slot][Bucket(A, d)]++;
    r->Fence = s->FenceId;
    r->SlotFlags = (slot << 16) | Flags | (ByPoll ? MW_PERF_JOB_BY_POLL : 0) |
                   (s->Next > 1 ? MW_PERF_JOB_SECOND : 0);
    r->SubmitTick = s->SubmitTick;
    r->StartTick = A->JobStartTick;
    r->EndTick = now;
    A->RingNext++;
    A->LastJobEndTick = now;
    if (ByPoll)
        A->ReapPoll++;
    else
        A->ReapIsr++;
}

/* ---- devices and contexts ---- */

/* Exported by ntoskrnl, not declared in the WDK headers (probe.c). */
NTKERNELAPI PCHAR PsGetProcessImageFileName(PEPROCESS Process);

/* The calling process is dwm.exe (the image name, up to 15 characters). */
static BOOLEAN IsDwm(void)
{
    static const CHAR want[] = "dwm.exe";
    PCHAR img = PsGetProcessImageFileName(PsGetCurrentProcess());
    ULONG i;

    if (img == NULL)
        return FALSE;
    for (i = 0; i < sizeof(want); i++) {
        CHAR c = img[i];

        if (c >= 'A' && c <= 'Z')
            c = (CHAR)(c - 'A' + 'a');
        if (c != want[i])
            return FALSE;
    }
    return TRUE;
}

NTSTATUS APIENTRY MwCreateDevice(IN_CONST_HANDLE hAdapter, DXGKARG_CREATEDEVICE *Arg)
{
    MwBc("CreateDevice: flags 0x%08x (system device %u)", Arg->Flags.Value, (ULONG)Arg->Flags.SystemDevice);
    MW_DEVICE *dev = (MW_DEVICE *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*dev), MW_TAG);

    if (dev == NULL)
        return STATUS_NO_MEMORY;
    dev->Adapter = (MW_ADAPTER *)hAdapter;
    /* dwm.exe composes the desktop: with G610Csg its work gets a CSG of
     * higher priority, so that a heavy program does not hold it up.
     * dxgkrnl (WDDM 2.0) tells the KMD no context priority; the process
     * that makes the device is the caller (CreateDevice runs in it). */
    dev->HighPriority = IsDwm();
    Arg->hDevice = dev;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwDestroyDevice(IN_CONST_HANDLE hDevice)
{
    MW_DEVICE *dev = (MW_DEVICE *)hDevice;

    /* its tiler heaps go (CSF: they were made through its escapes) */
    MwCsfOwnerGone(dev->Adapter->Csf, dev);
    /* its video decoder session ends: buffers and imports (vdecproxy.c) */
    MwVdecKmdDeviceGone((MW_DEVICE *)hDevice);
    ExFreePoolWithTag(hDevice, MW_TAG);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwCreateContext(IN_CONST_HANDLE hDevice, DXGKARG_CREATECONTEXT *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*ctx), MW_TAG);

    if (ctx == NULL)
        return STATUS_NO_MEMORY;
    ctx->Device = (MW_DEVICE *)hDevice;
    MwBc("CreateContext: node %u engine %u flags 0x%08x", Arg->NodeOrdinal, Arg->EngineAffinity, Arg->Flags.Value);
    Arg->hContext = ctx;
    Arg->ContextInfo.DmaBufferSize = MW_DMA_BUFFER_SIZE;
    Arg->ContextInfo.DmaBufferSegmentSet = 0;           /* system memory, as viogpu3d */
    Arg->ContextInfo.DmaBufferPrivateDataSize = sizeof(MW_DMA_PRIVATE);
    Arg->ContextInfo.AllocationListSize = MW_LIST_SIZE;
    Arg->ContextInfo.PatchLocationListSize = MW_LIST_SIZE;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwDestroyContext(IN_CONST_HANDLE hContext)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)hContext;

    /* G610Csg 2: what a preemption handed back of it will not come again. */
    MwCsfContextGone(ctx->Device->Adapter->Csf, ctx);
    ExFreePoolWithTag(hContext, MW_TAG);
    return STATUS_SUCCESS;
}

/* ---- building DMA buffers ---- */

/* The DMA buffer itself is never read: SubmitCommand gets only its physical
 * address. It carries one marker word so that no submission is empty. */
static void MarkDmaBuffer(VOID **DmaBuffer)
{
    *(ULONG *)*DmaBuffer = MW_DMA_MAGIC;
    *DmaBuffer = (PUCHAR)*DmaBuffer + sizeof(ULONG);
}

/* One patch location per allocation the buffer references. Nothing in our
 * DMA buffer needs patching (GPU addresses are fixed), but WDDM 1.x VidMm
 * learns from the patch list what to make resident: with the UMD's empty
 * list the job's allocation was never mapped into the aperture (WinPE runs
 * 13-14: no MAP_APERTURE_SEGMENT for it, translation fault at its address). */
static void PatchEveryAllocation(UINT Allocations, D3DDDI_PATCHLOCATIONLIST **Out, UINT OutSize)
{
    for (UINT i = 0; i < Allocations && i < OutSize; i++) {
        RtlZeroMemory(*Out, sizeof(**Out));
        (*Out)->AllocationIndex = i;
        (*Out)->SlotId = i;
        (*Out)++;
    }
}

NTSTATUS APIENTRY MwRender(IN_CONST_HANDLE hContext, DXGKARG_RENDER *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)hContext;
    MW_DMA_PRIVATE *priv = (MW_DMA_PRIVATE *)Arg->pDmaBufferPrivateData;
    ULONG count;

    if (priv == NULL || Arg->DmaBufferPrivateDataSize < sizeof(*priv) || Arg->DmaSize < sizeof(ULONG))
        return STATUS_INVALID_PARAMETER;
    if (Arg->CommandLength % sizeof(MW_COMMAND) != 0)
        return STATUS_INVALID_PARAMETER;
    count = Arg->CommandLength / sizeof(MW_COMMAND);
    if (count > MW_MAX_COMMANDS)
        return STATUS_INVALID_PARAMETER;

    /* pCommand is the UMD's buffer, mapped in the caller's process. */
    if (MwSocHas(ctx->Device->Adapter, MK_SOC_CAP_CSF)) {
        /* MW_CSF_COMMANDs, two MW_COMMAND slots each, kept as they are:
         * Count counts the slots. */
        MW_CSF_COMMAND *out = (MW_CSF_COMMAND *)priv->Commands;
        if (count % 2 != 0)
            return STATUS_INVALID_PARAMETER;
        __try {
            for (ULONG i = 0; i < count / 2; i++) {
                MW_CSF_COMMAND c = ((const MW_CSF_COMMAND *)Arg->pCommand)[i];
                if (c.Type != MW_CMD_CSF || c.Queue != 0 || c.StreamAddr == 0 || (c.StreamAddr & 63) != 0 ||
                    c.StreamSize == 0 || (c.StreamSize & 7) != 0)
                    return STATUS_INVALID_PARAMETER;
                c.Reserved = 0;         /* Gen is kept: csf_wddm_submit compares it */
                out[i] = c;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return STATUS_INVALID_USER_BUFFER;
        }
    } else {
        __try {
            for (ULONG i = 0; i < count; i++) {
                MW_COMMAND c = ((const MW_COMMAND *)Arg->pCommand)[i];
                if (c.Type != MW_CMD_JOB || c.Slot > 1 || c.Jc == 0)
                    return STATUS_INVALID_PARAMETER;
                priv->Commands[i] = c;
            }
        } __except (EXCEPTION_EXECUTE_HANDLER) {
            return STATUS_INVALID_USER_BUFFER;
        }
    }
    priv->Count = count;
    priv->Reserved = MW_DMA_MAGIC;
    /* dxgkrnl hands the private data out again as it is. What a present
     * left here was carried out once more at this render's submission, and
     * at every render after it until the next present: a second and third
     * full blt of each frame (750 blts for 250 presents, presenttest,
     * 2026-11-27), and, once the window's surfaces had been destroyed, a
     * blt between freed allocations (the bugcheck 0x7E of that day). */
    RtlZeroMemory(&priv->Present, sizeof(priv->Present));

    PatchEveryAllocation(Arg->AllocationListSize, &Arg->pPatchLocationListOut, Arg->PatchLocationListOutSize);
    MarkDmaBuffer(&Arg->pDmaBuffer);
    {
        MW_ADAPTER *a = ctx->Device->Adapter;
        a->Renders++;
        InterlockedAdd64(&a->RenderAllocs, Arg->AllocationListSize);
        InterlockedAdd64(&a->RenderCmds, count);
        MwMaxLong(&a->RenderAllocsMax, (LONG)Arg->AllocationListSize);
        MwMaxLong(&a->RenderCmdsMax, (LONG)count);
    }
    MwVersionRendered();    /* confirms a WddmProbe once DWM is drawing */
    return STATUS_SUCCESS;
}

/* Presents are done by the CPU at submission (MwSubmitCommand): a blt from
 * the source allocation's pages, or a colour fill, into the primary (the
 * POST framebuffer) or the destination allocation's pages. Render records
 * what to do in the DMA buffer's private data and patches both allocations
 * so that VidMm makes them resident, which is when their pages are known.
 * Flips are not handled yet. */
NTSTATUS APIENTRY MwPresent(IN_CONST_HANDLE hContext, DXGKARG_PRESENT *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)hContext;
    MW_ADAPTER *a = ctx->Device->Adapter;
    MW_DMA_PRIVATE *priv = (MW_DMA_PRIVATE *)Arg->pDmaBufferPrivateData;

    if (a->Hdmi.Switch) {
        MW_ALLOCATION *s_ = (MW_ALLOCATION *)Arg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation;
        MW_ALLOCATION *d_ = (MW_ALLOCATION *)Arg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation;
        a->Hdmi.LastPresentFlags = (LONG)Arg->Flags.Value;
        a->Hdmi.LastPresentSrcWH = s_ != NULL ? (LONG)(s_->Width << 16 | (s_->Height & 0xFFFF) | ((s_->Flags & MW_ALLOC_PRIMARY) ? 0x8000u : 0)) : 0;
        a->Hdmi.LastPresentDstWH = d_ != NULL ? (LONG)(d_->Width << 16 | (d_->Height & 0xFFFF) | ((d_->Flags & MW_ALLOC_PRIMARY) ? 0x8000u : 0)) : 0;
        if (Arg->Flags.Blt)
            InterlockedIncrement(&a->Hdmi.PresentBltsH);
        if (Arg->Flags.ColorFill)
            InterlockedIncrement(&a->Hdmi.PresentFillsH);
    }
    if (Arg->Flags.Flip) {
        /* A flip is memory-mapped here (FlipOnVSyncMmIo): dxgkrnl calls
         * SetVidPnSourceAddress for it and there is nothing to put in a DMA
         * buffer. It also comes without the private data a blt has, which
         * the check below turned into STATUS_INVALID_PARAMETER for every
         * flip dwm made once SetDisplayMode worked (Fail_Present 0xC000000D
         * on the TaishanPi 3M; the UMD saw E_INVALIDARG and dwm rebuilt its
         * swap chain, 37 times in the trace). */
        if (priv != NULL && Arg->DmaBufferPrivateDataSize >= sizeof(*priv)) {
            RtlZeroMemory(priv, sizeof(*priv));
            priv->Reserved = MW_DMA_MAGIC;
        }
        a->PresentFlips++;
        a->Presents++;
        return STATUS_SUCCESS;
    }
    if (priv == NULL || Arg->DmaBufferPrivateDataSize < sizeof(*priv))
        return STATUS_INVALID_PARAMETER;
    RtlZeroMemory(priv, sizeof(*priv));
    priv->Reserved = MW_DMA_MAGIC;
    if (Arg->Flags.Blt || Arg->Flags.ColorFill) {
        MW_PRESENT_OP *op = &priv->Present;
        op->Kind = Arg->Flags.ColorFill ? MW_PRESENT_FILL : MW_PRESENT_BLT;
        op->Color = Arg->Color;
        /* Rotate: the source is the desktop as Windows sees it and the
         * driver turns it for the path ("Supporting Rotation in a Display
         * Miniport Driver"; only when the flag is set, whatever the path).
         * Only a present into the framebuffer is turned (DoPresent). */
        op->Rotate = Arg->Flags.Rotate ? a->RotDeg : 0;
        /* A present's allocation list has fixed slots; an unused one has
         * no allocation. */
        op->Src = (MW_ALLOCATION *)Arg->pAllocationList[DXGK_PRESENT_SOURCE_INDEX].hDeviceSpecificAllocation;
        op->Dst = (MW_ALLOCATION *)Arg->pAllocationList[DXGK_PRESENT_DESTINATION_INDEX].hDeviceSpecificAllocation;
        /* Which allocations those were, for the look-up at submission. */
        op->SrcSerial = op->Src != NULL ? op->Src->Serial : 0;
        op->DstSerial = op->Dst != NULL ? op->Dst->Serial : 0;
        op->SrcRect = Arg->SrcRect;
        op->DstRect = Arg->DstRect;
        op->NumRects = Arg->SubRectCnt <= MW_MAX_RECTS ? Arg->SubRectCnt : 0;
        for (ULONG i = 0; i < op->NumRects; i++)
            op->Rects[i] = Arg->pDstSubRects[i];
        /* Both allocations must be resident (and their pages known). */
        for (UINT i = DXGK_PRESENT_SOURCE_INDEX;
             i <= DXGK_PRESENT_DESTINATION_INDEX && Arg->PatchLocationListOutSize > 0; i++) {
            if (Arg->pAllocationList[i].hDeviceSpecificAllocation == NULL)
                continue;
            RtlZeroMemory(Arg->pPatchLocationListOut, sizeof(*Arg->pPatchLocationListOut));
            Arg->pPatchLocationListOut->AllocationIndex = i;
            Arg->pPatchLocationListOut->SlotId = i;
            Arg->pPatchLocationListOut++;
            Arg->PatchLocationListOutSize--;
        }
    }
    if (Arg->pDmaBuffer != NULL && Arg->DmaSize >= sizeof(ULONG))
        MarkDmaBuffer(&Arg->pDmaBuffer);
    a->Presents++;
    return STATUS_SUCCESS;
}

/* ---- allocations a present may still use ---- */

void MwAllocLive(MW_ADAPTER *A, MW_ALLOCATION *Alloc)
{
    KIRQL irql;

    Alloc->Pins = 0;
    KeAcquireSpinLock(&A->LiveLock, &irql);
    Alloc->Serial = ++A->LiveSerial;
    InsertTailList(&A->LiveAllocs, &Alloc->Live);
    KeReleaseSpinLock(&A->LiveLock, irql);
}

static void WaitForPins(MW_ALLOCATION *Alloc)
{
    /* A pin lasts one frame's copy. PASSIVE_LEVEL (DestroyAllocation,
     * BuildPagingBuffer). */
    for (ULONG i = 0; Alloc->Pins != 0 && i < 20000; i++) {
        if (KeGetCurrentIrql() < DISPATCH_LEVEL) {
            LARGE_INTEGER ms;
            ms.QuadPart = -10000;
            KeDelayExecutionThread(KernelMode, FALSE, &ms);
        } else {
            KeStallExecutionProcessor(50);
        }
    }
}

/* Destroyed: no present finds it from here on, and the ones copying
 * finish first. */
void MwAllocDead(MW_ADAPTER *A, MW_ALLOCATION *Alloc)
{
    KIRQL irql;

    KeAcquireSpinLock(&A->LiveLock, &irql);
    RemoveEntryList(&Alloc->Live);
    InitializeListHead(&Alloc->Live);
    KeReleaseSpinLock(&A->LiveLock, irql);
    WaitForPins(Alloc);
}

/* ---- the CPU's view of an allocation ----
 * VidMm's MDL (MAP_APERTURE_SEGMENT's pMdl) is VidMm's: mapping it with
 * MmGetSystemAddressForMdlSafe records a system mapping in it
 * (MDL_MAPPED_TO_SYSTEM_VA, MappedSystemVa) that the driver never undoes,
 * and that is released, if at all, by whoever frees that MDL, by the
 * MDL's size at that time. A release by a larger size hands back system
 * PTEs that are still valid: bugcheck 0x1A, 0x5100 (allocation bitmap
 * corrupt) when the next caller gets them, a valid kernel RW cached PTE
 * over RAM in parameter 4 (TaishanPi 4M, 2026-12-21). Here the pages are
 * mapped through an MDL of the driver's own, with the same cache type as
 * before (MmCached, as the macro asked), and unmapped by the driver
 * before the pages go back to VidMm. */
typedef struct _MW_ALLOC_KVA {
    PMDL SrcMdl;            /* VidMm's, the pages were copied from */
    PMDL Mdl;               /* ours */
    PUCHAR Va;              /* page MdlPage of SrcMdl */
} MW_ALLOC_KVA;

static void KvaFree(MW_ALLOC_KVA *K)
{
    if (K->Va != NULL)
        MmUnmapLockedPages(K->Va, K->Mdl);
    if (K->Mdl != NULL)
        ExFreePoolWithTag(K->Mdl, MW_TAG);
    ExFreePoolWithTag(K, MW_TAG);
}

/* Replaces MmGetSystemAddressForMdlSafe(Mdl) + MdlPage pages. Mdl is
 * Alloc->Mdl as the caller holds it: pinned (AllocPin), or under CopyLock
 * with Alloc->Mdl not NULL, or in MAP_APERTURE_SEGMENT. Maps from MdlPage
 * to the end of the allocation or of the MDL, as much as the old view
 * reached. NULL without memory. IRQL <= DISPATCH_LEVEL. */
PUCHAR MwAllocKva(MW_ALLOCATION *Alloc, PMDL Mdl)
{
    MW_ALLOC_KVA *k, *mine;
    SIZE_T total, pages;

    if (Alloc == NULL || Mdl == NULL)
        return NULL;
    k = Alloc->Kva;
    if (k != NULL)
        return k->SrcMdl == Mdl ? k->Va : NULL;
    total = ADDRESS_AND_SIZE_TO_SPAN_PAGES(MmGetMdlVirtualAddress(Mdl), MmGetMdlByteCount(Mdl));
    if ((SIZE_T)Alloc->MdlPage >= total)
        return NULL;
    pages = total - Alloc->MdlPage;
    if (Alloc->Pages != 0 && pages > Alloc->Pages)
        pages = Alloc->Pages;
    if (pages == 0 || pages > (MAXULONG >> PAGE_SHIFT))
        return NULL;
    mine = (MW_ALLOC_KVA *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*mine), MW_TAG);
    if (mine == NULL)
        return NULL;
    mine->SrcMdl = Mdl;
    mine->Mdl = (PMDL)ExAllocatePool2(POOL_FLAG_NON_PAGED, MmSizeOfMdl(NULL, pages << PAGE_SHIFT), MW_TAG);
    if (mine->Mdl == NULL) {
        KvaFree(mine);
        return NULL;
    }
    MmInitializeMdl(mine->Mdl, NULL, pages << PAGE_SHIFT);
    RtlCopyMemory(MmGetMdlPfnArray(mine->Mdl), MmGetMdlPfnArray(Mdl) + Alloc->MdlPage,
                  pages * sizeof(PFN_NUMBER));
    /* VidMm holds the pages locked while they are mapped. */
    mine->Mdl->MdlFlags |= MDL_PAGES_LOCKED;
    mine->Va = (PUCHAR)MmMapLockedPagesSpecifyCache(mine->Mdl, KernelMode, MmCached, NULL, FALSE,
                                                    (ULONG)NormalPagePriority | MdlMappingNoExecute);
    if (mine->Va == NULL) {
        KvaFree(mine);
        return NULL;
    }
    k = (MW_ALLOC_KVA *)InterlockedCompareExchangePointer((PVOID volatile *)&Alloc->Kva, mine, NULL);
    if (k != NULL) {
        /* made at the same time by another user of the same pages */
        KvaFree(mine);
        return k->SrcMdl == Mdl ? k->Va : NULL;
    }
    return mine->Va;
}

/* Nobody can be using it: pins drained, CopyLock held or the copy thread
 * past the allocation (MwCopyForget). Any IRQL <= DISPATCH_LEVEL. */
void MwAllocKvaRelease(MW_ALLOCATION *Alloc)
{
    MW_ALLOC_KVA *k = (MW_ALLOC_KVA *)InterlockedExchangePointer((PVOID volatile *)&Alloc->Kva, NULL);

    if (k != NULL)
        KvaFree(k);
}

/* Its pages are going back to VidMm (UNMAP_APERTURE_SEGMENT): a present
 * that starts now sees no pages, one that is copying finishes first, and
 * then the driver's view of the pages goes. Under CopyLock
 * (MwCopyForget), so the copy thread is not in it either. */
void MwAllocNoPages(MW_ADAPTER *A, MW_ALLOCATION *Alloc)
{
    KIRQL irql;

    KeAcquireSpinLock(&A->LiveLock, &irql);
    Alloc->Mdl = NULL;
    KeReleaseSpinLock(&A->LiveLock, irql);
    WaitForPins(Alloc);
    MwAllocKvaRelease(Alloc);
}

/* The allocation a present named, if it is still that one. Pinned: undo
 * with Unpin. The MDL is returned as it is under the lock (NULL: not
 * resident). */
static BOOLEAN AllocPin(MW_ADAPTER *A, MW_ALLOCATION *Alloc, ULONG64 Serial, PMDL *Mdl)
{
    KIRQL irql;
    BOOLEAN found = FALSE;

    KeAcquireSpinLock(&A->LiveLock, &irql);
    for (LIST_ENTRY *e = A->LiveAllocs.Flink; e != &A->LiveAllocs; e = e->Flink) {
        if (CONTAINING_RECORD(e, MW_ALLOCATION, Live) == Alloc) {
            found = (BOOLEAN)(Alloc->Serial == Serial);
            break;
        }
    }
    if (found) {
        InterlockedIncrement(&Alloc->Pins);
        *Mdl = Alloc->Mdl;
    }
    KeReleaseSpinLock(&A->LiveLock, irql);
    return found;
}

static void Unpin(MW_ALLOCATION *Alloc)
{
    InterlockedDecrement(&Alloc->Pins);
}

/* The CPU view of a resident allocation, or NULL. */
static PUCHAR AllocationVa(MW_ALLOCATION *Alloc, PMDL Mdl)
{
    PUCHAR va;
    if (Alloc == NULL || Mdl == NULL)
        return NULL;
    va = MwAllocKva(Alloc, Mdl);
    return va;
}

static void ClipRect(RECT *R, LONG W, LONG H)
{
    if (R->left < 0) R->left = 0;
    if (R->top < 0) R->top = 0;
    if (R->right > W) R->right = W;
    if (R->bottom > H) R->bottom = H;
}

/* ---- the present trace (Pt*, docs/G610-M4.md) ----
 * What a CPU copy into the firmware framebuffer carried: where from and to,
 * how many bytes, PT_SAMPLES source pixels across the copy's middle row
 * (all zero is a black frame), and the middle pixel in the source and in
 * the destination before and after. Any IRQL: no registry here (MwPtPublish
 * writes it, at PASSIVE_LEVEL). */
#define PT_SAMPLES 64

static ULONG PtMs(const MW_ADAPTER *A)
{
    return (ULONG)(KeQueryInterruptTime() / 10000) - A->Pt.StartMs;
}

static ULONG64 PtPa(const MW_ALLOCATION *Alloc, PMDL Mdl)
{
    if (Alloc == NULL || Mdl == NULL)
        return 0;
    return (ULONG64)MmGetMdlPfnArray(Mdl)[Alloc->MdlPage] << PAGE_SHIFT;
}

/* Non-zero pixels of PT_SAMPLES across row y of the source, x0 to x1. */
static ULONG PtNonZero(const UCHAR *Src, LONG Pitch, LONG X0, LONG X1, LONG Y)
{
    const ULONG *row = (const ULONG *)(Src + (SIZE_T)Y * Pitch);
    ULONG n = 0;
    LONG w = X1 - X0;

    if (w <= 0)
        return 0;
    for (ULONG i = 0; i < PT_SAMPLES; i++)
        if (row[X0 + (LONG)(((ULONG64)w * i) / PT_SAMPLES)] & 0x00FFFFFFu)
            n++;
    return n;
}

/* Before the copy of rectangle R (destination coordinates; the source is
 * at R + (Dx, Dy)). Returns the sample count of lit pixels. */
static ULONG PtBefore(MW_ADAPTER *A, ULONG Kind, const MW_ALLOCATION *SrcAlloc, PMDL SrcMdl,
                      const UCHAR *Src, LONG SrcPitch, const UCHAR *Dst, LONG DstPitch,
                      ULONG64 DstPa, const RECT *R, LONG Dx, LONG Dy)
{
    LONG mx = (R->left + R->right) / 2, my = (R->top + R->bottom) / 2;
    ULONG nz = PtNonZero(Src, SrcPitch, R->left + Dx, R->right + Dx, my + Dy);
    ULONG ms = PtMs(A);

    if (A->Pt.Seq == 0)
        A->Pt.FirstMs = ms;
    if (Kind == 1)
        A->Pt.BltFb++;
    else if (Kind == 2)
        A->Pt.BltAlloc++;
    else
        A->Pt.Flip++;
    if (nz == 0) {
        if (A->Pt.BlackSrc++ == 0)
            A->Pt.FirstBlackMs = ms;
        A->Pt.LastBlackMs = ms;
    } else {
        if (A->Pt.LitSrc++ == 0)
            A->Pt.FirstLitMs = ms;
        A->Pt.LastLitMs = ms;
    }
    A->Pt.LastKind = Kind;
    A->Pt.LastSrcPa = PtPa(SrcAlloc, SrcMdl);
    A->Pt.LastDstPa = DstPa;
    A->Pt.LastSrcGpuVa = SrcAlloc != NULL ? SrcAlloc->GpuVa : 0;
    A->Pt.LastBytes = (ULONG)((R->right - R->left) * (R->bottom - R->top) * 4);
    A->Pt.LastSrcW = SrcAlloc != NULL ? SrcAlloc->Width : 0;
    A->Pt.LastSrcH = SrcAlloc != NULL ? SrcAlloc->Height : 0;
    A->Pt.LastSrcPitch = (ULONG)SrcPitch;
    A->Pt.LastSrcFormat = SrcAlloc != NULL ? (ULONG)SrcAlloc->Format : 0;
    A->Pt.LastSrcFlags = SrcAlloc != NULL ? SrcAlloc->Flags : 0;
    A->Pt.LastNonZero = nz;
    A->Pt.SrcPix = *((const ULONG *)(Src + (SIZE_T)(my + Dy) * SrcPitch) + mx + Dx);
    A->Pt.DstBefore = *((const volatile ULONG *)(Dst + (SIZE_T)my * DstPitch) + mx);
    A->Pt.FenceDone = A->LastCompletedFence;
    A->Pt.FenceSubmitted = A->LastSubmittedFence;
    InterlockedIncrement(&A->Pt.Seq);
    return nz;
}

static void PtAfter(MW_ADAPTER *A, const UCHAR *Dst, LONG DstPitch, const RECT *R)
{
    LONG mx = (R->left + R->right) / 2, my = (R->top + R->bottom) / 2;

    KeMemoryBarrier();
    A->Pt.DstAfter = *((const volatile ULONG *)(Dst + (SIZE_T)my * DstPitch) + mx);
}

void MwPtPublish(MW_ADAPTER *A)
{
    MwVopPeek(A);
    if ((ULONG)A->Pt.Seq == A->Pt.Published)
        return;
    A->Pt.Published = (ULONG)A->Pt.Seq;
    MwLog(A, L"PtCopies", A->Pt.Published);
    MwLog(A, L"PtBltFb", A->Pt.BltFb);
    MwLog(A, L"PtBltAlloc", A->Pt.BltAlloc);
    MwLog(A, L"PtFlip", A->Pt.Flip);
    MwLog(A, L"PtBlackSrc", A->Pt.BlackSrc);
    MwLog(A, L"PtLitSrc", A->Pt.LitSrc);
    MwLog(A, L"PtFirstMs", A->Pt.FirstMs);
    MwLog(A, L"PtFirstBlackMs", A->Pt.FirstBlackMs);
    MwLog(A, L"PtFirstLitMs", A->Pt.FirstLitMs);
    MwLog(A, L"PtLastBlackMs", A->Pt.LastBlackMs);
    MwLog(A, L"PtLastLitMs", A->Pt.LastLitMs);
    MwLog(A, L"PtLastKind", A->Pt.LastKind);
    MwLog(A, L"PtLastSrcPaLow", (ULONG)A->Pt.LastSrcPa);
    MwLog(A, L"PtLastSrcPaHigh", (ULONG)(A->Pt.LastSrcPa >> 32));
    MwLog(A, L"PtLastDstPaLow", (ULONG)A->Pt.LastDstPa);
    MwLog(A, L"PtLastDstPaHigh", (ULONG)(A->Pt.LastDstPa >> 32));
    MwLog(A, L"PtLastSrcGpuVaLow", (ULONG)A->Pt.LastSrcGpuVa);
    MwLog(A, L"PtLastBytes", A->Pt.LastBytes);
    MwLog(A, L"PtLastSrcW", A->Pt.LastSrcW);
    MwLog(A, L"PtLastSrcH", A->Pt.LastSrcH);
    MwLog(A, L"PtLastSrcPitch", A->Pt.LastSrcPitch);
    MwLog(A, L"PtLastSrcFormat", A->Pt.LastSrcFormat);
    MwLog(A, L"PtLastSrcFlags", A->Pt.LastSrcFlags);
    MwLog(A, L"PtLastNonZero", A->Pt.LastNonZero);
    MwLog(A, L"PtSrcPix", A->Pt.SrcPix);
    MwLog(A, L"PtDstBefore", A->Pt.DstBefore);
    MwLog(A, L"PtDstAfter", A->Pt.DstAfter);
    MwLog(A, L"PtFenceDone", A->Pt.FenceDone);
    MwLog(A, L"PtFenceSubmitted", A->Pt.FenceSubmitted);
    MwLog(A, L"PtFlushTried", A->Pt.FlushTried);
    MwLog(A, L"PtFlushLit", A->Pt.FlushLit);
    MwLog(A, L"PtFlushFailed", A->Pt.FlushFailed);
    MwLog(A, L"PtPresents", A->Presents);
    MwLog(A, L"PtPresentFlips", A->PresentFlips);
    MwLog(A, L"PtPresentBlts", A->PresentBlts);
    MwLog(A, L"PtPresentFills", A->PresentFills);
    MwLog(A, L"PtPresentSkips", A->PresentSkips);
    MwLog(A, L"PtPresentGone", A->PresentGone);
    MwLog(A, L"PtFlips", A->Flips);
    MwLog(A, L"PtFlipCopies", A->FlipCopies);
    MwLog(A, L"PtFlipCopySkips", A->FlipCopySkips);
    MwLog(A, L"PtLastPath", A->LastPath);
    /* The RK3588's thermal monitor (adapter.c ThermMonDpc), with the
     * rest of the 5 s trace. */
    if (A->ThermMonOn) {
        MwLog(A, L"GpuTempMilliC", (ULONG)A->ThermMonMilliC);
        MwLog(A, L"GpuTempMaxMilliC", (ULONG)A->ThermMonMaxMilliC);
        MwLog(A, L"GpuTempHot", (ULONG)A->ThermMonHot);
        MwLog(A, L"GpuTempHotEvents", (ULONG)A->ThermMonHotEvents);
        MwLog(A, L"GpuTempInvalid", (ULONG)A->ThermMonInvalid);
        MwLog(A, L"GpuClkR88HighNow", (ULONG)A->R88High);
        MwLog(A, L"GpuClkR88HotDrops", (ULONG)A->R88HotDrops);
        MwLog(A, L"PerfAnswers25", (ULONG)A->PerfAnswers[1]);
    }
    /* What a flip copy costs (ShowPrimary, the CPU copy into the
     * firmware's framebuffer) and how many flips a second there were
     * since the last publish. */
    if (A->PerfHz != 0) {
        ULONG64 now = MwTick();
        MwLog(A, L"PtFlipCopyUsAvg",
              A->FlipCopies ? (ULONG)(A->FlipCopyTicks / A->FlipCopies * 1000000ull / A->PerfHz) : 0);
        MwLog(A, L"PtFlipCopyUsMax", (ULONG)(A->FlipCopyMaxTicks * 1000000ull / A->PerfHz));
        if (A->Pt.RateTick != 0 && now > A->Pt.RateTick)
            MwLog(A, L"PtFlipsPerSecX10",
                  (ULONG)((ULONG64)(A->Flips - A->Pt.RateFlips) * 10ull * A->PerfHz / (now - A->Pt.RateTick)));
        A->Pt.RateTick = now;
        A->Pt.RateFlips = A->Flips;
    }
}

/* MW_CSF_OP_PROBE (docs/G610-M4.md): does the GPU write the primary where
 * the copies read it? The primary last flipped to, or else the newest
 * resident one, pinned for the test; its middle pixel. PASSIVE_LEVEL. */
NTSTATUS MwCsfProbePrimary(MW_ADAPTER *A, MW_CSF_PROBE_DATA *D)
{
    static volatile LONG serial;
    MW_ALLOCATION *p = NULL, *shown = A->ShownAlloc;
    MW_CSF_PROBE_OUT o;
    KIRQL irql;
    PMDL mdl = NULL;
    volatile ULONG *cpu;
    PUCHAR va;
    ULONG pitch;
    SIZE_T off;

    RtlZeroMemory(D, sizeof(*D));
    if (A->Csf == NULL)
        return STATUS_NOT_SUPPORTED;
    KeAcquireSpinLock(&A->LiveLock, &irql);
    for (LIST_ENTRY *e = A->LiveAllocs.Flink; e != &A->LiveAllocs; e = e->Flink) {
        MW_ALLOCATION *x = CONTAINING_RECORD(e, MW_ALLOCATION, Live);

        if (!(x->Flags & MW_ALLOC_PRIMARY) || x->Mdl == NULL || !x->Mapped)
            continue;
        if (x == shown) {
            p = x;
            D->Found = 1;
            break;
        }
        if (p == NULL || x->Serial > p->Serial) {
            p = x;
            D->Found = 2;
        }
    }
    if (p != NULL) {
        InterlockedIncrement(&p->Pins);
        mdl = p->Mdl;
    }
    KeReleaseSpinLock(&A->LiveLock, irql);
    if (p == NULL)
        return STATUS_SUCCESS;
    pitch = p->Pitch ? p->Pitch : p->Width * 4;
    D->AllocW = p->Width;
    D->AllocH = p->Height;
    D->AllocPitch = pitch;
    D->AllocFlags = p->Flags;
    off = (SIZE_T)(p->Height / 2) * pitch + (SIZE_T)(p->Width / 2) * 4;
    va = off + 4 > (SIZE_T)p->MdlPages * PAGE_SIZE ? NULL :
         MwAllocKva(p, mdl);
    if (va == NULL) {
        Unpin(p);
        D->ProbeResult = -14;      /* EFAULT */
        return STATUS_SUCCESS;
    }
    cpu = (volatile ULONG *)(va + off);
    D->GpuVa = p->GpuVa + off;
    D->CpuPa = ((ULONG64)MmGetMdlPfnArray(mdl)[p->MdlPage + (off >> PAGE_SHIFT)] << PAGE_SHIFT) +
               (off & (PAGE_SIZE - 1));
    D->Value = 0x5A000000u | ((ULONG)InterlockedIncrement(&serial) & 0xFFFFFFu);
    D->CpuBefore = *cpu;
    MwCsfProbe(A->Csf, D->GpuVa, D->Value, &o);
    KeMemoryBarrier();
    D->CpuAfter = *cpu;
    Unpin(p);
    D->Pte = o.Pte;
    D->RecPa = o.RecPa;
    D->Control = o.Control;
    D->Done = o.Done;
    D->ProbeResult = o.Result;
    MwLog(A, L"ProbeFound", D->Found);
    MwLog(A, L"ProbeGpuVaLow", (ULONG)D->GpuVa);
    MwLog(A, L"ProbePteLow", (ULONG)D->Pte);
    MwLog(A, L"ProbePteHigh", (ULONG)(D->Pte >> 32));
    MwLog(A, L"ProbeRecPaLow", (ULONG)D->RecPa);
    MwLog(A, L"ProbeRecPaHigh", (ULONG)(D->RecPa >> 32));
    MwLog(A, L"ProbeCpuPaLow", (ULONG)D->CpuPa);
    MwLog(A, L"ProbeCpuPaHigh", (ULONG)(D->CpuPa >> 32));
    MwLog(A, L"ProbeValue", D->Value);
    MwLog(A, L"ProbeCpuBefore", D->CpuBefore);
    MwLog(A, L"ProbeCpuAfter", D->CpuAfter);
    MwLog(A, L"ProbeControl", D->Control);
    MwLog(A, L"ProbeDone", D->Done);
    MwLog(A, L"ProbeResult", (ULONG)D->ProbeResult);
    return STATUS_SUCCESS;
}

void MwPtPublishHook(void *Owner)
{
    MwPtPublish((MW_ADAPTER *)Owner);
}

/* Carry out a present on the CPU. 32-bit pixels only. Both allocations
 * are pinned (DoPresent). */
static void DoPresentPinned(MW_ADAPTER *A, const MW_PRESENT_OP *Op, PMDL SrcMdl, PMDL DstMdl)
{
    PUCHAR dst, src = NULL;
    LONG dstW, dstH, dstPitch, srcPitch = 0, srcW = 0, srcH = 0;
    ULONG n = Op->NumRects ? Op->NumRects : 1;
    ULONG64 t0 = MwTick(), longest = 0;
    UINT rot = 0;
    /* The picture's size in the framebuffer: the firmware's, or a smaller
     * source mode's that the window scales (MwScrW, scanout.c). */
    UINT sw = MwScrW(A), sh = MwScrH(A);
    ULONG dsrc = (MwDualOn(A) && Op->Dst != NULL && (Op->Dst->Flags & MW_ALLOC_PRIMARY))
                     ? MwDualSourceOfAlloc(A, Op->Dst)
                     : 0;

    if (dsrc != 0) {
        /* HdmiExtend: a primary of source 1's (or 2's, RK3588 UsbcDp)
         * goes to that source's framebuffer, unrotated (rotation is
         * source 0's). */
        MW_SRC2 *s2 = MwDualSrc(A, dsrc);
        if (s2->FbVa == NULL) {
            A->PresentSkips++;
            return;
        }
        MwScanXToFb(A, s2);
        dst = s2->FbVa;
        dstW = (LONG)s2->FbW;
        dstH = (LONG)s2->FbH;
        dstPitch = (LONG)s2->FbPitch;
        sw = s2->FbW;
        sh = s2->FbH;
        s2->Blts++;
    } else if (Op->Dst != NULL && (Op->Dst->Flags & MW_ALLOC_PRIMARY) && A->FbVa != NULL) {
        UINT lw, lh;
        A->Hdmi.ToFbFrom = 2;
        MwScanToFb(A);          /* a blt goes to the framebuffer: show it */
        dst = A->FbVa;
        /* Rotated, the rectangles are the desktop's and are clipped to its
         * size; MwRotCopy puts them in the framebuffer. */
        rot = Op->Rotate;
        MwRotLogicalSize(rot, sw, sh, &lw, &lh);
        dstW = (LONG)lw;
        dstH = (LONG)lh;
        dstPitch = (LONG)A->Fb.Pitch;
    } else {
        dst = AllocationVa(Op->Dst, DstMdl);
        if (dst == NULL) {
            A->PresentSkips++;
            return;
        }
        dstW = (LONG)Op->Dst->Width;
        dstH = (LONG)Op->Dst->Height;
        dstPitch = (LONG)(Op->Dst->Pitch ? Op->Dst->Pitch : Op->Dst->Width * 4);
    }
    if (Op->Kind == MW_PRESENT_BLT) {
        src = AllocationVa(Op->Src, SrcMdl);
        if (src == NULL) {
            A->PresentSkips++;
            return;
        }
        srcW = (LONG)Op->Src->Width;
        srcH = (LONG)Op->Src->Height;
        srcPitch = (LONG)(Op->Src->Pitch ? Op->Src->Pitch : Op->Src->Width * 4);
        /* A cached source the GPU drew into: the CPU's caches hold the
         * frame before it (cache.asm). The rows this present reads. */
        if (((Op->Src->Flags & (MW_ALLOC_CACHED | MW_ALLOC_CPU)) == MW_ALLOC_CACHED ||
             (A->Csf != NULL && !(Op->Src->Flags & MW_ALLOC_CPU))) && srcW > 0 && srcH > 0) {
            LONG top = Op->SrcRect.top < 0 ? 0 : Op->SrcRect.top;
            LONG bottom = Op->SrcRect.bottom > srcH ? srcH : Op->SrcRect.bottom;
            if (bottom > top)
                MwDcCleanInvalidate(src + (SIZE_T)top * srcPitch, (SIZE_T)(bottom - top) * srcPitch);
        }
    }

    for (ULONG i = 0; i < n; i++) {
        RECT r = Op->NumRects ? Op->Rects[i] : Op->DstRect;
        LONG dx = Op->SrcRect.left - Op->DstRect.left, dy = Op->SrcRect.top - Op->DstRect.top;

        ClipRect(&r, dstW, dstH);
        if (Op->Kind == MW_PRESENT_BLT) {
            /* Keep the source side inside the source too. */
            if (r.left + dx < 0) r.left = -dx;
            if (r.top + dy < 0) r.top = -dy;
            if (r.right + dx > srcW) r.right = srcW - dx;
            if (r.bottom + dy > srcH) r.bottom = srcH - dy;
        }
        if (r.right <= r.left || r.bottom <= r.top)
            continue;
        if (rot != 0) {
            MW_ROT_RECT l;
            l.Left = r.left;
            l.Top = r.top;
            l.Right = r.right;
            l.Bottom = r.bottom;
            if (Op->Kind == MW_PRESENT_BLT) {
                MwRotCopy(rot, dst, dstPitch, sw, sh, src, srcPitch, dx, dy, &l);
                A->PresentBltBytes += (ULONG64)(l.Right - l.Left) * (ULONG64)(l.Bottom - l.Top) * 4;
            } else {
                MW_ROT_RECT f = MwRotRect(rot, sw, sh, &l);
                for (LONG y = f.Top; y < f.Bottom; y++) {
                    ULONG *d = (ULONG *)(dst + (SIZE_T)y * dstPitch) + f.Left;
                    for (LONG x = 0; x < f.Right - f.Left; x++)
                        d[x] = Op->Color;
                }
            }
            continue;
        }
        if (i == 0 && Op->Kind == MW_PRESENT_BLT)
            (void)PtBefore(A, dst == A->FbVa ? 1 : 2, Op->Src, SrcMdl, src, srcPitch, dst, dstPitch,
                           dst == A->FbVa ? (ULONG64)A->Fb.PhysicAddress.QuadPart : PtPa(Op->Dst, DstMdl),
                           &r, dx, dy);
        for (LONG y = r.top; y < r.bottom; y++) {
            ULONG *d = (ULONG *)(dst + (SIZE_T)y * dstPitch) + r.left;
            if (Op->Kind == MW_PRESENT_BLT) {
                const ULONG *s = (const ULONG *)(src + (SIZE_T)(y + dy) * srcPitch) + r.left + dx;
                RtlCopyMemory(d, s, (SIZE_T)(r.right - r.left) * 4);
                A->PresentBltBytes += (ULONG64)(r.right - r.left) * 4;
            } else {
                for (LONG x = 0; x < r.right - r.left; x++)
                    d[x] = Op->Color;
            }
        }
        if (i == 0 && Op->Kind == MW_PRESENT_BLT)
            PtAfter(A, dst, dstPitch, &r);
    }
    if (Op->Kind == MW_PRESENT_BLT)
        A->PresentBlts++;
    else
        A->PresentFills++;
    if (rot != 0)
        A->RotPresents++;
    MwTickAdd(&A->PresentBltTicks, &longest, t0);
}

/* The allocations are the ones DxgkDdiPresent saw only if they are still
 * in the list with the same number: dxgkrnl can destroy either before the
 * present's DMA buffer is submitted, and the structure is freed then. */
static void DoPresent(MW_ADAPTER *A, const MW_PRESENT_OP *Op)
{
    PMDL srcMdl = NULL, dstMdl = NULL;
    BOOLEAN src = FALSE, dst = FALSE;
    BOOLEAN needSrc = (BOOLEAN)(Op->Kind == MW_PRESENT_BLT && Op->Src != NULL);

    if (Op->Dst != NULL)
        dst = AllocPin(A, Op->Dst, Op->DstSerial, &dstMdl);
    if (needSrc)
        src = AllocPin(A, Op->Src, Op->SrcSerial, &srcMdl);
    if ((Op->Dst != NULL && !dst) || (needSrc && !src) ||
        (Op->Kind == MW_PRESENT_BLT && Op->Src == NULL)) {
        A->PresentGone++;
        A->PresentSkips++;
    } else {
        DoPresentPinned(A, Op, srcMdl, dstMdl);
    }
    if (src)
        Unpin(Op->Src);
    if (dst)
        Unpin(Op->Dst);
}

NTSTATUS APIENTRY MwPatch(IN_CONST_HANDLE hAdapter, const DXGKARG_PATCH *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;

    /* Nothing to patch; record where VidMm put the first allocation. */
    a->Patches++;
    a->PatchAllocations = Arg->AllocationListSize;
    a->PatchPatchLocations = Arg->PatchLocationListSubmissionLength;
    if (Arg->AllocationListSize != 0 && Arg->pAllocationList != NULL) {
        a->PatchSegment0 = Arg->pAllocationList[0].SegmentId;
        a->PatchAddress0 = (ULONG64)Arg->pAllocationList[0].PhysicalAddress.QuadPart;
    }
    return STATUS_SUCCESS;
}

/* ---- the queue, at interrupt level ---- */

static void NotifyCompleted(MW_ADAPTER *A, ULONG Fence)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};

    n.InterruptType = DXGK_INTERRUPT_DMA_COMPLETED;
    n.DmaCompleted.SubmissionFenceId = Fence;
    n.DmaCompleted.NodeOrdinal = 0;
    n.DmaCompleted.EngineOrdinal = 0;
    MwRing(MW_RING_DMA_DONE, 0, Fence);
    A->Dxgk.DxgkCbNotifyInterrupt(A->Dxgk.DeviceHandle, &n);
    A->LastNotifiedFence = Fence;
    A->LastNotifiedNode = 0;
    A->LastCompletedFence = Fence;
    A->LastDoneTick = MwTick();
    A->Node0Notifies++;
    for (ULONG i = 0; i < MW_SUB_LOG; i++)
        if (A->SubLog[i].Fence == Fence && A->SubLog[i].DoneTick == 0)
            A->SubLog[i].DoneTick = A->LastDoneTick;
    A->NeedDpc = TRUE;
    (void)InterlockedCompareExchange64(&A->NotifyTick, (LONG64)MwTick(), 0);
}

/* Fence A was submitted before fence B (fences increase, and wrap). */
static BOOLEAN FenceBefore(ULONG A, ULONG B)
{
    return (LONG)(A - B) < 0;
}

/* Answer the waiting preemption request: nothing is running. Submissions
 * from before the request go back to the scheduler, which resubmits them
 * with new fences; one that ran part way leaves where it got to in its
 * context. Later submissions stay queued. */
static void FinishPreempt(MW_ADAPTER *A)
{
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};

    while (A->QCount != 0) {
        MW_SUBMISSION *s = &A->Queue[A->QHead];

        if (!FenceBefore(s->FenceId, A->PreemptFence))
            break;
        if (s->Next < s->Count && (s->Next != 0 || s->ResumeTail != 0)) {
            MW_CONTEXT *c = s->Ctx;
            if (c != NULL) {
                c->ResumeValid = TRUE;
                c->ResumeGen = A->ResetGen;
                c->ResumeCount = s->Count;
                c->ResumeNext = s->Next;
                c->ResumeTail = s->ResumeTail;
                RtlCopyMemory(c->ResumeCommands, s->Commands, s->Count * sizeof(MW_COMMAND));
            } else {
                A->ResumeLost++;
            }
        }
        A->QHead = (A->QHead + 1) % MW_QUEUE_DEPTH;
        A->QCount--;
        A->PreemptDropped++;
    }
    n.InterruptType = DXGK_INTERRUPT_DMA_PREEMPTED;
    n.DmaPreempted.PreemptionFenceId = A->PreemptFence;
    n.DmaPreempted.LastCompletedFenceId = A->LastCompletedFence;
    n.DmaPreempted.NodeOrdinal = 0;
    n.DmaPreempted.EngineOrdinal = 0;
    MwRing(MW_RING_PREEMPTED, 0, A->PreemptFence);
    A->Dxgk.DxgkCbNotifyInterrupt(A->Dxgk.DeviceHandle, &n);
    A->PreemptAnswered++;
    A->PreemptPending = FALSE;
    MwTickAdd(&A->PreemptTicks, &A->PreemptMaxTicks, A->PreemptTick);
    A->NeedDpc = TRUE;
}

/* Start the next job chain, completing every submission that has none left
 * and answering a preemption request when nothing is running. Called with
 * the queue owned (interrupt level). */
static void Kick(MW_ADAPTER *A)
{
    while (!A->Running && A->QCount != 0) {
        MW_SUBMISSION *s = &A->Queue[A->QHead];

        if (!A->GpuUp || s->Next >= s->Count) {
            if (s->Count != 0 && s->SubmitTick != 0)
                Sample(A, MwTick() - s->SubmitTick, &A->FenceCount, &A->FenceTicks, &A->FenceMaxTicks,
                       A->FenceHist);
            NotifyCompleted(A, s->FenceId);
            A->QHead = (A->QHead + 1) % MW_QUEUE_DEPTH;
            A->QCount--;
            continue;
        }
        if (A->PreemptPending && A->Slice != 0) {
            /* Nothing is running: answer before anything else starts. */
            if (FenceBefore(s->FenceId, A->PreemptFence) && s->Next != 0 && s->ResumeTail == 0)
                A->StopsAtBoundary++;
            FinishPreempt(A);
            continue;
        }
        /* No chain runs: a clock change asked for is written here, before
         * the next one starts (gpuclk_calc.h). */
        MwGpuClkBetweenChains(A);
        const MW_COMMAND *c = &s->Commands[s->Next++];
        ULONG64 jc = s->ResumeTail != 0 ? s->ResumeTail : c->Jc;
        s->ResumeTail = 0;
        if (!s->Started) {
            s->Started = TRUE;
            if (s->SubmitTick != 0) {
                A->WaitCount++;
                MwTickAdd(&A->WaitTicks, &A->WaitMaxTicks, s->SubmitTick);
                if (s->BehindOther) {
                    ULONG64 ignored = 0;
                    A->WaitOtherCount++;
                    MwTickAdd(&ignored, &A->WaitOtherMaxTicks, s->SubmitTick);
                }
            }
        }
        A->RunningSlot = c->Slot;
        A->RunningCtx = s->Ctx;
        A->RunningFlag = (A->ChainFlag++ & 1) != 0;
        A->StopAsked = FALSE;
        A->Running = TRUE;
        A->JobStart = KeQueryInterruptTime();
        A->JobStartTick = MwTick();
        /* A bubble: this chain could have started when the last one ended. */
        if (A->LastJobEndTick != 0 && s->SubmitTick != 0 && s->SubmitTick <= A->LastJobEndTick)
            Sample(A, A->JobStartTick - A->LastJobEndTick, &A->GapCount, &A->GapTicks, &A->GapMaxTicks,
                   A->GapHist);
        A->LastJobEndTick = 0;
        (void)MkJobTakeStatus(&A->Gpu, c->Slot);
        InterlockedExchange(&A->Gpu.MmuIrqStatus, 0);
        MkJobStart(&A->Gpu, c->Slot, jc, A->RunningFlag);
    }
    /* TimeSlice 0 answers here only: the queue has drained, every DMA
     * buffer ran to its end and was notified complete, so the answer hands
     * nothing back and nothing is resubmitted (dxgkrnl submits nothing on
     * the node while its preemption packet waits). */
    if (!A->Running && A->PreemptPending)
        FinishPreempt(A);
    if (!A->Running)
        MwGpuClkBetweenChains(A);
}

/* With a preemption request waiting: soft-stop the running chain once it
 * has run for TimeSlice ms, so a chain just started or resumed always gets
 * that long. Vertex/tiler chains (slot 1) are short and are let finish;
 * the request is answered at the chain boundary. */
static void MaybeStop(MW_ADAPTER *A)
{
    ULONG64 now;

    if (!A->PreemptPending || !A->Running || A->Slice == 0)
        return;
    now = KeQueryInterruptTime();
    if (A->StopAsked) {
        if (!A->StopSlowSeen && (now - A->StopAskedAt) / 10000 > MW_STOP_SLOW_MS) {
            A->StopSlowSeen = TRUE;
            A->StopSlow++;
        }
        return;
    }
    if (A->RunningSlot != 0 || (now - A->JobStart) / 10000 < A->Slice)
        return;
    if (A->QCount == 0 || !FenceBefore(A->Queue[A->QHead].FenceId, A->PreemptFence))
        return;
    MkJobSoftStop(&A->Gpu, A->RunningSlot, A->RunningFlag);
    A->StopAsked = TRUE;
    A->StopSlowSeen = FALSE;
    A->StopAskedAt = now;
    A->SoftStops++;
}

/* Collect the running chain's outcome. TRUE if it finished, either way, or
 * stopped. */
static BOOLEAN Reap(MW_ADAPTER *A, BOOLEAN CheckTimeout)
{
    MK_GPU *gpu = &A->Gpu;
    ULONG slot = A->RunningSlot;
    ULONG bits;
    BOOLEAN failed;

    if (!A->Running)
        return FALSE;
    bits = MkJobTakeStatus(gpu, slot);
    if (bits & (1u << (16 + slot)) || gpu->MmuIrqStatus != 0) {
        A->LastJsStatus = MkJobSlotStatus(gpu, slot);
        failed = TRUE;
        if (A->LastJsStatus == JS_STATUS_STOPPED && gpu->MmuIrqStatus == 0) {
            if (!A->StopAsked) {
                A->StopUnasked++;
            } else {
                /* kbase (kbase_job_done): a soft-stopped chain has JS_HEAD
                 * equal to JS_TAIL; if not, it was wrongly marked stopped
                 * and is not to be resumed. */
                ULONG64 tail = MkJobTail(gpu, slot), head = MkJobHead(gpu, slot);
                if (tail == 0 || tail != head) {
                    A->StopBadTail++;
                } else {
                    MW_SUBMISSION *s = &A->Queue[A->QHead];
                    JobEnded(A, MW_PERF_JOB_STOPPED | JS_STATUS_STOPPED, CheckTimeout);
                    A->Running = FALSE;
                    A->StopAsked = FALSE;
                    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->JobStartTick);
                    A->StopsTaken++;
                    s->Next--;              /* this chain again, from its tail */
                    s->ResumeTail = tail;
                    return TRUE;
                }
            }
        }
    } else if (bits & (1u << slot)) {
        if (A->StopAsked)
            A->StopsRacedDone++;
        failed = FALSE;
    } else if (CheckTimeout && (KeQueryInterruptTime() - A->JobStart) / 10000 > MW_JOB_TIMEOUT_MS) {
        A->LastJsStatus = MkJobSlotStatus(gpu, slot);
        MkJobHardStop(gpu, slot);
        A->JobsTimedOut++;
        failed = TRUE;
    } else {
        return FALSE;
    }

    JobEnded(A, failed ? MW_PERF_JOB_FAILED | (A->LastJsStatus & 0xFF) : JS_STATUS_DONE, CheckTimeout);
    A->Running = FALSE;
    A->StopAsked = FALSE;
    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->JobStartTick);
    if (!failed) {
        A->JobsDone++;
        return TRUE;
    }
    /* A fault leaves the address space stopped: start the GPU over, and
     * drop the rest of this submission (its later chains depend on it). */
    A->JobsFailed++;
    /* Above 600 MHz a fault may be the clock: back to 594 MHz first. */
    MwGpuClkFallback(A);
    A->LastFaultStatus = gpu->LastMmuFault;
    A->LastFaultAddress = gpu->LastFaultAddress;
    A->Queue[A->QHead].Next = A->Queue[A->QHead].Count;
    A->Queue[A->QHead].ResumeTail = 0;
    gpu->Resets++;
    if (!MkGpuBringup(gpu))
        A->GpuUp = FALSE;
    return TRUE;
}

/* From the ISR, after MkIsr has collected the status. */
BOOLEAN MwJobInterrupt(MW_ADAPTER *A)
{
    if (Reap(A, FALSE))
        Kick(A);
    if (A->NeedDpc) {
        A->NeedDpc = FALSE;
        A->Dxgk.DxgkCbQueueDpc(A->Dxgk.DeviceHandle);
    }
    return TRUE;
}

typedef struct {
    MW_ADAPTER *A;
    const MW_SUBMISSION *New;
    NTSTATUS Status;
} MW_SYNC;

static BOOLEAN SyncSubmit(PVOID Context)
{
    MW_SYNC *s = (MW_SYNC *)Context;
    MW_ADAPTER *a = s->A;

    if (a->QCount == MW_QUEUE_DEPTH) {
        s->Status = STATUS_GRAPHICS_INSUFFICIENT_DMA_BUFFER;
        return FALSE;
    }
    MW_SUBMISSION *q = &a->Queue[(a->QHead + a->QCount) % MW_QUEUE_DEPTH];
    MW_CONTEXT *c = s->New->Ctx;

    a->Submissions++;
    a->LastSubmitTick = MwTick();
    a->QueueDepthSum += a->QCount;
    if (a->QCount > a->QueueDepthMax)
        a->QueueDepthMax = a->QCount;

    *q = *s->New;
    q->BehindOther = a->Running && a->RunningCtx != c;
    /* The resubmission of a submission preempted part way: the context's
     * next one, with the same commands. Anything else and the saved point
     * is dropped. */
    if (c != NULL && c->ResumeValid) {
        BOOLEAN same = c->ResumeGen == a->ResetGen && c->ResumeCount == q->Count &&
                       c->ResumeNext < q->Count;
        for (ULONG i = 0; same && i < q->Count; i++)
            same = c->ResumeCommands[i].Slot == q->Commands[i].Slot &&
                   c->ResumeCommands[i].Jc == q->Commands[i].Jc;
        c->ResumeValid = FALSE;
        if (same) {
            q->Next = c->ResumeNext;
            q->ResumeTail = c->ResumeTail;
            a->Resumes++;
        } else {
            a->ResumeMismatch++;
        }
    }
    a->QCount++;
    a->LastSubmittedFence = s->New->FenceId;
    {
        MW_SUB_REC *r = &a->SubLog[a->SubLogNext++ % MW_SUB_LOG];
        r->Fence = s->New->FenceId;
        r->Info = s->New->Info;
        r->SubmitTick = a->LastSubmitTick;
        r->DoneTick = 0;
    }
    Kick(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    s->Status = STATUS_SUCCESS;
    return TRUE;
}

static BOOLEAN SyncPoll(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;

    a->PollRuns++;
    a->LastPollTick = MwTick();
    if (Reap(a, TRUE))
        Kick(a);
    MaybeStop(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return a->QCount != 0 || a->PreemptPending;
}

static BOOLEAN Synchronize(MW_ADAPTER *A, PKSYNCHRONIZE_ROUTINE Routine, PVOID Context)
{
    BOOLEAN ret = FALSE;
    NTSTATUS st = A->Dxgk.DxgkCbSynchronizeExecution(A->Dxgk.DeviceHandle, Routine, Context, 0, &ret);
    return NT_SUCCESS(st) && ret;
}

/* The fallback for interrupts that never arrive, and the job timeout. */
static VOID PollDpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    if (a->Stopping) {
        InterlockedExchange(&a->PollArmed, 0);
        return;
    }
    if (Synchronize(a, SyncPoll, a)) {
        MwArmPoll(a);
        return;
    }
    /* Idle. A submission that raced with this saw PollArmed set and did
     * not arm the timer, so look once more after letting go. */
    InterlockedExchange(&a->PollArmed, 0);
    KeMemoryBarrier();
    if ((a->QCount != 0 || a->PreemptPending) && InterlockedExchange(&a->PollArmed, 1) == 0)
        MwArmPoll(a);
}

void MwArmPoll(MW_ADAPTER *A)
{
    LARGE_INTEGER due;
    due.QuadPart = -10000LL * (A->PollMs != 0 ? A->PollMs : MW_POLL_MS);
    KeSetTimer(&A->PollTimer, due, &A->PollDpc);
}

/* ---- VSync, emulated ---- */

static BOOLEAN SyncVsync(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    DXGKARGCB_NOTIFY_INTERRUPT_DATA n = {0};
    ULONG tgt;

    /* HdmiExtend: source 0's target only while source 0 has a path. */
    if (!MwDualOn(a) || a->PathActive) {
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n.CrtcVsync.VidPnTargetId = a->Hdmi.ActiveTarget;     /* 0 unless HdmiHpd moved VP0 to HDMI */
        /* The flip this vsync completes: the one whose pixels are shown. */
        n.CrtcVsync.PhysicalAddress = a->CopyThread != NULL ? a->ShownAddr : a->ScanAddr;
        MwRing(MW_RING_VSYNC, n.CrtcVsync.VidPnTargetId, (ULONG64)n.CrtcVsync.PhysicalAddress.QuadPart);
        a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n);
        /* HdmiDuplicate: the same vsync, the same flip, on the clone's
         * second target, as two CRTCs would raise it (dual_calc.h
         * MwCloneVsyncTarget). CloneTgt is set before Clone goes TRUE. */
        tgt = MwCloneVsyncTarget(a->Hdmi.Clone, a->Hdmi.CloneTgt, n.CrtcVsync.VidPnTargetId, a->Hdmi.S2.Active,
                                 a->Hdmi.S2.Target, a->Hdmi.Children);
        if (tgt != MW_DUAL_NONE) {
            n.CrtcVsync.VidPnTargetId = tgt;
            MwRing(MW_RING_VSYNC, tgt, (ULONG64)n.CrtcVsync.PhysicalAddress.QuadPart);
            a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n);
            a->Hdmi.CloneVsyncs++;
        }
    }
    /* And source 1's target, from the same emulated tick (hpd.c). */
    /* Target read once, then checked (dual_calc.h MwDualVsyncTarget):
     * DualBind may be unbinding the source on another processor. */
    tgt = MwDualOn(a) ? MwDualVsyncTarget(a->Hdmi.S2.Active, a->Hdmi.S2.Target, a->Hdmi.Children) : MW_DUAL_NONE;
    if (tgt != MW_DUAL_NONE) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA n2 = {0};
        n2.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n2.CrtcVsync.VidPnTargetId = tgt;
        n2.CrtcVsync.PhysicalAddress = a->Hdmi.S2.ShownAddr;
        MwRing(MW_RING_VSYNC, n2.CrtcVsync.VidPnTargetId, (ULONG64)n2.CrtcVsync.PhysicalAddress.QuadPart);
        a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n2);
    }
    /* RK3588 UsbcDp next to HdmiExtend: source 2's target too. */
    tgt = MwDualOn(a) && a->Hdmi.Sources3
              ? MwDualVsyncTarget(a->Hdmi.S3.Active, a->Hdmi.S3.Target, a->Hdmi.Children)
              : MW_DUAL_NONE;
    if (tgt != MW_DUAL_NONE) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA n3 = {0};
        n3.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n3.CrtcVsync.VidPnTargetId = tgt;
        n3.CrtcVsync.PhysicalAddress = a->Hdmi.S3.ShownAddr;
        MwRing(MW_RING_VSYNC, n3.CrtcVsync.VidPnTargetId, (ULONG64)n3.CrtcVsync.PhysicalAddress.QuadPart);
        a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n3);
    }
    return TRUE;
}

/* How far the flip copy has to turn a primary, in degrees (rotate.h).
 *
 * dxgkrnl creates primaries with the panel's own, non-rotated dimensions,
 * and DWM draws its desktop into them already rotated: such a flip is
 * shown as it is, scanned out or copied, at 0 degrees, as before rotation
 * existed. A primary of the rotated size (the panel's width and height
 * exchanged) cannot be the panel's picture as it stands: it is the desktop
 * the right way up, and on a 90 or 270 degree path it is turned here. At
 * 180 degrees the size says nothing, so the RotateFlips setting decides:
 * off (the default) trusts DWM to have turned it.
 *
 * Any IRQL; reads only. */
UINT MwFlipDegrees(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    UINT deg = A->RotDeg, sw = MwScrW(A), sh = MwScrH(A);

    if (deg == 0 || P == NULL)
        return 0;
    if (deg == 90 || deg == 270)
        return (P->Width == sh && P->Height == sw && P->Width != P->Height) ? deg : 0;
    return (A->RotateFlips && P->Width == sw && P->Height == sh) ? deg : 0;
}

/* The primary just made current, to the framebuffer: there is no scanout
 * engine pointed at our allocations, so a flip is a CPU copy. Only when the
 * primary changes, not on every vsync. */
static void ShowPrimary(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    PUCHAR src;
    ULONG w, h, pitch;
    ULONG64 t0 = MwTick();
    UINT sw = MwScrW(A), sh = MwScrH(A);

    if (A->FbVa == NULL || P->Mdl == NULL || A->Hdmi.Hold) {
        A->FlipCopySkips++;     /* Hold: HdmiDiag 2 keeps its test pattern on the screen */
        return;
    }
    src = MwAllocKva(P, P->Mdl);
    if (src == NULL) {
        A->FlipCopySkips++;
        return;
    }
    /* The kernel's view of the primary is a cached mapping
     * (MwAllocKva), and the GPU writes memory behind the
     * CPU's caches (no coherency on the RK3588 or RK3576). Lines the last
     * copy left in the caches would be read again instead of this frame:
     * stale 64-byte blocks where the picture changes (the Start menu on
     * the 4M, 2026-12-16). Out of the caches first, as the blt present
     * does for a cached source. A primary only the CPU writes has nothing
     * to lose. */
    if (A->Csf != NULL && !(P->Flags & MW_ALLOC_CPU) && P->Size != 0) {
        SIZE_T len = P->Size;
        if (P->MdlPages != 0 && len > ((SIZE_T)P->MdlPages << PAGE_SHIFT))
            len = (SIZE_T)P->MdlPages << PAGE_SHIFT;
        MwDcCleanInvalidate(src, len);
    }
    {
        UINT deg = MwFlipDegrees(A, P);
        if (deg != 0) {
            MW_ROT_RECT l;
            ULONG rp = P->Pitch ? P->Pitch : P->Width * 4;
            l.Left = 0;
            l.Top = 0;
            l.Right = (long)P->Width;
            l.Bottom = (long)P->Height;
            if (rp < P->Width * 4 || (SIZE_T)rp * P->Height > P->Size) {
                A->FlipCopySkips++;
                return;
            }
            MwRotCopy(deg, A->FbVa, (long)A->Fb.Pitch, sw, sh, src, (long)rp, 0, 0, &l);
            MwHpdCloneCopy(A, P, src);      /* HdmiDuplicate's second display */
            A->RotFlipCopies++;
            A->FlipCopies++;
            A->LastPath = 3;
            MwTickAdd(&A->FlipCopyTicks, &A->FlipCopyMaxTicks, t0);
            return;
        }
    }
    /* A smaller source mode's primary lands in the top left corner, which
     * is what the window scales up (scanout.c). */
    w = min(P->Width ? P->Width : sw, sw);
    h = min(P->Height ? P->Height : sh, sh);
    pitch = P->Pitch ? P->Pitch : w * 4;
    {
        RECT r = {0, 0, (LONG)w, (LONG)h};
        ULONG nz;

        /* On a CSF Mali (docs/G610-M4.md): PresentGpuFlush 1 cleans the
         * GPU's caches before every flip copy. Without it, a black source
         * is cleaned and sampled again (PtFlushTried, PtFlushLit), the
         * first 16 times: lit after it means the frame sat in the GPU's L2. */
        if (A->Csf != NULL && A->PresentGpuFlush && !NT_SUCCESS(MwCsfFlushCaches(A->Csf)))
            A->Pt.FlushFailed++;
        nz = PtBefore(A, 3, P, P->Mdl, src, (LONG)pitch, A->FbVa, (LONG)A->Fb.Pitch,
                      (ULONG64)A->Fb.PhysicAddress.QuadPart, &r, 0, 0);
        if (nz == 0 && A->Csf != NULL && A->Pt.FlushTried < 16) {
            A->Pt.FlushTried++;
            if (!NT_SUCCESS(MwCsfFlushCaches(A->Csf)))
                A->Pt.FlushFailed++;
            else if (PtNonZero(src, (LONG)pitch, 0, (LONG)w, (LONG)h / 2) != 0)
                A->Pt.FlushLit++;
        }
        for (ULONG y = 0; y < h; y++)
            RtlCopyMemory(A->FbVa + (SIZE_T)y * A->Fb.Pitch, src + (SIZE_T)y * pitch, (SIZE_T)w * 4);
        PtAfter(A, A->FbVa, (LONG)A->Fb.Pitch, &r);
    }
    MwHpdCloneCopy(A, P, src);              /* HdmiDuplicate's second display */
    A->FlipCopies++;
    A->LastPath = 2;
    MwTickAdd(&A->FlipCopyTicks, &A->FlipCopyMaxTicks, t0);
}

static VOID VsyncDpc(PKDPC Dpc, PVOID Context, PVOID Arg1, PVOID Arg2)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    MW_ALLOCATION *p;
    UNREFERENCED_PARAMETER(Dpc);
    UNREFERENCED_PARAMETER(Arg1);
    UNREFERENCED_PARAMETER(Arg2);

    if (a->Stopping || !a->VsyncOn)
        return;
    /* The period the timer really keeps, which is the most flips a second
     * there can be. */
    if (a->LastVsyncTick != 0)
        MwTickAdd(&a->VsyncTicks, &a->VsyncGapMaxTicks, a->LastVsyncTick);
    a->LastVsyncTick = MwTick();
    p = a->ScanAlloc;
    /* Compare flips, not allocations. On the TaishanPi 3M the compositor
     * flipped 71 times and one frame reached the framebuffer: it flips to
     * the same primary again and again, with new pixels in it. */
    if (a->CopyThread != NULL) {
        LONG seq = a->FlipSeq;
        if (seq != a->ShownSeq) {
            if (InterlockedCompareExchange(&a->CopyBusy, 1, 0) == 0) {
                if (p != NULL && a->SourceVisible) {
                    KeSetEvent(&a->CopyEvent, IO_NO_INCREMENT, FALSE);
                } else {
                    /* Nothing to copy: the flip is done as it is. */
                    a->ShownAddr = a->ScanAddr;
                    a->ShownSeq = seq;
                    InterlockedExchange(&a->CopyBusy, 0);
                }
            } else {
                a->CopyDeferred++;      /* the previous frame is still being copied */
            }
        }
    } else {
        LONG seq = a->FlipSeq;
        if (p != NULL && seq != a->ShownSeq && a->SourceVisible) {
            ULONG64 flipped = a->FlipTick;
            ShowPrimary(a, p);
            a->ShownAlloc = p;
            a->ShownFlipTick = flipped;
            a->ShownSeq = seq;
            /* How long the flip waited for this vsync, copy included. */
            if (flipped != 0)
                MwTickAdd(&a->FlipWaitTicks, &a->FlipWaitMaxTicks, flipped);
        }
    }
    /* Flip to the vsync that reports it, either path: for a scanned-out
     * flip the wait for the tick, for a copied one the copy as well. */
    {
        LONG shown = a->ShownSeq;
        if (shown != a->ReportedSeq) {
            ULONG64 ft = a->ShownFlipTick;
            a->ReportedSeq = shown;
            if (ft != 0) {
                MwTickAdd(&a->FlipShowTicks, &a->FlipShowMaxTicks, ft);
                a->FlipShows++;
            }
        }
    }
    /* HdmiExtend: source 1's flip, if it was not scanned out at once, to
     * the copy thread; without a primary, or invisible, it is done as it is.
     * Without the copy thread it is shown as it stands (a copy takes
     * CopyLock, which a DPC cannot). */
    for (ULONG x = 1; MwDualOn(a) && x <= (a->Hdmi.Sources3 ? 2u : 1u); x++) {
        MW_SRC2 *s2 = x == 1 ? &a->Hdmi.S2 : &a->Hdmi.S3;
        LONG seq = s2->FlipSeq;
        if (!s2->Active)
            continue;
        if (seq != s2->ShownSeq) {
            if (s2->ScanAlloc != NULL && s2->Visible && a->CopyThread != NULL) {
                if (InterlockedCompareExchange(&s2->CopyBusy, 1, 0) == 0)
                    KeSetEvent(&a->CopyEvent, IO_NO_INCREMENT, FALSE);
            } else {
                s2->ShownAddr = s2->ScanAddr;
                InterlockedExchange(&s2->ShownSeq, seq);
            }
        }
        s2->Vsyncs++;
    }
    /* An IOMMU fault turns scan-out off (scanout.c); look every 8th tick. */
    if ((a->Vsyncs & 7) == 0)
        MwScanCheck(a);
    a->Vsyncs++;
    if (Synchronize(a, SyncVsync, a))
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
}

/* The period the emulated vsync should keep now (vsync_calc.h). */
static LONGLONG VsyncWant(const MW_ADAPTER *A)
{
    return (LONGLONG)MwVsyncChoose(A->Hdmi.Switch, A->Hdmi.RefNum, A->Hdmi.RefDen, A->TimingPixelRate,
                                   A->TimingTotalW, A->TimingTotalH);
}

/* VsyncTimer 1: the high-resolution timer, one shot at a time, each tick
 * aimed at Base + n periods of interrupt time. A periodic ExSetTimer
 * counted each period from when the last tick fired, which is up to a
 * clock interrupt late: on the board it kept 17.04 ms for a 16.67 ms
 * period. Here a late tick does not move the next one. */
static void VsyncExNext(MW_ADAPTER *A)
{
    EXT_SET_PARAMETERS sp;
    LONGLONG p = A->VsyncArmed, now = (LONGLONG)KeQueryInterruptTime(), due;

    if (p <= 0)
        return;
    A->VsyncN++;
    due = A->VsyncBase + A->VsyncN * p;
    if (due <= now) {
        /* Missed one or more (a debugger, a long DPC): next one ahead. */
        A->VsyncN = (now - A->VsyncBase) / p + 1;
        due = A->VsyncBase + A->VsyncN * p;
        A->VsyncLate++;
    }
    ExInitializeSetTimerParameters(&sp);
    ExSetTimer(A->VsyncEx, -(due - now), 0, &sp);
}

/* (Re)arm at the mode's period, the first tick one period from now.
 * FALSE when it is not in use. */
static BOOLEAN VsyncExArm(MW_ADAPTER *A)
{
    LONGLONG p;

    if (A->VsyncMode == 0 || A->VsyncEx == NULL)
        return FALSE;
    p = VsyncWant(A);
    A->VsyncBase = (LONGLONG)KeQueryInterruptTime();
    A->VsyncN = 0;
    InterlockedExchange64(&A->VsyncArmed, p);
    InterlockedIncrement(&A->VsyncRearms);
    MwLog(A, L"VsyncPeriod100ns", (ULONG)p);
    VsyncExNext(A);
    return TRUE;
}

/* Cancels it and waits for a callback already running (PASSIVE_LEVEL in
 * MwCommandStop; from ControlInterrupt only the cancel). */
static void VsyncExCancel(MW_ADAPTER *A)
{
    if (A->VsyncEx == NULL)
        return;
    /* Armed 0 first: a callback running now then sets no next tick. */
    InterlockedExchange64(&A->VsyncArmed, 0);
    ExCancelTimer(A->VsyncEx, NULL);
    if (KeGetCurrentIrql() == PASSIVE_LEVEL) {
        LARGE_INTEGER ms;
        ms.QuadPart = -10000;
        while (A->VsyncInCb != 0)
            KeDelayExecutionThread(KernelMode, FALSE, &ms);
        ExCancelTimer(A->VsyncEx, NULL);
    }
}

/* The high-resolution timer's tick, at DISPATCH_LEVEL: the same work as
 * the KTIMER's DPC, then the next tick. Every 64th tick it looks whether
 * the mode's period changed (a mode set does not turn the interrupt off
 * and on). */
static VOID VsyncExCallback(PEX_TIMER Timer, PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    UNREFERENCED_PARAMETER(Timer);

    InterlockedIncrement(&a->VsyncInCb);
    if (!a->Stopping && a->VsyncOn && a->VsyncArmed != 0) {
        VsyncDpc(NULL, a, NULL, NULL);
        if ((a->Vsyncs & 63) == 0 && MwVsyncRearm((mwv_u64)a->VsyncArmed, (mwv_u64)VsyncWant(a)))
            (void)VsyncExArm(a);
        else
            VsyncExNext(a);
    }
    InterlockedDecrement(&a->VsyncInCb);
}

/* Copies the current primary to the framebuffer when the vsync DPC asks,
 * and then lets the next vsync report that flip. It reads which primary
 * under CopyLock, so an allocation freed meanwhile is not touched. */
static VOID CopyThread(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;
    KAFFINITY big = (KAFFINITY)0xF0 & KeQueryActiveProcessors();

    /* The Cortex-A72 cores are 4 to 7 on the RK3576. */
    if (big != 0)
        KeSetSystemAffinityThreadEx(big);
    KeSetPriorityThread(KeGetCurrentThread(), 15);
    for (;;) {
        KeWaitForSingleObject(&a->CopyEvent, Executive, KernelMode, FALSE, NULL);
        if (a->CopyStop)
            break;
        ExAcquireFastMutex(&a->CopyLock);
        /* HdmiExtend wakes this thread for source 1 too: source 0's copy only
         * when the vsync DPC asked for it (CopyBusy). Without HdmiExtend
         * every wake is source 0's, as it always was. */
        if (!MwDualOn(a) || a->CopyBusy) {
            LONG seq = a->FlipSeq;
            MW_ALLOCATION *p = a->ScanAlloc;
            PHYSICAL_ADDRESS addr = a->ScanAddr;
            ULONG64 flipped = a->FlipTick;

            if (MwScanUsable(a, p)) {
                /* The display controller reads it; a flip that raced the
                 * switch is put right here. */
                if (!a->ScanShowing)
                    MwScanFlip(a, p);
                a->LastPath = 1;
            } else if (p != NULL && a->SourceVisible && !a->Stopping) {
                ShowPrimary(a, p);
                a->Hdmi.ToFbFrom = 3;
                MwScanToFb(a);
            }
            a->ShownAlloc = p;
            a->ShownAddr = addr;
            a->ShownFlipTick = flipped;
            a->ShownSeq = seq;
            if (flipped != 0)
                MwTickAdd(&a->FlipWaitTicks, &a->FlipWaitMaxTicks, flipped);
        }
        if (MwDualOn(a) && (a->Hdmi.S2.CopyBusy || (a->Hdmi.Sources3 && a->Hdmi.S3.CopyBusy)))
            MwDualCopy(a);
        ExReleaseFastMutex(&a->CopyLock);
        InterlockedExchange(&a->CopyBusy, 0);
        if (MwDualOn(a)) {
            InterlockedExchange(&a->Hdmi.S2.CopyBusy, 0);
            InterlockedExchange(&a->Hdmi.S3.CopyBusy, 0);
        }
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

/* An allocation is going away or losing its pages: the copy thread must
 * not be reading it, and must not pick it up afterwards. */
void MwCopyForget(MW_ADAPTER *A, MW_ALLOCATION *Alloc, BOOLEAN Freed)
{
    ExAcquireFastMutex(&A->CopyLock);
    if (Freed) {
        InterlockedCompareExchangePointer((PVOID volatile *)&A->ScanAlloc, NULL, Alloc);
        if (A->ShownAlloc == Alloc)
            A->ShownAlloc = NULL;
        /* HdmiExtend's source 1; NULL without it. */
        InterlockedCompareExchangePointer((PVOID volatile *)&A->Hdmi.S2.ScanAlloc, NULL, Alloc);
        InterlockedCompareExchangePointer((PVOID volatile *)&A->Hdmi.S3.ScanAlloc, NULL, Alloc);
    } else {
        /* Mdl = NULL, once the presents copying from it are done; under
         * CopyLock still, for the copy thread. */
        MwAllocNoPages(A, Alloc);
    }
    ExReleaseFastMutex(&A->CopyLock);
}

void MwCommandInit(MW_ADAPTER *A)
{
    HANDLE h;
    OBJECT_ATTRIBUTES oa;

    A->Stopping = FALSE;
    ExInitializeFastMutex(&A->CopyLock);
    KeInitializeSpinLock(&A->LiveLock);
    InitializeListHead(&A->LiveAllocs);
    KeInitializeEvent(&A->CopyEvent, SynchronizationEvent, FALSE);
    A->CopyStop = FALSE;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    if (NT_SUCCESS(PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, CopyThread, A))) {
        if (!NT_SUCCESS(ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode,
                                                  (PVOID *)&A->CopyThread, NULL)))
            A->CopyThread = NULL;       /* it runs, idle; the DPC copies */
        ZwClose(h);
    }
    KeInitializeTimer(&A->PollTimer);
    KeInitializeDpc(&A->PollDpc, PollDpc, A);
    KeInitializeTimer(&A->VsyncTimer);
    KeInitializeDpc(&A->VsyncDpc, VsyncDpc, A);
    /* Without it (it cannot fail but for memory) VsyncTimer 1 falls back
     * to the KTIMER. */
    A->VsyncEx = ExAllocateTimer(VsyncExCallback, A, EX_TIMER_HIGH_RESOLUTION);
}

/* RemoveDevice: after MwCommandStop; waits for a callback still running. */
void MwCommandFree(MW_ADAPTER *A)
{
    if (A->VsyncEx != NULL) {
        ExDeleteTimer(A->VsyncEx, TRUE, TRUE, NULL);
        A->VsyncEx = NULL;
    }
}

void MwCommandStop(MW_ADAPTER *A)
{
    A->Stopping = TRUE;
    KeMemoryBarrier();
    KeCancelTimer(&A->PollTimer);
    InterlockedExchange(&A->VsyncOn, 0);
    KeCancelTimer(&A->VsyncTimer);
    VsyncExCancel(A);
    KeFlushQueuedDpcs();
    InterlockedExchange(&A->PollArmed, 0);
    /* A preemption request still waiting is not answered: dxgkrnl is
     * stopping the adapter, and a chain stopped part way belongs to a
     * submission it already took back. */
    A->PreemptPending = FALSE;
    if (A->CopyThread != NULL) {
        PKTHREAD t = A->CopyThread;
        A->CopyStop = TRUE;
        KeSetEvent(&A->CopyEvent, IO_NO_INCREMENT, FALSE);
        KeWaitForSingleObject(t, Executive, KernelMode, FALSE, NULL);
        A->CopyThread = NULL;
        ObDereferenceObject(t);
    }
}

/* ---- the CSF backend (docs/G610-M4.md) ----
 * The queue above is the job manager's. On a CSF Mali the DMA buffers go to
 * csfgpu.c's worker instead; the fences, the preemption answer and the
 * submission log stay here, at the device's interrupt level as before. */

static BOOLEAN SyncCsfSubmitted(PVOID Context)
{
    MW_SYNC *s = (MW_SYNC *)Context;
    MW_ADAPTER *a = s->A;
    MW_SUB_REC *r = &a->SubLog[a->SubLogNext++ % MW_SUB_LOG];

    a->Submissions++;
    a->LastSubmitTick = MwTick();
    a->LastSubmittedFence = s->New->FenceId;
    r->Fence = s->New->FenceId;
    r->Info = s->New->Info;
    r->SubmitTick = a->LastSubmitTick;
    r->DoneTick = 0;
    return TRUE;
}

static NTSTATUS CsfSubmit(MW_ADAPTER *A, const MW_SUBMISSION *Sub)
{
    MW_SYNC sync;
    /* dwm's contexts on the high lane (G610Csg); paging buffers have none. */
    ULONG prio = Sub->Ctx != NULL && Sub->Ctx->Device->HighPriority ? 1 : 0;
    NTSTATUS st = MwCsfSubmit(A->Csf, Sub->FenceId, Sub->Ctx != NULL ? (const void *)Sub->Ctx->Device : NULL,
                              prio, Sub->Ctx, Sub->Commands, Sub->Count / 2);

    if (NT_SUCCESS(st)) {
        sync.A = A;
        sync.New = Sub;
        sync.Status = STATUS_SUCCESS;
        (void)Synchronize(A, SyncCsfSubmitted, &sync);
    }
    A->Submits++;
    return st;
}

static BOOLEAN SyncCsfCompleted(PVOID Context)
{
    MW_SYNC *s = (MW_SYNC *)Context;
    MW_ADAPTER *a = s->A;

    if (FenceBefore(a->LastCompletedFence, s->New->FenceId) || a->Node0Notifies == 0) {
        a->JobsDone++;
        NotifyCompleted(a, s->New->FenceId);
    }
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

/* The worker, at PASSIVE_LEVEL: every submission up to Fence is done. */
static void CsfCompleted(void *Owner, ULONG Fence)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Owner;
    MW_SUBMISSION one;
    MW_SYNC sync;

    one.FenceId = Fence;
    sync.A = a;
    sync.New = &one;
    sync.Status = STATUS_SUCCESS;
    (void)Synchronize(a, SyncCsfCompleted, &sync);
}

static BOOLEAN SyncCsfIdle(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;

    /* Nothing of ours on the GPU: the request waiting is answered with
     * nothing handed back (the G52's TimeSlice 0 answer). */
    if (a->PreemptPending && a->Csf != NULL && MwCsfBusy(a->Csf) == 0)
        FinishPreempt(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

/* G610Csg 2: the worker finished the request with this serial: suspended
 * the busy groups, handed back what was not done, completed the rest. */
typedef struct {
    MW_ADAPTER *A;
    ULONG Serial;
} MW_CSF_PREEMPTED;

static BOOLEAN SyncCsfPreempted(PVOID Context)
{
    MW_CSF_PREEMPTED *p = (MW_CSF_PREEMPTED *)Context;
    MW_ADAPTER *a = p->A;

    a->CsfPreemptServed = p->Serial;
    /* A newer request (Asked) is answered when the worker has done that
     * one too: it may cut later. */
    if (a->PreemptPending && a->CsfPreemptAsked == p->Serial)
        FinishPreempt(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

static void CsfPreempted(void *Owner, ULONG Serial)
{
    MW_CSF_PREEMPTED p;

    p.A = (MW_ADAPTER *)Owner;
    p.Serial = Serial;
    (void)Synchronize(p.A, SyncCsfPreempted, &p);
}

static void CsfIdle(void *Owner)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Owner;

    if (a->PreemptPending)
        (void)Synchronize(a, SyncCsfIdle, a);
}

void MwCsfHooks(MW_ADAPTER *A, MW_CSF_HOOKS *H)
{
    RtlZeroMemory(H, sizeof(*H));
    H->Owner = A;
    H->Log = MwLogHook;
    H->Completed = CsfCompleted;
    H->Idle = CsfIdle;
    H->Preempted = CsfPreempted;
    H->Publish = MwPtPublishHook;
    /* CsfRecover (default 1): csfgpu.h. StartDevice, PASSIVE_LEVEL. */
    H->Recover = MwSetting(A, L"CsfRecover", 1) != 0;
    H->FlushMode = MwSetting(A, L"CsfFlushMode", 1);
    /* CsfIsolate (default 0): csfgpu.h, docs/SETTINGS.md. */
    H->Isolate = MwSetting(A, L"CsfIsolate", 0) != 0;
    /* G610Csg (default 0): docs/G610-M4.md, csfgpu.h. */
    MwCommandSettings(A);
    H->Csg = A->CsfCsg;
    /* The RK3588's clock governor, idle until GpuDvfs turns it on. */
    if (A->Gpu.Soc != NULL && A->Gpu.Soc->Id == MK_SOC_RK3588)
        H->Tick = MwR88DvfsTick;
}

NTSTATUS APIENTRY MwSubmitCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_SUBMITCOMMAND *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    const MW_DMA_PRIVATE *priv = (const MW_DMA_PRIVATE *)Arg->pDmaBufferPrivateData;
    MW_SUBMISSION sub;
    MW_SYNC sync;

    /* WddmProbe: node 1 is the copy (paging) node; its work is done on the
     * CPU when it is built (wddm2x.c). */
    if (Arg->NodeOrdinal == MW_COPY_NODE && MwNodeCount() > 1) {
        a->Submits++;
        return MwCopyNodeSubmit(a, Arg->SubmissionFenceId);
    }
    RtlZeroMemory(&sub, sizeof(sub));
    sub.FenceId = Arg->SubmissionFenceId;
    sub.SubmitTick = MwTick();
    /* The context: where a preempted submission leaves its resume point,
     * and which waits were behind another context's chain. Only compared
     * and written to with TimeSlice set. Paging submissions have none. */
    if (!Arg->Flags.Paging)
        sub.Ctx = (MW_CONTEXT *)Arg->hContext;
    /* A present: done here, on the CPU; the submission then carries no
     * job and completes at once. */
    if (!Arg->Flags.Paging && priv != NULL && Arg->DmaBufferPrivateDataSize >= sizeof(*priv) &&
        priv->Reserved == MW_DMA_MAGIC && priv->Present.Kind != MW_PRESENT_NONE)
        /* HdmiHpd 3 can move the framebuffer under it (hpd.c UseFb). */
        if (MwHpdFbEnter(a)) {
            DoPresent(a, &priv->Present);
            MwHpdFbLeave(a);
        }
    /* Paging buffers (empty: map/unmap happen on the CPU), presents and
     * anything without our private data carry no jobs. */
    if (!Arg->Flags.Paging && priv != NULL && Arg->DmaBufferPrivateDataSize >= sizeof(*priv) &&
        priv->Reserved == MW_DMA_MAGIC && priv->Count <= MW_MAX_COMMANDS) {
        sub.Count = priv->Count;
        RtlCopyMemory(sub.Commands, priv->Commands, sub.Count * sizeof(MW_COMMAND));
    }
    sub.Info = (sub.Count & MW_SUB_CHAINS) | (Arg->Flags.Paging ? MW_SUB_PAGING : 0);
    if (priv == NULL || Arg->DmaBufferPrivateDataSize < sizeof(*priv) || priv->Reserved != MW_DMA_MAGIC)
        sub.Info |= MW_SUB_NOPRIV;
    else if (!Arg->Flags.Paging && priv->Present.Kind != MW_PRESENT_NONE)
        sub.Info |= MW_SUB_PRESENT | ((ULONG)priv->Present.Kind & 0xFF) << 16;
    /* A CSF Mali: the worker puts the jobs on the group's queue
     * (csfgpu.c); its fence comes back through CsfCompleted. With the
     * GPU off, the G52 queue below completes everything at once. */
    if (a->Csf != NULL)
        return CsfSubmit(a, &sub);

    sync.A = a;
    sync.New = &sub;
    sync.Status = STATUS_UNSUCCESSFUL;
    (void)Synchronize(a, SyncSubmit, &sync);
    if (NT_SUCCESS(sync.Status) && sub.Count != 0 && !a->Stopping &&
        InterlockedExchange(&a->PollArmed, 1) == 0)
        MwArmPoll(a);
    a->Submits++;
    return sync.Status;
}

typedef struct {
    MW_ADAPTER *A;
    ULONG Fence;
    ULONG Serial;               /* G610Csg 2: MwCsfPreempt's */
} MW_PREEMPT;

static BOOLEAN SyncPreempt(PVOID Context)
{
    MW_PREEMPT *p = (MW_PREEMPT *)Context;
    MW_ADAPTER *a = p->A;

    a->PreemptRequests++;
    if (a->PreemptPending)
        a->PreemptOverlap++;            /* answered once, with the newer fence */
    else
        a->PreemptTick = MwTick();
    if (!a->Running && a->QCount == 0)
        a->PreemptIdle++;
    a->PreemptPending = TRUE;
    a->PreemptFence = p->Fence;
    if (Reap(a, FALSE) || !a->Running)
        Kick(a);
    MaybeStop(a);
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

static BOOLEAN SyncCsfPreempt(PVOID Context)
{
    MW_PREEMPT *p = (MW_PREEMPT *)Context;
    MW_ADAPTER *a = p->A;

    a->PreemptRequests++;
    if (a->PreemptPending)
        a->PreemptOverlap++;
    else
        a->PreemptTick = MwTick();
    a->PreemptPending = TRUE;
    a->PreemptFence = p->Fence;
    a->CsfPreemptAsked = p->Serial;
    if (MwCsfBusy(a->Csf) == 0) {
        a->PreemptIdle++;
        FinishPreempt(a);
    } else if (p->Serial != 0 && a->CsfPreemptServed == p->Serial) {
        /* G610Csg 2: the worker was quicker than this (SyncCsfPreempted). */
        FinishPreempt(a);
    }
    if (a->NeedDpc) {
        a->NeedDpc = FALSE;
        a->Dxgk.DxgkCbQueueDpc(a->Dxgk.DeviceHandle);
    }
    return TRUE;
}

NTSTATUS APIENTRY MwPreemptCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_PREEMPTCOMMAND *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    MW_PREEMPT p;

    /* WddmProbe: the copy node answers for itself (wddm2x.c). */
    if (Arg->NodeOrdinal == MW_COPY_NODE && MwNodeCount() > 1)
        return MwCopyNodePreempt(a, Arg->PreemptionFenceId);

    InterlockedIncrement(&a->PreemptCalls);
    InterlockedExchange64(&a->LastPreemptCallTick, (LONG64)MwTick());
    InterlockedExchange((volatile LONG *)&a->LastPreemptCallFence, (LONG)Arg->PreemptionFenceId);
    /* EnablePreemption 0 (the INF) does not keep this from being called.
     * dxgmms2 (22631) has a second path: when it wants another context on
     * the node and the policy refuses (EnablePreemption 0), it sets a
     * deadline (VidSchiSwitchContextWithCheck, node +0x80/+0x88), and if
     * the same context still holds the hardware queue when it passes,
     * VidSchiCheckHwProgress -> VidSchiNeedToForcePreemptNode ->
     * VidSchiSubmitPreemptionCommand preempts anyway. Until 2026-11-25 a
     * request with TimeSlice 0 was dropped here, never answered, and
     * TdrDelay later dxgkrnl reset node 0 with the driver idle: FurMark at
     * 5.5 frames a second against dwm, 4 TDRs in 5 minutes, every snapshot
     * with nothing queued and everything notified (docs/PERF.md).
     * With TimeSlice 0 it is now answered once the queue has drained (Kick):
     * no chain is stopped and nothing is handed back. PreemptAnswer 0 drops
     * it as before. */
    if (a->Slice == 0 && !a->PreemptAnswer)
        return STATUS_SUCCESS;
    p.A = a;
    p.Fence = Arg->PreemptionFenceId;
    p.Serial = 0;
    if (a->Csf != NULL) {
        /* Answered when the worker finds nothing left (CsfIdle), or now.
         * G610Csg 2: the worker suspends the busy groups and hands back
         * what is not done (MwCsfPreempt), then CsfPreempted answers. The
         * request goes to the worker first: everything SubmitCommand gave
         * it so far is before the cut. */
        if (a->CsfCsg >= 2)
            p.Serial = MwCsfPreempt(a->Csf);
        (void)Synchronize(a, SyncCsfPreempt, &p);
        return STATUS_SUCCESS;
    }
    (void)Synchronize(a, SyncPreempt, &p);
    /* The poll timer takes the stop once the slice is up. */
    if (!a->Stopping && a->PreemptPending && InterlockedExchange(&a->PollArmed, 1) == 0)
        MwArmPoll(a);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwQueryCurrentFence(IN_CONST_HANDLE hAdapter, DXGKARG_QUERYCURRENTFENCE *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    Arg->CurrentFence = Arg->NodeOrdinal == MW_COPY_NODE ? MwCopyNodeFence() : a->LastCompletedFence;
    return STATUS_SUCCESS;
}

/* ---- recovery ---- */

/* ms from Then to Now (performance counter), 0xFFFFFFFF for never. */
static ULONG MsSince(MW_ADAPTER *A, ULONG64 Then, ULONG64 Now)
{
    if (Then == 0 || A->PerfHz == 0 || Now < Then)
        return 0xFFFFFFFFu;
    return (ULONG)((Now - Then) * 1000 / A->PerfHz);
}

/* What the job layer looked like when dxgkrnl decided on a reset: before
 * anything is touched. At the interrupt's level. Which of these says what
 * is in docs/PERF.md ("TDRs with no job fault"). */
static void TdrSnap(MW_ADAPTER *a)
{
    LONG n = InterlockedIncrement(&a->TdrCount) - 1;
    MW_TDR_SNAP *t = &a->Tdr[n % MW_TDR_SNAPS];
    ULONG64 now = MwTick(), it = KeQueryInterruptTime();
    const MW_SUBMISSION *h = &a->Queue[a->QHead];

    RtlZeroMemory(t, sizeof(*t));
    t->Node = a->TdrNode;
    t->Running = a->Running;
    t->Slot = a->RunningSlot;
    t->RunMs = a->Running ? (ULONG)((it - a->JobStart) / 10000) : 0;
    if (a->Gpu.Regs != NULL && a->GpuUp && a->Csf == NULL) {
        t->JsStatus = MkJobSlotStatus(&a->Gpu, a->RunningSlot);
        t->JsHeadLo = (ULONG)MkJobHead(&a->Gpu, a->RunningSlot);
        t->JsTailLo = (ULONG)MkJobTail(&a->Gpu, a->RunningSlot);
        t->JobRaw = MkJobRawStat(&a->Gpu);
    }
    t->JobPending = (ULONG)a->Gpu.JobIrqStatus;
    t->QCount = a->QCount;
    if (a->QCount != 0) {
        t->HeadFence = h->FenceId;
        t->HeadNext = h->Next;
        t->HeadCount = h->Count;
        t->HeadStarted = h->Started;
        t->HeadAgeMs = MsSince(a, h->SubmitTick, now);
    }
    t->LastSubmitted = a->LastSubmittedFence;
    t->LastCompleted = a->LastCompletedFence;
    t->SinceDoneMs = MsSince(a, a->LastDoneTick, now);
    t->SinceChainEndMs = MsSince(a, a->LastChainEndTick, now);
    t->SinceIsrMs = MsSince(a, a->LastIsrTick, now);
    t->SincePollMs = MsSince(a, a->LastPollTick, now);
    t->SinceSubmitMs = MsSince(a, a->LastSubmitTick, now);
    t->PreemptPending = a->PreemptPending;
    t->PreemptMs = a->PreemptPending ? MsSince(a, a->PreemptTick, now) : 0;
    t->StopAsked = a->StopAsked;
    t->StopMs = a->StopAsked ? (ULONG)((it - a->StopAskedAt) / 10000) : 0;
    t->GpuClk = a->GpuClk;
    t->MilliC = (ULONG)a->Therm.LastMilliC;
    if (!a->ThermOn) {
        /* No guard timer (the RK3588): the TSADC now, if it is mapped. */
        long mc = 0;
        if (MwGpuTempMilliC(a, &mc))
            t->MilliC = (ULONG)mc;
    }
    t->JobsDone = a->JobsDone;
    t->ClkPending = a->ClkPending;
    t->SinceDpcMs = MsSince(a, (ULONG64)a->LastDpcTick, now);
    t->NotifyPending = a->NotifyTick != 0;
    t->LastNotifiedFence = a->LastNotifiedFence;
    t->LastNotifiedNode = a->LastNotifiedNode;
    {
        ULONG c[2];
        Mw2xCounters(c, 2);         /* copy-node submits and fence */
        t->CopySubmits = c[0];
        t->CopyFence = c[1];
    }
    t->VsyncOn = (ULONG)a->VsyncOn;
    t->SinceVsyncMs = MsSince(a, a->LastVsyncTick, now);
    t->FlipsUnreported = (ULONG)(a->FlipSeq - a->ReportedSeq);
    t->SinceFlipMs = MsSince(a, a->FlipTick, now);
    t->SourceVisible = a->SourceVisible;
    t->PreemptCalls = (ULONG)a->PreemptCalls;
    t->PreemptAnswered = a->PreemptAnswered;
    t->SincePreemptMs = MsSince(a, (ULONG64)a->LastPreemptCallTick, now);
    t->LastPreemptFence = a->LastPreemptCallFence;
    {
        ULONG c[9];
        Mw2xCounters(c, 9);
        t->CopyPreempts = c[8];
    }
    t->Node0Submits = a->Submissions;
    t->Node0Notifies = a->Node0Notifies;
    for (ULONG k = 0; k < MW_SUB_LOG; k++) {
        const MW_SUB_REC *r = &a->SubLog[(a->SubLogNext - 1 - k) % MW_SUB_LOG];
        if (r->SubmitTick == 0) {
            t->Sub[k][2] = t->Sub[k][3] = 0xFFFFFFFFu;
            continue;
        }
        t->Sub[k][0] = r->Fence;
        t->Sub[k][1] = r->Info;
        t->Sub[k][2] = MsSince(a, r->SubmitTick, now);
        t->Sub[k][3] = MsSince(a, r->DoneTick, now);
    }
}

static BOOLEAN SyncTdrSnapOnly(PVOID Context)
{
    TdrSnap((MW_ADAPTER *)Context);
    return TRUE;
}

static BOOLEAN SyncReset(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;

    TdrSnap(a);
    if (a->Running)
        MkJobHardStop(&a->Gpu, a->RunningSlot);
    a->Running = FALSE;
    /* A TDR above 600 MHz: 594 MHz now, counted for the fault policy. */
    MwGpuClkResetFault(a);
    a->QHead = a->QCount = 0;
    a->NeedDpc = FALSE;
    /* A request waiting is part of what the reset recovers from, and a
     * point saved in a context refers to GPU state the reset discards. */
    a->PreemptPending = FALSE;
    a->StopAsked = FALSE;
    a->ResetGen++;
    if (a->Gpu.Regs != NULL) {
        a->Gpu.Resets++;
        a->GpuUp = MkGpuBringup(&a->Gpu);
    }
    return TRUE;
}

/* A CSF Mali's TDR (docs/G610-M4.md): the snapshot and the queue's state
 * at interrupt level, then, at PASSIVE_LEVEL, the group is ended and made
 * again, or the MCU rebooted (csf_wddm.c). Everything dxgkrnl submitted
 * after LastCompletedFence is gone. */
static BOOLEAN SyncCsfReset(PVOID Context)
{
    MW_ADAPTER *a = (MW_ADAPTER *)Context;

    TdrSnap(a);
    a->NeedDpc = FALSE;
    a->PreemptPending = FALSE;
    a->ResetGen++;
    return TRUE;
}

static void CsfReset(MW_ADAPTER *A)
{
    (void)Synchronize(A, SyncCsfReset, A);
    A->Gpu.Resets++;
    (void)MwCsfReset(A->Csf);
}

/* CsfIsolate's engine reset (Microsoft Learn: DxgkDdiResetEngine, "TDR
 * changes in Windows 8"). The group is ended and made again with the
 * firmware kept; only the device whose job was running starts its
 * contexts again (csf_wddm.c). LastAbortedFenceId is the packet that was in
 * execution: one queue, each job waits for the one before, so the oldest
 * not done; dxgkrnl puts its device in error and resubmits the packets
 * after it with new fences. It must lie between the last completed and the
 * last submitted fence (else bugcheck 0x119), and becomes the node's last
 * completed one. A firmware that does not let the group go fails the DDI:
 * dxgkrnl then resets the adapter (ResetFromTimeout, the MCU again). */
static BOOLEAN SyncCsfEngineDone(PVOID Context)
{
    MW_SYNC *s = (MW_SYNC *)Context;

    s->A->LastCompletedFence = s->New->FenceId;
    return TRUE;
}

static NTSTATUS CsfResetEngine(MW_ADAPTER *A, DXGKARG_RESETENGINE *Arg)
{
    MW_SUBMISSION one;
    MW_SYNC sync;
    ULONG aborted = 0;
    NTSTATUS st;

    (void)Synchronize(A, SyncCsfReset, A);
    A->Gpu.Resets++;
    st = MwCsfResetEngine(A->Csf, &aborted);
    if (!NT_SUCCESS(st)) {
        MwTdrLogQueue(A);
        return st;
    }
    if (aborted == 0 || !FenceBefore(A->LastCompletedFence, aborted) ||
        FenceBefore(A->LastSubmittedFence, aborted))
        aborted = A->LastCompletedFence;
    Arg->LastAbortedFenceId = aborted;
    one.FenceId = aborted;
    sync.A = A;
    sync.New = &one;
    sync.Status = STATUS_SUCCESS;
    (void)Synchronize(A, SyncCsfEngineDone, &sync);
    MwTdrLogQueue(A);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwResetFromTimeout(IN_CONST_HANDLE hAdapter)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    a->TdrNode = 0xFFFFFFFFu;
    if (a->Csf != NULL) {
        CsfReset(a);
        MwTdrLogQueue(a);
        return STATUS_SUCCESS;
    }
    (void)Synchronize(a, SyncReset, a);
    MwTdrLogQueue(a);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwRestartFromTimeout(IN_CONST_HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

/* After the CSF state in a TDR's secondary dump data: source 0's flip and
 * vsync state, which a TDR with the GPU idle points at (a flip dxgkrnl
 * never saw retire), and the preemption requests. Reason: the bugcheck
 * code dxgkrnl collects for. flips: SetVidPnSourceAddress calls on source
 * 0; unrep: flips not yet reported done by a vsync; flipms, vsyncms: ms
 * since the last of each; vis: source visible; tgt: the target source 0's
 * vsync is reported on; clone: Clone and CloneTgt (HdmiDuplicate); cvs:
 * vsyncs reported on CloneTgt; copy: CopyBusy and the longest flip copy
 * in us; preempt: calls, answered, one waiting. */
static void DescribeDisplay(MW_ADAPTER *a, const DXGKARG_COLLECTDBGINFO *Arg)
{
    size_t used = 0;
    ULONG64 now = MwTick();

    if (!NT_SUCCESS(RtlStringCbLengthA((NTSTRSAFE_PCSTR)Arg->pBuffer, Arg->BufferSize, &used)) ||
        used + 1 >= Arg->BufferSize)
        return;
    (void)RtlStringCbPrintfA((NTSTRSAFE_PSTR)((PCHAR)Arg->pBuffer + used), Arg->BufferSize - used,
                             " | reason 0x%x flips %u unrep %ld flipms %u vsyncms %u vis %u tgt %u "
                             "clone %u:%u cvs %u copy %ld %uus preempt %ld/%u pend %u",
                             Arg->Reason, a->Flips, a->FlipSeq - a->ReportedSeq, MsSince(a, a->FlipTick, now),
                             MsSince(a, a->LastVsyncTick, now), (ULONG)a->SourceVisible, a->Hdmi.ActiveTarget,
                             (ULONG)a->Hdmi.Clone, a->Hdmi.CloneTgt, a->Hdmi.CloneVsyncs, a->CopyBusy,
                             a->PerfHz != 0 ? (ULONG)(a->FlipCopyMaxTicks * 1000000ull / a->PerfHz) : 0,
                             a->PreemptCalls, a->PreemptAnswered, (ULONG)a->PreemptPending);
}

NTSTATUS APIENTRY MwCollectDbgInfo(IN_CONST_HANDLE hAdapter, const DXGKARG_COLLECTDBGINFO *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;

    if (a->Csf != NULL && Arg->pBuffer != NULL && Arg->BufferSize > 0) {
        MwCsfDescribe(a->Csf, (PCHAR)Arg->pBuffer, Arg->BufferSize);
        DescribeDisplay(a, Arg);
        return STATUS_SUCCESS;
    }
    if (Arg->pBuffer != NULL && Arg->BufferSize > 0)
        (void)RtlStringCbPrintfA((NTSTRSAFE_PSTR)Arg->pBuffer, Arg->BufferSize,
                                 "maliwddm: submitted %u completed %u running %u queued %u "
                                 "done %u failed %u timedout %u js 0x%x fault 0x%x @0x%llx "
                                 "slice %u preempt %u/%u stop %u/%u",
                                 a->LastSubmittedFence, a->LastCompletedFence, a->Running, a->QCount,
                                 a->JobsDone, a->JobsFailed, a->JobsTimedOut, a->LastJsStatus,
                                 a->LastFaultStatus, a->LastFaultAddress, a->Slice, a->PreemptPending,
                                 a->PreemptFence, a->StopAsked, a->SoftStops);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwGetNodeMetadata(IN_CONST_HANDLE hAdapter, UINT NodeOrdinal,
                                    DXGKARG_GETNODEMETADATA *Arg)
{
    BOOLEAN csf = MwSocHas((MW_ADAPTER *)hAdapter, MK_SOC_CAP_CSF);

    RtlZeroMemory(Arg, sizeof(*Arg));
    /* WddmProbe: the ordinal carries the physical adapter in its top 16
     * bits, and node 1 is the copy (paging) node (wddm2x.c). */
    if (MwNodeCount() > 1) {
        UINT node = DXGKNODEMETADATA_GETNODEORDINAL(NodeOrdinal);
        if (DXGKNODEMETADATA_GETPHYSICALADAPTERINDEX(NodeOrdinal) != 0 || node >= MwNodeCount())
            return STATUS_INVALID_PARAMETER;
        Arg->GpuMmuSupported = MwGpuMmu();     /* the same bit as DRIVERCAPS and PHYSICALADAPTERCAPS */
        if (MwPlan.Engine[node] == MW2_ENGINE_COPY) {
            Arg->EngineType = DXGK_ENGINE_TYPE_COPY;
            (void)RtlStringCbCopyW(Arg->FriendlyName, sizeof(Arg->FriendlyName),
                                   csf ? L"Mali-G610 paging" : L"Mali-G52 paging");
            return STATUS_SUCCESS;
        }
    }
    Arg->EngineType = DXGK_ENGINE_TYPE_3D;
    (void)RtlStringCbCopyW(Arg->FriendlyName, sizeof(Arg->FriendlyName),
                           csf ? L"Mali-G610 command stream" : L"Mali-G52 job manager");
    return STATUS_SUCCESS;
}

/* ---- what WDDM 1.2+ requires of a full driver ----
 * dxgkrnl failed the adapter (code 43) right after DRIVERCAPS while these
 * five were NULL; viogpu3d fills all of them. */

NTSTATUS APIENTRY MwResetEngine(IN_CONST_HANDLE hAdapter, DXGKARG_RESETENGINE *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    if (Arg->NodeOrdinal == MW_COPY_NODE) {     /* nothing runs there */
        a->TdrNode = Arg->NodeOrdinal;
        (void)Synchronize(a, SyncTdrSnapOnly, a);
        MwTdrLogQueue(a);
        Arg->LastAbortedFenceId = MwCopyNodeFence();
        return STATUS_SUCCESS;
    }
    a->TdrNode = Arg->NodeOrdinal;
    if (a->Csf != NULL && MwCsfIsolate(a->Csf))
        return CsfResetEngine(a, Arg);
    if (a->Csf != NULL)
        CsfReset(a);
    else
        (void)Synchronize(a, SyncReset, a);
    Arg->LastAbortedFenceId = a->LastCompletedFence;
    MwTdrLogQueue(a);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwQueryEngineStatus(IN_CONST_HANDLE hAdapter, DXGKARG_QUERYENGINESTATUS *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->EngineStatus.Responsive = 1;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwCancelCommand(IN_CONST_HANDLE hAdapter, const DXGKARG_CANCELCOMMAND *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    UNREFERENCED_PARAMETER(Arg);
    return STATUS_SUCCESS;
}

/* No vsync interrupt yet (the VOP2 is not ours to touch). */
/* Only VSync is controllable here. Before this, nothing ever raised one,
 * and on installed Windows (2026-10-17) the desktop hung right after the
 * commit: ControlInterrupt was called, then no SetVidPnSourceAddress or
 * Present ever came, while dxgkrnl's flip queue kept growing. */
NTSTATUS APIENTRY MwControlInterrupt(IN_CONST_HANDLE hAdapter, IN_CONST_DXGK_INTERRUPT_TYPE Type,
                                     IN_BOOLEAN Enable)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;

    if (Type != DXGK_INTERRUPT_CRTC_VSYNC)
        return STATUS_SUCCESS;
    if (a->Hdmi.Switch)
        InterlockedIncrement(Enable ? &a->Hdmi.IntOn : &a->Hdmi.IntOff);
    if (Enable) {
        if (InterlockedExchange(&a->VsyncOn, 1) == 0) {
            LARGE_INTEGER due;
            a->LastVsyncTick = 0;       /* the gap while it was off is not a period */
            if (!VsyncExArm(a)) {
                due.QuadPart = -166667;           /* 16.7 ms, relative */
                KeSetTimerEx(&a->VsyncTimer, due, 16, &a->VsyncDpc);
            }
        }
    } else if (InterlockedExchange(&a->VsyncOn, 0) != 0) {
        KeCancelTimer(&a->VsyncTimer);
        VsyncExCancel(a);
    }
    MwLog(a, L"VsyncOn", (ULONG)a->VsyncOn);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwGetScanLine(IN_CONST_HANDLE hAdapter, DXGKARG_GETSCANLINE *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->InVerticalBlank = FALSE;
    Arg->ScanLine = 0;
    return STATUS_SUCCESS;
}

/* GDI hardware acceleration (SupportKernelModeCommandBuffer). A render-only
 * adapter is never GDI's, so this is not expected to be called; it says so
 * instead of building a DMA buffer it cannot. */
NTSTATUS APIENTRY MwRenderKm(IN_CONST_HANDLE hContext, DXGKARG_RENDER *Arg)
{
    MW_CONTEXT *ctx = (MW_CONTEXT *)hContext;
    UNREFERENCED_PARAMETER(Arg);
    MwLog(ctx->Device->Adapter, L"RenderKmCalled", 1);
    return STATUS_NOT_SUPPORTED;
}

/* The third DDI SupportPerEngineTDR requires (with ResetEngine and
 * QueryEngineStatus): dxgkrnl said so in WinPE run 10 ("Driver reports
 * SupportPerEngineTDR cap but does not fill in all of the required DDIs")
 * and failed the start with STATUS_INVALID_PARAMETER. One engine, so
 * nothing depends on it. */
NTSTATUS APIENTRY MwQueryDependentEngineGroup(IN_CONST_HANDLE hAdapter,
                                              DXGKARG_QUERYDEPENDENTENGINEGROUP *Arg)
{
    UNREFERENCED_PARAMETER(hAdapter);
    Arg->DependentNodeOrdinalMask = 0;
    return STATUS_SUCCESS;
}

/* ---- MW_ESCAPE_PERF: the queue's part ---- */

typedef struct {
    MW_ADAPTER *A;
    MW_ESCAPE_PERF_DATA *D;     /* non-paged: written at interrupt level */
} MW_PERF_SNAP;

static BOOLEAN SyncPerf(PVOID Context)
{
    MW_PERF_SNAP *p = (MW_PERF_SNAP *)Context;
    MW_ADAPTER *a = p->A;
    MW_ESCAPE_PERF_DATA *d = p->D;

    for (ULONG i = 0; i < 2; i++) {
        d->SlotJobs[i] = a->SlotJobs[i];
        d->SlotTicks[i] = a->SlotTicks[i];
        d->SlotMaxTicks[i] = a->SlotMaxTicks[i];
        RtlCopyMemory(d->SlotHist[i], a->SlotHist[i], sizeof(d->SlotHist[i]));
    }
    d->FenceCount = a->FenceCount;
    d->FenceTicks = a->FenceTicks;
    d->FenceMaxTicks = a->FenceMaxTicks;
    RtlCopyMemory(d->FenceHist, a->FenceHist, sizeof(d->FenceHist));
    d->GapCount = a->GapCount;
    d->GapTicks = a->GapTicks;
    d->GapMaxTicks = a->GapMaxTicks;
    RtlCopyMemory(d->GapHist, a->GapHist, sizeof(d->GapHist));
    d->ReapIsr = a->ReapIsr;
    d->ReapPoll = a->ReapPoll;
    d->PollRuns = a->PollRuns;
    d->QueueDepthSum = a->QueueDepthSum;
    d->QueueDepthMax = a->QueueDepthMax;
    d->Submissions = a->Submissions;
    d->RingNext = a->RingNext;
    RtlCopyMemory(d->Ring, a->Ring, sizeof(d->Ring));
    return TRUE;
}

/* The queue's counters, copied at its interrupt level so one reading is
 * consistent, into D (the escape's buffer, which may be paged: the copy
 * goes through non-paged pool). PASSIVE_LEVEL. */
NTSTATUS MwPerfSnapshot(MW_ADAPTER *A, MW_ESCAPE_PERF_DATA *D)
{
    MW_PERF_SNAP p;
    MW_ESCAPE_PERF_DATA *tmp = (MW_ESCAPE_PERF_DATA *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*tmp), MW_TAG);

    if (tmp == NULL)
        return STATUS_NO_MEMORY;
    p.A = A;
    p.D = tmp;
    (void)Synchronize(A, SyncPerf, &p);
    for (ULONG i = 0; i < 2; i++) {
        D->SlotJobs[i] = tmp->SlotJobs[i];
        D->SlotTicks[i] = tmp->SlotTicks[i];
        D->SlotMaxTicks[i] = tmp->SlotMaxTicks[i];
        RtlCopyMemory(D->SlotHist[i], tmp->SlotHist[i], sizeof(D->SlotHist[i]));
    }
    D->FenceCount = tmp->FenceCount;
    D->FenceTicks = tmp->FenceTicks;
    D->FenceMaxTicks = tmp->FenceMaxTicks;
    RtlCopyMemory(D->FenceHist, tmp->FenceHist, sizeof(D->FenceHist));
    D->GapCount = tmp->GapCount;
    D->GapTicks = tmp->GapTicks;
    D->GapMaxTicks = tmp->GapMaxTicks;
    RtlCopyMemory(D->GapHist, tmp->GapHist, sizeof(D->GapHist));
    D->ReapIsr = tmp->ReapIsr;
    D->ReapPoll = tmp->ReapPoll;
    D->PollRuns = tmp->PollRuns;
    D->QueueDepthSum = tmp->QueueDepthSum;
    D->QueueDepthMax = tmp->QueueDepthMax;
    D->Submissions = tmp->Submissions;
    D->RingNext = tmp->RingNext;
    RtlCopyMemory(D->Ring, tmp->Ring, sizeof(D->Ring));
    D->PollMs = A->PollMs;
    ExFreePoolWithTag(tmp, MW_TAG);
    return STATUS_SUCCESS;
}
