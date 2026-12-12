// SPDX-License-Identifier: GPL-2.0
/*
 * The RK3566/RK3568 display hardware: the RK3568 VOP2 and the dw-hdmi
 * controller with its HDMI 2.0 TX PHY. With A->Hdmi.R68 set, hdmi.c's
 * functions come here and hpd.c (hot-plug, EDID, VidPN, HdmiExtend's two
 * sources) and scanout.c (the VOP2 IOMMU, flips) run unchanged on top.
 *
 * The arrangement (rk3568_calc.h has the values and their mainline
 * sources). The firmware hands over one of:
 *   - a DSI panel on VP1 (TaishanPi 1M: DSI1, VPLL, Esmart0, every window
 *     on VP1). The panel's timing, clock and DSI host are never touched:
 *     its window is only pointed at a framebuffer, switched off and on.
 *     HDMI gets VP0 with Esmart1, on the HPLL, next to it (MIX_DUAL).
 *   - HDMI on VP0 through Esmart0 (MIX_VP0). Mode sets reprogram VP0 and
 *     the controller and keep the overlay.
 *
 * A mode set (MwR68ModeSet), in mainline's order: VP0 to standby, the HPLL
 * to the pixel clock and DCLK_VOP0 = HPLL / 1, VP0's timing and window and
 * the overlay, then the controller (frame composer, PHY twice, video path,
 * AVI, packetizer, sampler) and the PHY's PLL lock. The HPLL is refused
 * when ACLK_VOP or the panel's DCLK runs from it.
 *
 * Registers of the controller are bytes 4 apart. Nothing here runs above
 * PASSIVE_LEVEL; hpd.c holds HwLock around it, except the HPD read.
 */
#include "maliwddm.h"

#define CRU_CLKSEL(n)           (0x100u + (n) * 4u)
#define CRU_GATE(n)             (0x300u + (n) * 4u)
#define PMUCRU_HPLL_CON(i)      (0x40u + (i) * 4u)
#define PMUCRU_MODE             0x80u
#define PMUCRU_CLKSEL(n)        (0x100u + (n) * 4u)
#define PLL_LOCK                (1u << 10)
#define GRF_VO_CON1             0x364u
#define GRF_GPIO4C_IOMUX_H      0x74u
#define GRF_GPIO4D_IOMUX_L      0x78u
#define GRF_GPIO4C_P            0xB8u
#define GRF_GPIO4D_P            0xBCu

static __inline void Wr(PUCHAR B, ULONG Off, ULONG V)
{
    WRITE_REGISTER_ULONG((PULONG)(B + Off), V);
}

static __inline ULONG Rd(PUCHAR B, ULONG Off)
{
    return READ_REGISTER_ULONG((PULONG)(B + Off));
}

static __inline void HW(MW_HDMI *H, ULONG Reg, ULONG V)
{
    WRITE_REGISTER_ULONG((PULONG)(H->R68Hdmi + Reg * 4), V & 0xFF);
}

static __inline UCHAR HR(MW_HDMI *H, ULONG Reg)
{
    return (UCHAR)(READ_REGISTER_ULONG((PULONG)(H->R68Hdmi + Reg * 4)) & 0xFF);
}

static __inline void HMod(MW_HDMI *H, ULONG Reg, ULONG Mask, ULONG V)
{
    HW(H, Reg, (HR(H, Reg) & ~Mask) | (V & Mask));
}

static void Us(ULONG U)
{
    KeStallExecutionProcessor(U);
}

static void Ms(ULONG M)
{
    LARGE_INTEGER t;
    t.QuadPart = -(LONGLONG)M * 10000;
    KeDelayExecutionThread(KernelMode, FALSE, &t);
}

static PUCHAR MapOne(ULONG Pa, SIZE_T Len)
{
    PHYSICAL_ADDRESS p;
    p.QuadPart = Pa;
    return (PUCHAR)MmMapIoSpaceEx(p, Len, PAGE_READWRITE | PAGE_NOCACHE);
}

static void VopList(MW_HDMI *H, const MW_REGW *L, ULONG N)
{
    for (ULONG i = 0; i < N; i++)
        Wr(H->R68Vop, L[i].Off, L[i].Val);
}

/* ---- mapping, and the controller made reachable ---- */

/* What mainline's driver has at bind: the controller's clocks (pclk_hdmi_host,
 * clk_hdmi_sfr, clk_hdmi_cec: CLKGATE_CON21 bits 3-5), the DDC pads read
 * through (RK3568_GRF_VO_CON1 SDAIN/SCLIN masks), the DDC and CEC pins
 * (hdmitx_scl/sda, hdmitxm0_cec: function 1, no pull), every interrupt of
 * the controller muted (no ISR here: HPD is polled). The firmware's own
 * HDMI path does the same; on a DSI boot nothing else did. */
static void Prepare(MW_HDMI *H)
{
    Wr(H->R68Cru, CRU_GATE(21), 0x38u << 16);
    Wr(H->R68Grf, GRF_VO_CON1, 0xC000u << 16 | 0xC000u);
    Wr(H->R68Grf, GRF_GPIO4C_IOMUX_H, 0xFu << (12 + 16) | 1u << 12);
    Wr(H->R68Grf, GRF_GPIO4D_IOMUX_L, 0xFFu << 16 | 0x11u);
    Wr(H->R68Grf, GRF_GPIO4C_P, 3u << (14 + 16));
    Wr(H->R68Grf, GRF_GPIO4D_P, 0xFu << 16);
    Us(10);
    HW(H, DWH_IH_MUTE, HR(H, DWH_IH_MUTE) | 3);
    H->R68Version = (ULONG)HR(H, DWH_DESIGN_ID) << 8 | HR(H, DWH_REVISION_ID);
    H->R68PhyType = HR(H, DWH_CONFIG2_ID);
}

NTSTATUS MwR68Map(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->R68Vop == NULL)
        H->R68Vop = MapOne(R68_VOP_PA, R68_VOP_SIZE);
    if (H->R68Hdmi == NULL)
        H->R68Hdmi = MapOne(R68_HDMI_PA, R68_HDMI_SIZE);
    if (H->R68Cru == NULL)
        H->R68Cru = MapOne(R68_CRU_PA, PAGE_SIZE);
    if (H->R68PmuCru == NULL)
        H->R68PmuCru = MapOne(R68_PMUCRU_PA, PAGE_SIZE);
    if (H->R68Grf == NULL)
        H->R68Grf = MapOne(R68_GRF_PA, PAGE_SIZE);
    if (H->R68Vop == NULL || H->R68Hdmi == NULL || H->R68Cru == NULL || H->R68PmuCru == NULL || H->R68Grf == NULL) {
        MwLog(A, L"R68_Map", 0);
        return STATUS_INSUFFICIENT_RESOURCES;
    }
    return STATUS_SUCCESS;
}

void MwR68Unmap(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->R68Vop != NULL)
        MmUnmapIoSpace(H->R68Vop, R68_VOP_SIZE);
    if (H->R68Hdmi != NULL)
        MmUnmapIoSpace(H->R68Hdmi, R68_HDMI_SIZE);
    if (H->R68Cru != NULL)
        MmUnmapIoSpace(H->R68Cru, PAGE_SIZE);
    if (H->R68PmuCru != NULL)
        MmUnmapIoSpace(H->R68PmuCru, PAGE_SIZE);
    if (H->R68Grf != NULL)
        MmUnmapIoSpace(H->R68Grf, PAGE_SIZE);
    H->R68Vop = H->R68Hdmi = H->R68Cru = H->R68PmuCru = H->R68Grf = NULL;
}

/* The VOP's and the controller's bus clocks on (ACLK_VOP, HCLK_VOP:
 * CLKGATE_CON20 bits 8 and 9; the controller's: CON21 bits 3 and 4). */
BOOLEAN MwR68Powered(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (H->R68Vop == NULL || H->R68Hdmi == NULL || H->R68Cru == NULL)
        return FALSE;
    return (Rd(H->R68Cru, CRU_GATE(20)) & 0x300u) == 0 && (Rd(H->R68Cru, CRU_GATE(21)) & 0x18u) == 0;
}

/* Every window the firmware left enabled, and what it reads: the address,
 * the stride and the height (cluster windows: CTRL0 bit 0, MST 0x10, VIR
 * 0x18, ACT_INFO 0x20; Esmart and Smart: REGION0_CTRL 0x10 bit 0, MST
 * 0x14, VIR 0x1C, ACT_INFO 0x20; rk3568_vop_cluster_regs and
 * rk3568_vop_smart_regs). MwScanStart enters each at its own address, so
 * that turning the IOMMU on finds every buffer being fetched mapped: on
 * the board (2026-12-12) a fault at an address outside every entered
 * range stalled both ports, and both screens stayed black. */
static void WindowsAtStart(MW_ADAPTER *A)
{
    static const struct { ULONG Base, En, Mst, Vir; } w[MW_R68_WINS] = {
        { 0x1000, 0x00, 0x10, 0x18 }, { 0x1200, 0x00, 0x10, 0x18 },     /* Cluster0, Cluster1 */
        { 0x1800, 0x10, 0x14, 0x1C }, { 0x1A00, 0x10, 0x14, 0x1C },     /* Esmart0, Esmart1 */
        { 0x1C00, 0x10, 0x14, 0x1C }, { 0x1E00, 0x10, 0x14, 0x1C },     /* Smart0, Smart1 */
    };
    MW_HDMI *H = &A->Hdmi;
    WCHAR name[24];

    H->R68Wins = 0;
    for (ULONG i = 0; i < MW_R68_WINS; i++) {
        ULONG en = Rd(H->R68Vop, w[i].Base + w[i].En), mst, vir, act, bytes;
        if (!(en & 1))
            continue;
        mst = Rd(H->R68Vop, w[i].Base + w[i].Mst);
        vir = Rd(H->R68Vop, w[i].Base + w[i].Vir) & 0xFFFF;
        act = Rd(H->R68Vop, w[i].Base + 0x20);
        bytes = vir * 4 * ((act >> 16) + 1);
        if (vir == 0 || bytes == 0 || bytes > 64u * 1024 * 1024)
            bytes = 16u * 1024 * 1024;  /* not a size to believe: enter 16 MB */
        H->R68WinPa[H->R68Wins] = mst & ~0xFFFu;
        H->R68WinBytes[H->R68Wins] = bytes + (mst & 0xFFFu);
        H->R68Wins++;
        (void)RtlStringCchPrintfW(name, ARRAYSIZE(name), L"R68_Win%uMst", i);
        MwLog(A, name, mst);
        (void)RtlStringCchPrintfW(name, ARRAYSIZE(name), L"R68_Win%uVir", i);
        MwLog(A, name, vir);
        (void)RtlStringCchPrintfW(name, ARRAYSIZE(name), L"R68_Win%uAct", i);
        MwLog(A, name, act);
    }
    MwLog(A, L"R68_Wins", H->R68Wins);
}

/* From MwHpdSettings: is this path to run, and what did the firmware hand
 * over. The VOP2 is read here (DSP_IF_EN, the panel port's timing): the
 * firmware reads the same registers itself. Trace: R68_* . */
BOOLEAN MwR68Settings(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG ifen, dsiVp, hdmiVp;

    H->R68 = FALSE;
    if (!MwSocHas(A, MK_SOC_CAP_RK3568_DISPLAY))
        return FALSE;
    if (MwSetting(A, L"Rk356xDisplay", 1) == 0) {
        MwLog(A, L"R68_Off", 1);
        return FALSE;
    }
    if (!NT_SUCCESS(MwR68Map(A))) {
        MwR68Unmap(A);
        return FALSE;
    }
    if ((Rd(H->R68Cru, CRU_GATE(20)) & 0x300u) != 0) {
        /* The VOP's bus clock is gated: nothing lit, nothing to read. */
        MwLog(A, L"R68_VopGated", Rd(H->R68Cru, CRU_GATE(20)));
        MwR68Unmap(A);
        return FALSE;
    }
    ifen = Rd(H->R68Vop, R68_DSP_IF_EN);
    dsiVp = MwR68DsiVp(ifen);
    hdmiVp = MwR68HdmiVp(ifen);
    MwLog(A, L"R68_IfEn", ifen);
    /* A DSI panel on VP1 or VP2 leaves VP0 to HDMI. A panel on VP0, or
     * neither output lit by the firmware, is not a handover this path
     * knows: off, the copy path as before. */
    if (dsiVp != R68_NO_VP && dsiVp != 0) {
        H->R68Dsi = TRUE;
        H->R68PanelVp = dsiVp;
        H->R68HdmiEsmart = 1;
    } else if (dsiVp == R68_NO_VP && hdmiVp == 0) {
        H->R68Dsi = FALSE;
        H->R68PanelVp = R68_NO_VP;
        H->R68HdmiEsmart = 0;
    } else {
        MwLog(A, L"R68_Unknown", ifen);
        MwR68Unmap(A);
        return FALSE;
    }
    {
        mwh_u32 ps = Rd(H->R68Vop, R68_OVL_PORT_SEL), want, ls;
        MwR68Mixer(MW_R68_MIX_DUAL, &want, &ls);
        H->R68Mix = ps == want ? MW_R68_MIX_DUAL : H->R68Dsi ? MW_R68_MIX_VP1 : MW_R68_MIX_VP0;
        MwLog(A, L"R68_PortSel", ps);
    }
    Prepare(H);
    WindowsAtStart(A);
    MwLog(A, L"R68_Dsi", H->R68Dsi);
    MwLog(A, L"R68_PanelVp", H->R68PanelVp);
    MwLog(A, L"R68_HdmiVersion", H->R68Version);
    MwLog(A, L"R68_PhyType", H->R68PhyType);
    H->R68 = TRUE;
    return TRUE;
}

/* The panel's timing as its port runs it (hpd.c: H->Panel). */
static BOOLEAN PanelTiming(MW_ADAPTER *A, MW_TIMING *T)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG b = R68_VP(H->R68PanelVp);

    RtlZeroMemory(T, sizeof(*T));
    if (!H->R68Dsi || H->R68Vop == NULL)
        return FALSE;
    T->Clock = A->TimingPixelRate / 1000;
    return MwR68TimingFromVp(Rd(H->R68Vop, b + R68_VP_HTOTAL_HS_END), Rd(H->R68Vop, b + R68_VP_HACT_ST_END),
                             Rd(H->R68Vop, b + R68_VP_VTOTAL_VS_END), Rd(H->R68Vop, b + R68_VP_VACT_ST_END), T) != 0;
}

int MwR68Win(MW_ADAPTER *A, ULONG Target, MW_DUAL_WIN *W)
{
    MW_HDMI *H = &A->Hdmi;
    return MwR68DualWin(Target, H->R68Dsi, H->R68PanelVp, H->R68HdmiEsmart, W);
}

/* ---- HPD and DDC ---- */

/* HDMI_PHY_STAT0's HPD, as dw_hdmi_phy_read_hpd. Raw: the whole byte. */
BOOLEAN MwR68ReadHpd(MW_ADAPTER *A, ULONG *Raw)
{
    MW_HDMI *H = &A->Hdmi;
    UCHAR st;

    if (!MwR68Powered(A)) {
        *Raw = 0xFFFFFFFFu;
        return FALSE;
    }
    st = HR(H, DWH_PHY_STAT0);
    *Raw = st;
    return (st & DWH_PHY_HPD) != 0;
}

/* dw_hdmi_i2c_init: standard mode, interrupts muted (polled here). */
static void DdcInit(MW_HDMI *H)
{
    HW(H, DWH_I2CM_SOFTRSTZ, 0);
    HW(H, DWH_I2CM_DIV, 0);
    HW(H, DWH_I2CM_INT, 0x08);
    HW(H, DWH_I2CM_CTLINT, 0x88);
    HW(H, DWH_IH_I2CM_STAT0, 3);
    HW(H, DWH_IH_MUTE_I2CM_STAT0, 3);
}

/* One byte at Off of the EDID segment Seg (READ_EXT with the segment
 * pointer for blocks 2 and up, as dw_hdmi_i2c_read). */
static NTSTATUS DdcByte(MW_HDMI *H, ULONG Seg, ULONG Off, UCHAR *V)
{
    HW(H, DWH_I2CM_SLAVE, 0x50);
    HW(H, DWH_I2CM_SEGADDR, 0x30);
    HW(H, DWH_I2CM_SEGPTR, Seg);
    HW(H, DWH_I2CM_ADDRESS, Off);
    HW(H, DWH_I2CM_OPERATION, Seg ? 0x02 : 0x01);
    for (ULONG i = 0; i < 2000; i++) {          /* 20 ms */
        UCHAR st = HR(H, DWH_IH_I2CM_STAT0);
        if (st & 1) {
            HW(H, DWH_IH_I2CM_STAT0, 3);
            return STATUS_DEVICE_PROTOCOL_ERROR;
        }
        if (st & 2) {
            HW(H, DWH_IH_I2CM_STAT0, 3);
            *V = HR(H, DWH_I2CM_DATAI);
            return STATUS_SUCCESS;
        }
        Us(10);
    }
    return STATUS_IO_TIMEOUT;
}

static NTSTATUS DdcBlock(MW_HDMI *H, ULONG Block, UCHAR *Buf)
{
    UCHAR sum = 0;

    for (ULONG i = 0; i < 128; i++) {
        NTSTATUS st = DdcByte(H, Block >> 1, (Block & 1) * 128 + i, &Buf[i]);
        if (!NT_SUCCESS(st))
            return st;
        sum = (UCHAR)(sum + Buf[i]);
    }
    return sum == 0 ? STATUS_SUCCESS : STATUS_CRC_ERROR;
}

NTSTATUS MwR68ReadEdid(MW_ADAPTER *A, UCHAR *Buf, ULONG Max, ULONG *Len)
{
    MW_HDMI *H = &A->Hdmi;
    NTSTATUS st = STATUS_UNSUCCESSFUL;
    ULONG ext, blocks;

    *Len = 0;
    if (!MwR68Powered(A) || Max < 128)
        return STATUS_DEVICE_NOT_READY;
    for (ULONG tries = 0; tries < 3; tries++) {
        DdcInit(H);
        st = DdcBlock(H, 0, Buf);
        if (NT_SUCCESS(st))
            break;
        Ms(20);
    }
    MwLog(A, L"R68_Edid0", (ULONG)st);
    if (!NT_SUCCESS(st))
        return st;
    ext = Buf[126];
    blocks = 1;
    while (blocks <= ext && (blocks + 1) * 128 <= Max) {
        if (!NT_SUCCESS(DdcBlock(H, blocks, Buf + blocks * 128)))
            break;
        blocks++;
    }
    *Len = blocks * 128;
    MwLog(A, L"R68_EdidBytes", *Len);
    return STATUS_SUCCESS;
}

/* ---- the PHY ---- */

static void PhyConf(MW_HDMI *H, ULONG Mask, BOOLEAN On)
{
    HMod(H, DWH_PHY_CONF0, Mask, On ? Mask : 0);
}

static void PhyI2cWrite(MW_HDMI *H, ULONG Reg, ULONG V)
{
    HW(H, DWH_IH_I2CMPHY_STAT0, 0xFF);
    HW(H, DWH_PHY_I2CM_ADDRESS, Reg);
    HW(H, DWH_PHY_I2CM_DATAO_1, V >> 8);
    HW(H, DWH_PHY_I2CM_DATAO_0, V);
    HW(H, DWH_PHY_I2CM_OPERATION, 0x10);
    for (ULONG i = 0; i < 1000; i++) {          /* 10 ms */
        UCHAR st = HR(H, DWH_IH_I2CMPHY_STAT0) & 3;
        if (st) {
            HW(H, DWH_IH_I2CMPHY_STAT0, st);
            return;
        }
        Us(10);
    }
}

/* dw_hdmi_phy_power_off (gen2). */
static void PhyOff(MW_HDMI *H)
{
    PhyConf(H, DWH_CONF0_TXPWRON, FALSE);
    for (ULONG i = 0; i < 5 && (HR(H, DWH_PHY_STAT0) & DWH_PHY_TX_PHY_LOCK); i++)
        Ms(2);
    PhyConf(H, DWH_CONF0_PDDQ, TRUE);
}

/* dw_hdmi_phy_init: hdmi_phy_configure twice. */
static NTSTATUS PhyInit(MW_ADAPTER *A, const MW_TIMING *T)
{
    MW_HDMI *H = &A->Hdmi;
    MW_R68_PHY p;
    BOOLEAN locked = FALSE;

    if (!MwR68Phy(T->Clock, &p))
        return STATUS_NOT_SUPPORTED;
    for (ULONG pass = 0; pass < 2; pass++) {
        PhyConf(H, DWH_CONF0_SELDATAENPOL, TRUE);
        PhyConf(H, DWH_CONF0_SELDIPIF, FALSE);
        PhyOff(H);
        PhyConf(H, DWH_CONF0_SVSRET, TRUE);
        HW(H, DWH_MC_PHYRSTZ, 1);               /* dw_hdmi_phy_gen2_reset */
        HW(H, DWH_MC_PHYRSTZ, 0);
        HW(H, DWH_MC_HEACPHY_RST, 1);
        HMod(H, DWH_PHY_TST0, 0x20, 0x20);      /* dw_hdmi_phy_i2c_set_addr */
        HW(H, DWH_PHY_I2CM_SLAVE, DWH_PHY_GEN2_ADDR);
        HMod(H, DWH_PHY_TST0, 0x20, 0);
        PhyI2cWrite(H, DWH_3D_CPCE_CTRL, p.Cpce);
        PhyI2cWrite(H, DWH_3D_GMPCTRL, p.Gmp);
        PhyI2cWrite(H, DWH_3D_CURRCTRL, p.Curr);
        PhyI2cWrite(H, DWH_3D_PLLPHBYCTRL, 0);
        PhyI2cWrite(H, DWH_3D_MSM_CTRL, DWH_3D_MSM_FB_CLK);
        PhyI2cWrite(H, DWH_3D_TXTERM, p.Term);
        PhyI2cWrite(H, DWH_3D_CKSYMTXCTRL, p.Sym);
        PhyI2cWrite(H, DWH_3D_VLEVCTRL, p.Vlev);
        PhyI2cWrite(H, DWH_3D_CKCALCTRL, DWH_3D_CKCALCTRL_OVERRIDE);
        PhyConf(H, DWH_CONF0_TXPWRON, TRUE);    /* dw_hdmi_phy_power_on */
        PhyConf(H, DWH_CONF0_PDDQ, FALSE);
        locked = FALSE;
        for (ULONG i = 0; i < 5 && !locked; i++) {
            locked = (HR(H, DWH_PHY_STAT0) & DWH_PHY_TX_PHY_LOCK) != 0;
            if (!locked)
                Ms(2);
        }
        MwLog(A, pass ? L"R68_PhyLock2" : L"R68_PhyLock1", locked);
    }
    return locked ? STATUS_SUCCESS : STATUS_IO_TIMEOUT;
}

/* dw_hdmi_setup for RGB 8 bits per component: the frame composer, the PHY,
 * the video path, the AVI frame (an HDMI sink only), the packetizer in
 * bypass, the sampler, HDCP off, the overflow workaround. */
static NTSTATUS Controller(MW_ADAPTER *A, const MW_TIMING *T)
{
    MW_HDMI *H = &A->Hdmi;
    MW_R68_BW fc[MW_R68_FC_WRITES];
    BOOLEAN hdmi = H->Sink.IsHdmi != 0;
    ULONG n = MwR68Composer(T, hdmi, fc), i;
    NTSTATUS st;

    /* hdmi_av_composer: the composer's timing and control periods; the
     * AVI frame comes after the video path, as in dw_hdmi_setup. */
    for (i = 0; i < n && fc[i].Reg < DWH_FC_AVICONF3; i++)
        HW(H, fc[i].Reg, fc[i].Val);
    st = PhyInit(A, T);
    /* dw_hdmi_enable_video_path */
    HW(H, DWH_MC_CLKDIS, 0x7E);
    HW(H, DWH_MC_CLKDIS, 0x7C);
    HW(H, DWH_MC_FLOWCTRL, 0);
    for (; i < n; i++)
        HW(H, fc[i].Reg, fc[i].Val);
    /* hdmi_video_packetize: 8 bits, bypass */
    HW(H, DWH_VP_PR_CD, 4 << 4);
    HMod(H, DWH_FC_DATAUTO3, 0x04, 0);
    HW(H, DWH_VP_STUFF, (HR(H, DWH_VP_STUFF) & ~0x27u) | 0x27u);
    HW(H, DWH_VP_REMAP, 0);
    HW(H, DWH_VP_CONF, (HR(H, DWH_VP_CONF) & ~0x7Fu) | 0x40u | 0x04u | 0x03u);
    /* hdmi_video_sample: RGB888 */
    HW(H, DWH_TX_INVID0, 0x01);
    HW(H, DWH_TX_INSTUFFING, 0x07);
    for (ULONG r = 0; r < 6; r++)
        HW(H, DWH_TX_GYDATA0 + r, 0);
    /* hdmi_tx_hdcp_config */
    HMod(H, DWH_A_HDCPCFG0, 0x04, 0);
    HMod(H, DWH_A_VIDPOLCFG, 0x10, 0x10);
    HMod(H, DWH_A_HDCPCFG1, 0x02, 0x02);
    /* dw_hdmi_clear_overflow */
    HW(H, DWH_MC_SWRSTZ, 0xFDu);
    HW(H, DWH_FC_INVIDCONF, HR(H, DWH_FC_INVIDCONF));
    MwLog(A, L"R68_SinkHdmi", hdmi);
    return st;
}

/* ---- the VOP2 ---- */

static void CfgDone(MW_HDMI *H, ULONG Vp)
{
    Wr(H->R68Vop, R68_CFG_DONE, MwCfgDone(Vp));
}

/* VP0 to standby, as vop2_crtc_atomic_disable: the whole register, and
 * DSP_HOLD_VALID at the end of the frame (50 ms at most). Nothing to wait
 * for when it is in standby already. */
static BOOLEAN Vp0Standby(MW_HDMI *H)
{
    if (Rd(H->R68Vop, R68_VP(0) + R68_VP_DSP_CTRL) & R68_DSP_CTRL_STANDBY)
        return TRUE;
    Wr(H->R68Vop, R68_VP_INT_CLR(0), R68_INT_DSP_HOLD_VALID << 16 | R68_INT_DSP_HOLD_VALID);
    Wr(H->R68Vop, R68_VP(0) + R68_VP_DSP_CTRL, R68_DSP_CTRL_STANDBY);
    CfgDone(H, 0);
    for (ULONG i = 0; i < 500; i++) {
        if (Rd(H->R68Vop, R68_VP_INT_RAW(0)) & R68_INT_DSP_HOLD_VALID) {
            Wr(H->R68Vop, R68_VP_INT_CLR(0), R68_INT_DSP_HOLD_VALID << 16 | R68_INT_DSP_HOLD_VALID);
            return TRUE;
        }
        Us(100);
    }
    return FALSE;
}

/* The overlay to Mix, if it is not: PORT_SEL and LAYER_SEL, which the
 * firmware left to take effect at once (OVL_CTRL LAYERSEL_REGDONE_IMD),
 * then each port's config done and PORT_SEL read back as
 * rk3568_vop2_wait_for_port_mux_done does. */
static void Overlay(MW_ADAPTER *A, ULONG Mix)
{
    MW_HDMI *H = &A->Hdmi;
    mwh_u32 ps, ls;
    ULONG i;

    if (H->R68Mix == Mix)
        return;
    MwR68Mixer(Mix, &ps, &ls);
    Wr(H->R68Vop, R68_OVL_CTRL, Rd(H->R68Vop, R68_OVL_CTRL) | R68_OVL_REGDONE_IMD);
    Wr(H->R68Vop, R68_OVL_PORT_SEL, ps);
    Wr(H->R68Vop, R68_OVL_LAYER_SEL, ls);
    CfgDone(H, 0);
    if (H->R68Dsi)
        CfgDone(H, H->R68PanelVp);
    for (i = 0; i < 500 && Rd(H->R68Vop, R68_OVL_PORT_SEL) != ps; i++)
        Us(100);
    H->R68Mix = Mix;
    MwLog(A, L"R68_Mix", Mix);
    MwLog(A, L"R68_MixWait", i);
}

/* The panel's window on Fb (the firmware's framebuffer) or off. */
static void PanelWin(MW_ADAPTER *A, BOOLEAN On, ULONG Fb, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    MW_REGW w[MW_R68_WIN_WRITES];
    ULONG n;

    if (!H->R68Dsi || H->FwFb.Width == 0)
        return;
    if (On) {
        n = MwR68WinWrites(0, Fb, Pitch, H->FwFb.Width, H->FwFb.Height, FALSE, w);
        VopList(H, w, n);
    } else {
        Wr(H->R68Vop, R68_ESMART(0) + R68_WIN_REGION0_CTRL, 0);
    }
    CfgDone(H, H->R68PanelVp);
    MwLog(A, L"R68_PanelWinSet", On ? Fb : 0);
}

void MwR68PanelWindow(MW_ADAPTER *A, BOOLEAN On)
{
    MW_HDMI *H = &A->Hdmi;

    if (!H->R68 || !MwR68Powered(A))
        return;
    PanelWin(A, On, H->FwFb.PhysicAddress.LowPart, H->FwFb.Pitch);
    MwLog(A, L"R68_PanelWin", On);
}

/* The HPLL to Hz (rockchip_rk3036_pll_set_params with the mode switch the
 * firmware's PmuCruSetPllRate makes): slow mode, dividers, lock, normal. */
static BOOLEAN Hpll(MW_ADAPTER *A, const MW_R68_PLL *P)
{
    MW_HDMI *H = &A->Hdmi;
    ULONG i;

    Wr(H->R68PmuCru, PMUCRU_MODE, 3u << (2 + 16) | 0u << 2);
    Wr(H->R68PmuCru, PMUCRU_HPLL_CON(0), MwR68PllCon0(P));
    Wr(H->R68PmuCru, PMUCRU_HPLL_CON(1), MwR68PllCon1(P));
    Wr(H->R68PmuCru, PMUCRU_HPLL_CON(2), Rd(H->R68PmuCru, PMUCRU_HPLL_CON(2)) & ~0xFFFFFFu);
    for (i = 0; i < 100 && !(Rd(H->R68PmuCru, PMUCRU_HPLL_CON(1)) & PLL_LOCK); i++)
        Us(100);
    Wr(H->R68PmuCru, PMUCRU_MODE, 3u << (2 + 16) | 1u << 2);
    MwLog(A, L"R68_HpllLockWait", i);
    return i < 100;
}

/* HDMI on VP0 at T from FbAddr. STATUS_DEVICE_NOT_READY: refused before
 * any write (hpd.c then keeps everything as it was). */
NTSTATUS MwR68ModeSet(MW_ADAPTER *A, const MW_TIMING *T, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;
    MW_R68_PLL pll;
    MW_R68_VP r;
    MW_REGW w[MW_R68_WIN_WRITES];
    ULONG n, b = R68_VP(0), aclk, dclkPanel;
    NTSTATUS st;

    MwLog(A, L"R68_MsetClock", T->Clock);
    MwLog(A, L"R68_MsetSize", (ULONG)T->HDisplay << 16 | T->VDisplay);
    if (!MwR68Powered(A) || !MwR68TimingOk(T) || !MwR68Pll(T->Clock * 1000u, &pll)) {
        MwLog(A, L"R68_MsetStatus", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    /* The HPLL must be HDMI's alone: ACLK_VOP_PRE's parent (CLKSEL_CON38
     * 7:6, 2 = HPLL) and the panel's DCLK (CLKSEL_CON39 + port, 11:10,
     * 0 = HPLL) elsewhere. */
    aclk = Rd(H->R68Cru, CRU_CLKSEL(38));
    dclkPanel = H->R68Dsi ? Rd(H->R68Cru, CRU_CLKSEL(39 + H->R68PanelVp)) : 0xFFFFFFFFu;
    if (((aclk >> 6) & 3) == 2 || (H->R68Dsi && ((dclkPanel >> 10) & 3) == 0)) {
        MwLog(A, L"R68_HpllShared", aclk);
        MwLog(A, L"R68_MsetStatus", (ULONG)STATUS_DEVICE_NOT_READY);
        return STATUS_DEVICE_NOT_READY;
    }
    MwLog(A, L"R68_Hpll", pll.Hz);
    MwLog(A, L"R68_Hold", Vp0Standby(H));
    PhyOff(H);
    /* Clocks: the HPLL, DCLK_VOP0 = HPLL / 1 (CLKSEL_CON39: parent 0, div
     * 0) and its gate (CLKGATE_CON20 bit 10), CLK_HDMI_REF from the HPLL
     * (PMU CLKSEL_CON8 bit 7 = 0), the controller's gates. */
    if (!Hpll(A, &pll)) {
        MwLog(A, L"R68_MsetStatus", (ULONG)STATUS_IO_TIMEOUT);
        return STATUS_IO_TIMEOUT;
    }
    Wr(H->R68Cru, CRU_CLKSEL(39), (0x3u << (10 + 16)) | (0xFFu << 16));
    Wr(H->R68Cru, CRU_GATE(20), 1u << (10 + 16));
    Wr(H->R68PmuCru, PMUCRU_CLKSEL(8), 1u << (7 + 16));
    Wr(H->R68Cru, CRU_GATE(21), 0x38u << 16);
    Us(100);

    /* VP0: the HDMI interface on it, its timing (vop2_crtc_atomic_enable,
     * vop2_post_config, rk3568_vop2_setup_bg_dly), the window, the
     * overlay, and out of standby. */
    Wr(H->R68Vop, R68_DSP_IF_EN, MwR68IfEnHdmi(Rd(H->R68Vop, R68_DSP_IF_EN), 0));
    Wr(H->R68Vop, R68_DSP_IF_POL, MwR68IfPolHdmi(Rd(H->R68Vop, R68_DSP_IF_POL), T));
    MwR68VpRegs(T, 0, &r);
    Wr(H->R68Vop, b + R68_VP_HTOTAL_HS_END, r.HtotalHsEnd);
    Wr(H->R68Vop, b + R68_VP_HACT_ST_END, r.HactStEnd);
    Wr(H->R68Vop, b + R68_VP_VACT_ST_END, r.VactStEnd);
    Wr(H->R68Vop, b + R68_VP_VTOTAL_VS_END, r.VtotalVsEnd);
    Wr(H->R68Vop, b + R68_VP_MIPI_CTRL, 0);
    Wr(H->R68Vop, b + R68_VP_POST_HACT, r.HactStEnd);
    Wr(H->R68Vop, b + R68_VP_POST_VACT, r.VactStEnd);
    Wr(H->R68Vop, b + R68_VP_POST_SCL, R68_SCL_ONE);
    Wr(H->R68Vop, b + R68_VP_POST_SCL_CTRL, 0);
    Wr(H->R68Vop, b + R68_VP_DSP_BG, 0);
    Wr(H->R68Vop, R68_VP_BG_MIX(0), r.BgMix);
    Wr(H->R68Vop, b + R68_VP_PRE_SCAN, r.PreScan);
    n = MwR68WinWrites(H->R68HdmiEsmart, FbAddr, Pitch, T->HDisplay, T->VDisplay, TRUE, w);
    VopList(H, w, n);
    if (H->R68Dsi)
        Overlay(A, MW_R68_MIX_DUAL);
    Wr(H->R68Vop, b + R68_VP_DSP_CTRL, R68_DSP_CTRL_HDMI);
    CfgDone(H, 0);
    Us(100);

    st = Controller(A, T);
    /* One source (no HdmiExtend): HDMI is source 0's now, and the panel,
     * which Windows was told is gone, shows black. */
    if (H->R68Dsi && !H->Extend) {
        PanelWin(A, FALSE, 0, 0);
        A->Win0Mst = R68_ESMART(H->R68HdmiEsmart) + R68_WIN_YRGB_MST;
        A->Win0Cfg = MwCfgDone(0);
    }
    MwLog(A, L"R68_VpRaw", Rd(H->R68Vop, R68_VP_INT_RAW(0)));
    MwLog(A, L"R68_MsetStatus", (ULONG)st);
    return st;
}

/* HDMI off and the panel alone again, on Fb (the firmware's framebuffer):
 * the PHY powered down, VP0 to standby, HDMI's window off, the panel's
 * window back on. The panel's port was never touched. */
NTSTATUS MwR68DsiRestore(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch)
{
    MW_HDMI *H = &A->Hdmi;

    if (!MwR68Powered(A) || !H->R68Dsi)
        return STATUS_DEVICE_NOT_READY;
    PhyOff(H);
    MwLog(A, L"R68_Hold", Vp0Standby(H));
    Wr(H->R68Vop, R68_ESMART(H->R68HdmiEsmart) + R68_WIN_REGION0_CTRL, 0);
    CfgDone(H, 0);
    PanelWin(A, TRUE, FbAddr, Pitch);
    if (!H->Extend) {
        A->Win0Mst = R68_ESMART(0) + R68_WIN_YRGB_MST;
        A->Win0Cfg = MwCfgDone(H->R68PanelVp);
    }
    MwLog(A, L"R68_DsiRestore", 1);
    return STATUS_SUCCESS;
}

/* HdmiExtend's "both outputs" arrangement: the panel stays on its port
 * with its window on Fb; the overlay gives VP0 to HDMI's window. HDMI's
 * own mode set follows (hpd.c DualStep). */
NTSTATUS MwR68PanelToVp2(MW_ADAPTER *A, ULONG FbAddr, ULONG Pitch, BOOLEAN FromVp0)
{
    MW_HDMI *H = &A->Hdmi;

    UNREFERENCED_PARAMETER(FromVp0);
    if (!MwR68Powered(A) || !H->R68Dsi)
        return STATUS_DEVICE_NOT_READY;
    Overlay(A, MW_R68_MIX_DUAL);
    PanelWin(A, TRUE, FbAddr, Pitch);
    return STATUS_SUCCESS;
}

ULONG MwR68VpRawStatus(MW_ADAPTER *A)
{
    MW_HDMI *H = &A->Hdmi;

    if (!MwR68Powered(A))
        return 0xFFFFFFFFu;
    return Rd(H->R68Vop, R68_VP_INT_RAW(0));
}

/* hpd.c: the panel's timing at start. */
BOOLEAN MwR68PanelTiming(MW_ADAPTER *A, MW_TIMING *T)
{
    return PanelTiming(A, T);
}
