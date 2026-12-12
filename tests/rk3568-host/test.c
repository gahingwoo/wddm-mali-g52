// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/rk3568_calc.h against values worked out by hand from
 * mainline Linux (rockchip_vop2_reg.c rk3568 data, clk-rk3568.c
 * rk3568_pll_rates, dw_hdmi-rockchip.c tables) and against what the
 * firmware (edk2-rockchip DisplayDxe Vop2SetMode) writes for the overlay.
 */
#include <stdio.h>
#include "../../drivers/maliwddm/rk3568_calc.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* CEA 1920x1080p60 (VIC 16) and 1280x720p60 (VIC 4). */
static const MW_TIMING m1080 = { 148500, 1920, 2008, 2052, 2200, 1080, 1084, 1089, 1125, 1, 1, 16, 0 };
static const MW_TIMING m720 = { 74250, 1280, 1390, 1430, 1650, 720, 725, 730, 750, 1, 1, 4, 0 };

static mwh_u32 PllHz(const MW_R68_PLL *p)
{
    return (mwh_u32)((unsigned long long)R68_PLL_REF_HZ * p->FbDiv / ((unsigned long long)p->RefDiv * p->PostDiv1 * p->PostDiv2));
}

int main(void)
{
    mwh_u32 ps, ls;
    MW_R68_VP r;
    MW_R68_PLL p;
    MW_R68_PHY phy;
    MW_TIMING t;
    MW_DUAL_WIN w;
    MW_REGW wr[MW_R68_WIN_WRITES];
    MW_R68_BW fc[MW_R68_FC_WRITES];
    unsigned n;

    /* The overlay: the firmware's two arrangements, and the dual one. */
    MwR68Mixer(MW_R68_MIX_VP1, &ps, &ls);
    CHECK(ps == 0x55050858u && ls == 0x00107632u, "VP1 0x%08x 0x%08x", ps, ls);
    MwR68Mixer(MW_R68_MIX_VP0, &ps, &ls);
    CHECK(ps == 0x00000885u && ls == 0x00107632u, "VP0 0x%08x 0x%08x", ps, ls);
    MwR68Mixer(MW_R68_MIX_DUAL, &ps, &ls);
    CHECK(ps == 0x51050850u && ls == 0x00107326u, "dual 0x%08x 0x%08x", ps, ls);
    /* Each layer selects a different window, in both. */
    for (unsigned mix = 0; mix < 3; mix++) {
        unsigned seen = 0;
        MwR68Mixer(mix, &ps, &ls);
        for (unsigned i = 0; i < 6; i++)
            seen |= 1u << ((ls >> (4 * i)) & 0xF);
        CHECK(seen == 0xCF, "mix %u layers 0x%x", mix, seen);
    }

    /* Interfaces. */
    CHECK(MwR68DsiVp(R68_IF_EN_MIPI1 | 1u << 21) == 1 && MwR68HdmiVp(R68_IF_EN_MIPI1 | 1u << 21) == R68_NO_VP, "dsi vp");
    CHECK(MwR68HdmiVp(MwR68IfEnHdmi(R68_IF_EN_MIPI1 | 1u << 21, 0)) == 0 &&
              MwR68DsiVp(MwR68IfEnHdmi(R68_IF_EN_MIPI1 | 1u << 21, 0)) == 1, "hdmi keeps mipi1");
    CHECK(MwR68IfPolHdmi(0x00030000u | 0xF0u, &m1080) == (0x10030000u | 0x30u), "pol 0x%08x",
          MwR68IfPolHdmi(0x00030000u | 0xF0u, &m1080));

    /* VP0 at 1080p60, as vop2_crtc_atomic_enable and rk3568_vop2_setup_bg_dly. */
    MwR68VpRegs(&m1080, 0, &r);
    CHECK(r.HtotalHsEnd == 0x0898002cu && r.HactStEnd == 0x00c00840u && r.VtotalVsEnd == 0x04650005u &&
              r.VactStEnd == 0x00290461u, "1080 timing %08x %08x %08x %08x", r.HtotalHsEnd, r.HactStEnd,
          r.VtotalVsEnd, r.VactStEnd);
    CHECK(r.PreScan == 0x03e9002cu && r.BgMix == 42u << 24, "prescan 0x%08x", r.PreScan);
    CHECK(MwR68TimingFromVp(r.HtotalHsEnd, r.HactStEnd, r.VtotalVsEnd, r.VactStEnd, &t) && t.HDisplay == 1920 &&
              t.HSyncStart == 2008 && t.HSyncEnd == 2052 && t.HTotal == 2200 && t.VDisplay == 1080 &&
              t.VSyncStart == 1084 && t.VSyncEnd == 1089 && t.VTotal == 1125, "readback");
    CHECK(!MwR68TimingFromVp(0, 0, 0, 0, &t), "readback of nothing");

    /* The HPLL. */
    CHECK(MwR68Pll(148500000u, &p) && p.RefDiv == 1 && p.FbDiv == 99 && p.PostDiv1 == 4 && p.PostDiv2 == 4,
          "148.5 table");
    CHECK(MwR68PllCon0(&p) == 0xFFFF4063u && MwR68PllCon1(&p) == 0x11FF1101u, "148.5 regs %08x %08x",
          MwR68PllCon0(&p), MwR68PllCon1(&p));
    CHECK(MwR68Pll(74250000u, &p) && p.RefDiv == 2 && PllHz(&p) == 74250000u, "74.25");
    {
        static const mwh_u32 hz[] = { 25175000u, 27000000u, 65000000u, 106500000u, 108000000u, 146250000u,
                                      154000000u, 162000000u, 193250000u, 241500000u, 268500000u, 297000000u };
        for (unsigned i = 0; i < sizeof(hz) / sizeof(hz[0]); i++) {
            mwh_u32 d;
            int ok = MwR68Pll(hz[i], &p);
            d = ok ? (p.Hz > hz[i] ? p.Hz - hz[i] : hz[i] - p.Hz) : 0;
            CHECK(ok && p.Hz == PllHz(&p) && d * 1000ull <= hz[i] && p.FbDiv >= 16 && p.FbDiv <= 2400 &&
                      p.PostDiv2 <= p.PostDiv1 && p.PostDiv1 <= 7,
                  "pll %u -> %u (%u/%u/%u/%u)", hz[i], p.Hz, p.RefDiv, p.FbDiv, p.PostDiv1, p.PostDiv2);
        }
    }
    CHECK(!MwR68Pll(0, &p), "pll 0");

    /* PHY entries. */
    CHECK(MwR68Phy(148500, &phy) && phy.Cpce == 0x0051 && phy.Gmp == 2 && phy.Curr == 0 && phy.Sym == 0x802b &&
              phy.Term == 4 && phy.Vlev == 0x0209, "phy 148.5");
    CHECK(MwR68Phy(74250, &phy) && phy.Cpce == 0x0072 && phy.Gmp == 1 && phy.Sym == 0x8009 && phy.Vlev == 0x0272,
          "phy 74.25");
    CHECK(MwR68Phy(297000, &phy) && phy.Cpce == 0x0040 && phy.Gmp == 3 && phy.Term == 5, "phy 297");
    CHECK(!MwR68Phy(600001, &phy), "phy too fast");

    /* Modes. */
    CHECK(MwR68TimingOk(&m1080) && MwR68TimingOk(&m720), "cea ok");
    t = m1080;
    t.Clock = 594000;
    CHECK(!MwR68TimingOk(&t), "no scrambling yet");
    t = m1080;
    t.Fw = 1;
    CHECK(!MwR68TimingOk(&t), "firmware timing");
    {
        MW_TIMING list[3] = { m1080, m1080, m720 };
        list[1].Clock = 594000;
        CHECK(MwR68Filter(list, 3) == 2 && list[1].HDisplay == 1280, "filter");
    }

    /* Windows. */
    CHECK(MwR68DualWin(MW_DUAL_PANEL, 1, 1, 1, &w) && w.Mst == 0x1814 && w.CfgDone == 0x28002, "panel win");
    CHECK(MwR68DualWin(MW_DUAL_HDMI, 1, 1, 1, &w) && w.Mst == 0x1A14 && w.CfgDone == 0x18001, "hdmi win");
    CHECK(MwR68DualWin(0, 0, R68_NO_VP, 0, &w) && w.Mst == 0x1814 && w.CfgDone == 0x18001, "hdmi boot win");
    CHECK(!MwR68DualWin(1, 0, R68_NO_VP, 0, &w), "no second target on an HDMI boot");
    n = MwR68WinWrites(1, 0x12340000u, 7680, 1920, 1080, 1, wr);
    CHECK(n == 8 && wr[0].Off == 0x1A00 && wr[1].Val == 1920 && wr[2].Val == 0x12340000u && wr[3].Val == 0x0437077fu &&
              wr[7].Off == 0x1A10 && wr[7].Val == 1, "win writes");
    CHECK(MwR68WinWrites(0, 0, 1920, 480, 800, 0, wr) == 7 && wr[0].Off == 0x181C, "panel win writes");

    /* The frame composer at 1080p60. */
    n = MwR68Composer(&m1080, 1, fc);
    CHECK(n == 27 && fc[0].Reg == 0x1000 && fc[0].Val == 0x78 && fc[1].Val == 0x80 && fc[2].Val == 0x07 &&
              fc[3].Val == 0x18 && fc[4].Val == 0x01 && fc[7].Val == 45 && fc[8].Val == 88 && fc[10].Val == 44 &&
              fc[12].Val == 4 && fc[13].Val == 5,
          "composer");
    CHECK(fc[21].Reg == DWH_FC_AVICONF0 && fc[22].Val == 0x28 && fc[24].Val == 16, "avi");
    CHECK(MwR68Composer(&m1080, 0, fc) == 21 && fc[0].Val == 0x70, "dvi");

    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
