// SPDX-License-Identifier: GPL-2.0
/*
 * g610probe: milestones M1 and M2 for the Mali-G610 on the TaishanPi 4M
 * (RK3588). A KMDF driver for ACPI\RKCP7410 that identifies the GPU, builds
 * the MCU's page tables, loads mali_csffw.bin, boots the MCU and sends
 * GLB_PING (M1, g610_core.c), then starts one command stream group and runs
 * streams the driver writes itself (M2, g610_m2.c). This file is the Windows
 * side: resources, interrupts, memory, the firmware file and the log.
 *
 * Firmware contract (edk2 TaishanPi 4M DSDT): _CRS is one Memory32Fixed at
 * 0xFB000000, 2 MiB, then three interrupts in the order job, mmu, gpu; the
 * firmware has powered PD_GPU and ungated the GPU clocks.
 *
 * Everything goes to the device's "Device Parameters" key, readable over SSH:
 *   reg query "HKLM\SYSTEM\CurrentControlSet\Enum\ACPI\RKCP7410" /s
 * Result 1 = the MCU answered GLB_PING and every interrupt arrived.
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
#include "g610_core.h"

#define G610_TAG        'P016'
#define MMIO_MIN        0xa0000         /* up to doorbell 1, M2's stream doorbell */
#define FW_MAX          (4u * 1024 * 1024)
#define LOG_CHARS       32768

/* RK3588 PMU: PD_GPU state (Linux pm-domains.c, rk3588_pmu and RK3588_PD_GPU). */
#define PMU_PA                  0xfd8d8000ULL
#define PMU_IDLE_ACK            0x118   /* bit 0: GPU bus idle acknowledged */
#define PMU_IDLE_STATUS         0x120   /* bit 0: GPU bus idle */
#define PMU_REPAIR_STATUS       0x290   /* bit 1: PD_GPU on */

typedef struct _DEVICE_CONTEXT {
    WDFDEVICE Device;
    volatile UCHAR *Gpu;
    SIZE_T GpuLength;
    PHYSICAL_ADDRESS GpuPa;
    WDFINTERRUPT Irq[3];                /* job, mmu, gpu */
    volatile LONG JobBits, GpuBits, MmuBits;
    volatile LONG JobCount, GpuCount, MmuCount;
    volatile LONG As0FaultStatus, As1FaultStatus;
    KEVENT JobEvent, GpuEvent;
    HANDLE Key;
    WCHAR *Log;
    SIZE_T LogLen;
    PUCHAR Fw;
    SIZE_T FwSize;
    BOOLEAN Skip;
    BOOLEAN SkipM2;
    BOOLEAN Ran;
    BOOLEAN M2Ran;
    struct g610_plat Plat;
    struct g610_dev Dev;
    struct g610_m2 M2;
} DEVICE_CONTEXT, *PDEVICE_CONTEXT;
WDF_DECLARE_CONTEXT_TYPE_WITH_NAME(DEVICE_CONTEXT, GetContext)

DRIVER_INITIALIZE DriverEntry;
EVT_WDF_DRIVER_DEVICE_ADD G610EvtDeviceAdd;
EVT_WDF_DEVICE_PREPARE_HARDWARE G610EvtPrepareHardware;
EVT_WDF_DEVICE_RELEASE_HARDWARE G610EvtReleaseHardware;
EVT_WDF_DEVICE_D0_ENTRY_POST_INTERRUPTS_ENABLED G610EvtD0EntryPostInterruptsEnabled;
EVT_WDF_DEVICE_D0_EXIT_PRE_INTERRUPTS_DISABLED G610EvtD0ExitPreInterruptsDisabled;
EVT_WDF_INTERRUPT_ISR G610JobIsr, G610MmuIsr, G610GpuIsr;
EVT_WDF_INTERRUPT_DPC G610JobDpc, G610GpuDpc, G610MmuDpc;

/* The folder of g610probe.sys, from the service's ImagePath. */
static WCHAR g_DriverDir[512];

/* ---------------------------------------------------------------- */
/* Log: registry values under Device Parameters, a text trail, DbgPrint */
/* ---------------------------------------------------------------- */

static void RegSet(PDEVICE_CONTEXT c, PCWSTR Name, ULONG Type, const void *Data, ULONG Size)
{
    UNICODE_STRING n;

    if (!c->Key)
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

static void LogFlushText(PDEVICE_CONTEXT c)
{
    if (c->Log)
        RegSet(c, L"Log", REG_SZ, c->Log, (ULONG)((c->LogLen + 1) * sizeof(WCHAR)));
    if (c->Key)
        (void)ZwFlushKey(c->Key);
}

static void LogAppend(PDEVICE_CONTEXT c, const char *Text)
{
    if (!c->Log)
        return;
    while (*Text && c->LogLen + 2 < LOG_CHARS)
        c->Log[c->LogLen++] = (WCHAR)(UCHAR)*Text++;
    if (c->LogLen + 2 < LOG_CHARS)
        c->Log[c->LogLen++] = L'\n';
    c->Log[c->LogLen] = 0;
}

static void PlatLog(void *Ctx, const char *Name, u64 Val)
{
    PDEVICE_CONTEXT c = (PDEVICE_CONTEXT)Ctx;
    WCHAR wname[64];
    char line[96];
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
    (void)RtlStringCbPrintfA(line, sizeof(line), "  %s = 0x%llx", Name, (unsigned long long)Val);
    LogAppend(c, line);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "g610probe: %s = 0x%llx\n", Name, (unsigned long long)Val);
}

static void PlatMsg(void *Ctx, const char *Text)
{
    PDEVICE_CONTEXT c = (PDEVICE_CONTEXT)Ctx;

    LogAppend(c, Text);
    DbgPrintEx(DPFLTR_IHVDRIVER_ID, DPFLTR_ERROR_LEVEL, "g610probe: %s\n", Text);
    /* Each step reaches the disk before the next one touches the GPU. */
    LogFlushText(c);
}

static void Log32(PDEVICE_CONTEXT c, const char *Name, ULONG Val)
{
    PlatLog(c, Name, Val);
}

/* ---------------------------------------------------------------- */
/* Platform for g610_core                                            */
/* ---------------------------------------------------------------- */

static u32 PlatRd(void *Ctx, u32 Off)
{
    PDEVICE_CONTEXT c = (PDEVICE_CONTEXT)Ctx;

    if (!c->Gpu || Off + 4 > c->GpuLength)
        return 0;
    return READ_REGISTER_ULONG((volatile ULONG *)(c->Gpu + Off));
}

static void PlatWr(void *Ctx, u32 Off, u32 Val)
{
    PDEVICE_CONTEXT c = (PDEVICE_CONTEXT)Ctx;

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

static void *PlatAlloc(void *Ctx, usize Size, u64 PaLimit, u64 *Pa)
{
    PHYSICAL_ADDRESS low, high, skip;
    SIZE_T sz = ROUND_TO_PAGES(Size);
    PVOID va;

    UNREFERENCED_PARAMETER(Ctx);
    low.QuadPart = 0;
    high.QuadPart = (LONGLONG)PaLimit;
    skip.QuadPart = 0;
    /* Uncached, as m1probe used on the G52: no CPU cache maintenance needed. */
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
        to.QuadPart = -(LONGLONG)((end - now) * 10);    /* 100 ns units, relative */
        (void)KeWaitForSingleObject(Ev, Executive, KernelMode, FALSE, &to);
        got |= (u32)InterlockedExchange(Bits, 0);
    }
    return got;
}

static u32 PlatWaitJob(void *Ctx, u32 Mask, u32 Ms)
{
    PDEVICE_CONTEXT c = (PDEVICE_CONTEXT)Ctx;

    return WaitBits(c, &c->JobBits, &c->JobEvent, Mask, Ms);
}

static u32 PlatWaitGpu(void *Ctx, u32 Mask, u32 Ms)
{
    PDEVICE_CONTEXT c = (PDEVICE_CONTEXT)Ctx;

    return WaitBits(c, &c->GpuBits, &c->GpuEvent, Mask, Ms);
}

static u32 TimerHz(void)
{
#if defined(_M_ARM64)
    /* CNTFRQ_EL0: op0 3, op1 3, CRn 14, CRm 0, op2 0. */
    return (u32)_ReadStatusReg(ARM64_SYSREG(3, 3, 14, 0, 0));
#else
    return 0;
#endif
}

/* ---------------------------------------------------------------- */
/* Interrupts                                                        */
/* ---------------------------------------------------------------- */

static PDEVICE_CONTEXT IrqContext(WDFINTERRUPT Interrupt)
{
    return GetContext(WdfInterruptGetDevice(Interrupt));
}

BOOLEAN G610JobIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEVICE_CONTEXT c = IrqContext(Interrupt);
    ULONG st;

    UNREFERENCED_PARAMETER(MessageID);
    st = PlatRd(c, JOB_INT_STAT);
    if (!st)
        return FALSE;
    PlatWr(c, JOB_INT_CLEAR, st);
    InterlockedOr(&c->JobBits, (LONG)st);
    InterlockedIncrement(&c->JobCount);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

BOOLEAN G610GpuIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEVICE_CONTEXT c = IrqContext(Interrupt);
    ULONG st;

    UNREFERENCED_PARAMETER(MessageID);
    st = PlatRd(c, GPU_INT_STAT);
    if (!st)
        return FALSE;
    PlatWr(c, GPU_INT_CLEAR, st);
    InterlockedOr(&c->GpuBits, (LONG)st);
    InterlockedIncrement(&c->GpuCount);
    WdfInterruptQueueDpcForIsr(Interrupt);
    return TRUE;
}

BOOLEAN G610MmuIsr(WDFINTERRUPT Interrupt, ULONG MessageID)
{
    PDEVICE_CONTEXT c = IrqContext(Interrupt);
    ULONG st;

    UNREFERENCED_PARAMETER(MessageID);
    st = PlatRd(c, MMU_INT_STAT);
    if (!st)
        return FALSE;
    if (st & MMU_IRQ_AS(0))
        c->As0FaultStatus = (LONG)PlatRd(c, AS_BASE(0) + AS_FAULTSTATUS);
    if (st & MMU_IRQ_AS(G610_M2_AS))
        c->As1FaultStatus = (LONG)PlatRd(c, AS_BASE(G610_M2_AS) + AS_FAULTSTATUS);
    PlatWr(c, MMU_INT_CLEAR, st);
    InterlockedOr(&c->MmuBits, (LONG)st);
    InterlockedIncrement(&c->MmuCount);
    return TRUE;
}

VOID G610JobDpc(WDFINTERRUPT Interrupt, WDFOBJECT Object)
{
    UNREFERENCED_PARAMETER(Object);
    KeSetEvent(&IrqContext(Interrupt)->JobEvent, IO_NO_INCREMENT, FALSE);
}

VOID G610GpuDpc(WDFINTERRUPT Interrupt, WDFOBJECT Object)
{
    UNREFERENCED_PARAMETER(Object);
    KeSetEvent(&IrqContext(Interrupt)->GpuEvent, IO_NO_INCREMENT, FALSE);
}

VOID G610MmuDpc(WDFINTERRUPT Interrupt, WDFOBJECT Object)
{
    UNREFERENCED_PARAMETER(Interrupt);
    UNREFERENCED_PARAMETER(Object);
}

/* ---------------------------------------------------------------- */
/* Firmware file                                                     */
/* ---------------------------------------------------------------- */

static NTSTATUS G610ReadFile(PCWSTR Path, PUCHAR *Out, SIZE_T *OutSize)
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
    buf = (PUCHAR)ExAllocatePool2(POOL_FLAG_NON_PAGED, size, G610_TAG);
    if (!buf) {
        st = STATUS_INSUFFICIENT_RESOURCES;
        goto out;
    }
    off.QuadPart = 0;
    st = ZwReadFile(h, NULL, NULL, NULL, &iosb, buf, size, &off, NULL);
    if (NT_SUCCESS(st) && iosb.Information != size)
        st = STATUS_END_OF_FILE;
    if (!NT_SUCCESS(st)) {
        ExFreePoolWithTag(buf, G610_TAG);
        goto out;
    }
    *Out = buf;
    *OutSize = size;
out:
    ZwClose(h);
    return st;
}

/* Device Parameters FirmwarePath, then System32\drivers, then the driver's own folder. */
static NTSTATUS LoadFirmware(PDEVICE_CONTEXT c)
{
    ULONG64 buf[(sizeof(KEY_VALUE_PARTIAL_INFORMATION) + 520 * sizeof(WCHAR) + 7) / 8];
    PKEY_VALUE_PARTIAL_INFORMATION v = (PKEY_VALUE_PARTIAL_INFORMATION)buf;
    WCHAR path[600];
    UNICODE_STRING n;
    NTSTATUS st;
    ULONG len;

    RtlInitUnicodeString(&n, L"FirmwarePath");
    if (c->Key && NT_SUCCESS(ZwQueryValueKey(c->Key, &n, KeyValuePartialInformation, v, sizeof(buf) - sizeof(WCHAR), &len)) &&
        v->Type == REG_SZ && v->DataLength >= sizeof(WCHAR)) {
        ((WCHAR *)v->Data)[v->DataLength / sizeof(WCHAR)] = 0;
        st = G610ReadFile((PCWSTR)v->Data, &c->Fw, &c->FwSize);
        Log32(c, "FwOpenRegistryPath", (ULONG)st);
        if (NT_SUCCESS(st)) {
            Log32(c, "FwSource", 1);
            return st;
        }
    }

    st = G610ReadFile(L"\\SystemRoot\\System32\\drivers\\mali_csffw.bin", &c->Fw, &c->FwSize);
    Log32(c, "FwOpenSystem32Drivers", (ULONG)st);
    if (NT_SUCCESS(st)) {
        Log32(c, "FwSource", 2);
        return st;
    }

    if (g_DriverDir[0] &&
        NT_SUCCESS(RtlStringCbPrintfW(path, sizeof(path), L"%wsmali_csffw.bin", g_DriverDir))) {
        st = G610ReadFile(path, &c->Fw, &c->FwSize);
        Log32(c, "FwOpenDriverDir", (ULONG)st);
        if (NT_SUCCESS(st)) {
            Log32(c, "FwSource", 3);
            return st;
        }
    }
    return st;
}

/* ---------------------------------------------------------------- */
/* PnP and power                                                     */
/* ---------------------------------------------------------------- */

/* M2's group and AS1 first, then the MCU, then M2's memory if the GPU is quiet. */
static void Teardown(PDEVICE_CONTEXT c)
{
    if (c->Ran) {
        if (c->M2Ran)
            g610_m2_stop(&c->M2);
        g610_probe_stop(&c->Dev);
        if (c->M2Ran)
            g610_m2_free(&c->M2);
        c->M2Ran = FALSE;
        c->Ran = FALSE;
    }
}

static void ClearFlag(PDEVICE_CONTEXT c, PCWSTR Name)
{
    ULONG zero = 0;

    RegSet(c, Name, REG_DWORD, &zero, sizeof(zero));
    if (c->Key)
        (void)ZwFlushKey(c->Key);
}

static void ClearInProgress(PDEVICE_CONTEXT c)
{
    ClearFlag(c, L"InProgress");
}

/* PD_GPU on and its bus not idle, or a GPU access is an SError. */
static NTSTATUS CheckPowerDomain(PDEVICE_CONTEXT c)
{
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *pmu;
    ULONG repair, idle, ack;

    pa.QuadPart = PMU_PA;
    pmu = (volatile UCHAR *)MmMapIoSpaceEx(pa, PAGE_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (!pmu) {
        PlatMsg(c, "prepare: could not map the PMU");
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    repair = READ_REGISTER_ULONG((volatile ULONG *)(pmu + PMU_REPAIR_STATUS));
    idle = READ_REGISTER_ULONG((volatile ULONG *)(pmu + PMU_IDLE_STATUS));
    ack = READ_REGISTER_ULONG((volatile ULONG *)(pmu + PMU_IDLE_ACK));
    MmUnmapIoSpace((PVOID)pmu, PAGE_SIZE);
    Log32(c, "PmuRepairStatus", repair);
    Log32(c, "PmuIdleStatus", idle);
    Log32(c, "PmuIdleAck", ack);
    if (!(repair & 2) || (idle & 1) || (ack & 1)) {
        PlatMsg(c, "prepare: PD_GPU is off or its bus is idle; the firmware must power it. Not touching the GPU");
        return STATUS_DEVICE_NOT_READY;
    }
    return STATUS_SUCCESS;
}

NTSTATUS G610EvtPrepareHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesRaw, WDFCMRESLIST ResourcesTranslated)
{
    static const PFN_WDF_INTERRUPT_ISR isr[3] = { G610JobIsr, G610MmuIsr, G610GpuIsr };
    static const PFN_WDF_INTERRUPT_DPC dpc[3] = { G610JobDpc, G610MmuDpc, G610GpuDpc };
    static const char *const gsiv_name[3] = { "GsivJob", "GsivMmu", "GsivGpu" };
    PDEVICE_CONTEXT c = GetContext(Device);
    ULONG i, n, nirq = 0, val, one;
    BOOLEAN haveMem = FALSE;
    NTSTATUS st;

    c->Device = Device;
    st = IoOpenDeviceRegistryKey(WdfDeviceWdmGetPhysicalDevice(Device), PLUGPLAY_REGKEY_DEVICE,
                                 KEY_ALL_ACCESS, &c->Key);
    if (!NT_SUCCESS(st))
        c->Key = NULL;
    c->Log = (WCHAR *)ExAllocatePool2(POOL_FLAG_NON_PAGED, LOG_CHARS * sizeof(WCHAR), G610_TAG);
    c->LogLen = 0;
    if (c->Log)
        c->Log[0] = 0;
    PlatMsg(c, "g610probe: prepare");
    Log32(c, "Result", 0);
    Log32(c, "Step", 0);

    if (RegGetDword(c, L"Disable", &val) && val) {
        PlatMsg(c, "prepare: Disable is set; not touching the GPU");
        c->Skip = TRUE;
        return STATUS_SUCCESS;
    }
    /* A run that never finished (bugcheck, power cut) is not repeated on every boot. */
    if (RegGetDword(c, L"InProgress", &val) && val && !(RegGetDword(c, L"Force", &val) && val)) {
        Log32(c, "SkippedAfterUnfinishedRun", 1);
        PlatMsg(c, "prepare: the last run did not finish; set Force=1 or delete InProgress to run again");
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

            PlatLog(c, gsiv_name[nirq], r->u.Interrupt.Vector);
            WDF_INTERRUPT_CONFIG_INIT(&cfg, isr[nirq], dpc[nirq]);
            cfg.InterruptRaw = r;
            cfg.InterruptTranslated = t;
            st = WdfInterruptCreate(Device, &cfg, WDF_NO_OBJECT_ATTRIBUTES, &c->Irq[nirq]);
            if (!NT_SUCCESS(st)) {
                Log32(c, "InterruptCreateStatus", (ULONG)st);
                PlatMsg(c, "prepare: WdfInterruptCreate failed");
                return st;
            }
            nirq++;
        }
    }
    PlatLog(c, "MmioBase", (u64)c->GpuPa.QuadPart);
    PlatLog(c, "MmioLength", c->GpuLength);
    Log32(c, "IrqCount", nirq);
    if (!haveMem || c->GpuLength < MMIO_MIN || nirq != 3) {
        PlatMsg(c, "prepare: _CRS must be one Memory32Fixed (2 MiB) and three interrupts: job, mmu, gpu");
        return STATUS_DEVICE_CONFIGURATION_ERROR;
    }

    st = CheckPowerDomain(c);
    if (!NT_SUCCESS(st)) {
        /* In case the PMU bits mean something else on this board than in Linux's table. */
        if (!(RegGetDword(c, L"IgnorePmu", &val) && val))
            return st;
        PlatMsg(c, "prepare: IgnorePmu is set; going on");
    }

    /*
     * M2 has its own switches. A crash during M2 leaves both InProgress and
     * M2InProgress set: Force=1 then runs M1 alone, ForceM2=1 as well runs M2.
     */
    if (RegGetDword(c, L"DisableM2", &val) && val) {
        PlatMsg(c, "prepare: DisableM2 is set; M1 only");
        c->SkipM2 = TRUE;
    } else if (RegGetDword(c, L"M2InProgress", &val) && val && !(RegGetDword(c, L"ForceM2", &val) && val)) {
        Log32(c, "M2SkippedAfterUnfinishedRun", 1);
        PlatMsg(c, "prepare: the last M2 run did not finish; M1 only. Set ForceM2=1 or delete M2InProgress to run M2");
        c->SkipM2 = TRUE;
    }

    st = LoadFirmware(c);
    if (!NT_SUCCESS(st)) {
        Log32(c, "FwSource", 0);
        PlatMsg(c, "prepare: mali_csffw.bin (arch10.8) not found: copy it to C:\\Windows\\System32\\drivers");
        return st;
    }

    /* From here on the GPU may be touched (the ISRs run once connected). */
    one = 1;
    RegSet(c, L"InProgress", REG_DWORD, &one, sizeof(one));
    if (c->Key)
        (void)ZwFlushKey(c->Key);

    c->Gpu = (volatile UCHAR *)MmMapIoSpaceEx(c->GpuPa, c->GpuLength, PAGE_READWRITE | PAGE_NOCACHE);
    if (!c->Gpu) {
        PlatMsg(c, "prepare: could not map the GPU registers");
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    /*
     * The probe itself runs in D0 entry, with the interrupts connected. Until
     * then the GPU's masks hold whatever the firmware left; the ISRs clear
     * anything that fires.
     */
    return STATUS_SUCCESS;
}

NTSTATUS G610EvtD0EntryPostInterruptsEnabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE PreviousState)
{
    PDEVICE_CONTEXT c = GetContext(Device);
    int r, r2 = G610_RESULT_NONE;
    BOOLEAN m2ran;

    UNREFERENCED_PARAMETER(PreviousState);
    if (c->Skip || !c->Gpu || !c->Fw)
        return STATUS_SUCCESS;

    c->Plat.ctx = c;
    c->Plat.rd = PlatRd;
    c->Plat.wr = PlatWr;
    c->Plat.udelay = PlatUdelay;
    c->Plat.alloc = PlatAlloc;
    c->Plat.free = PlatFree;
    c->Plat.barrier = PlatBarrier;
    c->Plat.wait_job_irq = PlatWaitJob;
    c->Plat.wait_gpu_irq = PlatWaitGpu;
    c->Plat.now_us = PlatNowUs;
    c->Plat.timer_hz = TimerHz();
    c->Plat.log = PlatLog;
    c->Plat.msg = PlatMsg;

    c->Ran = TRUE;
    r = g610_probe_run(&c->Dev, &c->Plat, c->Fw, c->FwSize);
    if ((r == G610_RESULT_OK || r == G610_RESULT_NO_IRQ) && !c->SkipM2) {
        ULONG one = 1;

        RegSet(c, L"M2InProgress", REG_DWORD, &one, sizeof(one));
        if (c->Key)
            (void)ZwFlushKey(c->Key);
        c->M2Ran = TRUE;
        r2 = g610_m2_run(&c->M2, &c->Dev);
    } else {
        Log32(c, "M2Result", 4);        /* not run */
    }
    /* Done either way: stop the group and the MCU now rather than leave them unattended. */
    m2ran = c->M2Ran;
    Teardown(c);
    Log32(c, "JobIrqCount", (ULONG)c->JobCount);
    Log32(c, "GpuIrqCount", (ULONG)c->GpuCount);
    Log32(c, "MmuIrqCount", (ULONG)c->MmuCount);
    Log32(c, "MmuIrqBits", (ULONG)c->MmuBits);
    Log32(c, "As0FaultStatusIsr", (ULONG)c->As0FaultStatus);
    Log32(c, "As1FaultStatusIsr", (ULONG)c->As1FaultStatus);
    PlatMsg(c, r == G610_RESULT_OK ? "result: OK" :
               r == G610_RESULT_NO_IRQ ? "result: MCU answered, job interrupt missing" : "result: FAILED");
    if (m2ran) {
        PlatMsg(c, r2 == G610_RESULT_OK ? "m2 result: OK" :
                   r2 == G610_RESULT_NO_IRQ ? "m2 result: streams ran, a CSG interrupt was missing" :
                   "m2 result: FAILED");
        ClearFlag(c, L"M2InProgress");
    }
    ClearInProgress(c);
    if (r != G610_RESULT_OK || (m2ran && r2 != G610_RESULT_OK))
        return STATUS_DEVICE_HARDWARE_ERROR;
    return STATUS_SUCCESS;
}

NTSTATUS G610EvtD0ExitPreInterruptsDisabled(WDFDEVICE Device, WDF_POWER_DEVICE_STATE TargetState)
{
    UNREFERENCED_PARAMETER(TargetState);
    Teardown(GetContext(Device));
    return STATUS_SUCCESS;
}

NTSTATUS G610EvtReleaseHardware(WDFDEVICE Device, WDFCMRESLIST ResourcesTranslated)
{
    PDEVICE_CONTEXT c = GetContext(Device);

    UNREFERENCED_PARAMETER(ResourcesTranslated);
    Teardown(c);
    if (c->Gpu) {
        PlatWr(c, GPU_INT_MASK, 0);
        PlatWr(c, JOB_INT_MASK, 0);
        PlatWr(c, MMU_INT_MASK, 0);
        MmUnmapIoSpace((PVOID)c->Gpu, c->GpuLength);
        c->Gpu = NULL;
    }
    if (c->Fw) {
        ExFreePoolWithTag(c->Fw, G610_TAG);
        c->Fw = NULL;
    }
    /* Reaching here means no bugcheck: the next boot may run the probe again. */
    if (!c->Skip)
        ClearInProgress(c);
    LogFlushText(c);
    if (c->Log) {
        ExFreePoolWithTag(c->Log, G610_TAG);
        c->Log = NULL;
    }
    if (c->Key) {
        ZwClose(c->Key);
        c->Key = NULL;
    }
    return STATUS_SUCCESS;
}

NTSTATUS G610EvtDeviceAdd(WDFDRIVER Driver, PWDFDEVICE_INIT DeviceInit)
{
    WDF_PNPPOWER_EVENT_CALLBACKS pnp;
    WDF_OBJECT_ATTRIBUTES attr;
    WDFDEVICE device;
    PDEVICE_CONTEXT c;
    NTSTATUS st;

    UNREFERENCED_PARAMETER(Driver);
    WDF_PNPPOWER_EVENT_CALLBACKS_INIT(&pnp);
    pnp.EvtDevicePrepareHardware = G610EvtPrepareHardware;
    pnp.EvtDeviceReleaseHardware = G610EvtReleaseHardware;
    pnp.EvtDeviceD0EntryPostInterruptsEnabled = G610EvtD0EntryPostInterruptsEnabled;
    pnp.EvtDeviceD0ExitPreInterruptsDisabled = G610EvtD0ExitPreInterruptsDisabled;
    WdfDeviceInitSetPnpPowerEventCallbacks(DeviceInit, &pnp);

    WDF_OBJECT_ATTRIBUTES_INIT_CONTEXT_TYPE(&attr, DEVICE_CONTEXT);
    st = WdfDeviceCreate(&DeviceInit, &attr, &device);
    if (!NT_SUCCESS(st))
        return st;
    c = GetContext(device);
    KeInitializeEvent(&c->JobEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&c->GpuEvent, SynchronizationEvent, FALSE);
    return STATUS_SUCCESS;
}

/* ImagePath is \SystemRoot\System32\DriverStore\FileRepository\g610probe.inf_..\g610probe.sys. */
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
            /* A relative ImagePath (System32\...) is under \SystemRoot. */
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
    WDF_DRIVER_CONFIG_INIT(&config, G610EvtDeviceAdd);
    return WdfDriverCreate(DriverObject, RegistryPath, WDF_NO_OBJECT_ATTRIBUTES, &config, WDF_NO_HANDLE);
}
