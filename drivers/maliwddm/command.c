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
#include "overlap_calc.h"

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
    /* PresentInPlace (default 1): a window's blt present lands in dxgkrnl's
     * staging surface straight from the GPU (present_calc.h). 0: the CPU
     * blt at submission, as before. */
    A->PresentInPlaceOn = MwSetting(A, L"PresentInPlace", 1) != 0 ? 1 : 0;
    /* PatchList (default 1): a patch location for every allocation of a
     * render (PatchEveryAllocation). 0 leaves them out at WDDM 2.x, where
     * the UMD makes every buffer resident at creation and GPU addresses
     * never move; at 1.3 they are always written, since VidMm pages in
     * from them there. Not yet measured on a board. */
    A->PatchEvery = MwWddmVersion < DXGKDDI_WDDMv2 || MwSetting(A, L"PatchList", 1) != 0;
    /* JobOverlap (default 0): a marked vertex/tiler chain of the next
     * submission may run on slot 1 beside the head's last fragment chain
     * (overlap_calc.h). Not with TimeSlice. JobFlushReduce (default 0):
     * a chain skips its start cache flush when the caches have been
     * flushed since its submission, as Linux does on Bifrost. Neither
     * has run on a board. */
    A->Overlap = MwSetting(A, L"JobOverlap", 0) == 1 && A->Slice == 0;
    A->FlushReduce = MwSetting(A, L"JobFlushReduce", 0) == 1;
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

/* A chain has been collected: Flags are MW_PERF_JOB_* and the slot's
 * status; S its submission, Start when it started. Interrupt level. */
static void ChainEnded(MW_ADAPTER *A, ULONG Slot, ULONG64 Start, const MW_SUBMISSION *s, ULONG Flags,
                       BOOLEAN ByPoll)
{
    ULONG64 now = MwTick(), d = now - Start;

    A->LastChainEndTick = now;
    ULONG slot = Slot & 1;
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
    r->StartTick = Start;
    r->EndTick = now;
    A->RingNext++;
    if (ByPoll)
        A->ReapPoll++;
    else
        A->ReapIsr++;
}

/* The head's running chain has been collected, before the queue moves on. */
static void JobEnded(MW_ADAPTER *A, ULONG Flags, BOOLEAN ByPoll)
{
    ChainEnded(A, A->RunningSlot, A->JobStartTick, &A->Queue[A->QHead], Flags, ByPoll);
    A->LastJobEndTick = A->LastChainEndTick;
}

/* GPU time: at least one chain on it (BusyTicks), and two (OverlapTicks,
 * added by the callers). Call after every change of Running or AheadOn. */
static void BusyUpdate(MW_ADAPTER *A)
{
    BOOLEAN busy = A->Running || A->AheadOn;

    if (busy && A->BusySince == 0) {
        A->BusySince = MwTick();
    } else if (!busy && A->BusySince != 0) {
        A->BusyTicks += MwTick() - A->BusySince;
        A->BusySince = 0;
    }
}

/* The head's chain stopped running while the chain ahead still runs: the
 * time both ran. */
static void OverlapEnded(MW_ADAPTER *A)
{
    if (A->AheadOn && !A->AheadOverlapDone) {
        A->OverlapTicks += MwTick() - A->AheadStartTick;
        A->AheadOverlapDone = TRUE;
    }
}

/* ---- devices and contexts ---- */

NTSTATUS APIENTRY MwCreateDevice(IN_CONST_HANDLE hAdapter, DXGKARG_CREATEDEVICE *Arg)
{
    MwBc("CreateDevice: flags 0x%08x (system device %u)", Arg->Flags.Value, (ULONG)Arg->Flags.SystemDevice);
    MW_DEVICE *dev = (MW_DEVICE *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*dev), MW_TAG);

    if (dev == NULL)
        return STATUS_NO_MEMORY;
    dev->Adapter = (MW_ADAPTER *)hAdapter;
    Arg->hDevice = dev;
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwDestroyDevice(IN_CONST_HANDLE hDevice)
{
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
    __try {
        for (ULONG i = 0; i < count; i++) {
            MW_COMMAND c = ((const MW_COMMAND *)Arg->pCommand)[i];
            if ((c.Type & ~MW_CMD_FLAG_OVERLAP) != MW_CMD_JOB || c.Slot > 1 || c.Jc == 0)
                return STATUS_INVALID_PARAMETER;
            priv->Commands[i] = c;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return STATUS_INVALID_USER_BUFFER;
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

    {
        MW_ADAPTER *a = ctx->Device->Adapter;
        if (a->PatchEvery)
            PatchEveryAllocation(Arg->AllocationListSize, &Arg->pPatchLocationListOut,
                                 Arg->PatchLocationListOutSize);
    }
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

static void PresentPlan(MW_ADAPTER *A, MW_PRESENT_OP *Op);
C_ASSERT(MWP_ALLOC_PRIMARY == MW_ALLOC_PRIMARY && MWP_ALLOC_CACHED == MW_ALLOC_CACHED &&
         MWP_ALLOC_CPU == MW_ALLOC_CPU && MWP_PAGE == PAGE_SIZE);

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
        /* PresentInPlace: whether the GPU has put the frame into the
         * destination already, or is to from the next frame on. */
        PresentPlan(a, op);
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

/* Its pages are going back to VidMm (UNMAP_APERTURE_SEGMENT): a present
 * that starts now sees no pages, one that is copying finishes first. */
void MwAllocNoPages(MW_ADAPTER *A, MW_ALLOCATION *Alloc)
{
    KIRQL irql;

    KeAcquireSpinLock(&A->LiveLock, &irql);
    Alloc->Mdl = NULL;
    KeReleaseSpinLock(&A->LiveLock, irql);
    WaitForPins(Alloc);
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
    va = (PUCHAR)MmGetSystemAddressForMdlSafe(Mdl, NormalPagePriority | MdlMappingNoExecute);
    return va != NULL ? va + (SIZE_T)Alloc->MdlPage * PAGE_SIZE : NULL;
}

static void ClipRect(RECT *R, LONG W, LONG H)
{
    if (R->left < 0) R->left = 0;
    if (R->top < 0) R->top = 0;
    if (R->right > W) R->right = W;
    if (R->bottom > H) R->bottom = H;
}

/* ---- PresentInPlace (present_calc.h) ----
 *
 * A pairing points the first PairPages pages of a GPU copy surface's GPU
 * addresses at a staging surface's pages. The UMD's next GPU copy then
 * writes the frame into the staging surface, and the present that follows
 * finds it there (MW_PRESENT_OP.InPlace). Made and undone at passive level
 * under MmuLock: in DxgkDdiPresent, when an allocation's pages change or
 * go (MwPresentForgetLocked), and never at SubmitCommand, which runs at
 * DISPATCH_LEVEL (d3dkmddi.h) where MmuLock cannot be taken.
 *
 * Why the order holds. The UMD copies on the GPU, waits for the GPU, and
 * then calls pfnPresentCb, in which dxgkrnl calls DxgkDdiPresent in the
 * same thread, queues the present behind the copy on the same context and
 * copies the staging surface out once it is done (the 40 ms of
 * pfnPresentCb measured on 2026-11-27 include that copy). So a pairing made
 * at DxgkDdiPresent N is in the page tables before the GPU copy of frame
 * N + 1 is submitted, the blt of frame N (SubmitCommand N) is over before
 * that copy reaches the GPU, and dxgkrnl has read frame N out of the
 * staging surface before the GPU writes frame N + 1 into it.
 */

/* Every chain submitted until now has ended, or 2 s have passed. After a
 * pairing is undone: a GPU copy already running may still write through
 * the old page table entries, and the staging surface's pages must not go
 * back to VidMm before it is done. PASSIVE_LEVEL, no lock held. */
void MwPresentDrain(MW_ADAPTER *A)
{
    ULONG target = A->LastSubmittedFence;
    ULONG64 t0 = KeQueryInterruptTime();
    ULONG ms;

    for (ULONG i = 0;; i++) {
        if (!A->GpuUp || (!A->Running && A->QCount == 0) || (LONG)(A->LastCompletedFence - target) >= 0)
            break;
        if (i >= 2000) {
            A->PresentDrainTimeouts++;
            break;
        }
        {
            LARGE_INTEGER d;
            d.QuadPart = -10000;    /* 1 ms */
            KeDelayExecutionThread(KernelMode, FALSE, &d);
        }
    }
    ms = (ULONG)((KeQueryInterruptTime() - t0) / 10000);
    A->PresentDrains++;
    if (ms > A->PresentDrainMaxMs)
        A->PresentDrainMaxMs = ms;
}

/* The CPU view of a mapped allocation's first page, at passive level under
 * MmuLock (its Mdl cannot change then). */
static PUCHAR PairVa(MW_ALLOCATION *X)
{
    if (!X->Mapped || X->Mdl == NULL)
        return NULL;
    return AllocationVa(X, X->Mdl);
}

/* Undo Src's pairing. Its GPU addresses show its own pages again when
 * RestoreOwn and it has them (else nothing: a MAP is about to write them,
 * or they are going). With Fixup the frame the GPU last wrote is copied
 * from the staging surface into Src's own pages: only for the present of
 * Src's own device, after the UMD has waited for its copy, when nothing of
 * that device can be writing either. Under MmuLock; TRUE when there was a
 * pairing (the caller drains the GPU once the lock is let go). */
static BOOLEAN UnpairLocked(MW_ADAPTER *A, MW_ALLOCATION *Src, BOOLEAN RestoreOwn, BOOLEAN Fixup)
{
    MW_ALLOCATION *dst = Src->PairDst;
    ULONG pages = Src->PairPages;
    BOOLEAN own;
    KIRQL irql;

    if (dst == NULL)
        return FALSE;
    own = RestoreOwn && Src->Mapped && Src->Mdl != NULL && Src->MdlPages >= pages;
    if (Fixup && own) {
        PUCHAR from = PairVa(dst), to = PairVa(Src);
        SIZE_T bytes = (SIZE_T)Src->Pitch * Src->Height;
        if (from != NULL && to != NULL && bytes <= ((SIZE_T)pages << PAGE_SHIFT)) {
            MwDcCleanInvalidate(from, bytes);
            RtlCopyMemory(to, from, bytes);
            /* Src is the GPU's: no dirty line may be left to land on what
             * it writes next. */
            MwDcCleanInvalidate(to, bytes);
            A->PresentFixups++;
        }
    }
    if (A->GpuUp) {
        if (own)
            (void)MkMmuMapPages(&A->Gpu, Src->GpuVa, MmGetMdlPfnArray(Src->Mdl) + Src->MdlPage, pages,
                                (Src->Flags & MW_ALLOC_NOEXEC) != 0);
        else
            MkMmuUnmapPages(&A->Gpu, Src->GpuVa, pages);
    }
    KeAcquireSpinLock(&A->LiveLock, &irql);
    Src->PairDst = NULL;
    Src->PairDstSerial = 0;
    Src->PairPages = 0;
    Src->PairGen++;
    dst->PairSrc = NULL;
    KeReleaseSpinLock(&A->LiveLock, irql);
    A->PresentUnpairs++;
    return TRUE;
}

BOOLEAN MwPresentForgetLocked(MW_ADAPTER *A, MW_ALLOCATION *Alloc)
{
    BOOLEAN drain = FALSE;

    /* A GPU copy surface: its own addresses are rewritten or unmapped by
     * the caller. */
    if (Alloc->PairDst != NULL)
        drain |= UnpairLocked(A, Alloc, FALSE, FALSE);
    /* A staging surface: the GPU copy surface goes back to its own pages
     * before these leave. */
    if (Alloc->PairSrc != NULL)
        drain |= UnpairLocked(A, Alloc->PairSrc, TRUE, FALSE);
    return drain;
}

/* At DxgkDdiPresent (PASSIVE_LEVEL), for a blt present: note who presents
 * into what, say whether the frame is in the destination already, and make
 * or undo the pairing for the frames after this one. */
static void PresentPlan(MW_ADAPTER *A, MW_PRESENT_OP *Op)
{
    MW_ALLOCATION *src = Op->Src, *dst = Op->Dst;
    MWP_SURF s, d;
    BOOLEAN drain = FALSE;
    int why, act;

    Op->InPlace = FALSE;
    Op->CleanDst = FALSE;
    Op->PairGen = 0;
    /* Only the UMD's GPU copy surface is ever paired. */
    if (Op->Kind != MW_PRESENT_BLT || src == NULL || dst == NULL ||
        (src->Flags & (MW_ALLOC_CACHED | MW_ALLOC_CPU)) != MW_ALLOC_CACHED)
        return;
    if (KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    ExAcquireFastMutex(&A->MmuLock);
    MwPresentNote(&src->SrcNote, &dst->DstNote, src->Serial, dst->Serial);
    s.Flags = src->Flags;
    s.Width = src->Width;
    s.Height = src->Height;
    s.Pitch = src->Pitch;
    s.Pages = src->Pages;
    d.Flags = dst->Flags;
    d.Width = dst->Width;
    d.Height = dst->Height;
    d.Pitch = dst->Pitch;
    d.Pages = dst->Pages;
    why = MwPresentFits(A->PresentInPlaceOn != 0 && A->GpuUp, TRUE, Op->Rotate, &s, &d,
                        dst->Mapped && dst->Mdl != NULL ? dst->MdlPages : 0,
                        Op->SrcRect.left, Op->SrcRect.top, Op->DstRect.left, Op->DstRect.top);
    if (why == MWP_WHY_OK && !(src->Mapped && src->Mdl != NULL))
        why = MWP_WHY_NOPAGES;
    if (why == MWP_WHY_OK)
        why = MwPresentStart(&src->SrcNote, &dst->DstNote);

    act = MwPresentPlanAction(src->PairDst == dst && src->PairDstSerial == dst->Serial,
                              src->PairDst != NULL && (src->PairDst != dst || src->PairDstSerial != dst->Serial),
                              dst->PairSrc != NULL && dst->PairSrc != src, why);
    if (act & MWP_ACT_INPLACE) {
        /* The GPU copy of this frame went into dst. */
        Op->InPlace = TRUE;
        Op->PairGen = src->PairGen;
    } else {
        /* Paired elsewhere, or no longer fit to be: this frame is in the
         * staging surface it was paired with; back into src's pages. */
        if (act & MWP_ACT_UNPAIR)
            drain |= UnpairLocked(A, src, TRUE, TRUE);
        /* Another source holds dst (it presented into dst first). */
        if (act & MWP_ACT_EVICT)
            drain |= UnpairLocked(A, dst->PairSrc, TRUE, FALSE);
        if (act & MWP_ACT_PAIR) {
            ULONG pages = MwPresentFramePages(src->Pitch, src->Height);
            NTSTATUS st = MkMmuMapPages(&A->Gpu, src->GpuVa, MmGetMdlPfnArray(dst->Mdl) + dst->MdlPage, pages,
                                        (src->Flags & MW_ALLOC_NOEXEC) != 0);
            if (NT_SUCCESS(st)) {
                KIRQL irql;
                KeAcquireSpinLock(&A->LiveLock, &irql);
                src->PairDst = dst;
                src->PairDstSerial = dst->Serial;
                src->PairPages = pages;
                src->PairGen++;
                dst->PairSrc = src;
                KeReleaseSpinLock(&A->LiveLock, irql);
                /* This frame is still copied; the copy is then cleaned
                 * out of the caches before the GPU writes there. */
                Op->CleanDst = TRUE;
                A->PresentPairs++;
            } else {
                /* L3 tables exist for every mapped address: not seen. */
                if (src->Mapped && src->Mdl != NULL)
                    (void)MkMmuMapPages(&A->Gpu, src->GpuVa, MmGetMdlPfnArray(src->Mdl) + src->MdlPage, pages,
                                        (src->Flags & MW_ALLOC_NOEXEC) != 0);
                why = MWP_WHY_PAGES;
            }
        }
    }
    if ((ULONG)why < MWP_WHY_COUNT)
        A->PresentWhy[why]++;
    ExReleaseFastMutex(&A->MmuLock);
    if (drain)
        MwPresentDrain(A);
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

    if (MwDualOn(A) && Op->Dst != NULL && (Op->Dst->Flags & MW_ALLOC_PRIMARY) &&
        MwDualSourceOfAlloc(A, Op->Dst) == 1) {
        /* HdmiExtend: a primary of source 1's goes to source 1's
         * framebuffer, unrotated (rotation is source 0's). */
        MW_SRC2 *s2 = &A->Hdmi.S2;
        if (s2->FbVa == NULL) {
            A->PresentSkips++;
            return;
        }
        MwScan2ToFb(A);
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
    /* PresentInPlace: the GPU wrote the frame into dst already; the CPU
     * only drops what its caches hold of the rows dxgkrnl reads. */
    if (Op->Kind == MW_PRESENT_BLT && Op->InPlace) {
        BOOLEAN paired;
        ULONG gen;
        KIRQL irql;
        unsigned top, bottom;

        KeAcquireSpinLock(&A->LiveLock, &irql);
        paired = (BOOLEAN)(Op->Src->PairDst == Op->Dst);
        gen = Op->Src->PairGen;
        KeReleaseSpinLock(&A->LiveLock, irql);
        if (MwPresentAtSubmit(TRUE, Op->PairGen, paired, gen) == MWP_DO_INPLACE) {
            if (MwPresentRows(Op->DstRect.top, Op->DstRect.bottom, (unsigned)dstH, &top, &bottom))
                MwDcCleanInvalidate(dst + (SIZE_T)top * dstPitch, (SIZE_T)(bottom - top) * dstPitch);
            A->PresentBlts++;
            A->PresentInPlace++;
            MwTickAdd(&A->PresentBltTicks, &longest, t0);
            return;
        }
        A->PresentStale++;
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
        if ((Op->Src->Flags & (MW_ALLOC_CACHED | MW_ALLOC_CPU)) == MW_ALLOC_CACHED && srcW > 0 && srcH > 0) {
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
    }
    /* Paired at this present: the GPU writes dst from the next frame on,
     * and a dirty line of this copy written back after that would land on
     * it. */
    if (Op->Kind == MW_PRESENT_BLT && Op->CleanDst && rot == 0) {
        SIZE_T bytes = (SIZE_T)dstPitch * (SIZE_T)dstH;
        MwDcCleanInvalidate(dst, bytes);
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

/* The first-chain bookkeeping of a submission (the wait statistics). */
static void FirstChain(MW_ADAPTER *A, MW_SUBMISSION *s)
{
    if (s->Started)
        return;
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

/* JobOverlap: with the head's last chain running on slot 0, start the
 * first chain of the next submission on slot 1 if overlap_calc.h allows.
 * Interrupt level; nothing here runs with the setting off. */
static void MaybeAhead(MW_ADAPTER *A)
{
    MW_OVL_STATE st;
    MW_OVL_SUB q[MW_OVL_SCAN + 1];
    ULONG n = 0, idx;
    unsigned pick, why;

    if (!A->Overlap || !A->Running || A->AheadOn)
        return;
    for (; n < A->QCount && n <= MW_OVL_SCAN; n++) {
        const MW_SUBMISSION *s = &A->Queue[(A->QHead + n) % MW_QUEUE_DEPTH];
        q[n].Count = s->Count;
        q[n].Next = s->Next;
        q[n].FirstSlot = s->Count != 0 ? s->Commands[0].Slot : 0;
        q[n].FirstMarked = s->Count != 0 && (s->Commands[0].Type & MW_CMD_FLAG_OVERLAP) != 0;
        q[n].Resume = s->ResumeTail != 0;
        q[n].Ctx = s->Ctx;
    }
    st.On = A->Overlap;
    st.Slice = A->Slice;
    st.GpuUp = A->GpuUp;
    st.PreemptPending = A->PreemptPending;
    st.ClkPending = A->ClkPending != 0;
    st.Running = A->Running;
    st.RunningSlot = A->RunningSlot;
    st.AheadOn = A->AheadOn;
    why = MwOverlapPick(&st, q, n, &pick);
    if (why != MW_OVL_START) {
        /* Once per fragment chain, and only the reasons that concern the
         * submission behind it: the others change as work arrives. */
        if (why < MW_OVL_REASONS && !A->AheadCounted) {
            A->OverlapWhy[why]++;
            A->AheadCounted = TRUE;
        }
        return;
    }
    idx = (A->QHead + pick) % MW_QUEUE_DEPTH;
    {
        MW_SUBMISSION *s = &A->Queue[idx];
        const MW_COMMAND *c = &s->Commands[s->Next++];

        FirstChain(A, s);
        A->AheadIdx = idx;
        A->AheadOn = TRUE;
        A->AheadCounted = TRUE;
        A->AheadOverlapDone = FALSE;
        A->AheadFlag = (A->ChainFlag++ & 1) != 0;
        A->AheadStart = KeQueryInterruptTime();
        A->AheadStartTick = MwTick();
        A->OverlapStarts++;
        /* Slot 1 is idle: what it reported last is stale. The MMU status
         * belongs to the chain on slot 0 and is left for its Reap. */
        (void)MkJobTakeStatus(&A->Gpu, 1);
        MkJobStartEx(&A->Gpu, 1, c->Jc, A->AheadFlag, A->FlushReduce, s->FlushId);
    }
}

/* The submission whose chain was started ahead is the head now: that chain
 * is the running one. */
static void AheadPromote(MW_ADAPTER *A)
{
    MW_SUBMISSION *s = &A->Queue[A->QHead];

    A->AheadOn = FALSE;
    A->Running = TRUE;
    A->RunningSlot = 1;
    A->RunningCtx = s->Ctx;
    A->RunningFlag = A->AheadFlag;
    A->StopAsked = FALSE;
    A->JobStart = A->AheadStart;
    A->JobStartTick = A->AheadStartTick;
    A->AheadCounted = FALSE;
}

/* Start the next job chain, completing every submission that has none left
 * and answering a preemption request when nothing is running. Called with
 * the queue owned (interrupt level). */
static void Kick(MW_ADAPTER *A)
{
    while (!A->Running && A->QCount != 0) {
        MW_SUBMISSION *s = &A->Queue[A->QHead];

        /* JobOverlap: its first chain is already on the GPU. */
        if (A->AheadOn && A->AheadIdx == A->QHead) {
            AheadPromote(A);
            break;
        }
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
        FirstChain(A, s);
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
        A->AheadCounted = FALSE;
        (void)MkJobTakeStatus(&A->Gpu, c->Slot);
        InterlockedExchange(&A->Gpu.MmuIrqStatus, 0);
        if (A->FlushReduce)
            MkJobStartEx(&A->Gpu, c->Slot, jc, A->RunningFlag, TRUE, s->FlushId);
        else
            MkJobStart(&A->Gpu, c->Slot, jc, A->RunningFlag);
    }
    MaybeAhead(A);
    BusyUpdate(A);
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

#define MW_REAP_NONE    0       /* still running */
#define MW_REAP_DONE    1       /* finished, or soft-stopped to be resumed */
#define MW_REAP_FAILED  2       /* faulted or timed out: the GPU is to be reset */

/* Collect the head's running chain. On a failure the rest of the head's
 * submission is dropped (its later chains depend on it); the caller resets
 * the GPU. */
static ULONG ReapHead(MW_ADAPTER *A, BOOLEAN CheckTimeout)
{
    MK_GPU *gpu = &A->Gpu;
    ULONG slot = A->RunningSlot;
    ULONG bits;
    BOOLEAN failed;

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
                    return MW_REAP_DONE;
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
        return MW_REAP_NONE;
    }

    OverlapEnded(A);
    JobEnded(A, failed ? MW_PERF_JOB_FAILED | (A->LastJsStatus & 0xFF) : JS_STATUS_DONE, CheckTimeout);
    A->Running = FALSE;
    A->StopAsked = FALSE;
    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->JobStartTick);
    if (!failed) {
        A->JobsDone++;
        return MW_REAP_DONE;
    }
    A->JobsFailed++;
    A->Queue[A->QHead].Next = A->Queue[A->QHead].Count;
    A->Queue[A->QHead].ResumeTail = 0;
    return MW_REAP_FAILED;
}

/* JobOverlap: the chain started ahead on slot 1 has ended. A failed one
 * drops the rest of its submission, which completes in its turn. */
static void AheadEnded(MW_ADAPTER *A, BOOLEAN Failed, BOOLEAN ByPoll)
{
    MW_SUBMISSION *s = &A->Queue[A->AheadIdx];

    if (A->Running)
        OverlapEnded(A);    /* the head's chain still ran: both until now */
    ChainEnded(A, 1, A->AheadStartTick, s, Failed ? MW_PERF_JOB_FAILED | (A->LastJsStatus & 0xFF) : JS_STATUS_DONE,
               ByPoll);
    MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->AheadStartTick);
    A->AheadOn = FALSE;
    if (Failed) {
        A->JobsFailed++;
        s->Next = s->Count;
        s->ResumeTail = 0;
    } else {
        A->JobsDone++;
    }
}

static ULONG ReapAhead(MW_ADAPTER *A, BOOLEAN CheckTimeout)
{
    MK_GPU *gpu = &A->Gpu;
    ULONG bits = MkJobTakeStatus(gpu, 1);
    BOOLEAN failed;

    if (bits & (1u << 17) || gpu->MmuIrqStatus != 0) {
        A->LastJsStatus = MkJobSlotStatus(gpu, 1);
        failed = TRUE;
    } else if (bits & (1u << 1)) {
        failed = FALSE;
    } else if (CheckTimeout && (KeQueryInterruptTime() - A->AheadStart) / 10000 > MW_JOB_TIMEOUT_MS) {
        A->LastJsStatus = MkJobSlotStatus(gpu, 1);
        MkJobHardStop(gpu, 1);
        A->JobsTimedOut++;
        failed = TRUE;
    } else {
        return MW_REAP_NONE;
    }
    AheadEnded(A, failed, CheckTimeout);
    return failed ? MW_REAP_FAILED : MW_REAP_DONE;
}

/* Collect what ended. TRUE if a chain finished, either way, or stopped. */
static BOOLEAN Reap(MW_ADAPTER *A, BOOLEAN CheckTimeout)
{
    MK_GPU *gpu = &A->Gpu;
    ULONG ahead = A->AheadOn ? ReapAhead(A, CheckTimeout) : MW_REAP_NONE;
    ULONG head = A->Running ? ReapHead(A, CheckTimeout) : MW_REAP_NONE;

    if (ahead == MW_REAP_FAILED || head == MW_REAP_FAILED) {
        /* A fault leaves the address space stopped for both slots, and the
         * reset below stops whatever still runs: that chain's submission
         * loses the rest of its chains as well. */
        if (A->AheadOn)
            AheadEnded(A, TRUE, CheckTimeout);
        if (A->Running) {
            OverlapEnded(A);
            JobEnded(A, MW_PERF_JOB_FAILED | JS_STATUS_TERMINATED, CheckTimeout);
            A->Running = FALSE;
            A->StopAsked = FALSE;
            MwTickAdd(&A->JobTicks, &A->JobMaxTicks, A->JobStartTick);
            A->JobsFailed++;
            A->Queue[A->QHead].Next = A->Queue[A->QHead].Count;
            A->Queue[A->QHead].ResumeTail = 0;
        }
        /* Above 600 MHz a fault may be the clock: back to 594 MHz first. */
        MwGpuClkFallback(A);
        A->LastFaultStatus = gpu->LastMmuFault;
        A->LastFaultAddress = gpu->LastFaultAddress;
        gpu->Resets++;
        if (!MkGpuBringup(gpu))
            A->GpuUp = FALSE;
    }
    BusyUpdate(A);
    return ahead != MW_REAP_NONE || head != MW_REAP_NONE;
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
    /* JobFlushReduce: the UMD wrote the commands before this; a cache
     * flush after this read makes the chains' start flush redundant. */
    q->FlushId = a->FlushReduce && a->GpuUp ? MkLatestFlushId(&a->Gpu) : 0;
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

    /* HdmiExtend: source 0's target only while source 0 has a path. */
    if (!MwDualOn(a) || a->PathActive) {
        n.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n.CrtcVsync.VidPnTargetId = a->Hdmi.ActiveTarget;     /* 0 unless HdmiHpd moved VP0 to HDMI */
        /* The flip this vsync completes: the one whose pixels are shown. */
        n.CrtcVsync.PhysicalAddress = a->CopyThread != NULL ? a->ShownAddr : a->ScanAddr;
        MwRing(MW_RING_VSYNC, n.CrtcVsync.VidPnTargetId, (ULONG64)n.CrtcVsync.PhysicalAddress.QuadPart);
        a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n);
    }
    /* And source 1's target, from the same emulated tick (hpd.c). */
    if (MwDualOn(a) && a->Hdmi.S2.Active) {
        DXGKARGCB_NOTIFY_INTERRUPT_DATA n2 = {0};
        n2.InterruptType = DXGK_INTERRUPT_CRTC_VSYNC;
        n2.CrtcVsync.VidPnTargetId = a->Hdmi.S2.Target;
        n2.CrtcVsync.PhysicalAddress = a->Hdmi.S2.ShownAddr;
        MwRing(MW_RING_VSYNC, n2.CrtcVsync.VidPnTargetId, (ULONG64)n2.CrtcVsync.PhysicalAddress.QuadPart);
        a->Dxgk.DxgkCbNotifyInterrupt(a->Dxgk.DeviceHandle, &n2);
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
    src = (PUCHAR)MmGetSystemAddressForMdlSafe(P->Mdl, NormalPagePriority | MdlMappingNoExecute);
    if (src == NULL) {
        A->FlipCopySkips++;
        return;
    }
    src += (SIZE_T)P->MdlPage << PAGE_SHIFT;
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
    for (ULONG y = 0; y < h; y++)
        RtlCopyMemory(A->FbVa + (SIZE_T)y * A->Fb.Pitch, src + (SIZE_T)y * pitch, (SIZE_T)w * 4);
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
    if (MwDualOn(a) && a->Hdmi.S2.Active) {
        MW_SRC2 *s2 = &a->Hdmi.S2;
        LONG seq = s2->FlipSeq;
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
        if (MwDualOn(a) && a->Hdmi.S2.CopyBusy)
            MwDualCopy(a);
        ExReleaseFastMutex(&a->CopyLock);
        InterlockedExchange(&a->CopyBusy, 0);
        if (MwDualOn(a))
            InterlockedExchange(&a->Hdmi.S2.CopyBusy, 0);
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
    if (a->Gpu.Regs != NULL && a->GpuUp) {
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
    t->AheadOn = a->AheadOn;
    if (a->AheadOn) {
        t->AheadMs = (ULONG)((it - a->AheadStart) / 10000);
        t->AheadFence = a->Queue[a->AheadIdx].FenceId;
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
    if (a->AheadOn)
        MkJobHardStop(&a->Gpu, 1);
    a->Running = FALSE;
    a->AheadOn = FALSE;
    BusyUpdate(a);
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

NTSTATUS APIENTRY MwResetFromTimeout(IN_CONST_HANDLE hAdapter)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;
    a->TdrNode = 0xFFFFFFFFu;
    (void)Synchronize(a, SyncReset, a);
    MwTdrLogQueue(a);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwRestartFromTimeout(IN_CONST_HANDLE hAdapter)
{
    UNREFERENCED_PARAMETER(hAdapter);
    return STATUS_SUCCESS;
}

NTSTATUS APIENTRY MwCollectDbgInfo(IN_CONST_HANDLE hAdapter, const DXGKARG_COLLECTDBGINFO *Arg)
{
    MW_ADAPTER *a = (MW_ADAPTER *)hAdapter;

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
    UNREFERENCED_PARAMETER(hAdapter);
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
            (void)RtlStringCbCopyW(Arg->FriendlyName, sizeof(Arg->FriendlyName), L"Mali-G52 paging");
            return STATUS_SUCCESS;
        }
    }
    Arg->EngineType = DXGK_ENGINE_TYPE_3D;
    (void)RtlStringCbCopyW(Arg->FriendlyName, sizeof(Arg->FriendlyName), L"Mali-G52 job manager");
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
