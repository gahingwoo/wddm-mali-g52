/* Scan-out of a primary by the display controller, in place of the copy
 * to the firmware framebuffer (docs/PERF.md, stage 2).
 *
 * The RK3576's VOP2 takes one address for the window it shows, and a
 * primary's pages are wherever VidMm found them. The VOP2 has an IOMMU of
 * its own (two instances, 0x27d07e00 and 0x27d07f00, "rockchip,iommu-v2"),
 * so a primary gets a fixed range of IO addresses and its pages are entered
 * there when VidMm maps it, from the same page list the Mali's MMU is
 * given. The firmware framebuffer is entered at its own physical address,
 * so the picture the VOP2 is already showing survives the moment
 * translation is switched on, and the bugcheck screen and a hand-back have
 * something to return to.
 *
 * A flip is then two writes: ESMART0's address, and the port's "config
 * done". The window's size, stride and format are the firmware's and are
 * the primary's too, or the primary is not scanned out and is copied.
 *
 * The VOP2's own registers are only ever written here. On this SoC reading
 * them back has cost the HDMI signal before (in the firmware). The IOMMU's
 * registers are read, as Linux reads them.
 *
 * It is on from the start unless the ScanOut setting (a DWORD in Device
 * Parameters) is 0; MW_ESCAPE_SCANOUT turns it on and off while running.
 * Until 2026-11-21 it was off unless the setting was 1, so every flip on
 * a board nobody had run "m5test scan 5" on was a CPU copy: about 25 ms a
 * frame on the TaishanPi 3M's 800x1280 panel.
 *
 * Rotation does not stop it. The source mode, and so every shared
 * primary, keeps the panel's own size at every rotation and DWM draws the
 * desktop already turned into it (display.c), so a 90 or 270 degree
 * desktop is scanned out like an unturned one. The VOP2 itself cannot
 * turn a picture by 90 or 270 degrees: on the RK3576 the Esmart windows
 * can only mirror vertically and the Cluster windows only mirror
 * (rk3576_vop_win_data in mainline rockchip_vop2_reg.c). Only a primary of
 * the turned size would need that, and it is copied (MwFlipDegrees).
 *
 * If the IOMMU reports a fault while a primary is shown, MwScanCheck puts
 * the window back on the framebuffer and flips are copied from then on.
 *
 * Smaller source modes (ScaledModes, docs/DISPLAY-MODES.md). The window
 * scales: committing a source mode smaller than the firmware's sets
 * Esmart0's size, position and scaler for it (MwScanScale, values from
 * scale.h) and from then on the window reads that size, from the top left
 * of the framebuffer or from a primary of that size. So both ways of
 * putting a frame on the screen keep working unchanged: a flip of a
 * primary of that size is the same two writes (three when its stride is
 * not the framebuffer's), and the copy puts the picture where it always
 * did, in the top left corner, which is now what the window stretches.
 * The mode back at the firmware's size, the device stopping or handing
 * the display back, and D3, put the firmware's window back
 * (MwScanNativeWindow). At HdmiHpd 3 none of this runs: hdmi.c sets real
 * modes there. */

#include "maliwddm.h"

/* The SoC's VOP2 (MwScanStart sets them): the RK3576's at 0x27D00000
 * with its IOMMU at +0x7E00/+0x7F00, the RK3568's at 0xFE040000 with
 * vop_mmu at +0x3E00/+0x3F00 (rk356x-base.dtsi; "rockchip,rk3568-iommu"
 * is the same v2 format, iommu_data_ops_v2). Both have CFG_DONE at 0 and
 * Esmart0 at 0x1800. */
#define VOP_PA                  (A->VopPa)
#define VOP_SIZE                (A->VopMapSize)
#define VOP_CFG_DONE            0x0000u
#define VOP_ESMART0_YRGB_MST    0x1814u
#define VOP_MMU0                (A->VopMmu0)
#define VOP_MMU1                (A->VopMmu1)

#define VMMU_DTE_ADDR            0x00
#define VMMU_STATUS              0x04
#define VMMU_COMMAND             0x08
#define VMMU_INT_MASK            0x1C
#define VMMU_AUTO_GATING         0x24
#define VMMU_STATUS_PAGING       0x1u
#define VMMU_STATUS_STALL        0x4u
#define VMMU_CMD_ENABLE_PAGING   0
#define VMMU_CMD_DISABLE_PAGING  1
#define VMMU_CMD_ENABLE_STALL    2
#define VMMU_CMD_DISABLE_STALL   3
#define VMMU_CMD_ZAP_CACHE       4
#define VMMU_CMD_PAGE_FAULT_DONE 5
#define VMMU_PAGE_FAULT_ADDR    0x0C
#define VMMU_STATUS_FAULT        0x2u

/* IO addresses. DRAM starts at 0x40000000 on the RK3576, so the firmware
 * framebuffer, entered at its physical address, cannot be down here. On
 * the RK3566 DRAM starts at 0: the slots go where no framebuffer entered
 * at its own address is (IovaBase). */
#define SCAN_IOVA_BASE          (A->ScanIovaBase)
#define SCAN_PT_SPAN            0x00400000u     /* one page table: 4 MB */
/* A slot is the framebuffer's size rounded up to whole page tables, so the
 * mode the firmware set decides it: 8 MB at 1920x1080, 16 at 2560x1440,
 * 36 at 3840x2160. Six of the largest end below 0x40000000. */
#define SCAN_SLOT_BYTES         (A->ScanSlotBytes)
#define SCAN_SLOT_PAGES         (SCAN_SLOT_BYTES >> PAGE_SHIFT)
#define SCAN_TABLES             (A->ScanTablesTotal)
#define SCAN_SLOT_MAX           0x04000000u     /* 64 MB */

static __inline void W(MW_ADAPTER *A, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((PULONG)(A->VopVa + Off), V);
}

static __inline ULONG R(MW_ADAPTER *A, ULONG Off)
{
    return READ_REGISTER_ULONG((PULONG)(A->VopVa + Off));
}

/* The v2 entry: bits 31:12 of the address in place, 35:32 in 11:8, 39:36
 * in 7:4 (rk_mk_dte_v2 in Linux). */
static ULONG Entry(ULONG64 Pa, ULONG Flags)
{
    return (ULONG)(Pa & 0xFFFFF000u) | (ULONG)((Pa >> 32) & 0xF) << 8 | (ULONG)((Pa >> 36) & 0xF) << 4 | Flags;
}

static PULONG Table(MW_ADAPTER *A, ULONG Index)
{
    return (PULONG)((PUCHAR)A->ScanTables + (SIZE_T)Index * PAGE_SIZE);
}

/* The page table for an IO address, entered in the directory on first use. */
static PULONG TableFor(MW_ADAPTER *A, ULONG Iova)
{
    PULONG dt = Table(A, 0);
    ULONG d = Iova >> 22;

    if ((dt[d] & 1) == 0) {
        if (A->ScanTablesUsed >= SCAN_TABLES)
            return NULL;
        dt[d] = Entry((ULONG64)A->ScanTablesPa.QuadPart + (ULONG64)A->ScanTablesUsed * PAGE_SIZE, 1);
        A->ScanTablesUsed++;
    }
    return (PULONG)((PUCHAR)A->ScanTables +
                    (SIZE_T)(((ULONG64)(dt[d] & 0xFFFFF000u) - (ULONG64)A->ScanTablesPa.QuadPart)));
}

static BOOLEAN Enter(MW_ADAPTER *A, ULONG Iova, ULONG64 Pa)
{
    PULONG pt = TableFor(A, Iova);

    if (pt == NULL)
        return FALSE;
    pt[(Iova >> 12) & 0x3FF] = Entry(Pa, 0x2 | 0x1);    /* readable, valid */
    return TRUE;
}

static void Zap(MW_ADAPTER *A)
{
    KeMemoryBarrier();
    if (A->ScanPaging) {
        W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
        W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
    }
}

static BOOLEAN WaitStatus(MW_ADAPTER *A, ULONG Mask, ULONG Want)
{
    for (int i = 0; i < 200; i++) {
        if ((R(A, VOP_MMU0 + VMMU_STATUS) & Mask) == Want && (R(A, VOP_MMU1 + VMMU_STATUS) & Mask) == Want)
            return TRUE;
        KeStallExecutionProcessor(50);
    }
    return FALSE;
}

/* Tables only; no register is touched. PASSIVE_LEVEL, after the
 * framebuffer is known. */
void MwScanStart(MW_ADAPTER *A)
{
    PHYSICAL_ADDRESS lo = {0}, hi, vop;
    ULONG64 fb = (ULONG64)A->Fb.PhysicAddress.QuadPart;
    ULONG64 res = A->Hdmi.ResVa != NULL ? (ULONG64)A->Hdmi.ResPa.QuadPart : 0;
    /* UsbcDp: DP's own framebuffer, entered the same way (hpd.c MwHpdReserve). */
    ULONG64 dpr = A->Hdmi.Dp.ResVa != NULL ? (ULONG64)A->Hdmi.Dp.ResPa.QuadPart : 0;
    SIZE_T dprBytes = A->Hdmi.Dp.ResBytes;
    SIZE_T n;

    A->ScanReady = FALSE;
    A->Win0Mst = VOP_ESMART0_YRGB_MST;
    A->Win0Cfg = 0x00018001;
    A->VopPa = 0x27D00000u;
    A->VopMapSize = 0x8000u;
    A->VopMmu0 = 0x7E00u;
    A->VopMmu1 = 0x7F00u;
    A->ScanIovaBase = 0x10000000u;
    if (A->Hdmi.R68) {
        A->VopPa = R68_VOP_PA;
        A->VopMapSize = R68_VOP_SIZE;
        A->VopMmu0 = R68_VOP_MMU0;
        A->VopMmu1 = R68_VOP_MMU1;
        /* Source 0 starts on the firmware's screen: Esmart0 on the panel's
         * port, or on VP0 for HDMI (rk356x.c). */
        if (A->Hdmi.R68Dsi)
            A->Win0Cfg = MwCfgDone(A->Hdmi.R68PanelVp);
    }
    /* HdmiExtend: room for both sources' primaries (DWM keeps three or so
     * per source). Without it the six there always were. */
    A->ScanSlotCount = (A->Hdmi.ExtendSetting || A->Hdmi.Dp.Setting) && A->Hdmi.Level >= 3 ? MW_SCAN_SLOTS_MAX
                                                                                             : MW_SCAN_SLOTS;
    /* The RK3576's VOP2 only (malisoc.h). Elsewhere ScanReady stays FALSE:
     * every flip is copied into the firmware's framebuffer (command.c),
     * no smaller source modes, and nothing in this file runs. */
    if (!MwSocHas(A, MK_SOC_CAP_RK3576_DISPLAY) && !A->Hdmi.R68) {
        MwLog(A, L"ScanOutSoc", 0);
        return;
    }
    /* RK3566: the VOP2 IOMMU only with Rk356xIommu 1. Without it (the
     * default) the VOP2 reads physical addresses as the firmware left it:
     * the panel the firmware's framebuffer, HDMI the reserved one, both
     * contiguous, and every flip is a CPU copy into them (command.c, hpd.c
     * MwDualCopy). On the board (2026-12-12) turning it on with the panel
     * lit faulted on instance 1 and stalled both ports. */
    if (A->Hdmi.R68 && !A->Hdmi.R68Iommu) {
        MwLog(A, L"ScanOutIommu", 0);
        return;
    }
    if (A->Hdmi.R68) {
        /* Translation already on (a start after a stop that could not turn
         * it off): its tables were the last start's. Not used. */
        PHYSICAL_ADDRESS mp;
        PUCHAR v;
        mp.QuadPart = R68_VOP_PA + R68_VOP_MMU0;
        v = (PUCHAR)MmMapIoSpaceEx(mp, 0x200, PAGE_READWRITE | PAGE_NOCACHE);
        if (v != NULL) {
            ULONG s0 = READ_REGISTER_ULONG((PULONG)(v + VMMU_STATUS));
            ULONG s1 = READ_REGISTER_ULONG((PULONG)(v + 0x100 + VMMU_STATUS));
            MmUnmapIoSpace(v, 0x200);
            MwLog(A, L"ScanMmuAtStart", (s0 & 0xFFFF) | s1 << 16);
            if ((s0 | s1) & VMMU_STATUS_PAGING)
                return;
        }
    }
    {
        ULONG64 dram = A->Hdmi.R68 ? 0 : 0x40000000ull;
        if (A->FbVa == NULL || A->FbSize == 0 || fb < dram || fb + A->FbSize > 0x100000000ull)
            return;
        if (res != 0 && (res < dram || res + A->Hdmi.ResBytes > 0x100000000ull))
            res = 0;
        if (dpr != 0 && (dpr < dram || dpr + dprBytes > 0x100000000ull))
            dpr = 0;
    }
    A->ScanSlotBytes = (ULONG)((A->FbSize + SCAN_PT_SPAN - 1) & ~((SIZE_T)SCAN_PT_SPAN - 1));
    /* HdmiHpd level 3 (hpd.c): the driver's own framebuffer is entered at its
     * address like the firmware's, and a slot must hold a primary of its
     * size. Without it (res 0) this is what it always was. */
    if (res != 0) {
        ULONG r = (ULONG)((A->Hdmi.ResBytes + SCAN_PT_SPAN - 1) & ~((SIZE_T)SCAN_PT_SPAN - 1));
        if (r > A->ScanSlotBytes)
            A->ScanSlotBytes = r;
    }
    if (dpr != 0) {
        ULONG r = (ULONG)((dprBytes + SCAN_PT_SPAN - 1) & ~((SIZE_T)SCAN_PT_SPAN - 1));
        if (r > A->ScanSlotBytes)
            A->ScanSlotBytes = r;
    }
    if (A->ScanSlotBytes > SCAN_SLOT_MAX)
        return;
    /* RK3566: also every buffer the firmware's windows read, and a guard
     * of 64 KB after each framebuffer (rk356x.c WindowsAtStart). */
    {
        ULONG64 idPa[2 + MW_R68_WINS], idEnd[2 + MW_R68_WINS];
        ULONG ids = 0;
        if (A->Hdmi.R68) {
            idPa[ids] = fb & ~0xFFFull;
            idEnd[ids++] = fb + A->FbSize + 0x10000;
            if (res != 0) {
                idPa[ids] = res;
                idEnd[ids++] = res + A->Hdmi.ResBytes + 0x10000;
            }
            for (ULONG i = 0; i < A->Hdmi.R68Wins; i++) {
                idPa[ids] = A->Hdmi.R68WinPa[i];
                idEnd[ids++] = (ULONG64)A->Hdmi.R68WinPa[i] + A->Hdmi.R68WinBytes[i] + 0x10000;
            }
            for (ULONG i = 0; i < ids; i++)
                if (idEnd[i] > 0x100000000ull)
                    idEnd[i] = 0x100000000ull;
            {
                /* The first 256 MB-aligned range for every slot that
                 * holds none of what is entered at its own address. */
                ULONG64 span = (ULONG64)A->ScanSlotCount * A->ScanSlotBytes, b;
                for (b = 0x10000000ull; b + span <= 0xF0000000ull; b += 0x10000000ull) {
                    BOOLEAN clash = FALSE;
                    for (ULONG i = 0; i < ids; i++)
                        if (idPa[i] < b + span && idEnd[i] > b)
                            clash = TRUE;
                    if (!clash)
                        break;
                }
                if (b + span > 0xF0000000ull)
                    return;
                A->ScanIovaBase = (ULONG)b;
                MwLog(A, L"ScanIovaBase", A->ScanIovaBase);
                MwLog(A, L"ScanFbPa", (ULONG)fb);
            }
        }
        A->ScanTablesTotal = 1 + (ULONG)(((fb + A->FbSize - 1) >> 22) - (fb >> 22) + 1) +
                             A->ScanSlotCount * (A->ScanSlotBytes / SCAN_PT_SPAN);
        if (res != 0)
            A->ScanTablesTotal += (ULONG)(((res + A->Hdmi.ResBytes - 1) >> 22) - (res >> 22) + 1);
        if (dpr != 0)
            A->ScanTablesTotal += (ULONG)(((dpr + dprBytes - 1) >> 22) - (dpr >> 22) + 1);
        for (ULONG i = 0; i < ids; i++)
            A->ScanTablesTotal += (ULONG)(((idEnd[i] - 1) >> 22) - (idPa[i] >> 22) + 1);
        hi.QuadPart = 0xFFFFFFFFll;
        n = (SIZE_T)SCAN_TABLES * PAGE_SIZE;
        A->ScanTables = MmAllocateContiguousMemorySpecifyCache(n, lo, hi, lo, MmNonCached);
        if (A->ScanTables == NULL)
            return;
        RtlZeroMemory(A->ScanTables, n);
        A->ScanTablesPa = MmGetPhysicalAddress(A->ScanTables);
        A->ScanTablesUsed = 1;                  /* the directory */
        for (ULONG64 p = fb & ~0xFFFull; p < fb + A->FbSize; p += PAGE_SIZE)
            if (!Enter(A, (ULONG)p, p))
                goto fail;
        for (ULONG64 p = res; res != 0 && p < res + A->Hdmi.ResBytes; p += PAGE_SIZE)
            if (!Enter(A, (ULONG)p, p))
                goto fail;
        for (ULONG64 p = dpr; dpr != 0 && p < dpr + dprBytes; p += PAGE_SIZE)
            if (!Enter(A, (ULONG)p, p))
                goto fail;
        for (ULONG i = 0; i < ids; i++)
            for (ULONG64 p = idPa[i]; p < idEnd[i]; p += PAGE_SIZE)
                if (!Enter(A, (ULONG)p, p))
                    goto fail;
        if (ids != 0)
            MwLog(A, L"ScanTablesUsed", A->ScanTablesUsed);
    }
    vop.QuadPart = VOP_PA;
    A->VopVa = (PUCHAR)MmMapIoSpaceEx(vop, VOP_SIZE, PAGE_READWRITE | PAGE_NOCACHE);
    if (A->VopVa == NULL)
        goto fail;
    for (int i = 0; i < MW_SCAN_SLOTS_MAX; i++)
        A->ScanSlot[i] = NULL;
    A->ScanReady = TRUE;
    A->Scaled = FALSE;
    A->WinVir = A->Fb.Pitch / 4;
    MwLog(A, L"ScanSlotBytes", A->ScanSlotBytes);
    /* On from the start unless the setting says 0 (m5test scan 4, or
     * reg add ... /v ScanOut /d 0). */
    A->ScanSetting = MwSetting(A, L"ScanOut", 1) != 0;
    MwLog(A, L"ScanOutSetting", A->ScanSetting);
    if (A->ScanSetting) {
        MW_ESCAPE_SCANOUT_DATA d = {0};
        d.Mode = 1;
        MwScanSet(A, &d);
        MwLog(A, L"ScanOutAtStart", d.Status);
    }
    return;
fail:
    MmFreeContiguousMemory(A->ScanTables);
    A->ScanTables = NULL;
}

/* Back to the firmware framebuffer. Any IRQL. */
void MwScanToFb(MW_ADAPTER *A)
{
    if (!A->ScanReady || !A->ScanShowing || A->Hdmi.Busy || A->Hdmi.Hold)
        return;
    if (!A->Hdmi.Switch && A->WinVir != A->Fb.Pitch / 4) {
        A->WinVir = A->Fb.Pitch / 4;
        W(A, MW_ESMART0_VIR, A->WinVir);
    }
    /* Source 0's window: Esmart0 on VP0 unless HdmiExtend has the panel,
     * source 0's, on VP2. */
    W(A, A->Win0Mst, A->Fb.PhysicAddress.LowPart);
    W(A, VOP_CFG_DONE, A->Win0Cfg);
    A->ScanShowing = FALSE;
    A->ScanToFbs++;
    if (A->Hdmi.Switch)
        MwHpdBlackEvent(A, 0x20 | A->Hdmi.ToFbFrom);    /* window off a primary, onto A->Fb */
}

/* Would a flip to this allocation be scanned out? Not if the driver has to
 * turn it (MwFlipDegrees): the window cannot rotate, and the copy does. */
ULONG MwScanWhy(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    if (!A->ScanOn || !A->ScanPaging)
        return MW_SCAN_WHY_OFF;
    if (P == NULL || P->ScanIova == 0 || !P->Mapped)
        return MW_SCAN_WHY_NOT_MAPPED;
    if (MwFlipDegrees(A, P) != 0)
        return MW_SCAN_WHY_ROTATED;
    if (A->Hdmi.Switch && (P->Width != A->Fb.Width || P->Height != A->Fb.Height || P->Pitch != A->Fb.Pitch))
        return MW_SCAN_WHY_SIZE;
    /* Smaller source modes: only a primary of the size the window reads
     * now. Without them only primaries of the firmware's size are entered
     * (MwScanMap), which is the same condition. */
    if (!A->Hdmi.Switch && A->ScaledModes && (P->Width != MwScrW(A) || P->Height != MwScrH(A)))
        return MW_SCAN_WHY_SIZE;
    return 0;
}

BOOLEAN MwScanUsable(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    return MwScanWhy(A, P) == 0;
}

/* From the vsync DPC, every few vsyncs: an IOMMU fault while a primary is
 * shown means the window reads pages that are not entered, and the
 * display stalls on every one of them. The window goes back to the
 * framebuffer, which is always entered, the faults are acknowledged as
 * MwScanSet does, and flips are copied until scan-out is turned on again.
 * Only the IOMMU's registers are read. Any IRQL. */
/* Our own entry for an IO address, 0 if its table does not exist: what
 * a fault is checked against (RK3566 trace). Any IRQL; never allocates. */
static ULONG PteOf(MW_ADAPTER *A, ULONG Iova)
{
    PULONG dt = Table(A, 0);
    ULONG d = Iova >> 22;

    if ((dt[d] & 1) == 0)
        return 0;
    return ((PULONG)((PUCHAR)A->ScanTables +
                     (SIZE_T)(((ULONG64)(dt[d] & 0xFFFFF000u) - (ULONG64)A->ScanTablesPa.QuadPart))))[(Iova >> 12) & 0x3FF];
}

/* RK3566: a page fault of either instance, from the vsync DPC, whether or
 * not scan-out is still on (board, 2026-12-12: after the first fault the
 * old check never ran again, and instance 1 stayed stalled on it with
 * paging on, status 0x28b, both screens black).
 *
 * The fault is recorded with our own entry for its address. A page
 * outside the slots whose table exists is entered at its own address and
 * the fault completed, up to 64 times, so that the fetch goes on; the
 * windows go back to the framebuffers and flips are copied. Past that, or
 * when the page cannot be entered, translation goes off on each instance
 * alone: fault completed and cache zapped first, then paging off, and a
 * stall only if paging did not go off without one. */
static void R68FaultCheck(MW_ADAPTER *A)
{
    ULONG mmu[2] = { VOP_MMU0, VOP_MMU1 }, st, addr, page;
    BOOLEAN fault = FALSE, fixable = TRUE;

    if (!A->ScanReady || A->VopVa == NULL)
        return;
    for (ULONG i = 0; i < 2; i++) {
        st = R(A, mmu[i] + VMMU_STATUS);
        if (!(st & VMMU_STATUS_PAGING) || !(st & VMMU_STATUS_FAULT))
            continue;
        fault = TRUE;
        addr = R(A, mmu[i] + VMMU_PAGE_FAULT_ADDR);
        page = addr & ~0xFFFu;
        if (A->ScanFaults == 0) {
            A->ScanFault0Addr = addr;
            A->ScanFault0Status = st | i << 31;
            A->ScanFault0Pte = PteOf(A, page);
        }
        A->ScanFaults++;
        A->ScanFaultAddr = addr;
        A->ScanFaultPte = PteOf(A, page);
        if (A->ScanFixes < 64 && (page < SCAN_IOVA_BASE || page >= SCAN_IOVA_BASE + A->ScanSlotCount * SCAN_SLOT_BYTES) &&
            (Table(A, 0)[page >> 22] & 1) != 0) {
            PULONG dt = Table(A, 0);
            PULONG pt = (PULONG)((PUCHAR)A->ScanTables +
                                 (SIZE_T)(((ULONG64)(dt[page >> 22] & 0xFFFFF000u) - (ULONG64)A->ScanTablesPa.QuadPart)));
            pt[(page >> 12) & 0x3FF] = Entry(page, 0x2 | 0x1);
            A->ScanFixes++;
        } else {
            fixable = FALSE;
        }
        KeMemoryBarrier();
        W(A, mmu[i] + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
        W(A, mmu[i] + VMMU_COMMAND, VMMU_CMD_PAGE_FAULT_DONE);
    }
    if (!fault)
        return;
    if (A->ScanOn) {
        InterlockedExchange(&A->ScanOn, 0);
        A->Hdmi.ToFbFrom = 5;
        MwScanToFb(A);
        MwScan2ToFb(A);
        A->ScanAutoOff++;
    }
    if (fixable)
        return;
    for (ULONG i = 0; i < 2; i++) {
        for (int k = 0; k < 50 && (R(A, mmu[i] + VMMU_STATUS) & VMMU_STATUS_PAGING); k++) {
            if (R(A, mmu[i] + VMMU_STATUS) & VMMU_STATUS_FAULT) {
                W(A, mmu[i] + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
                W(A, mmu[i] + VMMU_COMMAND, VMMU_CMD_PAGE_FAULT_DONE);
            }
            W(A, mmu[i] + VMMU_COMMAND, VMMU_CMD_DISABLE_PAGING);
            KeStallExecutionProcessor(100);
            if (k == 25)
                W(A, mmu[i] + VMMU_COMMAND, VMMU_CMD_ENABLE_STALL);
        }
        W(A, mmu[i] + VMMU_COMMAND, VMMU_CMD_DISABLE_STALL);
    }
    A->ScanPaging = (R(A, VOP_MMU0 + VMMU_STATUS) & VMMU_STATUS_PAGING) ||
                    (R(A, VOP_MMU1 + VMMU_STATUS) & VMMU_STATUS_PAGING);
    A->ScanPagingOffs++;
}

void MwScanCheck(MW_ADAPTER *A)
{
    BOOLEAN fault = FALSE;
    ULONG addr = 0;

    if (A->Hdmi.R68) {
        R68FaultCheck(A);
        return;
    }
    if (!A->ScanReady || !A->ScanPaging || !A->ScanOn)
        return;
    for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0)
        if (R(A, m + VMMU_STATUS) & VMMU_STATUS_FAULT) {
            fault = TRUE;
            addr = R(A, m + VMMU_PAGE_FAULT_ADDR);
        }
    if (!fault)
        return;
    InterlockedExchange(&A->ScanOn, 0);
    A->Hdmi.ToFbFrom = 5;
    MwScanToFb(A);
    MwScan2ToFb(A);
    /* The rest of the frame being read can fault again before the window
     * moves: acknowledge for a little while, about a millisecond. */
    for (int i = 0; i < 64; i++) {
        for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0)
            if (R(A, m + VMMU_STATUS) & VMMU_STATUS_FAULT) {
                W(A, m + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
                W(A, m + VMMU_COMMAND, VMMU_CMD_PAGE_FAULT_DONE);
            }
        KeStallExecutionProcessor(20);
    }
    A->ScanFaults++;
    A->ScanFaultAddr = addr;
    A->ScanAutoOff++;
}

/* An IOMMU instance's status (0 or 1), and its last page fault address;
 * read as MwScanCheck reads them. 0xFFFFFFFF without scan-out set up. For
 * the HDMI hot-plug trace (hpd.c). Any IRQL. */
ULONG MwScanMmuStatus(MW_ADAPTER *A, ULONG Which, ULONG *FaultAddr)
{
    ULONG m = Which ? VOP_MMU1 : VOP_MMU0;

    *FaultAddr = 0;
    if (!A->ScanReady || A->VopVa == NULL)
        return 0xFFFFFFFFu;
    *FaultAddr = R(A, m + VMMU_PAGE_FAULT_ADDR);
    return R(A, m + VMMU_STATUS);
}

/* The adapter leaving D0 (shutdown, restart, sleep): the window on the
 * framebuffer and translation off, so that whatever runs next finds the
 * VOP2 reading physical addresses again; back on when it returns to D0 if
 * it was on. PASSIVE_LEVEL. */
void MwScanPower(MW_ADAPTER *A, BOOLEAN On)
{
    MW_ESCAPE_SCANOUT_DATA d = {0};

    if (!A->ScanReady)
        return;
    if (!On) {
        /* A smaller source mode: the firmware's window while in D3, the
         * scaled one back at D0. */
        A->SclResume = A->Scaled;
        MwScanNativeWindow(A);
        if (A->ScanOn || A->ScanPaging) {
            A->ScanResume = A->ScanOn != 0;
            d.Mode = 2;
            MwScanSet(A, &d);
        }
    } else {
        if (A->SclResume) {
            A->SclResume = FALSE;
            (void)MwScanScale(A, A->ScrW, A->ScrH, A->ScrHow);
        }
        if (A->ScanResume) {
            A->ScanResume = FALSE;
            d.Mode = 1;
            MwScanSet(A, &d);
        }
    }
}

/* A flip: point the window at the primary. Called at the level
 * SetVidPnSourceAddress is. */
BOOLEAN MwScanFlip(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    if (!MwScanUsable(A, P) || A->Hdmi.Busy || A->Hdmi.Hold)
        return FALSE;
    /* A primary of a smaller source mode has a stride of its own. One of
     * the firmware's size has the framebuffer's, and nothing is written. */
    if (!A->Hdmi.Switch) {
        ULONG vir = (P->Pitch ? P->Pitch : P->Width * 4) / 4;
        if (vir != A->WinVir) {
            A->WinVir = vir;
            W(A, MW_ESMART0_VIR, vir);
        }
        if (A->Scaled)
            A->SclFlips++;
    }
    W(A, A->Win0Mst, P->ScanIova);
    W(A, VOP_CFG_DONE, A->Win0Cfg);
    A->ScanShowing = TRUE;
    A->ScanFlips++;
    return TRUE;
}

/* ---- HdmiExtend: source 1 (hpd.c has its state, dual_calc.h the windows) ----
 *
 * The same two writes as a flip of source 0, to the window source 1 is
 * shown through: Esmart0 on VP0 when it is HDMI's, Esmart1 on VP2 when it
 * is the panel's. A primary is scanned out only at the size and stride of
 * source 1's framebuffer, which is its committed mode. */
ULONG MwScan2Why(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    const MW_SRC2 *s = &A->Hdmi.S2;

    if (!A->ScanOn || !A->ScanPaging || s->WinMst == 0)
        return MW_SCAN_WHY_OFF;
    if (P == NULL || P->ScanIova == 0 || !P->Mapped)
        return MW_SCAN_WHY_NOT_MAPPED;
    if (P->Width != s->FbW || P->Height != s->FbH || P->Pitch != s->FbPitch)
        return MW_SCAN_WHY_SIZE;
    return 0;
}

/* At the level SetVidPnSourceAddress is. */
BOOLEAN MwScan2Flip(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    MW_SRC2 *s = &A->Hdmi.S2;

    if (MwScan2Why(A, P) != 0 || A->Hdmi.Busy || A->Hdmi.Hold)
        return FALSE;
    W(A, s->WinMst, P->ScanIova);
    W(A, VOP_CFG_DONE, s->WinCfg);
    s->Showing = TRUE;
    s->ScanFlips++;
    return TRUE;
}

/* Source 1's window back on its framebuffer. Any IRQL. */
void MwScan2ToFb(MW_ADAPTER *A)
{
    MW_SRC2 *s = &A->Hdmi.S2;

    if (!A->Hdmi.Extend || !A->ScanReady || !s->Showing || s->WinMst == 0 || A->Hdmi.Busy || A->Hdmi.Hold)
        return;
    W(A, s->WinMst, s->FbPa.LowPart);
    W(A, VOP_CFG_DONE, s->WinCfg);
    s->Showing = FALSE;
    s->ToFbs++;
}

/* A window onto a framebuffer whatever it showed, for a commit that has
 * just given a source its target (hpd.c). PASSIVE_LEVEL, flips held off. */
void MwScanWinToFb(MW_ADAPTER *A, ULONG Mst, ULONG Cfg, ULONG Pa)
{
    if (A->VopVa == NULL || Mst == 0)
        return;
    W(A, Mst, Pa);
    W(A, VOP_CFG_DONE, Cfg);
}

/* A primary of one of the smaller source modes, with a stride Esmart0 can
 * take (whole 32-bit words, VIR is 16 bits of them). */
static BOOLEAN ScaledPrimary(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    ULONG pitch = P->Pitch ? P->Pitch : P->Width * 4;

    if (!A->ScaledModes || P->Width == 0 || P->Height == 0 || (pitch & 3) || pitch < P->Width * 4 ||
        pitch / 4 > 0xFFFF)
        return FALSE;
    for (ULONG i = 1; i < A->ModeCount; i++)
        if (A->Modes[i].W == P->Width && A->Modes[i].H == P->Height)
            return TRUE;
    return FALSE;
}

/* Esmart0's size, position and scaler, and the window onto the
 * framebuffer, in one commit. */
static void WriteWindow(MW_ADAPTER *A, const MW_SCL_WIN *Win)
{
    A->WinVir = A->Fb.Pitch / 4;
    W(A, MW_ESMART0_VIR, A->WinVir);
    W(A, VOP_ESMART0_YRGB_MST, A->Fb.PhysicAddress.LowPart);
    W(A, MW_ESMART0_ACT_INFO, Win->ActInfo);
    W(A, MW_ESMART0_DSP_INFO, Win->DspInfo);
    W(A, MW_ESMART0_DSP_ST, Win->DspSt);
    W(A, MW_ESMART0_SCL_FACTOR, Win->SclFactor);
    W(A, MW_ESMART0_SCL_CTRL, Win->SclCtrl);
    W(A, VOP_CFG_DONE, 0x00018001);
    A->ScanShowing = FALSE;
}

/* The window for the source mode just committed (display.c): Width x Height shown
 * with scaling How (MW_SCL_*) on the firmware's timing. The framebuffer is
 * cleared first: until the next flip or copy the window shows its top
 * left corner. The firmware's size when the window was never changed
 * writes nothing at all. FALSE if the window cannot show it (no scan-out
 * set up, HdmiHpd 3, a size scale.h refuses). PASSIVE_LEVEL, from
 * CommitVidPn, UpdateActiveVidPnPresentPath and D0. */
BOOLEAN MwScanScale(MW_ADAPTER *A, UINT Width, UINT Height, UINT How)
{
    BOOLEAN native = Width == A->Fb.Width && Height == A->Fb.Height;
    MW_SCL_WIN win;

    if (native)
        How = MW_SCL_IDENTITY;
    if (!A->ScanReady || A->VopVa == NULL || A->Hdmi.Switch)
        return native;
    if (native && !A->Scaled)
        return TRUE;
    if (!native && A->Scaled && Width == A->ScrW && Height == A->ScrH && How == A->ScrHow)
        return TRUE;
    if (!MwSclWindow(Width, Height, A->Fb.Width, A->Fb.Height, How, &win)) {
        MwLog(A, L"Fail_ScanScale", Width << 16 | (Height & 0xFFFF));
        return FALSE;
    }
    /* Under CopyLock: the copy thread is not writing the framebuffer, or
     * reading a primary of the old size, while the window changes. */
    ExAcquireFastMutex(&A->CopyLock);
    if (A->FbVa != NULL)
        RtlZeroMemory(A->FbVa, A->FbSize);
    A->ScrW = Width;
    A->ScrH = Height;
    A->ScrHow = How;
    KeMemoryBarrier();
    A->Scaled = !native;
    WriteWindow(A, &win);
    A->SclApplied++;
    ExReleaseFastMutex(&A->CopyLock);
    MwLog(A, L"Scl_Src", Width << 16 | (Height & 0xFFFF));
    MwLog(A, L"Scl_How", How);
    MwLog(A, L"Scl_Dst", win.W << 16 | (win.H & 0xFFFF));
    MwLog(A, L"Scl_DstSt", win.DspSt);
    MwLog(A, L"Scl_Factor", win.SclFactor);
    MwLog(A, L"Scl_Ctrl", win.SclCtrl);
    MwLog(A, L"Scl_Applied", A->SclApplied);
    return TRUE;
}

/* The firmware's window again, onto the framebuffer: for whatever shows
 * the framebuffer next at its own size (Basic Display after a hand-back,
 * the firmware after a restart). ScrW, ScrH and ScrHow are kept for D0.
 * Nothing if the window was never changed. PASSIVE_LEVEL. */
void MwScanNativeWindow(MW_ADAPTER *A)
{
    MW_SCL_WIN win;

    if (!A->ScanReady || A->VopVa == NULL || A->Hdmi.Switch || !A->Scaled)
        return;
    if (!MwSclWindow(A->Fb.Width, A->Fb.Height, A->Fb.Width, A->Fb.Height, MW_SCL_IDENTITY, &win))
        return;
    A->Scaled = FALSE;
    WriteWindow(A, &win);
    MwLog(A, L"Scl_Native", A->SclApplied);
}

/* VidMm has given a primary its pages. Under MmuLock. */
void MwScanMap(MW_ADAPTER *A, MW_ALLOCATION *P, PPFN_NUMBER Pfn, ULONG Pages)
{
    int s;
    ULONG iova;

    if (!A->ScanReady || !(P->Flags & MW_ALLOC_PRIMARY) || Pages > SCAN_SLOT_PAGES)
        return;
    /* Only what the window is already set up for. At HdmiHpd 3 the mode can
     * change under a primary: dxgkrnl creates and maps the primary of the
     * new mode before CommitVidPn, while A->Fb is still the old one (board,
     * 2026-11-22: the 2560x1440 primary refused, every flip copied). So any
     * unpadded primary that fits a slot is entered, and MwScanWhy decides
     * per flip whether its size is the one on the screen. */
    if (A->Hdmi.Switch ? (P->Pitch != P->Width * 4 || P->Width == 0 || P->Height == 0)
                       : !(P->Width == A->Fb.Width && P->Height == A->Fb.Height && P->Pitch == A->Fb.Pitch) &&
                         !ScaledPrimary(A, P)) {
        A->ScanMismatch++;
        A->ScanLastW = P->Width;
        A->ScanLastH = P->Height;
        A->ScanLastPitch = P->Pitch;
        return;
    }
    for (s = 0; s < (int)A->ScanSlotCount; s++)
        if (A->ScanSlot[s] == P || A->ScanSlot[s] == NULL)
            break;
    if (s == (int)A->ScanSlotCount) {
        A->ScanNoSlot++;
        return;
    }
    iova = SCAN_IOVA_BASE + (ULONG)s * SCAN_SLOT_BYTES;
    for (ULONG i = 0; i < Pages; i++)
        if (!Enter(A, iova + i * PAGE_SIZE, (ULONG64)Pfn[i] << PAGE_SHIFT)) {
            A->ScanNoSlot++;
            return;
        }
    A->ScanSlot[s] = P;
    Zap(A);
    P->ScanIova = iova;
    A->ScanMaps++;
}

/* The primary is losing its pages or going away. Under MmuLock. */
void MwScanUnmap(MW_ADAPTER *A, MW_ALLOCATION *P)
{
    ULONG iova = P->ScanIova;

    if (!A->ScanReady || iova == 0)
        return;
    P->ScanIova = 0;
    if (A->ScanShowing)
        A->Hdmi.ToFbFrom = 4;
        MwScanToFb(A);          /* whichever primary it was: be safe */
    MwScan2ToFb(A);             /* HdmiExtend's source 1 likewise; nothing without it */
    /* The entries stay. The window moves at the next frame start, and
     * until then the VOP2 is still reading this primary: with the entries
     * cleared it faulted (IOMMU status 0x40b, seen when dwm.exe was ended
     * a dozen times in a row). It reads at most one frame from pages that
     * are no longer ours, and the next primary in the slot overwrites the
     * entries. */
    for (int s = 0; s < (int)A->ScanSlotCount; s++)
        if (A->ScanSlot[s] == P)
            A->ScanSlot[s] = NULL;
}

/* MW_ESCAPE_SCANOUT. PASSIVE_LEVEL.
 *   1: translation on if it is not, and flips scan out from now on
 *   0: flips are copied again; the window goes back to the framebuffer
 *   2: as 0, and translation off as well
 *   5: as 1, and at every start from now on; 4: as 0, and not at start
 *   anything else: only report */
NTSTATUS MwScanSet(MW_ADAPTER *A, MW_ESCAPE_SCANOUT_DATA *D)
{
    if (!A->ScanReady) {
        D->Status = 0xFFFFFFFFu;
        return STATUS_SUCCESS;
    }
    if (D->Mode == 4 || D->Mode == 5) {
        MwSetSetting(A, L"ScanOut", D->Mode == 5);
        A->ScanSetting = D->Mode == 5;
        D->Mode = D->Mode == 5 ? 1 : 0;
    }
    ExAcquireFastMutex(&A->MmuLock);
    if (D->Mode == 1) {
        if (!A->ScanPaging) {
            ULONG dte = Entry((ULONG64)A->ScanTablesPa.QuadPart, 1);
            for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0) {
                W(A, m + VMMU_DTE_ADDR, dte);
                W(A, m + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
                W(A, m + VMMU_INT_MASK, 0);
                /* "Workaround for iommu blocked" in Linux: bit 31. */
                W(A, m + VMMU_AUTO_GATING, R(A, m + VMMU_AUTO_GATING) | 0x80000000u);
            }
            W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_ENABLE_PAGING);
            W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_ENABLE_PAGING);
            A->ScanPaging = WaitStatus(A, VMMU_STATUS_PAGING, VMMU_STATUS_PAGING);
            /* RK3566: what each instance took, to compare with ScanDte. */
            if (A->Hdmi.R68) {
                MwLog(A, L"ScanDte", dte);
                MwLog(A, L"ScanDte0", R(A, VOP_MMU0 + VMMU_DTE_ADDR));
                MwLog(A, L"ScanDte1", R(A, VOP_MMU1 + VMMU_DTE_ADDR));
                MwLog(A, L"ScanMmu0On", R(A, VOP_MMU0 + VMMU_STATUS));
                MwLog(A, L"ScanMmu1On", R(A, VOP_MMU1 + VMMU_STATUS));
            }
        }
        InterlockedExchange(&A->ScanOn, A->ScanPaging ? 1 : 0);
    } else if (D->Mode == 0 || D->Mode == 2) {
        InterlockedExchange(&A->ScanOn, 0);
        A->Hdmi.ToFbFrom = 6;
        MwScanToFb(A);
        MwScan2ToFb(A);
        if (D->Mode == 2 && A->ScanPaging) {
            LARGE_INTEGER frames;
            frames.QuadPart = -500000;          /* 50 ms: the window has moved */
            KeDelayExecutionThread(KernelMode, FALSE, &frames);
            W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_ENABLE_STALL);
            W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_ENABLE_STALL);
            WaitStatus(A, VMMU_STATUS_STALL, VMMU_STATUS_STALL);
            W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_DISABLE_PAGING);
            W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_DISABLE_PAGING);
            A->ScanPaging = !WaitStatus(A, VMMU_STATUS_PAGING, 0);
            W(A, VOP_MMU0 + VMMU_COMMAND, VMMU_CMD_DISABLE_STALL);
            W(A, VOP_MMU1 + VMMU_COMMAND, VMMU_CMD_DISABLE_STALL);
        }
    }
    D->Status = (A->ScanOn ? 1u : 0) | (A->ScanPaging ? 2u : 0) | (A->ScanShowing ? 4u : 0);
    D->Mmu0Status = R(A, VOP_MMU0 + VMMU_STATUS);
    D->Mmu1Status = R(A, VOP_MMU1 + VMMU_STATUS);
    /* A fault is reported once, with its address, and then cleared so
     * translation goes on. */
    for (ULONG m = VOP_MMU0; m <= VOP_MMU1; m += VOP_MMU1 - VOP_MMU0)
        if (R(A, m + VMMU_STATUS) & VMMU_STATUS_FAULT) {
            A->ScanFaults++;
            A->ScanFaultAddr = R(A, m + VMMU_PAGE_FAULT_ADDR);
            W(A, m + VMMU_COMMAND, VMMU_CMD_ZAP_CACHE);
            W(A, m + VMMU_COMMAND, VMMU_CMD_PAGE_FAULT_DONE);
        }
    D->Faults = A->ScanFaults;
    D->FaultAddr = A->ScanFaultAddr;
    D->Flips = A->ScanFlips;
    D->Maps = A->ScanMaps;
    D->ToFbs = A->ScanToFbs;
    D->Mismatch = A->ScanMismatch;
    D->NoSlot = A->ScanNoSlot;
    D->FbPa = A->Fb.PhysicAddress.LowPart;
    ExReleaseFastMutex(&A->MmuLock);
    return STATUS_SUCCESS;
}

/* The device is stopping or handing the display back: the window on the
 * framebuffer, translation off, and only then the tables freed. */
void MwScanStop(MW_ADAPTER *A)
{
    MW_ESCAPE_SCANOUT_DATA d = {0};

    if (!A->ScanReady)
        return;
    MwScanNativeWindow(A);
    d.Mode = 2;
    MwScanSet(A, &d);
    A->ScanReady = FALSE;
    if (A->VopVa != NULL && !A->ScanPaging) {
        MmUnmapIoSpace(A->VopVa, VOP_SIZE);
        A->VopVa = NULL;
        MmFreeContiguousMemory(A->ScanTables);
        A->ScanTables = NULL;
    }
    /* If translation would not go off the tables stay: the VOP2 still
     * reads the framebuffer through them. */
}
