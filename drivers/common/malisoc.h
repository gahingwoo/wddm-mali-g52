/* SPDX-License-Identifier: GPL-2.0 */
/*
 * Which SoC GPU0 is on, one row per SoC, keyed by the ACPI _HID the
 * firmware gives GPU0. Every fixed physical address and every property
 * of one SoC is in its row here, or behind one of the row's capabilities.
 * An unknown HID, or a GPU0 whose register block is not where its row
 * says, is refused before any fixed address is touched.
 *
 *   RKCP7402  RK3576  Mali-G52 MC3     edk2-rk3576 (TaishanPi 3M, ROCK 4D, CM5-IO)
 *   RKCP6402  RK3566  Mali-G52 1-Core-2EE  edk2-rockchip Rk356x (TaishanPi 1M)
 *
 * The RK3566 values are mainline Linux's: rk356x-base.dtsi (gpu@fde60000,
 * GIC_SPI 40/41/39, power-management@fdd90000), pm-domains.c
 * (rk3568_pmu, RK3568_PD_GPU), rk3566.dtsi (gpu_opp_table) and the commit
 * that added the node (810028668c6d: "Mali-G52 1-Core-2EE").
 */
#pragma once
#include <ntddk.h>

/* The same numbers as woa-rk3576's rk_soc.h (RkSocRk3576, RkSocRk3566),
 * whose drivers pick their per-SoC rows the same way: by the _HID, with
 * the register base checked, and a refusal in the System event log
 * (malisoc_km.h) for anything else. */
#define MK_SOC_RK3576               1
#define MK_SOC_RK3566               2

/* What a SoC's row allows besides the GPU itself. */
#define MK_SOC_CAP_RK3576_DISPLAY   0x01u   /* VOP2 scan-out, HDMI, DP, DSI backlight */
#define MK_SOC_CAP_RK3576_GPUCLK    0x02u   /* CRU_CLKSEL_CON165, GpuRail, TSADC guard */
#define MK_SOC_CAP_VDPU383          0x04u   /* video decode through vdpu383.sys */
#define MK_SOC_CAP_RK3568_DISPLAY   0x08u   /* RK3568 VOP2 scan-out, dw-hdmi (rk356x.c) */

/* A mainline operating point: MHz, and opp-microvolt's lowest value. */
typedef struct _MK_SOC_OPP {
    ULONG Mhz, MinUv;
} MK_SOC_OPP;

typedef struct _MK_SOC {
    ULONG Id;
    PCWSTR Hid;                 /* GPU0's _HID */
    PCWSTR Name;
    PCWSTR AdapterString;       /* HardwareInformation.AdapterString */
    PCWSTR BiosString;
    /* GPU0's register block and interrupts (job, MMU, GPU) as the DSDT
     * must give them; the block is checked, the GSIVs are for the log. */
    ULONG64 GpuPa;
    ULONG GpuSize;
    ULONG Gsiv[3];
    /* PD_GPU, read and never written: on when (STATUS & StatusMask) == 0
     * and (Bus[i] & BusMask[i]) == 0 for each i with a mask. */
    ULONG64 PmuPa;
    ULONG PmuStatus, PmuStatusMask;
    ULONG PmuBus[2], PmuBusMask[2];
    /* GPU_ID >> 16 accepted: (prod & ProdMask) == Prod. */
    ULONG ProdMask, Prod;
    ULONG Caps;                 /* MK_SOC_CAP_* */
    ULONG64 DebugUartPa;        /* probe.c's ProbeUart, when no ProbeUartBase is set */
    /* mainline gpu_opp_table; the driver does not change the clock on a
     * SoC without MK_SOC_CAP_RK3576_GPUCLK, and reports the highest. */
    const MK_SOC_OPP *Opp;
    ULONG OppCount;
} MK_SOC;

extern const MK_SOC MkSocTable[];
extern const ULONG MkSocCount;

/* The row whose HID is in a REG_MULTI_SZ hardware ID list ("ACPI\RKCPxxxx"
 * or "*RKCPxxxx"), NULL for none. Bytes is the list's size in bytes. */
const MK_SOC *MkSocByHardwareIds(PCWSTR Ids, ULONG Bytes);
/* The same for a PDO (IoGetDeviceProperty). PASSIVE_LEVEL. */
const MK_SOC *MkSocFromPdo(PDEVICE_OBJECT Pdo);
const MK_SOC *MkSocById(ULONG Id);

/* GPU0's first memory resource is the SoC's GPU block. */
BOOLEAN MkSocGpuRegsOk(const MK_SOC *Soc, ULONG64 Pa, ULONG64 Length);
/* PD_GPU is on and its bus out of idle (the PMU, mapped for the read). */
BOOLEAN MkSocGpuPowered(const MK_SOC *Soc);
/* GPU_ID is a G52 this row expects. */
BOOLEAN MkSocGpuIdOk(const MK_SOC *Soc, ULONG GpuId);
/* The highest operating point in Hz, 0 for none. */
ULONG MkSocMaxHz(const MK_SOC *Soc);

static __inline BOOLEAN MkSocHas(const MK_SOC *Soc, ULONG Cap)
{
    return Soc != NULL && (Soc->Caps & Cap) == Cap;
}
