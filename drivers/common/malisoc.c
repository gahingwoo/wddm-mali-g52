// SPDX-License-Identifier: GPL-2.0
/*
 * The per-SoC table (malisoc.h). The RK3576 row is what the driver always
 * did, written down: the same PMU page, bits and GPU_ID it checked before.
 */
#include "malisoc.h"

/* rk3576.dtsi gpu_opp_table (as adapter.c's MwGpuOpp, mainline column). */
static const MK_SOC_OPP Rk3576Opp[] = {
    { 300, 700000 }, { 400, 700000 }, { 500, 700000 }, { 600, 700000 },
    { 700, 725000 }, { 800, 775000 }, { 900, 825000 }, { 950, 850000 },
};

/* rk3566.dtsi gpu_opp_table: opp-microvolt <min target max>, the lowest. */
static const MK_SOC_OPP Rk3566Opp[] = {
    { 200, 850000 }, { 300, 850000 }, { 400, 850000 },
    { 600, 900000 }, { 700, 950000 }, { 800, 1000000 },
};

const MK_SOC MkSocTable[] = {
    {
        MK_SOC_RK3576, L"RKCP7402", L"RK3576",
        L"Rockchip RK3576 Mali-G52", L"UEFI (edk2-rk3576)",
        /* rk3576.dtsi gpu@27800000, GIC_SPI 347/348/349 */
        0x27800000ULL, 0x20000, { 379, 380, 381 },
        /* PMU 0x27380000: PWR_STATUS0 bit 25 PD_GPU off, BUS_IDLE_ACK0 bit 0 */
        0x27380000ULL, 0x230, 1u << 25, { 0x120, 0 }, { 1u << 0, 0 },
        0xFFFF, 0x7402,
        MK_SOC_CAP_RK3576_DISPLAY | MK_SOC_CAP_RK3576_GPUCLK | MK_SOC_CAP_VDPU383,
        0x2AD40000ULL,                  /* UART0 */
        Rk3576Opp, (ULONG)ARRAYSIZE(Rk3576Opp),
    },
    {
        MK_SOC_RK3566, L"RKCP6402", L"RK3566",
        L"Rockchip RK3566 Mali-G52 2EE", L"UEFI (edk2-rockchip)",
        /* rk356x-base.dtsi gpu@fde60000, GIC_SPI 40 job, 41 mmu, 39 gpu */
        0xFDE60000ULL, 0x4000, { 72, 73, 71 },
        /* PMU 0xFDD90000, pm-domains.c rk3568_pmu and RK3568_PD_GPU:
         * status 0x98 bit 0 (1: off), bus idle ack 0x60 bit 1, bus idle
         * 0x68 bit 1 (DOMAIN_RK3568("gpu", BIT(0), BIT(1), ...)) */
        0xFDD90000ULL, 0x98, 1u << 0, { 0x60, 0x68 }, { 1u << 1, 1u << 1 },
        /* Panfrost matches a G52 as (GPU_ID >> 16) & 0xf00f == 0x7002
         * (panfrost_gpu.c, GPU_MODEL(g52, 0x7002)): 0x7402 is Mesa's
         * "G52 r1", 0x7212 its "G52". The RK3566's own value has not
         * been read on a board yet. */
        0xF00F, 0x7002,
        MK_SOC_CAP_RK3568_DISPLAY,
        0xFE660000ULL,                  /* UART2, the debug console */
        Rk3566Opp, (ULONG)ARRAYSIZE(Rk3566Opp),
    },
};

const ULONG MkSocCount = (ULONG)ARRAYSIZE(MkSocTable);

static WCHAR Upper(WCHAR C)
{
    return C >= L'a' && C <= L'z' ? (WCHAR)(C - L'a' + L'A') : C;
}

/* S (Len characters) is "ACPI\<Hid>" or "*<Hid>", case aside. */
static BOOLEAN IdIs(PCWSTR S, ULONG Len, PCWSTR Hid)
{
    static const WCHAR acpi[] = L"ACPI\\";
    ULONG skip, n = 0, i;

    if (Len > 5 && Upper(S[0]) == acpi[0] && Upper(S[1]) == acpi[1] && Upper(S[2]) == acpi[2] &&
        Upper(S[3]) == acpi[3] && S[4] == acpi[4])
        skip = 5;
    else if (Len > 1 && S[0] == L'*')
        skip = 1;
    else
        return FALSE;
    while (Hid[n] != 0)
        n++;
    if (Len - skip != n)
        return FALSE;
    for (i = 0; i < n; i++)
        if (Upper(S[skip + i]) != Upper(Hid[i]))
            return FALSE;
    return TRUE;
}

const MK_SOC *MkSocByHardwareIds(PCWSTR Ids, ULONG Bytes)
{
    ULONG count = (ULONG)(Bytes / sizeof(WCHAR)), start = 0;

    if (Ids == NULL)
        return NULL;
    for (ULONG i = 0; i < count; i++) {
        if (Ids[i] != 0)
            continue;
        if (i == start)
            break;                      /* the empty string that ends the list */
        for (ULONG s = 0; s < MkSocCount; s++)
            if (IdIs(Ids + start, i - start, MkSocTable[s].Hid))
                return &MkSocTable[s];
        start = i + 1;
    }
    return NULL;
}

const MK_SOC *MkSocFromPdo(PDEVICE_OBJECT Pdo)
{
    WCHAR ids[256];
    ULONG len = 0;

    if (Pdo == NULL)
        return NULL;
    RtlZeroMemory(ids, sizeof(ids));
    if (!NT_SUCCESS(IoGetDeviceProperty(Pdo, DevicePropertyHardwareID, (ULONG)(sizeof(ids) - sizeof(WCHAR)),
                                        ids, &len)))
        return NULL;
    return MkSocByHardwareIds(ids, len);
}

const MK_SOC *MkSocById(ULONG Id)
{
    for (ULONG s = 0; s < MkSocCount; s++)
        if (MkSocTable[s].Id == Id)
            return &MkSocTable[s];
    return NULL;
}

BOOLEAN MkSocGpuRegsOk(const MK_SOC *Soc, ULONG64 Pa, ULONG64 Length)
{
    /* The job slots and AS0 end below 0x4000 on every G52. */
    return Soc != NULL && Pa == Soc->GpuPa && Length >= 0x4000 && Length <= Soc->GpuSize;
}

BOOLEAN MkSocGpuPowered(const MK_SOC *Soc)
{
    PHYSICAL_ADDRESS pa;
    volatile UCHAR *pmu;
    BOOLEAN on;

    if (Soc == NULL || Soc->PmuPa == 0)
        return FALSE;
    pa.QuadPart = (LONGLONG)Soc->PmuPa;
    pmu = (volatile UCHAR *)MmMapIoSpaceEx(pa, 0x1000, PAGE_READWRITE | PAGE_NOCACHE);
    if (pmu == NULL)
        return FALSE;
    on = (READ_REGISTER_ULONG((PULONG)(pmu + Soc->PmuStatus)) & Soc->PmuStatusMask) == 0;
    for (ULONG i = 0; i < 2; i++)
        if (Soc->PmuBusMask[i] != 0 &&
            (READ_REGISTER_ULONG((PULONG)(pmu + Soc->PmuBus[i])) & Soc->PmuBusMask[i]) != 0)
            on = FALSE;
    MmUnmapIoSpace((PVOID)pmu, 0x1000);
    return on;
}

BOOLEAN MkSocGpuIdOk(const MK_SOC *Soc, ULONG GpuId)
{
    return Soc != NULL && ((GpuId >> 16) & Soc->ProdMask) == Soc->Prod;
}

ULONG MkSocMaxHz(const MK_SOC *Soc)
{
    if (Soc == NULL || Soc->OppCount == 0)
        return 0;
    return Soc->Opp[Soc->OppCount - 1].Mhz * 1000000u;
}
