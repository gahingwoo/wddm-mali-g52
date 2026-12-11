// SPDX-License-Identifier: GPL-2.0
/*
 * malicsf: KMDF side. Binds the GPU of the edk2 TaishanPi 4M DSDT
 * (ACPI\RKCP7410, the device g610probe binds: install one or the other),
 * exposes \\.\MaliG52 with VERSION "panthor", and hands every request to
 * csf_transport() in the caller's thread (user mappings are made in the
 * calling process; waits block there). A worker thread runs csf_service()
 * on every interrupt and every 10 ms, so jobs complete and dependent jobs
 * start with nobody waiting.
 *
 * Firmware contract as for g610probe: _CRS is one Memory32Fixed at
 * 0xFB000000 (2 MiB) and three interrupts, job, mmu, gpu; the firmware has
 * powered PD_GPU and ungated the GPU clocks; mali_csffw.bin (arch10.8) is in
 * System32\drivers or the driver's folder.
 *
 * Counters and the bring-up log go to the device's registry key:
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7410" /s
 */
#include <ntddk.h>
#include <wdf.h>
#include <ntstrsafe.h>
#if defined(_M_ARM64)
#include <intrin.h>
#ifndef ARM64_SYSREG
#define ARM64_SYSREG(op0, op1, crn, crm, op2) \
    ((((op0) & 1) << 14) | (((op1) & 7) << 11) | (((crn) & 15) << 7) | (((crm) & 15) << 3) | ((op2) & 7))
#endif
#endif
#include "csf.h"

#define CSF_TAG         'fsCM'
#define MMIO_MIN        0x200000u       /* doorbells up to 31 and the LATEST_FLUSH_ID page */
#define FW_MAX          (4u * 1024 * 1024)

/* RK3588 PMU: PD_GPU state (Linux pm-domains.c, rk3588_pmu and RK3588_PD_GPU). */
#define PMU_PA                  0xfd8d8000ULL
#define PMU_IDLE_ACK            0x118
#define PMU_IDLE_STATUS         0x120
#define PMU_REPAIR_STATUS       0x290

/* maliwddm's cache.asm: DC CVAC / DC CIVAC by VA, then DSB SY. */
VOID MwDcClean(PVOID Va, SIZE_T Length);
VOID MwDcCleanInvalidate(PVOID Va, SIZE_T Length);

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE Device;
    volatile UCHAR *Gpu;
    SIZE_T GpuLength;
    PHYSICAL_ADDRESS GpuPa;
    WDFINTERRUPT Irq[3];                /* job, mmu, gpu */
    volatile LONG JobBits, GpuBits, MmuBits;
    volatile LONG MmuFaultStatus;
    volatile LONG64 MmuFaultAddr;
    KEVENT JobEvent, GpuEvent;          /* synchronization: the bring-up's waits */
    KEVENT WorkEvent;                   /* synchronization: an interrupt for the worker */
    KEVENT ProgressEvent;               /* notification: something may have completed */
    ERESOURCE Lock;                     /* the driver lock; held at PASSIVE_LEVEL */
    BOOLEAN LockReady;
    HANDLE Key;
    PUCHAR Fw;
    SIZE_T FwSize;
    BOOLEAN Skip;
    BOOLEAN Up;
    PKTHREAD Worker;
    volatile LONG StopWorker;
    struct csf_os Os;
    struct csf_dev Dev;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

typedef struct csf_file CSF_FILE;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(CSF_FILE, GetFile)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD CsfEvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE CsfEvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE CsfEvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED CsfEvtD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED CsfEvtD0ExitPreInterruptsDisabled;
EVT_WDF_INTERRUPT_ISR CsfJobIsr, CsfMmuIsr, CsfGpuIsr;
EVT_WDF_INTERRUPT_DPC CsfJobDpc, CsfMmuDpc, CsfGpuDpc;
EVT_WDF_IO_IN_CALLER_CONTEXT CsfEvtIoInCallerContext;
EVT_WDF_DEVICE_FILE_CREATE CsfEvtFileCreate;
EVT_WDF_FILE_CLEANUP CsfEvtFileCleanup;
EVT_WDF_OBJECT_CONTEXT_CLEANUP CsfEvtDeviceCleanup;

static WCHAR g_DriverDir[512];

/* The os callbacks get the device context. */
static PDEVICE_CONTEXT C(void *Ctx)
{
    return (PDEVICE_CONTEXT)Ctx;
}

/* ---------------------------------------------------------------- */
/* Log: registry values under Device Parameters, and DbgPrint         */
/* ---------------------------------------------------------------- */

static void RegSet(PDEVICE_CONTEXT c, PCWSTR Name, ULONG Type, const void *Data, ULONG Size)
{
    UNICODE_STRING n;

    if (!c->Key || KeGetCurrentIrql() != PASSIVE_LEVEL)
        return;
    RtlInitUnicodeString(&n, Name);
    (void)ZwSetValueKey(c->Key, &n, 0, Type, (PVOID)Data, Size);
}

static BOOLEAN RegGetDword(PDEVICE_CONTEXT c, PCWSTR Name, ULONG *Out)
{
    ULONG64 buf[(sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 8 + 7) / 8];
    PKEY_VALUE_PARTIAL_INFORMATION v = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    UNICODE_STRING n;
    ULONG len;

    if (!c->Key)
        return FALSE;
    RtlInitUnicodeString(&n, Name);
    if (!NT_SUCCESS(ZwQueryValueKey(c->Key, &n, KeyValuePartialInformation, v, sizeof(buf), &len)))
        return FALSE;
    if (v->Type != REG_DWORD || v->DataLength != 4)
        return FALSE;
    *Out = *(ULONG *)v->Data;
    return TRUE;
}

static void PlatLog(void *Ctx, const char *Name, u64 Val)
{
    PDEVICE_CONTEXT c = C(Ctx);
    WCHAR wname[64];
    ULONG i;

    for (i = 0; Name[i] && i + 1 < ARRAYSIZE(wname); i++)
        wname[i] = (WCHAR)(UCHAR)Name[i];
    wname[i] = 0;
    if (Val <= 0xffffffffull) {
        ULONG v = (ULONG)Val;

        RegSet(c, wname, REG_DWORD, &v, sizeof(v));
    } else {
        RegSet(c, wname, REG_QWORD, &Val, sizeof(Val));
    }
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "malicsf: %s = 0x%llx\n", Name, (unsigned long long)Val);
}

static void PlatMsg(void *Ctx, const char *Text)
{
    UNREFERENCED_PARAMETER(Ctx);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "malicsf: %s\n", Text);
}

/* ---------------------------------------------------------------- */
/* g610_plat                                                         */
/* ---------------------------------------------------------------- */

static u32 PlatRd(void *Ctx, u32 Off)
{
    PDEVICE_CONTEXT c = C(Ctx);

    if (!c->Gpu || Off + 4 > c->GpuLength)
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(c->Gpu + Off));
}

static void PlatWr(void *Ctx, u32 Off, u32 Val)
{
    PDEVICE_CONTEXT c = C(Ctx);

    if (!c->Gpu || Off + 4 > c->GpuLength)
        return;
    WRITE_REGISTER_ULONG((volatile ULONG *)(c->Gpu + Off), Val);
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

static u32 WaitBits(PDEVICE_CONTEXT c, volatile LONG *Bits, PKEVENT Ev, u32 Mask, u32 Ms)
{
    u64 end = PlatNowUs(c) + (u64)Ms * 1000;
    u32 got = (u32)InterlockedExchange(Bits, 0);

    while (Mask && !(got & Mask)) {
        LARGE_INTEGER to;
        u64 now = PlatNowUs(c);

        if (now >= end)
            break;
        to.QuadPart = -(LONGLONG)((end - now) * 10);
        (void)KeWaitForSingleObject(Ev, Executive, KernelMode, FALSE, &to);
        got |= (u32)InterlockedExchange(Bits, 0);
    }
    return got;
}

static u32 PlatWaitJob(void *Ctx, u32 Mask, u32 Ms)
{
    PDEVICE_CONTEXT c = C(Ctx);

    return WaitBits(c, &c->JobBits, &c->JobEvent, Mask, Ms);
}

static u32 PlatWaitGpu(void *Ctx, u32 Mask, u32 Ms)
{
    PDEVICE_CONTEXT c = C(Ctx);

    return WaitBits(c, &c->GpuBits, &c->GpuEvent, Mask, Ms);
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
/* csf_os: memory                                                    */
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
    /* Write-combined, or cached for DRM_PANTHOR_BO_WB_MMAP (BO_SYNC then
     * cleans). Every mapping of the pages uses the same type. 40-bit PAs,
     * as MMU_FEATURES says. */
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

/* Runs in the calling process (IoInCallerContext, or file cleanup). */
static int OsMemMapUser(void *Ctx, struct csf_mem *M, u64 Size, u64 *Uva, void **Cookie)
{
    CSF_MEM_OS *o = (CSF_MEM_OS *)M->os;
    PVOID va = NULL;

    UNREFERENCED_PARAMETER(Ctx);
    UNREFERENCED_PARAMETER(Size);
    __try {
        va = MmMapLockedPagesSpecifyCache(o->Mdl, UserMode, o->Cache, NULL, FALSE,
                                          (ULONG)NormalPagePriority | MdlMappingNoExecute);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        va = NULL;
    }
    if (!va)
        return -MK_ENOMEM;
    *Uva = (u64)(ULONG_PTR)va;
    *Cookie = va;
    return 0;
}

static void OsMemUnmapUser(void *Ctx, struct csf_mem *M, void *Cookie)
{
    UNREFERENCED_PARAMETER(Ctx);
    MmUnmapLockedPages(Cookie, ((CSF_MEM_OS *)M->os)->Mdl);
}

/* BO_SYNC: the GPU is not coherent, the CPU's lines go to memory. */
static void OsMemSync(void *Ctx, struct csf_mem *M, u64 Off, u64 Size, int Invalidate)
{
    UNREFERENCED_PARAMETER(Ctx);
    if (Invalidate)
        MwDcCleanInvalidate((PUCHAR)M->kva + Off, (SIZE_T)Size);
    else
        MwDcClean((PUCHAR)M->kva + Off, (SIZE_T)Size);
}

typedef struct _CSF_MMIO_MAP {
    PMDL Mdl;
    PVOID Va;
} CSF_MMIO_MAP;

/*
 * The LATEST_FLUSH_ID page (CSF_GPU_LATEST_FLUSH_ID, the GPU's registers +
 * 64 KiB), as Linux panthor maps it for Mesa. An MDL over the kernel's
 * mapping of the register page, mapped uncached into the process. The WDK
 * gives no read-only user mapping of an MDL; the page holds only that
 * read-only register, so a write from the process changes nothing.
 */
static int OsMmioMapUser(void *Ctx, u64 *Uva, void **Cookie)
{
    PDEVICE_CONTEXT c = C(Ctx);
    CSF_MMIO_MAP *m;

    if (!c->Gpu || c->GpuLength < CSF_GPU_LATEST_FLUSH_ID + PAGE_SIZE)
        return -MK_ENODEV;
    m = (CSF_MMIO_MAP *)ExAllocatePool2(POOL_FLAG_NON_PAGED, sizeof(*m), CSF_TAG);
    if (!m)
        return -MK_ENOMEM;
    m->Mdl = IoAllocateMdl((PVOID)(c->Gpu + CSF_GPU_LATEST_FLUSH_ID), PAGE_SIZE, FALSE, FALSE, NULL);
    if (!m->Mdl) {
        ExFreePoolWithTag(m, CSF_TAG);
        return -MK_ENOMEM;
    }
    MmBuildMdlForNonPagedPool(m->Mdl);
    m->Va = NULL;
    __try {
        m->Va = MmMapLockedPagesSpecifyCache(m->Mdl, UserMode, MmNonCached, NULL, FALSE,
                                             (ULONG)NormalPagePriority | MdlMappingNoExecute);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        m->Va = NULL;
    }
    if (!m->Va) {
        IoFreeMdl(m->Mdl);
        ExFreePoolWithTag(m, CSF_TAG);
        return -MK_ENOMEM;
    }
    *Uva = (u64)(ULONG_PTR)m->Va;
    *Cookie = m;
    return 0;
}

static void OsMmioUnmapUser(void *Ctx, void *Cookie)
{
    CSF_MMIO_MAP *m = (CSF_MMIO_MAP *)Cookie;

    UNREFERENCED_PARAMETER(Ctx);
    MmUnmapLockedPages(m->Va, m->Mdl);
    IoFreeMdl(m->Mdl);
    ExFreePoolWithTag(m, CSF_TAG);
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

/* An ERESOURCE keeps the holder at PASSIVE_LEVEL: user mappings, registry
 * writes and waits all happen under the lock. */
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
    PDEVICE_CONTEXT c = C(Ctx);
    LARGE_INTEGER to;

    to.QuadPart = -(LONGLONG)Us * 10;
    (void)KeWaitForSingleObject(&c->ProgressEvent, Executive, KernelMode, FALSE, &to);
    KeClearEvent(&c->ProgressEvent);
}

static void OsWake(void *Ctx)
{
    KeSetEvent(&C(Ctx)->ProgressEvent, IO_NO_INCREMENT, FALSE);
}

static u32 OsTakeMmuIrq(void *Ctx, u32 *Status, u64 *Addr)
{
    PDEVICE_CONTEXT c = C(Ctx);
    u32 bits = (u32)InterlockedExchange(&c->MmuBits, 0);

    *Status = (u32)c->MmuFaultStatus;
    *Addr = (u64)c->MmuFaultAddr;
    return bits;
}

/* ---------------------------------------------------------------- */
/* Interrupts and the worker                                         */
/* ---------------------------------------------------------------- */

static PDEVICE_CONTEXT IrqContext(WDFINTERRUPT Interrupt)
{
    return GetContext(WdfInterruptGetDevice(Interrupt));
}

BOOLEAN CsfJobIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEVICE_CONTEXT c = IrqContext(Interrupt);
    ULONG st;

    UNREFERENCED_PARAMETER(MessageID);
    st = PlatRd(c, JOB_INT_STAT);
    if (!st)
        return FALSE;
    PlatWr(c, JOB_INT_CLEAR, st);
    InterlockedOr(&c->JobBits, (LONG)st);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

BOOLEAN CsfGpuIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEVICE_CONTEXT c = IrqContext(Interrupt);
    ULONG st;

    UNREFERENCED_PARAMETER(MessageID);
    st = PlatRd(c, GPU_INT_STAT);
    if (!st)
        return FALSE;
    PlatWr(c, GPU_INT_CLEAR, st);
    InterlockedOr(&c->GpuBits, (LONG)st);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

/* The fault registers of the lowest faulting AS are read here, before
 * the clear lets the next fault in. */
BOOLEAN CsfMmuIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEVICE_CONTEXT c = IrqContext(Interrupt);
    ULONG st, as;

    UNREFERENCED_PARAMETER(MessageID);
    st = PlatRd(c, MMU_INT_STAT);
    if (!st)
        return FALSE;
    for (as = 0; as < 8; as++)
        if (st & MMU_IRQ_AS(as)) {
            c->MmuFaultStatus = (LONG)PlatRd(c, AS_BASE(as) + AS_FAULTSTATUS);
            c->MmuFaultAddr = (LONG64)(PlatRd(c, AS_BASE(as) + AS_FAULTADDRESS) |
                                       ((u64)PlatRd(c, AS_BASE(as) + AS_FAULTADDRESS + 4) << 32));
            break;
        }
    PlatWr(c, MMU_INT_CLEAR, st);
    InterlockedOr(&c->MmuBits, (LONG)st);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

VOID CsfJobDpc(WDFINTERRUPT Interrupt, WDFOBJECT Object)
{
    PDEVICE_CONTEXT c = IrqContext(Interrupt);

    UNREFERENCED_PARAMETER(Object);
    KeSetEvent(&c->JobEvent, IO_NO_INCREMENT, FALSE);
    KeSetEvent(&c->WorkEvent, IO_NO_INCREMENT, FALSE);
}

VOID CsfGpuDpc(WDFINTERRUPT Interrupt, WDFOBJECT Object)
{
    UNREFERENCED_PARAMETER(Object);
    KeSetEvent(&IrqContext(Interrupt)->GpuEvent, IO_NO_INCREMENT, FALSE);
}

VOID CsfMmuDpc(WDFINTERRUPT Interrupt, WDFOBJECT Object)
{
    UNREFERENCED_PARAMETER(Object);
    KeSetEvent(&IrqContext(Interrupt)->WorkEvent, IO_NO_INCREMENT, FALSE);
}

static VOID Worker(PVOID Ctx)
{
    PDEVICE_CONTEXT c = C(Ctx);
    LARGE_INTEGER tick;

    tick.QuadPart = -10LL * 10000;      /* 10 ms: timeouts, and a lost interrupt */
    while (!c->StopWorker) {
        (void)KeWaitForSingleObject(&c->WorkEvent, Executive, KernelMode, FALSE, &tick);
        if (c->StopWorker)
            break;
        OsLock(c);
        csf_service(&c->Dev);
        OsUnlock(c);
        KeSetEvent(&c->ProgressEvent, IO_NO_INCREMENT, FALSE);
    }
    PsTerminateSystemThread(STATUS_SUCCESS);
}

static NTSTATUS WorkerStart(PDEVICE_CONTEXT c)
{
    OBJECT_ATTRIBUTES oa;
    HANDLE h;
    NTSTATUS st;

    c->StopWorker = 0;
    InitializeObjectAttributes(&oa, NULL, OBJ_KERNEL_HANDLE, NULL, NULL);
    st = PsCreateSystemThread(&h, THREAD_ALL_ACCESS, &oa, NULL, NULL, Worker, c);
    if (!NT_SUCCESS(st))
        return st;
    st = ObReferenceObjectByHandle(h, THREAD_ALL_ACCESS, *PsThreadType, KernelMode, (PVOID *)&c->Worker, NULL);
    ZwClose(h);
    return st;
}

static void WorkerStop(PDEVICE_CONTEXT c)
{
    if (!c->Worker)
        return;
    InterlockedExchange(&c->StopWorker, 1);
    KeSetEvent(&c->WorkEvent, IO_NO_INCREMENT, FALSE);
    (void)KeWaitForSingleObject(c->Worker, Executive, KernelMode, FALSE, NULL);
    ObDereferenceObject(c->Worker);
    c->Worker = NULL;
}

/* ---------------------------------------------------------------- */
/* Firmware file                                                     */
/* ---------------------------------------------------------------- */

static NTSTATUS CsfReadFile(PCWSTR Path, PUCHAR *Out, SIZE_T *OutSize)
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

static NTSTATUS LoadFirmware(PDEVICE_CONTEXT c)
{
    WCHAR path[600];
    NTSTATUS st;

    st = CsfReadFile(L"\\SystemRoot\\System32\\drivers\\mali_csffw.bin", &c->Fw, &c->FwSize);
    PlatLog(c, "FwOpenSystem32Drivers", (ULONG)st);
    if (NT_SUCCESS(st) || !g_DriverDir[0])
        return st;
    if (!NT_SUCCESS(RtlStringCbPrintfW(path, sizeof(path), L"%wsmali_csffw.bin", g_DriverDir)))
        return st;
    st = CsfReadFile(path, &c->Fw, &c->FwSize);
    PlatLog(c, "FwOpenDriverDir", (ULONG)st);
    return st;
}

/* PD_GPU on and its bus not idle, or a GPU access is an SError. */
static NTSTATUS CheckPowerDomain(PDEVICE_CONTEXT c)
{
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *pmu;
    ULONG repair, idle, ack;

    pa.QuadPart = PMU_PA;
    pmu = (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!pmu)
        return STATUS_INSUFFICIENT_RESOURCES;
    repair = READ_REGISTER_ULONG((volatile ULONG *)(pmu + PMU_REPAIR_STATUS));
    idle = READ_REGISTER_ULONG((volatile ULONG *)(pmu + PMU_IDLE_STATUS));
    ack = READ_REGISTER_ULONG((volatile ULONG *)(pmu + PMU_IDLE_ACK));
    MmUnmapIoSpace((PVOID)pmu, PAGE_SIZE);
    PlatLog(c, "PmuRepairStatus", repair);
    if (!(repair & 2) || (idle & 1) || (ack & 1)) {
        PlatMsg(c, "PD_GPU is off or its bus is idle; the firmware must power it");
        return STATUS_DEVICE_NOT_READY;
    }
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- */
/* PnP and power                                                     */
/* ---------------------------------------------------------------- */

NTSTATUS CsfEvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw, WDFCMRESLIST ResourcesTranslated)
{
    static const PFN_WDF_INTERRUPT_ISR isr[3] = { CsfJobIsr, CsfMmuIsr, CsfGpuIsr };
    static const PFN_WDF_INTERRUPT_DPC dpc[3] = { CsfJobDpc, CsfMmuDpc, CsfGpuDpc };
    PDEVICE_CONTEXT c = GetContext(Device);
    ULONG i, n, nirq = 0, val;
    BOOLEAN haveMem = FALSE;
    NTSTATUS st;

    c->Device = Device;
    st = IoOpenDeviceRegistryKey(WdfDeviceWdmGetPhysicalDevice(Device), PLUGPLAY_REGKEY_DEVICE,
                                 KEY_ALL_ACCESS, &c->Key);
    if (!NT_SUCCESS(st))
        c->Key = NULL;
    PlatLog(c, "Up", 0);
    if (RegGetDword(c, L"Disable", &val) && val) {
        PlatMsg(c, "Disable is set; not touching the GPU");
        c->Skip = TRUE;
        return STATUS_SUCCESS;
    }
    n = WdfCmResourceListGetCount(ResourcesTranslated);
    for (i = 0; i < n; i++) {
        PCM_PARTIAL_RESOURCE_DESCRIPTOR t = WdfCmResourceListGetDescriptor(ResourcesTranslated, i);
        PCM_PARTIAL_RESOURCE_DESCRIPTOR r = WdfCmResourceListGetDescriptor(ResourcesRaw, i);

        if (!t || !r)
            continue;
        if (t->Type == CmResourceTypeMemory && !haveMem) {
            c->GpuPa = t->u.Memory.Start;
            c->GpuLength = t->u.Memory.Length;
            haveMem = TRUE;
        } else if (t->Type == CmResourceTypeInterrupt && nirq < 3) {
            WDF_INTERRUPT_CONFIG cfg;

            WDF_INTERRUPT_CONFIG_INIT(&cfg, isr[nirq], dpc[nirq]);
            cfg.InterruptRaw = r;
            cfg.InterruptTranslated = t;
            st = WdfInterruptCreate(Device, &cfg, WDF_NO_OBJECT_ATTRIBUTES, &c->Irq[nirq]);
            if (!NT_SUCCESS(st))
                return st;
            nirq++;
        }
    }
    if (!haveMem || c->GpuLength < MMIO_MIN || nirq != 3) {
        PlatMsg(c, "_CRS must be one Memory32Fixed (2 MiB) and three interrupts: job, mmu, gpu");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }
    st = CheckPowerDomain(c);
    if (!NT_SUCCESS(st) && !(RegGetDword(c, L"IgnorePmu", &val) && val))
        return st;
    st = LoadFirmware(c);
    if (!NT_SUCCESS(st)) {
        PlatMsg(c, "mali_csffw.bin (arch10.8) not found: copy it to C:\\Windows\\System32\\drivers");
        return st;
    }
    c->Gpu = (volatile UCHAR *)MmMapIoSpaceEx(c->GpuPa, c->GpuLength, PAGE_READWRITE | PAGE_NOCACHE);
    if (!c->Gpu)
        return STATUS_INSUFFICIENT_RESOURCES;
    return STATUS_SUCCESS;
}

static void OsInit(PDEVICE_CONTEXT c)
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

/* Bring-up with the interrupts connected: M1, then the driver is up. */
NTSTATUS CsfEvtD0EntryPostInterruptsEnabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PDEVICE_CONTEXT c = GetContext(Device);
    int r;

    UNREFERENCED_PARAMETER(PreviousState);
    if (c->Skip || !c->Gpu || !c->Fw)
        return STATUS_SUCCESS;
    OsInit(c);
    OsLock(c);
    r = csf_init(&c->Dev, &c->Os, c->Fw, c->FwSize);
    OsUnlock(c);
    PlatLog(c, "InitResult", (u32)r);
    if (r) {
        OsLock(c);
        csf_fini(&c->Dev);
        OsUnlock(c);
        return STATUS_DEVICE_HARDWARE_ERROR;
    }
    c->Up = TRUE;
    PlatLog(c, "Up", 1);
    return WorkerStart(c);
}

/* Files are closed by now (no D0 exit with handles open: no idle power-down). */
NTSTATUS CsfEvtD0ExitPreInterruptsDisabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    PDEVICE_CONTEXT c = GetContext(Device);

    UNREFERENCED_PARAMETER(TargetState);
    WorkerStop(c);
    if (c->Up) {
        OsLock(c);
        csf_fini(&c->Dev);
        OsUnlock(c);
        c->Up = FALSE;
        PlatLog(c, "Up", 0);
    }
    return STATUS_SUCCESS;
}

NTSTATUS CsfEvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT c = GetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    if (c->Gpu) {
        PlatWr(c, GPU_INT_MASK, 0);
        PlatWr(c, JOB_INT_MASK, 0);
        PlatWr(c, MMU_INT_MASK, 0);
        MmUnmapIoSpace((PVOID)c->Gpu, c->GpuLength);
        c->Gpu = NULL;
    }
    if (c->Fw) {
        ExFreePoolWithTag(c->Fw, CSF_TAG);
        c->Fw = NULL;
    }
    if (c->Key) {
        ZwClose(c->Key);
        c->Key = NULL;
    }
    return STATUS_SUCCESS;
}

/* ---------------------------------------------------------------- */
/* Files and requests                                                */
/* ---------------------------------------------------------------- */

VOID CsfEvtFileCreate(WDFDEVICE Device, WDFREQUEST Request, WDFFILEOBJECT FileObject)
{
    PDEVICE_CONTEXT c = GetContext(Device);

    OsLock(c);
    csf_file_open(&c->Dev, GetFile(FileObject));
    OsUnlock(c);
    WdfRequestComplete(Request, STATUS_SUCCESS);
}

/* In the closing process: its mappings can still be undone. */
VOID CsfEvtFileCleanup(WDFFILEOBJECT FileObject)
{
    PDEVICE_CONTEXT c = GetContext(WdfFileObjectGetDevice(FileObject));

    OsLock(c);
    csf_file_close(&c->Dev, GetFile(FileObject));
    OsUnlock(c);
}

/* Synchronously, in the thread that sent it. */
VOID CsfEvtIoInCallerContext(WDFDEVICE Device, WDFREQUEST Request)
{
    PDEVICE_CONTEXT c = GetContext(Device);
    WDF_REQUEST_PARAMETERS params;
    WDFFILEOBJECT fo = WdfRequestGetFileObject(Request);
    PVOID buf = NULL;
    size_t len = 0;
    usize info = 0;
    NTSTATUS st;

    WDF_REQUEST_PARAMETERS_INIT(&params);
    WdfRequestGetParameters(Request, &params);
    if (params.Type != WdfRequestTypeDeviceControl || fo == NULL) {
        WdfRequestComplete(Request, STATUS_INVALID_DEVICE_REQUEST);
        return;
    }
    st = WdfRequestRetrieveInputBuffer(Request, 1, &buf, &len);
    if (!NT_SUCCESS(st)) {
        WdfRequestComplete(Request, st);
        return;
    }
    /* METHOD_BUFFERED: in and out share the system buffer. */
    if (csf_transport(&c->Dev, GetFile(fo), params.Parameters.DeviceIoControl.IoControlCode, buf,
                      params.Parameters.DeviceIoControl.InputBufferLength,
                      params.Parameters.DeviceIoControl.OutputBufferLength, &info)) {
        WdfRequestComplete(Request, STATUS_INVALID_PARAMETER);
        return;
    }
    WdfRequestCompleteWithInformation(Request, STATUS_SUCCESS, info);
}

NTSTATUS CsfEvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_FILEOBJECT_CONFIG fileCfg;
    WDF_OBJECT_ATTRIBUTES attr, fileAttr;
    DECLARE_CONST_UNICODE_STRING(name, MALIKM_DEVICE_NAME);
    DECLARE_CONST_UNICODE_STRING(link, MALIKM_DOS_NAME);
    /* SYSTEM and administrators: all; everyone else: read and write. */
    DECLARE_CONST_UNICODE_STRING(sddl, L"D:P(A;;GA;;;SY)(A;;GA;;;BA)(A;;GRGW;;;WD)");
    WDFDEVICE device;
    PDEVICE_CONTEXT c;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = CsfEvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = CsfEvtReleaseHardware;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled = CsfEvtD0EntryPostInterruptsEnabled;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled = CsfEvtD0ExitPreInterruptsDisabled;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_FILEOBJECT_CONFIG_INIT(&fileCfg, CsfEvtFileCreate, WDF_NO_EVENT_CALLBACK, CsfEvtFileCleanup);
    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&fileAttr, CSF_FILE);
    WdfDeviceInitSetFileObjectConfig(DeviceInit, &fileCfg, &fileAttr);
    WdfDeviceInitSetIoInCallerContextCallback(DeviceInit, CsfEvtIoInCallerContext);

    st = WdfDeviceInitAssignName(DeviceInit, &name);
    if (!NT_SUCCESS(st))
        return st;
    st = WdfDeviceInitAssignSDDLString(DeviceInit, &sddl);
    if (!NT_SUCCESS(st))
        return st;

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
    attr.EvtCleanupCallback = CsfEvtDeviceCleanup;
    st = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(st))
        return st;
    c = GetContext(device);
    c->Device = device;
    KeInitializeEvent(&c->JobEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->GpuEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->WorkEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->ProgressEvent, NotificationEvent, FALSE);
    st = ExInitializeResourceLite(&c->Lock);
    if (!NT_SUCCESS(st))
        return st;
    c->LockReady = TRUE;
    return WdfDeviceCreateSymbolicLink(device, &link);
}

VOID CsfEvtDeviceCleanup(WDFOBJECT Object)
{
    PDEVICE_CONTEXT c = GetContext((WDFDEVICE)Object);

    if (c->LockReady) {
        (void)ExDeleteResourceLite(&c->Lock);
        c->LockReady = FALSE;
    }
}

/* ImagePath is \SystemRoot\System32\DriverStore\FileRepository\malicsf.inf_..\malicsf.sys. */
static void FindDriverDir(PUNICODE_STRING RegistryPath)
{
    ULONG64 buf[(sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 512 * sizeof(WCHAR) + 7) / 8];
    PKEY_VALUE_PARTIAL_INFORMATION v = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    OBJECT_ATTRIBUTES oa;
    UNICODE_STRING n;
    HANDLE h;
    ULONG len, chars, i, cut = 0;
    WCHAR *s;

    InitializeObjectAttributes(&oa, RegistryPath, OBJ_KERNEL_HANDLE | OBJ_CASE_INSENSITIVE, NULL, NULL);
    if (!NT_SUCCESS(ZwOpenKey(&h, KEY_READ, &oa)))
        return;
    RtlInitUnicodeString(&n, L"ImagePath");
    if (NT_SUCCESS(ZwQueryValueKey(h, &n, KeyValuePartialInformation, v, sizeof(buf), &len)) &&
        (v->Type == REG_EXPAND_SZ || v->Type == REG_SZ)) {
        s = (WCHAR *)v->Data;
        chars = v->DataLength / sizeof(WCHAR);
        for (i = 0; i < chars && s[i]; i++)
            if (s[i] == L'\\')
                cut = i + 1;
        if (cut && cut < ARRAYSIZE(g_DriverDir) - 16) {
            const WCHAR *prefix = s[0] == L'\\' ? L"" : L"\\SystemRoot\\";
            WCHAR dir[512];

            RtlCopyMemory(dir, s, cut * sizeof(WCHAR));
            dir[cut] = 0;
            (void)RtlStringCbPrintfW(g_DriverDir, sizeof(g_DriverDir), L"%ws%ws", prefix, dir);
        }
    }
    ZwClose(h);
}

NTSTATUS DriverEntry(PDRIVER_OBJECT DriverObject, PUNICODE_STRING RegistryPath)
{
    WDF_DRIVER_CONFIG config;

    FindDriverDir(RegistryPath);
    WDF_DRIVER_CONFIG_INIT(&config, CsfEvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
