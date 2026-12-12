/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The RK3566/RK3568 display path (rk356x.c), the arithmetic: VOP2 register
 * values, the HPLL, the dw-hdmi frame composer and PHY table entries. No
 * register is touched here. Plain C with no WDK header, for
 * tests/rk3568-host.
 *
 * Every value is mainline Linux's:
 *   rockchip_drm_vop2.h, rockchip_vop2_reg.c   RK3568 registers and fields,
 *       rk3568_vop_video_ports (pre_scan_max_dly), rk3568_vop_win_data
 *       (layer_sel_id), rk3568_set_intf_mux, rk3568_vop2_setup_layer_mixer,
 *       rk3568_vop2_setup_bg_dly
 *   rockchip_drm_vop2.c   vop2_crtc_atomic_enable, vop2_post_config,
 *       vop2_dither_setup, vop2_cfg_done
 *   dw_hdmi-rockchip.c    rockchip_mpll_cfg, rockchip_cur_ctr,
 *       rockchip_phy_config, rk3568_chip_data (max_tmds_clock), RK3568_GRF_VO_CON1
 *   dw-hdmi.c, dw-hdmi.h  hdmi_av_composer, dw_hdmi_enable_video_path,
 *       hdmi_config_AVI, hdmi_video_packetize, hdmi_video_sample,
 *       hdmi_tx_hdcp_config, dw_hdmi_clear_overflow, hdmi_phy_configure,
 *       hdmi_phy_configure_dwc_hdmi_3d_tx
 *   clk-rk3568.c          rk3568_pll_rates, hpll (PMU PLL_CON(16), MODE_CON0
 *       shift 2), DCLK_VOP0..2 (CLKSEL_CON39..41), ACLK_VOP_PRE
 *       (CLKSEL_CON38), the HDMI gates (CLKGATE_CON21), CLK_HDMI_REF
 *       (PMU CLKSEL_CON8 bit 7)
 *   rk356x-base.dtsi      vop@fe040000, vop_mmu@fe043e00/fe043f00,
 *       hdmi@fe0a0000 (reg-io-width 4), cru, pmucru, grf
 *   pinctrl rk3568        hdmitx_scl GPIO4_C7, hdmitx_sda GPIO4_D0,
 *       hdmitxm0_cec GPIO4_D1, function 1, no pull
 */
#pragma once
#include "dual_calc.h"

/* ---- where things are ---- */

#define R68_VOP_PA              0xFE040000u
#define R68_VOP_SIZE            0x4000u     /* the VOP2 and its IOMMU */
#define R68_VOP_MMU0            0x3E00u
#define R68_VOP_MMU1            0x3F00u
#define R68_HDMI_PA             0xFE0A0000u
#define R68_HDMI_SIZE           0x20000u
#define R68_CRU_PA              0xFDD20000u
#define R68_PMUCRU_PA           0xFDD00000u
#define R68_GRF_PA              0xFDC60000u /* SYS_GRF */

/* ---- VOP2 ---- */

#define R68_CFG_DONE            0x000u
#define R68_DSP_IF_EN           0x028u
#define R68_DSP_IF_POL          0x030u
#define R68_VP_INT_CLR(vp)      (0xA4u + (mwh_u32)(vp) * 0x10u)
#define R68_VP_INT_RAW(vp)      (0xACu + (mwh_u32)(vp) * 0x10u)
#define R68_VP(vp)              (0xC00u + (mwh_u32)(vp) * 0x100u)
#define R68_VP_DSP_CTRL         0x00u
#define R68_VP_MIPI_CTRL        0x04u
#define R68_VP_DSP_BG           0x2Cu
#define R68_VP_PRE_SCAN         0x30u
#define R68_VP_POST_HACT        0x34u
#define R68_VP_POST_VACT        0x38u
#define R68_VP_POST_SCL         0x3Cu
#define R68_VP_POST_SCL_CTRL    0x40u
#define R68_VP_HTOTAL_HS_END    0x48u
#define R68_VP_HACT_ST_END      0x4Cu
#define R68_VP_VTOTAL_VS_END    0x50u
#define R68_VP_VACT_ST_END      0x54u
#define R68_OVL_CTRL            0x600u
#define R68_OVL_LAYER_SEL       0x604u
#define R68_OVL_PORT_SEL        0x608u
#define R68_VP_BG_MIX(vp)       (0x6E0u + (mwh_u32)(vp) * 4u)
#define R68_ESMART(i)           (0x1800u + (mwh_u32)(i) * 0x200u)
#define R68_WIN_CTRL0           0x00u
#define R68_WIN_REGION0_CTRL    0x10u
#define R68_WIN_YRGB_MST        0x14u
#define R68_WIN_VIR             0x1Cu
#define R68_WIN_ACT_INFO        0x20u
#define R68_WIN_DSP_INFO        0x24u
#define R68_WIN_DSP_ST          0x28u
#define R68_WIN_SCL_CTRL        0x30u

#define R68_DSP_CTRL_STANDBY    0x80000000u
#define R68_DSP_CTRL_HDMI       (15u | (1u << 18))  /* OUT_MODE AAAA, DITHER_DOWN_SEL allegro */
#define R68_IF_EN_HDMI          (1u << 1)
#define R68_IF_EN_HDMI_MUX      (3u << 10)
#define R68_IF_EN_MIPI0         (1u << 4)
#define R68_IF_EN_MIPI1         (1u << 20)
#define R68_IF_POL_HDMI         (0xFu << 4)
#define R68_IF_POL_CFG_DONE_IMD (1u << 28)
#define R68_OVL_REGDONE_IMD     (1u << 28)
#define R68_INT_DSP_HOLD_VALID  (1u << 6)
#define R68_SCL_ONE             0x10001000u

/* rk3568_vop_win_data layer_sel_id, and OVL_PORT_SEL's 2-bit fields. */
#define R68_LAYER_CLUSTER0      0u
#define R68_LAYER_CLUSTER1      1u
#define R68_LAYER_ESMART0       2u
#define R68_LAYER_SMART0        3u
#define R68_LAYER_ESMART1       6u
#define R68_LAYER_SMART1        7u

/* What drives a display interface in DSP_IF_EN: the port (0..2), or
 * R68_NO_VP when the interface is off. */
#define R68_NO_VP               0xFu

MW_HC_INLINE unsigned MwR68HdmiVp(mwh_u32 IfEn)
{
    return (IfEn & R68_IF_EN_HDMI) ? (unsigned)((IfEn >> 10) & 3u) : R68_NO_VP;
}

/* The port feeding a DSI host: MIPI1 first (the TaishanPi 1M's panel), then MIPI0. */
MW_HC_INLINE unsigned MwR68DsiVp(mwh_u32 IfEn)
{
    if (IfEn & R68_IF_EN_MIPI1)
        return (unsigned)((IfEn >> 21) & 3u);
    if (IfEn & R68_IF_EN_MIPI0)
        return (unsigned)((IfEn >> 16) & 3u);
    return R68_NO_VP;
}

/* rk3568_set_intf_mux for HDMI on port Vp: the interface on and muxed,
 * the pin polarity from the syncs (HSYNC_POSITIVE bit 4, VSYNC_POSITIVE
 * bit 5, no DCLK inversion), CFG_DONE_IMD. The other interfaces' bits are
 * kept. */
MW_HC_INLINE mwh_u32 MwR68IfEnHdmi(mwh_u32 IfEn, unsigned Vp)
{
    return (IfEn & ~R68_IF_EN_HDMI_MUX) | R68_IF_EN_HDMI | ((mwh_u32)(Vp & 3u) << 10);
}

MW_HC_INLINE mwh_u32 MwR68IfPolHdmi(mwh_u32 IfPol, const MW_TIMING *T)
{
    mwh_u32 pol = (T->PHSync ? 1u : 0u) | (T->PVSync ? 2u : 0u);
    return (IfPol & ~R68_IF_POL_HDMI) | (pol << 4) | R68_IF_POL_CFG_DONE_IMD;
}

/* ---- the windows and the overlay ----
 *
 * The firmware (edk2-rockchip DisplayDxe, Vop2SetMode) scans out through
 * Esmart0 and gives every window and layer to the one port it uses: VP0
 * for HDMI, the panel's port (VP1 on the TaishanPi 1M) for DSI. Next to a
 * lit panel HDMI gets Esmart1 alone on VP0 and the panel keeps Esmart0 on
 * its port, which the panel's timing and clock never leave:
 *
 *   MIX_VP0   every window on VP0, VP0 all six layers (the firmware's HDMI)
 *   MIX_VP1   every window on VP1, VP1 all six layers (the firmware's DSI)
 *   MIX_DUAL  Esmart1 on VP0 as its one layer (layer 0); the rest on VP1,
 *             layers 1 to 5, Esmart0 at the bottom (layer 1)
 *
 * PORT_SEL's low 12 bits are each port's last layer (8: none), as
 * rk3568_vop2_setup_layer_mixer counts them. */
#define MW_R68_MIX_VP0          0u
#define MW_R68_MIX_VP1          1u
#define MW_R68_MIX_DUAL         2u

MW_HC_INLINE mwh_u32 MwR68SelAll(unsigned Vp)
{
    mwh_u32 v = Vp & 3u;
    return v << 16 | v << 18 | v << 24 | v << 26 | v << 28 | v << 30;
}

MW_HC_INLINE void MwR68Mixer(unsigned Mix, mwh_u32 *PortSel, mwh_u32 *LayerSel)
{
    switch (Mix) {
    case MW_R68_MIX_DUAL:
        /* Esmart1's field (27:26) left at 0, VP0. */
        *PortSel = (MwR68SelAll(1) & ~(3u << 26)) | 8u << 8 | 5u << 4 | 0u;
        *LayerSel = R68_LAYER_ESMART1 | R68_LAYER_ESMART0 << 4 | R68_LAYER_SMART0 << 8 | R68_LAYER_SMART1 << 12 |
                    R68_LAYER_CLUSTER0 << 16 | R68_LAYER_CLUSTER1 << 20;
        break;
    case MW_R68_MIX_VP1:
        *PortSel = MwR68SelAll(1) | 8u << 8 | 5u << 4 | 8u;
        *LayerSel = R68_LAYER_ESMART0 | R68_LAYER_SMART0 << 4 | R68_LAYER_ESMART1 << 8 | R68_LAYER_SMART1 << 12 |
                    R68_LAYER_CLUSTER0 << 16 | R68_LAYER_CLUSTER1 << 20;
        break;
    default:
        *PortSel = MwR68SelAll(0) | 8u << 8 | 8u << 4 | 5u;
        *LayerSel = R68_LAYER_ESMART0 | R68_LAYER_SMART0 << 4 | R68_LAYER_ESMART1 << 8 | R68_LAYER_SMART1 << 12 |
                    R68_LAYER_CLUSTER0 << 16 | R68_LAYER_CLUSTER1 << 20;
        break;
    }
}

/* The window a target is shown through (hpd.c DualBind), as MwDualWin is
 * for the RK3576: HDMI on VP0 through HdmiEsmart (Esmart1 next to a panel,
 * Esmart0 on an HDMI boot), the panel through Esmart0 on its own port. */
MW_HC_INLINE int MwR68DualWin(unsigned Target, int Dsi, unsigned PanelVp, unsigned HdmiEsmart, MW_DUAL_WIN *W)
{
    unsigned esmart, vp;

    if (Dsi && Target == MW_DUAL_PANEL && PanelVp <= 2) {
        esmart = 0;
        vp = PanelVp;
    } else if ((Dsi && Target == MW_DUAL_HDMI) || (!Dsi && Target == 0)) {
        esmart = HdmiEsmart;
        vp = 0;
    } else {
        return 0;
    }
    W->Esmart = esmart;
    W->Vp = vp;
    W->Mst = R68_ESMART(esmart) + R68_WIN_YRGB_MST;
    W->Vir = R68_ESMART(esmart) + R68_WIN_VIR;
    W->CfgDone = MwCfgDone(vp);
    return 1;
}

/* An Esmart window showing W x H at Addr, Pitch bytes a line, ARGB8888
 * (XRGB8888 in DRM terms, Windows' B8G8R8X8), unscaled, at the port's
 * origin: the registers vop2_plane_atomic_update writes for it on the
 * RK3568. Ctrl0: also CTRL0 = 0 (no Y2R/R2Y/CSC, RGB in and out); the
 * panel's window keeps the firmware's CTRL0. The enable is last. */
#define MW_R68_WIN_WRITES       8u

MW_HC_INLINE unsigned MwR68WinWrites(unsigned Esmart, mwh_u32 Addr, mwh_u32 Pitch, unsigned W, unsigned H, int Ctrl0,
                                     MW_REGW *Out)
{
    mwh_u32 b = R68_ESMART(Esmart), size = ((mwh_u32)(H - 1) << 16) | (mwh_u32)(W - 1);
    unsigned n = 0;

    if (Ctrl0) {
        Out[n].Off = b + R68_WIN_CTRL0;
        Out[n++].Val = 0;
    }
    Out[n].Off = b + R68_WIN_VIR;
    Out[n++].Val = Pitch / 4;
    Out[n].Off = b + R68_WIN_YRGB_MST;
    Out[n++].Val = Addr;
    Out[n].Off = b + R68_WIN_ACT_INFO;
    Out[n++].Val = size;
    Out[n].Off = b + R68_WIN_DSP_INFO;
    Out[n++].Val = size;
    Out[n].Off = b + R68_WIN_DSP_ST;
    Out[n++].Val = 0;
    Out[n].Off = b + R68_WIN_SCL_CTRL;
    Out[n++].Val = 0;
    Out[n].Off = b + R68_WIN_REGION0_CTRL;
    Out[n++].Val = 1;                   /* enable, format 0 (ARGB8888), no RB swap */
    return n;
}

/* ---- a port's timing ---- */

typedef struct _MW_R68_VP {
    mwh_u32 HtotalHsEnd, HactStEnd, VtotalVsEnd, VactStEnd;
    mwh_u32 PreScan, BgMix;
} MW_R68_VP;

/* rk3568_vop_video_ports pre_scan_max_dly[3], the background delay. */
MW_HC_INLINE mwh_u32 MwR68BgDly(unsigned Vp)
{
    return Vp == 0 ? 42u : 40u;
}

MW_HC_INLINE void MwR68VpRegs(const MW_TIMING *T, unsigned Vp, MW_R68_VP *R)
{
    mwh_u32 hsync = (mwh_u32)(T->HSyncEnd - T->HSyncStart), hact_st = (mwh_u32)(T->HTotal - T->HSyncStart);
    mwh_u32 vsync = (mwh_u32)(T->VSyncEnd - T->VSyncStart), vact_st = (mwh_u32)(T->VTotal - T->VSyncStart);
    mwh_u32 bg = MwR68BgDly(Vp);

    R->HtotalHsEnd = (mwh_u32)T->HTotal << 16 | hsync;
    R->HactStEnd = hact_st << 16 | (hact_st + T->HDisplay);
    R->VtotalVsEnd = (mwh_u32)T->VTotal << 16 | vsync;
    R->VactStEnd = vact_st << 16 | (vact_st + T->VDisplay);
    R->PreScan = ((bg + (T->HDisplay >> 1) - 1) << 16) | hsync;
    R->BgMix = bg << 24;
}

/* The timing a port runs, read back from its four timing registers (the
 * panel's, which the driver never programs). The clock is not in them. */
MW_HC_INLINE int MwR68TimingFromVp(mwh_u32 HtotalHsEnd, mwh_u32 HactStEnd, mwh_u32 VtotalVsEnd, mwh_u32 VactStEnd,
                                   MW_TIMING *T)
{
    mwh_u32 htotal = HtotalHsEnd >> 16, hsync = HtotalHsEnd & 0xFFFF;
    mwh_u32 hst = HactStEnd >> 16, hend = HactStEnd & 0xFFFF;
    mwh_u32 vtotal = VtotalVsEnd >> 16, vsync = VtotalVsEnd & 0xFFFF;
    mwh_u32 vst = VactStEnd >> 16, vend = VactStEnd & 0xFFFF;

    if (htotal == 0 || vtotal == 0 || hend <= hst || vend <= vst || hst > htotal || vst > vtotal ||
        hend > htotal || vend > vtotal)
        return 0;
    T->HTotal = (mwh_u16)htotal;
    T->HDisplay = (mwh_u16)(hend - hst);
    T->HSyncStart = (mwh_u16)(htotal - hst);
    T->HSyncEnd = (mwh_u16)(htotal - hst + hsync);
    T->VTotal = (mwh_u16)vtotal;
    T->VDisplay = (mwh_u16)(vend - vst);
    T->VSyncStart = (mwh_u16)(vtotal - vst);
    T->VSyncEnd = (mwh_u16)(vtotal - vst + vsync);
    return T->HSyncStart >= T->HDisplay && T->VSyncStart >= T->VDisplay;
}

/* ---- the HPLL ----
 *
 * HDMI's pixel clock: DCLK_VOP0 is HPLL / 1, and CLK_HDMI_REF is the HPLL
 * itself (mainline sets the "ref" clock to the mode's clock and refuses a
 * mode whose clock it cannot make within 0.1 %, dw_hdmi_rockchip_mode_valid).
 * rk3568_pll_rates first; otherwise integer settings within the PLL's
 * limits (FREF/REFDIV at least 1 MHz, VCO 950 MHz to 3.8 GHz, FBDIV 16 to
 * 2400, POSTDIV2 <= POSTDIV1 <= 7, as every table entry has them). */
typedef struct _MW_R68_PLL {
    mwh_u32 Hz;                 /* what it makes */
    mwh_u32 RefDiv, FbDiv, PostDiv1, PostDiv2;
} MW_R68_PLL;

#define R68_PLL_REF_HZ          24000000u

MW_HC_INLINE int MwR68Pll(mwh_u32 Hz, MW_R68_PLL *P)
{
    /* rk3568_pll_rates, the entries up to 600 MHz: rate, refdiv, fbdiv, postdiv1, postdiv2 */
    static const mwh_u32 tab[][5] = {
        { 600000000u, 1, 100, 4, 1 }, { 594000000u, 1, 99, 4, 1 },  { 500000000u, 1, 125, 6, 1 },
        { 408000000u, 1, 68, 2, 2 },  { 312000000u, 1, 78, 6, 1 },  { 297000000u, 2, 99, 4, 1 },
        { 292500000u, 1, 195, 4, 4 }, { 241500000u, 2, 161, 4, 2 }, { 216000000u, 1, 72, 4, 2 },
        { 200000000u, 1, 100, 3, 4 }, { 148500000u, 1, 99, 4, 4 },  { 135000000u, 2, 45, 4, 1 },
        { 132000000u, 1, 66, 6, 2 },  { 128000000u, 1, 16, 3, 1 },  { 126400000u, 1, 79, 5, 3 },
        { 119000000u, 3, 119, 4, 2 }, { 115200000u, 1, 24, 5, 1 },  { 108000000u, 2, 45, 5, 1 },
        { 101000000u, 1, 101, 6, 4 }, { 100000000u, 1, 150, 6, 6 }, { 96000000u, 1, 96, 6, 4 },
        { 78750000u, 4, 315, 6, 4 },  { 74250000u, 2, 99, 4, 4 },   { 33300000u, 4, 111, 5, 4 },
    };
    unsigned long long best = ~0ull;
    int found = 0;

    if (Hz == 0)
        return 0;
    for (unsigned i = 0; i < sizeof(tab) / sizeof(tab[0]); i++)
        if (tab[i][0] == Hz) {
            P->Hz = Hz;
            P->RefDiv = tab[i][1];
            P->FbDiv = tab[i][2];
            P->PostDiv1 = tab[i][3];
            P->PostDiv2 = tab[i][4];
            return 1;
        }
    for (mwh_u32 ref = 1; ref <= 24; ref++)
        for (mwh_u32 p1 = 1; p1 <= 7; p1++)
            for (mwh_u32 p2 = 1; p2 <= p1; p2++) {
                unsigned long long div = (unsigned long long)ref * p1 * p2;
                unsigned long long fb = ((unsigned long long)Hz * div + R68_PLL_REF_HZ / 2) / R68_PLL_REF_HZ;
                unsigned long long vco, out, err;
                if (fb < 16 || fb > 2400)
                    continue;
                vco = (unsigned long long)R68_PLL_REF_HZ * fb / ref;
                if (vco < 950000000ull || vco > 3800000000ull)
                    continue;
                out = (unsigned long long)R68_PLL_REF_HZ * fb / div;
                err = out > Hz ? out - Hz : Hz - out;
                if (err * 1000 > Hz || err >= best)
                    continue;
                best = err;
                found = 1;
                P->Hz = (mwh_u32)out;
                P->RefDiv = ref;
                P->FbDiv = (mwh_u32)fb;
                P->PostDiv1 = p1;
                P->PostDiv2 = p2;
            }
    return found;
}

/* The PLL's registers (rockchip_rk3036_pll_set_params): CON0 and CON1
 * hiword-masked, integer mode (DSMPD), the fraction (CON2 23:0) zero. */
MW_HC_INLINE mwh_u32 MwR68PllCon0(const MW_R68_PLL *P)
{
    return (0xFFFFu << 16) | (P->PostDiv1 & 7u) << 12 | (P->FbDiv & 0xFFFu);
}

MW_HC_INLINE mwh_u32 MwR68PllCon1(const MW_R68_PLL *P)
{
    return ((0x3Fu | 0x1C0u | 0x1000u) << 16) | 0x1000u | (P->PostDiv2 & 7u) << 6 | (P->RefDiv & 0x3Fu);
}

/* ---- modes ---- */

#define R68_MAX_TMDS_KHZ        340000u     /* no scrambling yet (mainline allows 594000) */
#define R68_VP0_MAX_W           4096u
#define R68_VP0_MAX_H           2304u

MW_HC_INLINE int MwR68TimingOk(const MW_TIMING *T)
{
    MW_R68_PLL p;

    if (T->Fw || T->Clock < 25000u || T->Clock > R68_MAX_TMDS_KHZ)
        return 0;
    if (T->HDisplay == 0 || T->VDisplay == 0 || T->HDisplay > R68_VP0_MAX_W || T->VDisplay > R68_VP0_MAX_H)
        return 0;
    if (!(T->HDisplay <= T->HSyncStart && T->HSyncStart < T->HSyncEnd && T->HSyncEnd <= T->HTotal))
        return 0;
    if (!(T->VDisplay <= T->VSyncStart && T->VSyncStart < T->VSyncEnd && T->VSyncEnd <= T->VTotal))
        return 0;
    return MwR68Pll(T->Clock * 1000u, &p);
}

/* Keep only what the RK3568 path can drive, in order. */
MW_HC_INLINE unsigned MwR68Filter(MW_TIMING *M, unsigned N)
{
    unsigned k = 0;
    for (unsigned i = 0; i < N; i++)
        if (MwR68TimingOk(&M[i]))
            M[k++] = M[i];
    return k;
}

/* ---- dw-hdmi ----
 *
 * Byte registers, 4 bytes apart (reg-io-width 4). */
#define DWH_DESIGN_ID           0x0000u
#define DWH_REVISION_ID         0x0001u
#define DWH_CONFIG2_ID          0x0006u
#define DWH_IH_I2CM_STAT0       0x0105u
#define DWH_IH_I2CMPHY_STAT0    0x0108u
#define DWH_IH_MUTE_I2CM_STAT0  0x0185u
#define DWH_IH_MUTE             0x01FFu
#define DWH_TX_INVID0           0x0200u
#define DWH_TX_INSTUFFING       0x0201u
#define DWH_TX_GYDATA0          0x0202u
#define DWH_VP_PR_CD            0x0801u
#define DWH_VP_STUFF            0x0802u
#define DWH_VP_REMAP            0x0803u
#define DWH_VP_CONF             0x0804u
#define DWH_FC_INVIDCONF        0x1000u
#define DWH_FC_INHACTV0         0x1001u
#define DWH_FC_CTRLDUR          0x1011u
#define DWH_FC_EXCTRLDUR        0x1012u
#define DWH_FC_EXCTRLSPAC       0x1013u
#define DWH_FC_CH0PREAM         0x1014u
#define DWH_FC_CH1PREAM         0x1015u
#define DWH_FC_CH2PREAM         0x1016u
#define DWH_FC_AVICONF3         0x1017u
#define DWH_FC_AVICONF0         0x1019u
#define DWH_FC_AVICONF1         0x101Au
#define DWH_FC_AVICONF2         0x101Bu
#define DWH_FC_AVIVID           0x101Cu
#define DWH_FC_DATAUTO3         0x10B7u
#define DWH_FC_PRCONF           0x10E0u
#define DWH_FC_SCRAMBLER_CTRL   0x10E1u
#define DWH_PHY_CONF0           0x3000u
#define DWH_PHY_TST0            0x3001u
#define DWH_PHY_STAT0           0x3004u
#define DWH_PHY_I2CM_SLAVE      0x3020u
#define DWH_PHY_I2CM_ADDRESS    0x3021u
#define DWH_PHY_I2CM_DATAO_1    0x3022u
#define DWH_PHY_I2CM_DATAO_0    0x3023u
#define DWH_PHY_I2CM_OPERATION  0x3026u
#define DWH_MC_CLKDIS           0x4001u
#define DWH_MC_SWRSTZ           0x4002u
#define DWH_MC_FLOWCTRL         0x4004u
#define DWH_MC_PHYRSTZ          0x4005u
#define DWH_MC_HEACPHY_RST      0x4007u
#define DWH_A_HDCPCFG0          0x5000u
#define DWH_A_HDCPCFG1          0x5001u
#define DWH_A_VIDPOLCFG         0x5009u
#define DWH_I2CM_SLAVE          0x7E00u
#define DWH_I2CM_ADDRESS        0x7E01u
#define DWH_I2CM_DATAI          0x7E03u
#define DWH_I2CM_OPERATION      0x7E04u
#define DWH_I2CM_INT            0x7E05u
#define DWH_I2CM_CTLINT         0x7E06u
#define DWH_I2CM_DIV            0x7E07u
#define DWH_I2CM_SEGADDR        0x7E08u
#define DWH_I2CM_SOFTRSTZ       0x7E09u
#define DWH_I2CM_SEGPTR         0x7E0Au

#define DWH_PHY_HPD             0x02u
#define DWH_PHY_TX_PHY_LOCK     0x01u
#define DWH_CONF0_SVSRET        0x20u
#define DWH_CONF0_PDDQ          0x10u
#define DWH_CONF0_TXPWRON       0x08u
#define DWH_CONF0_SELDATAENPOL  0x02u
#define DWH_CONF0_SELDIPIF      0x01u
#define DWH_PHY_GEN2_ADDR       0x69u

/* The HDMI 2.0 TX PHY's own registers, written through its I2C master. */
#define DWH_3D_CKCALCTRL        0x05u
#define DWH_3D_CPCE_CTRL        0x06u
#define DWH_3D_CKSYMTXCTRL      0x09u
#define DWH_3D_VLEVCTRL         0x0Eu
#define DWH_3D_CURRCTRL         0x10u
#define DWH_3D_PLLPHBYCTRL      0x13u
#define DWH_3D_GMPCTRL          0x15u
#define DWH_3D_MSM_CTRL         0x17u
#define DWH_3D_TXTERM           0x19u
#define DWH_3D_CKCALCTRL_OVERRIDE 0x8000u
#define DWH_3D_MSM_FB_CLK       (3u << 1)

typedef struct _MW_R68_PHY {
    mwh_u16 Cpce, Gmp, Curr, Sym, Term, Vlev;
} MW_R68_PHY;

/* hdmi_phy_configure_dwc_hdmi_3d_tx's table lookups for 8 bits per
 * component: the first entry whose clock is not below the mode's. */
MW_HC_INLINE int MwR68Phy(mwh_u32 Khz, MW_R68_PHY *P)
{
    static const mwh_u32 mpll[][3] = {
        { 30666, 0x00b3, 0x0000 }, { 36800, 0x00b3, 0x0000 },  { 46000, 0x00b3, 0x0000 },
        { 61333, 0x0072, 0x0001 }, { 73600, 0x0072, 0x0001 },  { 92000, 0x0072, 0x0001 },
        { 122666, 0x0051, 0x0002 }, { 147200, 0x0051, 0x0002 }, { 184000, 0x0051, 0x0002 },
        { 226666, 0x0040, 0x0003 }, { 272000, 0x0040, 0x0003 }, { 340000, 0x0040, 0x0003 },
        { 600000, 0x1a40, 0x0003 },
    };
    static const mwh_u32 phy[][4] = {
        { 74250, 0x8009, 0x0004, 0x0272 },
        { 165000, 0x802b, 0x0004, 0x0209 },
        { 297000, 0x8039, 0x0005, 0x028d },
        { 594000, 0x8039, 0x0000, 0x019d },
    };
    unsigned i, j;

    for (i = 0; i < sizeof(mpll) / sizeof(mpll[0]) && Khz > mpll[i][0]; i++)
        ;
    for (j = 0; j < sizeof(phy) / sizeof(phy[0]) && Khz > phy[j][0]; j++)
        ;
    if (i == sizeof(mpll) / sizeof(mpll[0]) || j == sizeof(phy) / sizeof(phy[0]))
        return 0;
    P->Cpce = (mwh_u16)mpll[i][1];
    P->Gmp = (mwh_u16)mpll[i][2];
    P->Curr = 0;                /* rockchip_cur_ctr: 0 up to 600 MHz */
    P->Sym = (mwh_u16)phy[j][1];
    P->Term = (mwh_u16)phy[j][2];
    P->Vlev = (mwh_u16)phy[j][3];
    return 1;
}

typedef struct _MW_R68_BW {
    mwh_u16 Reg;
    mwh_u8 Val;
} MW_R68_BW;

/* The CEA-861 picture aspect of a VIC (AVI PB2 M1:M0): 1 4:3, 2 16:9, 0 none. */
MW_HC_INLINE mwh_u8 MwR68VicAspect(mwh_u8 Vic)
{
    switch (Vic) {
    case 1: case 2: case 6: case 10: case 14: case 17: case 21: case 25: case 29:
        return 1;
    case 0:
        return 0;
    default:
        return Vic <= 64 ? 2 : 0;
    }
}

/* hdmi_av_composer, dw_hdmi_enable_video_path's control periods,
 * hdmi_config_AVI (Hdmi), in that order, for RGB 8 bits per component,
 * progressive, no pixel repetition, no scrambling. The AVI frame says RGB
 * and, for a CEA mode, full range (the VOP2's pixels are full range and no
 * CSC runs). */
#define MW_R68_FC_WRITES        32u

MW_HC_INLINE unsigned MwR68Composer(const MW_TIMING *T, int Hdmi, MW_R68_BW *O)
{
    mwh_u32 hblank = (mwh_u32)(T->HTotal - T->HDisplay), vblank = (mwh_u32)(T->VTotal - T->VDisplay);
    mwh_u32 hdelay = (mwh_u32)(T->HSyncStart - T->HDisplay), hwidth = (mwh_u32)(T->HSyncEnd - T->HSyncStart);
    mwh_u32 vdelay = (mwh_u32)(T->VSyncStart - T->VDisplay), vwidth = (mwh_u32)(T->VSyncEnd - T->VSyncStart);
    mwh_u8 inv = 0x10;          /* DE active high, progressive */
    unsigned n = 0;

    if (T->PVSync)
        inv |= 0x40;
    if (T->PHSync)
        inv |= 0x20;
    if (Hdmi)
        inv |= 0x08;
#define MW_R68_W(r, v) (O[n].Reg = (mwh_u16)(r), O[n].Val = (mwh_u8)(v), n++)
    MW_R68_W(DWH_FC_INVIDCONF, inv);
    MW_R68_W(DWH_FC_INHACTV0, T->HDisplay & 0xFF);
    MW_R68_W(DWH_FC_INHACTV0 + 1, T->HDisplay >> 8);
    MW_R68_W(DWH_FC_INHACTV0 + 2, hblank & 0xFF);
    MW_R68_W(DWH_FC_INHACTV0 + 3, hblank >> 8);
    MW_R68_W(DWH_FC_INHACTV0 + 4, T->VDisplay & 0xFF);
    MW_R68_W(DWH_FC_INHACTV0 + 5, T->VDisplay >> 8);
    MW_R68_W(DWH_FC_INHACTV0 + 6, vblank);
    MW_R68_W(DWH_FC_INHACTV0 + 7, hdelay & 0xFF);
    MW_R68_W(DWH_FC_INHACTV0 + 8, hdelay >> 8);
    MW_R68_W(DWH_FC_INHACTV0 + 9, hwidth & 0xFF);
    MW_R68_W(DWH_FC_INHACTV0 + 10, hwidth >> 8);
    MW_R68_W(DWH_FC_INHACTV0 + 11, vdelay);
    MW_R68_W(DWH_FC_INHACTV0 + 12, vwidth);
    MW_R68_W(DWH_FC_SCRAMBLER_CTRL, 0);
    MW_R68_W(DWH_FC_CTRLDUR, 12);
    MW_R68_W(DWH_FC_EXCTRLDUR, 32);
    MW_R68_W(DWH_FC_EXCTRLSPAC, 1);
    MW_R68_W(DWH_FC_CH0PREAM, 0x0B);
    MW_R68_W(DWH_FC_CH1PREAM, 0x16);
    MW_R68_W(DWH_FC_CH2PREAM, 0x21);
    if (Hdmi) {
        mwh_u8 aspect = MwR68VicAspect(T->Vic);
        /* Y1Y0 RGB, no scan info; active format 8 ("as the picture") present for a CEA mode. */
        MW_R68_W(DWH_FC_AVICONF0, T->Vic ? 0x40 : 0x00);
        MW_R68_W(DWH_FC_AVICONF1, (aspect & 3) << 4 | (T->Vic ? 8 : 0));
        MW_R68_W(DWH_FC_AVICONF2, T->Vic ? 2 << 2 : 0);    /* Q1Q0: full range */
        MW_R68_W(DWH_FC_AVIVID, T->Vic & 0x7F);
        MW_R68_W(DWH_FC_PRCONF, 1 << 4);
        MW_R68_W(DWH_FC_AVICONF3, 0);
    }
#undef MW_R68_W
    return n;
}
