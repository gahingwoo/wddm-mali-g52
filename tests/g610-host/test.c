// SPDX-License-Identifier: GPL-2.0
/*
 * g610-host: drivers/g610probe/g610_core.c on Linux, against the real
 * arch10.8 mali_csffw.bin and a simulated Mali-G610. `make run FW=...`.
 *
 * The expected numbers here are worked out by hand from panthor and the
 * Arm descriptor format, not computed with the code under test.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sim.h"

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { unsigned long long _a = (a), _b = (b); checks++; if (_a != _b) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s == 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static u8 *fw;
static usize fw_size;

#define G610_ID 0xa8670005u     /* TSPI 4M under Linux: "Mali-G610 id 0xa867 major 0x0 minor 0x0 status 0x5" */
#define MMU_48_40 0x2830u       /* 48 VA bits, 40 PA bits */

static struct sim_cfg good_cfg(void)
{
    struct sim_cfg c;

    memset(&c, 0, sizeof(c));
    c.gpu_id = G610_ID;
    c.mmu_features = MMU_48_40;
    c.shader_present = 0x50005;
    c.glb_version = 0x01050000; /* 1.5.0, what panthor reports on the TSPI 4M */
    c.group_num = 8;
    return c;
}

static u64 logged(const char *name)
{
    u64 v = ~0ull;

    log_get(name, &v);
    return v;
}

/* ---- units ---- */

static void test_units(void)
{
    puts("== units");
    /*
     * MAIR 0x00000000f404ff44: idx0 0x44 NC, idx1 0xff WB RWA, idx2 0x04
     * device, idx3 0xf4 outer WB inner NC... inner 4 has bit 2, so WB with
     * no allocate hints; idx4-7 0 (device). Non-coherent:
     *   NC  = INNER_OUTER_NC (1<<6) | ALLOC_EXPL(0,0) (3<<2)  = 0x4c
     *   WB  = INNER_OUTER_WB (2<<6) | ALLOC_EXPL(1,1) (0xf)   = 0x8f
     *   0xf4 -> WB | ALLOC_EXPL(0,0)                          = 0x8c
     */
    CHECK_EQ(G610_S1_MAIR, 0xf404ff44ull);
    CHECK_EQ(g610_mair_to_memattr(G610_S1_MAIR, 0), 0x4c4c4c4c8c4c8f4cull);
    /* Coherent: WB entries gain SH_CPU_INNER (1<<4). */
    CHECK_EQ(g610_mair_to_memattr(G610_S1_MAIR, 1), 0x4c4c4c4c9c4c9f4cull);

    /* TRANSCFG for 48 VA bits: ADRMODE 6 | INA (55-48)=7 <<6 | PTW WB 2<<24 | PTW_RA 1<<30. */
    CHECK_EQ(g610_transcfg(48, 0), 0x420001c6ull);
    CHECK_EQ(g610_transcfg(48, 1), 0x620001c6ull);
    CHECK_EQ(g610_transcfg(40, 0), 0x420003c6ull);

    /*
     * PTE attributes: nG 0x800 | AF 0x400 | AP_UNPRIV 0x40 always.
     * RW cached exec:   + ATTRINDX1 0x4 + SH_IS 0x300            = 0xf44
     * RO uncached noex: + AP_RDONLY 0x80 + SH_OS 0x200 + XN 3<<53 = 0x0060000000000ec0
     * RW uncached exec: + SH_OS 0x200                             = 0xe40
     */
    CHECK_EQ(g610_prot_to_pte(G610_PROT_READ | G610_PROT_WRITE | G610_PROT_CACHE), 0xf44ull);
    CHECK_EQ(g610_prot_to_pte(G610_PROT_READ | G610_PROT_NOEXEC), 0x0060000000000ec0ull);
    CHECK_EQ(g610_prot_to_pte(G610_PROT_READ | G610_PROT_WRITE), 0xe40ull);

    /* Section flags -> prot (panthor vm_map_flags through flags_to_prot). */
    CHECK_EQ(g610_section_prot(0x9), G610_PROT_READ | G610_PROT_NOEXEC | G610_PROT_CACHE);
    CHECK_EQ(g610_section_prot(0xd), G610_PROT_READ | G610_PROT_CACHE);
    CHECK_EQ(g610_section_prot(0x8000000b), G610_PROT_READ | G610_PROT_WRITE | G610_PROT_NOEXEC | G610_PROT_CACHE);
    /* Cache mode 3 (cached coherent) is mapped uncached, as panthor does. */
    CHECK_EQ(g610_section_prot(0xc000001b), G610_PROT_READ | G610_PROT_WRITE | G610_PROT_NOEXEC);
    /* 0x2b also has PROT (bit 5): the parser skips it, the attributes would be RW cached. */
    CHECK_EQ(g610_section_prot(0x2b), G610_PROT_READ | G610_PROT_WRITE | G610_PROT_NOEXEC | G610_PROT_CACHE);

    /* Timers at 24 MHz: ceil(us * 24e6 / (1e6 << 10)). */
    CHECK_EQ(g610_conv_timeout(24000000, 10000), 235);
    CHECK_EQ(g610_conv_timeout(24000000, 800), 19);
    CHECK_EQ(g610_conv_timeout(0, 800), 0xffffffffu);
}

/* ---- firmware parser ---- */

static void put32(u8 *p, u32 v)
{
    p[0] = (u8)v; p[1] = (u8)(v >> 8); p[2] = (u8)(v >> 16); p[3] = (u8)(v >> 24);
}

static u32 get32le(const u8 *p)
{
    return p[0] | (p[1] << 8) | (p[2] << 16) | ((u32)p[3] << 24);
}

/* Offset of the n-th entry header in the file. */
static usize entry_off(const u8 *f, int n)
{
    usize off = 20;

    while (n--)
        off += (get32le(f + off) >> 8) & 0xff;
    return off;
}

static int parse_mut(void (*mut)(u8 *, usize *), struct g610_fw_info *info)
{
    u8 *c = malloc(fw_size);
    usize sz = fw_size;
    int r;

    memcpy(c, fw, fw_size);
    mut(c, &sz);
    r = g610_fw_parse(c, sz, info);
    free(c);
    return r;
}

static void m_magic(u8 *f, usize *s) { (void)s; f[0] ^= 1; }
static void m_major(u8 *f, usize *s) { (void)s; f[5] = 1; }
static void m_hsize(u8 *f, usize *s) { put32(f + 16, (u32)*s + 4); }
static void m_trunc(u8 *f, usize *s) { (void)f; *s = 0x2000; }   /* below the code sections' data */
static void m_flags(u8 *f, usize *s) { (void)s; f[entry_off(f, 0) + 4] |= 0x40; }
static void m_prot(u8 *f, usize *s) { (void)s; f[entry_off(f, 0) + 4] |= 0x20; }
static void m_unshared(u8 *f, usize *s) { (void)s; f[entry_off(f, 7) + 4 + 3] &= ~0x40; }
static void m_vaalign(u8 *f, usize *s) { (void)s; put32(f + entry_off(f, 0) + 8, 0x400010); }
static void m_varange(u8 *f, usize *s) { (void)s; put32(f + entry_off(f, 0) + 12, 0x3ff000); }
static void m_datarange(u8 *f, usize *s) { (void)s; put32(f + entry_off(f, 0) + 20, 0x1000); }
static void m_databig(u8 *f, usize *s)
{
    usize e = entry_off(f, 0);

    (void)s;
    put32(f + e + 12, 0x401000);        /* va.end: a 4 KiB section */
    put32(f + e + 16, 0);               /* data.start: data 0..0x1398, bigger than 4 KiB */
}
static void m_entalign(u8 *f, usize *s) { (void)s; f[entry_off(f, 0) + 1] = 0x21; }
static void m_entzero(u8 *f, usize *s) { (void)s; f[entry_off(f, 0) + 1] = 0; }
static void m_nonopt(u8 *f, usize *s)
{
    /* Entries 0-7 are sections, 8-9 config, 10-17 trace buffers; 18 is type 7, optional. */
    usize e = entry_off(f, 18);

    (void)s;
    f[e + 3] &= 0x7f;
}
static void m_noshared(u8 *f, usize *s)
{
    /* Move the shared section's VA so nothing sits at 0x4000000. */
    usize e = entry_off(f, 7);

    (void)s;
    put32(f + e + 8, 0x5000000);
    put32(f + e + 12, 0x5010000);
}

static void test_parser(void)
{
    struct g610_fw_info info;
    int r;

    puts("== parser on the real arch10.8 mali_csffw.bin");
    r = g610_fw_parse(fw, fw_size, &info);
    CHECK_EQ(r, 0);
    CHECK_EQ(info.major, 0);
    CHECK_EQ(info.minor, 3);
    CHECK_EQ(info.hdr_size, 792);
    /* Eight section entries; the one at 0x3000000 is protected mode (flags 0x2b), skipped. */
    CHECK_EQ(info.nsections, 7);
    CHECK_EQ(info.skipped_prot, 1);
    /* 2 config, 8 trace buffer, 1 timeline, plus types 5, 7, 8, 9 (optional). */
    CHECK_EQ(info.skipped_entries, 15);
    CHECK(info.shared >= 0);
    if (info.shared >= 0) {
        const struct g610_fw_section *s = &info.sections[info.shared];

        CHECK_EQ(s->va_start, 0x4000000);
        CHECK_EQ(s->va_end, 0x4010000);
        CHECK_EQ(s->flags, 0xc000001b);
    }
    {
        static const u32 want[7][3] = {
            { 0x400000, 0x410000, 0x9 }, { 0x410000, 0x420000, 0x9 },
            { 0x0, 0x10000, 0x9 }, { 0x800000, 0x820000, 0xd },
            { 0x2000000, 0x2040000, 0x8000000b }, { 0x1000000, 0x1040000, 0x80000009 },
            { 0x4000000, 0x4010000, 0xc000001b },
        };
        for (u32 i = 0; i < 7 && i < info.nsections; i++) {
            CHECK_EQ(info.sections[i].va_start, want[i][0]);
            CHECK_EQ(info.sections[i].va_end, want[i][1]);
            CHECK_EQ(info.sections[i].flags, want[i][2]);
        }
    }
    CHECK(info.git_sha_off != 0);
    if (info.git_sha_off)
        printf("    firmware git sha: %s\n", (const char *)fw + info.git_sha_off);

    CHECK_EQ(parse_mut(m_magic, &info), G610_FW_BAD_MAGIC);
    CHECK_EQ(parse_mut(m_major, &info), G610_FW_BAD_MAJOR);
    CHECK_EQ(parse_mut(m_hsize, &info), G610_FW_TRUNCATED);
    CHECK_EQ(parse_mut(m_trunc, &info), G610_FW_DATA_PAST_END);
    CHECK_EQ(parse_mut(m_flags, &info), G610_FW_BAD_FLAGS);
    CHECK_EQ(parse_mut(m_prot, &info), 0);
    CHECK_EQ(info.skipped_prot, 2);
    CHECK_EQ(info.nsections, 6);
    CHECK_EQ(parse_mut(m_unshared, &info), G610_FW_SHARED_NOT_SHARED);
    CHECK_EQ(parse_mut(m_vaalign, &info), G610_FW_VA_ALIGN);
    CHECK_EQ(parse_mut(m_varange, &info), G610_FW_VA_RANGE);
    CHECK_EQ(parse_mut(m_datarange, &info), G610_FW_DATA_RANGE);
    CHECK_EQ(parse_mut(m_databig, &info), G610_FW_DATA_TOO_BIG);
    CHECK_EQ(parse_mut(m_entalign, &info), G610_FW_ENTRY_ALIGN);
    CHECK_EQ(parse_mut(m_entzero, &info), G610_FW_ENTRY_TOO_LONG);
    CHECK_EQ(parse_mut(m_nonopt, &info), G610_FW_UNKNOWN_ENTRY);
    CHECK_EQ(parse_mut(m_noshared, &info), G610_FW_NO_SHARED);
    CHECK_EQ(g610_fw_parse(fw, 19, &info), G610_FW_TOO_SMALL);
}

/* ---- page tables ---- */

static void test_pagetables(void)
{
    static const u32 va_bits[] = { 48, 40, 39, 36 };

    puts("== page tables");
    for (u32 k = 0; k < 4; k++) {
        struct sim_cfg c = good_cfg();
        struct sim s;
        struct g610_plat p;
        struct g610_vm vm;
        struct sim_xlat x;
        u64 pa;
        u8 *a;

        sim_init(&s, &c);
        sim_plat(&s, &p);
        CHECK_EQ(g610_vm_init(&p, &vm, va_bits[k], 40), 0);
        CHECK_EQ(vm.start_level, va_bits[k] > 39 ? 0 : 1);
        a = p.alloc(&s, 0x3000, ~0ull, &pa);
        memset(a, 0x5a, 0x3000);
        a[0x1234] = 0xa5;
        CHECK_EQ(g610_vm_map(&p, &vm, 0x7ff000, pa, 0x3000, G610_PROT_READ | G610_PROT_NOEXEC), 0);
        /* Overlap is refused. */
        CHECK(g610_vm_map(&p, &vm, 0x800000, pa, 0x1000, G610_PROT_READ) != 0);
        /* Unaligned is refused. */
        CHECK(g610_vm_map(&p, &vm, 0x900800, pa, 0x1000, G610_PROT_READ) != 0);
        /* Past the VA range is refused. */
        CHECK(g610_vm_map(&p, &vm, 1ull << va_bits[k], pa, 0x1000, G610_PROT_READ) != 0);

        s.as[0].act_transtab = vm.pgd.pa;
        s.as[0].act_transcfg = g610_transcfg(va_bits[k], 0);
        CHECK_EQ(sim_translate(&s, 0x7ff000 + 0x1234, 0, 0, &x), 0);
        CHECK(x.host && *x.host == 0xa5);
        CHECK_EQ(x.pa, pa + 0x1234);
        CHECK(sim_translate(&s, 0x7ff000, 1, 0, &x) != 0);      /* read-only */
        CHECK(sim_translate(&s, 0x7ff000, 0, 1, &x) != 0);      /* no exec */
        CHECK(sim_translate(&s, 0x802000, 0, 0, &x) != 0);      /* unmapped */
        CHECK(sim_translate(&s, 0x7fe000, 0, 0, &x) != 0);
        g610_vm_free(&p, &vm);
        p.free(&s, a, 0x3000);
        CHECK_EQ(sim_live_allocs(&s), 0);
        sim_free_all(&s);
    }
}

/* ---- the whole probe ---- */

static int run(struct sim_cfg c, struct sim *s, struct g610_dev *d, int quiet)
{
    struct g610_plat p;
    static struct g610_plat keep;
    int r;

    sim_init(s, &c);
    sim_plat(s, &p);
    keep = p;
    log_reset();
    log_quiet = quiet;
    r = g610_probe_run(d, &keep, fw, fw_size);
    return r;
}

static void test_probe_ok(void)
{
    struct sim s;
    struct g610_dev d;
    struct g610_fw_info info;
    int r;

    puts("== probe, everything works");
    r = run(good_cfg(), &s, &d, 0);
    CHECK_EQ(r, G610_RESULT_OK);
    CHECK(s.error == NULL);
    if (s.error)
        fprintf(stderr, "sim error: %s\n", s.error);
    CHECK_EQ(logged("Step"), G610_STEP_DONE);
    CHECK_EQ(logged("Result"), G610_RESULT_OK);
    CHECK_EQ(logged("GpuId"), G610_ID);
    CHECK_EQ(logged("GlbVersion"), 0x01050000);
    CHECK_EQ(logged("GroupNum"), 8);
    CHECK_EQ(logged("CsgStreamNum"), 8);
    CHECK_EQ(logged("CsWorkRegs"), 0x60);
    CHECK_EQ(logged("PingAcked"), 1);
    CHECK_EQ(logged("PingIrq"), 1);
    CHECK_EQ(logged("McuBootIrq"), 1);
    CHECK_EQ(logged("GpuIrq"), 1);
    CHECK_EQ(logged("GlbCfgAcked"), 1);
    CHECK_EQ(s.pings_acked, 1);
    CHECK_EQ(s.coherency, GPU_COHERENCY_NONE);
    CHECK_EQ(s.as[0].act_memattr, 0x4c4c4c4c8c4c8f4cull);
    CHECK_EQ(s.as[0].act_transcfg, 0x420001c6ull);
    CHECK_EQ(s.seen_core_en_mask, 0x50005);
    CHECK_EQ(s.seen_poweroff_timer, 235);
    CHECK_EQ(s.seen_idle_timer, 19);
    CHECK_EQ(s.seen_progress_timer, (u32)((5ull * 500 * 1024 * 1024) >> 10));
    /* CFG_ALLOC_EN|PING|PROGRESS|POWEROFF|IDLE_EN|IDLE, no GLB_STATE before 4.1. */
    CHECK_EQ(s.seen_ack_irq_mask, 0x0400050e);

    /* Every byte of every section is where the MCU will look, with panthor's attributes. */
    g610_fw_parse(fw, fw_size, &info);
    for (u32 i = 0; i < info.nsections; i++) {
        const struct g610_fw_section *sec = &info.sections[i];
        u32 dsize = sec->data_end - sec->data_start, bad = 0;

        for (u32 va = sec->va_start; va < sec->va_end; va += 4096) {
            struct sim_xlat x;
            u64 want = g610_prot_to_pte(g610_section_prot(sec->flags));

            if (sim_translate(&s, va, 0, 0, &x)) {
                bad++;
                continue;
            }
            if ((x.pte & ~0xfffffffff003ull) != want)
                bad++;
            for (u32 o = 0; o < 4096; o += 64) {
                u32 off = va - sec->va_start + o;
                u8 exp = off < dsize ? fw[sec->data_start + off] : 0;

                /* The shared section's head was written by the sim's MCU. */
                if (i == (u32)info.shared && off < 0x10000)
                    continue;
                if (x.host[o] != exp)
                    bad++;
            }
        }
        CHECK_EQ(bad, 0);
    }
    {
        struct sim_xlat x;

        /* Reset vector: VA 0 holds the same bytes as the section at 0x400000. */
        CHECK_EQ(sim_translate(&s, 0, 0, 0, &x), 0);
        CHECK(x.host && !memcmp(x.host, fw + 0x131c, 0x7c));
        /* Code at 0x800000 executable, read-only. */
        CHECK_EQ(sim_translate(&s, 0x800000, 0, 1, &x), 0);
        CHECK(sim_translate(&s, 0x800000, 1, 0, &x) != 0);
        /* Data at 0x2000000 writable, not executable, cached (ATTRINDX 1). */
        CHECK_EQ(sim_translate(&s, 0x2000000, 1, 0, &x), 0);
        CHECK_EQ((x.pte >> 2) & 7, 1);
        CHECK(sim_translate(&s, 0x2000000, 0, 1, &x) != 0);
        /* Shared interface uncached (ATTRINDX 0), outer shareable. */
        CHECK_EQ(sim_translate(&s, 0x4000000, 1, 0, &x), 0);
        CHECK_EQ((x.pte >> 2) & 7, 0);
        CHECK_EQ((x.pte >> 8) & 3, 2);
        /* The protected-mode section is not mapped, nor anything between sections. */
        CHECK(sim_translate(&s, 0x3000000, 0, 0, &x) != 0);
        CHECK(sim_translate(&s, 0x420000, 0, 0, &x) != 0);
        CHECK(sim_translate(&s, 0x4010000, 0, 0, &x) != 0);
    }

    g610_probe_stop(&d);
    CHECK_EQ(s.mcu_status, MCU_STATUS_DISABLED);
    CHECK_EQ(s.as[0].act_transcfg, AS_TRANSCFG_ADRMODE_UNMAPPED);
    CHECK_EQ(s.l2_ready, 0);
    CHECK_EQ(s.job_mask | s.gpu_mask | s.mmu_mask, 0);
    CHECK_EQ(sim_live_allocs(&s), 0);
    CHECK(!s.freed_while_running);
    /* A second stop is harmless. */
    g610_probe_stop(&d);
    sim_free_all(&s);
}

struct fail_case {
    const char *name;
    void (*tweak)(struct sim_cfg *);
    int result;
    int fail_step;
    int leak;
};

static void t_badid(struct sim_cfg *c) { c->gpu_id = 0xaa070000; }      /* arch 10.10 */
static void t_zeroid(struct sim_cfg *c) { c->gpu_id = 0; }
static void t_ones(struct sim_cfg *c) { c->gpu_id = 0xffffffff; }
static void t_mmu(struct sim_cfg *c) { c->mmu_features = 0x2818; }      /* 24 VA bits */
static void t_reset(struct sim_cfg *c) { c->reset_never = 1; }
static void t_l2(struct sim_cfg *c) { c->l2_never = 1; }
static void t_noboot(struct sim_cfg *c) { c->mcu_never_boots = 1; }
static void t_noack(struct sim_cfg *c) { c->no_glb_ack = 1; }
static void t_ver0(struct sim_cfg *c) { c->glb_version = 0; }
static void t_groups(struct sim_cfg *c) { c->group_num = 2; }
static void t_nojob(struct sim_cfg *c) { c->job_irq_unwired = 1; }
static void t_nogpu(struct sim_cfg *c) { c->gpu_irq_unwired = 1; }
static void t_stuck(struct sim_cfg *c) { c->mcu_never_boots = 1; c->mcu_wont_stop = 1; c->reset_stuck_after_boot = 1; }
static void t_stop_by_reset(struct sim_cfg *c) { c->mcu_wont_stop = 1; }
static void t_v41(struct sim_cfg *c) { c->glb_version = 0x04010000; }

static void test_probe_failures(void)
{
    static const struct fail_case cases[] = {
        { "GPU_ID arch 10.10", t_badid, G610_RESULT_FAILED, G610_STEP_IDENT, 0 },
        { "GPU_ID 0", t_zeroid, G610_RESULT_FAILED, G610_STEP_IDENT, 0 },
        { "GPU_ID all ones", t_ones, G610_RESULT_FAILED, G610_STEP_IDENT, 0 },
        { "MMU_FEATURES nonsense", t_mmu, G610_RESULT_FAILED, G610_STEP_IDENT, 0 },
        { "reset never completes", t_reset, G610_RESULT_FAILED, G610_STEP_RESET, 0 },
        { "L2 never ready", t_l2, G610_RESULT_FAILED, G610_STEP_L2, 0 },
        { "MCU never boots", t_noboot, G610_RESULT_FAILED, G610_STEP_MCU_BOOT, 0 },
        { "no GLB acks", t_noack, G610_RESULT_FAILED, G610_STEP_PING, 0 },
        { "GLB version 0", t_ver0, G610_RESULT_FAILED, G610_STEP_IFACE, 0 },
        { "2 groups", t_groups, G610_RESULT_FAILED, G610_STEP_IFACE, 0 },
        { "job IRQ unwired", t_nojob, G610_RESULT_NO_IRQ, 0, 0 },
        { "gpu IRQ unwired", t_nogpu, G610_RESULT_OK, 0, 0 },
        { "MCU stuck, reset stuck", t_stuck, G610_RESULT_FAILED, G610_STEP_MCU_BOOT, 1 },
        { "MCU ignores disable, reset stops it", t_stop_by_reset, G610_RESULT_OK, 0, 0 },
        { "interface 4.1.0", t_v41, G610_RESULT_OK, 0, 0 },
    };

    puts("== probe, failures");
    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct fail_case *fc = &cases[i];
        struct sim_cfg c = good_cfg();
        struct sim s;
        struct g610_dev d;
        int r;

        fc->tweak(&c);
        r = run(c, &s, &d, 1);
        printf("  %-38s result %d, step %llu, %llu ms\n", fc->name, r,
               (unsigned long long)logged("Step"), (unsigned long long)(s.now_us / 1000));
        CHECK_EQ(r, fc->result);
        if (fc->fail_step)
            CHECK_EQ(logged("FailStep"), fc->fail_step);
        /* Never longer than the sum of the timeouts. */
        CHECK(s.now_us < 3000000);
        if (s.error && fc->tweak != t_noboot && fc->tweak != t_stuck)
            fprintf(stderr, "  sim error: %s\n", s.error);
        g610_probe_stop(&d);
        CHECK(!s.freed_while_running);
        if (fc->leak) {
            CHECK_EQ(logged("LeakedMemory"), 1);
            CHECK(sim_live_allocs(&s) > 0);
        } else {
            CHECK_EQ(sim_live_allocs(&s), 0);
        }
        if (fc->tweak == t_v41)
            CHECK_EQ(s.seen_ack_irq_mask, 0x0400750e);
        if (fc->tweak == t_badid)
            CHECK_EQ(s.as[0].updates, 0);
        sim_free_all(&s);
    }
}

/* ---- M2 ---- */

static void test_cs_encoding(void)
{
    puts("== CS instruction encoding");
    /* panthor prepare_job_instrs(), addr_reg 92, val_reg 94 (96 regs - 4 unpreserved). */
    CHECK_EQ(g610_cs_sync_add64(92, 94, CS_SYNC_SCOPE_SYSTEM, 1, 0, 0), 0x33005c5e00000001ull);
    CHECK_EQ(g610_cs_wait(0xff), 0x0300000000ff0000ull);                /* WAIT(all), 8 slots */
    CHECK_EQ(g610_cs_wait(1), 0x0300000000010000ull);                   /* WAIT(0) */
    CHECK_EQ(g610_cs_move48(92, 0x123456789abcull), 0x015c123456789abcull);
    CHECK_EQ(g610_cs_move48(92, 0xffff123456789abcull), 0x015c123456789abcull);   /* 48 bits only */
    CHECK_EQ(g610_cs_move32(94, 0x1234), 0x025e000000001234ull);
    /* FLUSH_CACHE2.clean_inv_all.no_wait.signal(0) r94: panthor's 0x233. */
    CHECK_EQ(g610_cs_flush_cache2(3, 3, 2, 94, 0, 0), 0x24005e0000000233ull);
    CHECK_EQ(g610_cs_error_barrier(), 0x2f00000000000000ull);
    CHECK_EQ(g610_cs_nop(), 0);
    /* STORE_MULTIPLE: opcode 21, base 48, address 40, mask 16, offset 0 (genxml v10). */
    CHECK_EQ(g610_cs_store_multiple(0, 16, 0xffff, 64), 0x15001000ffff0040ull);
    CHECK_EQ(g610_cs_store_multiple(4, 16, 0x3, -4), 0x150410000003fffcull);

    /* pack_region_range(): log2(size) - 1 in the low bits, base aligned to the size. */
    CHECK_EQ(g610_lock_region(0x4100000, 0x101000), 0x4000015ull);   /* 0x4100000 ^ 0x4200fff = 0x300fff: 4 MiB */
    CHECK_EQ(g610_lock_region(0x8000, 0x1000), 0x800eull);
    CHECK_EQ(g610_lock_region(0x10000, 0x10000), 0x1000full);
}

/* The test's own copy of the fill pattern. */
static u32 want_fill(u32 i)
{
    return 0xc5f00000u | ((i & 0xff) << 8) | ((i * 7u + 0x5au) & 0xff);
}

static u32 as1_word(struct sim *s, u64 va)
{
    struct sim_xlat x;
    u32 v = 0;

    if (sim_translate_as(s, 1, va, 0, 0, &x) == 0)
        memcpy(&v, x.host, 4);
    return v;
}

static void test_m2_ok(void)
{
    struct sim s;
    struct g610_dev d;
    struct g610_m2 m;
    struct sim_cs *cs;
    int r;

    puts("== M2, everything works");
    r = run(good_cfg(), &s, &d, 1);
    CHECK_EQ(r, G610_RESULT_OK);
    log_quiet = 0;
    r = g610_m2_run(&m, &d);
    CHECK_EQ(r, G610_RESULT_OK);
    CHECK(s.error == NULL);
    if (s.error)
        fprintf(stderr, "sim error: %s\n", s.error);
    CHECK_EQ(logged("Step"), G610_STEP_M2_DONE);
    CHECK_EQ(logged("M2Result"), G610_RESULT_OK);
    CHECK_EQ(logged("CsgStarted"), 1);
    CHECK_EQ(logged("CsStarted"), 1);
    CHECK_EQ(logged("StreamDone"), 1);
    CHECK_EQ(logged("FillOk"), 1);
    CHECK_EQ(logged("FillBadWords"), 0);
    CHECK_EQ(logged("FillWord0"), 0xc5f0005a);
    CHECK_EQ(logged("FillWord1"), 0xc5f00161);
    CHECK_EQ(logged("FillWord63"), 0xc5f03f13);   /* (63 * 7 + 0x5a) & 0xff = 0x13 */
    CHECK_EQ(logged("FillWord64"), 0xdeadc0de);
    CHECK_EQ(logged("CsgSuspended"), 1);
    CHECK_EQ(logged("CsgResumed"), 1);
    CHECK_EQ(logged("ResumeStreamDone"), 1);
    CHECK_EQ(logged("CsgTerminated"), 1);
    CHECK_EQ(logged("SyncSeqno"), 3);
    CHECK_EQ(logged("NopIrq"), 1);
    CHECK_EQ(logged("FillIrq"), 1);
    CHECK_EQ(logged("ResumeIrq"), 1);
    CHECK_EQ(logged("CsgStartIrq"), 1);
    CHECK_EQ(logged("SyncUpdateEvents"), 3);
    /* 4 compute and 4 fragment cores of 0x50005, 1 tiler, priority 15. */
    CHECK_EQ(logged("CsgEndpointReq"), 0xf0010404);

    /* The sim's own view. */
    CHECK_EQ(s.csg[0].starts, 1);
    CHECK_EQ(s.csg[0].suspends, 1);
    CHECK_EQ(s.csg[0].resumes, 1);
    CHECK_EQ(s.csg[0].terminates, 1);
    CHECK_EQ(s.csg[0].as, 1);
    CHECK_EQ(s.csg[0].ep_req, 0xf0010404);
    cs = &s.csg[0].cs[0];
    CHECK_EQ(cs->sync_adds, 3);
    CHECK_EQ(cs->stores, 4);
    CHECK_EQ(cs->flushes, 1);
    CHECK_EQ(cs->barriers, 3);
    CHECK_EQ(cs->ring_size, 4096);
    CHECK_EQ(cs->doorbell, 1);
    CHECK_EQ(cs->ring_base, 0x100000000ull);
    CHECK_EQ(s.user_doorbells, 3);
    CHECK_EQ(s.stray_doorbells, 0);
    CHECK_EQ(s.sync_irqs, 3);
    /* AS1 as panthor_vm_active() sets it; the MCU-side buffers went in under a lock. */
    CHECK_EQ(s.as[1].act_transcfg, 0x420001c6ull);
    CHECK_EQ(s.as[1].act_memattr, 0x4c4c4c4c8c4c8f4cull);
    CHECK_EQ(s.as[0].locks, 1);
    CHECK_EQ(s.as[0].unlocks, 1);
    CHECK_EQ(s.as[0].unlocked_base, 0x4000000);
    CHECK_EQ(s.as[0].unlocked_size, 0x400000);
    /* Memory as the GPU sees it through AS1. */
    {
        u32 bad = 0;
        struct sim_xlat x;
        u64 seq = 0;

        for (u32 i = 0; i < 64; i++)
            bad += as1_word(&s, 0x100020000ull + 4 * i) != want_fill(i);
        CHECK_EQ(bad, 0);
        CHECK_EQ(as1_word(&s, 0x100020000ull + 4 * 64), 0xdeadc0de);
        CHECK_EQ(sim_translate_as(&s, 1, 0x100010000ull, 0, 0, &x), 0);
        memcpy(&seq, x.host, 8);
        CHECK_EQ(seq, 3);
        /* Ring, sync and fill are not executable and are uncached (ATTRINDX 0). */
        CHECK(sim_translate_as(&s, 1, 0x100000000ull, 0, 1, &x) != 0);
        CHECK_EQ(sim_translate_as(&s, 1, 0x100000000ull, 0, 0, &x), 0);
        CHECK_EQ((x.pte >> 2) & 7, 0);
    }

    g610_m2_stop(&m);
    CHECK_EQ(s.as[1].act_transcfg, AS_TRANSCFG_ADRMODE_UNMAPPED);
    g610_probe_stop(&d);
    g610_m2_free(&m);
    CHECK_EQ(sim_live_allocs(&s), 0);
    CHECK(!s.freed_while_running);
    CHECK(!s.freed_while_as_live);
    CHECK_EQ(s.mmu_mask, 0);
    /* Again: harmless. */
    g610_m2_stop(&m);
    g610_m2_free(&m);
    sim_free_all(&s);
}

struct m2_case {
    const char *name;
    void (*tweak)(struct sim_cfg *);
    int m1_result, m2_result, fail_step;
    const char *key;            /* a logged value to check, or NULL */
    u64 val;
};

static void t_csg_noack(struct sim_cfg *c) { c->csg_no_ack = 1; }
static void t_never_runs(struct sim_cfg *c) { c->cs_never_runs = 1; }
static void t_fault(struct sim_cfg *c) { c->fault_store = 1; }
static void t_fatal(struct sim_cfg *c) { c->bad_opcode = 51 + 1; }      /* SYNC_ADD64 */
static void t_no_sync_irq(struct sim_cfg *c) { c->no_sync_irq = 1; }
static void t_no_susp(struct sim_cfg *c) { c->csg_no_suspend_ack = 1; }
static void t_no_term(struct sim_cfg *c) { c->csg_no_terminate_ack = 1; }
static void t_protm(struct sim_cfg *c) { c->csg_suspend_size = 0x23000; c->csg_protm_suspend_size = 0x3000; }

static void test_m2_failures(void)
{
    static const struct m2_case cases[] = {
        { "CSG requests never acked", t_csg_noack, G610_RESULT_OK, G610_RESULT_FAILED,
          G610_STEP_M2_CSG_START, "CsgStarted", 0 },
        { "CS never runs (doorbell ignored)", t_never_runs, G610_RESULT_OK, G610_RESULT_FAILED,
          G610_STEP_M2_NOP, "StreamDone", 0 },
        { "STORE translation fault (CS_FAULT)", t_fault, G610_RESULT_OK, G610_RESULT_FAILED,
          G610_STEP_M2_FILL, "CsFault", 0xc3 },
        { "SYNC_ADD64 invalid (CS_FATAL)", t_fatal, G610_RESULT_OK, G610_RESULT_FAILED,
          G610_STEP_M2_NOP, "CsFatal", 0x49 },
        { "no SYNC_UPDATE interrupt", t_no_sync_irq, G610_RESULT_OK, G610_RESULT_NO_IRQ,
          0, "FillOk", 1 },
        { "job IRQ unwired", t_nojob, G610_RESULT_NO_IRQ, G610_RESULT_NO_IRQ, 0, "FillOk", 1 },
        { "SUSPEND never acked", t_no_susp, G610_RESULT_OK, G610_RESULT_FAILED,
          G610_STEP_M2_SUSPEND, "CsgSuspended", 0 },
        { "TERMINATE never acked", t_no_term, G610_RESULT_OK, G610_RESULT_FAILED,
          G610_STEP_M2_TERMINATE, "CsgTerminated", 0 },
        { "interface 4.1.0 (endpoint_req2)", t_v41, G610_RESULT_OK, G610_RESULT_OK, 0, "FillOk", 1 },
        { "big suspend, protm suspend buffer", t_protm, G610_RESULT_OK, G610_RESULT_OK, 0, "FillOk", 1 },
        { "M1 failed: M2 not started", t_noack, G610_RESULT_FAILED, G610_RESULT_FAILED, 0, NULL, 0 },
    };

    puts("== M2, failures");
    for (u32 i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        const struct m2_case *fc = &cases[i];
        struct sim_cfg c = good_cfg();
        struct sim s;
        struct g610_dev d;
        struct g610_m2 m;
        u64 t0;
        int r;

        fc->tweak(&c);
        r = run(c, &s, &d, 1);
        CHECK_EQ(r, fc->m1_result);
        t0 = s.now_us;
        r = g610_m2_run(&m, &d);
        printf("  %-38s m2 %d, step %llu, %llu ms\n", fc->name, r,
               (unsigned long long)logged("Step"), (unsigned long long)((s.now_us - t0) / 1000));
        CHECK_EQ(r, fc->m2_result);
        if (fc->fail_step)
            CHECK_EQ(logged("M2FailStep"), fc->fail_step);
        if (fc->key)
            CHECK_EQ(logged(fc->key), fc->val);
        /* Never longer than the sum of the M2 timeouts. */
        CHECK(s.now_us - t0 < 3000000);
        CHECK(s.error == NULL);
        if (s.error)
            fprintf(stderr, "  sim error: %s\n", s.error);
        if (fc->tweak == t_fault) {
            CHECK_EQ(logged("CsFaultInfo"), 0x100020000ull);
            CHECK_EQ(logged("FillOk"), 0);
        }
        if (fc->tweak == t_v41)
            CHECK_EQ(s.csg[0].ep_req, 0xf0010404);
        if (fc->tweak == t_protm) {
            struct sim_xlat x;

            /* Suspend at 0x4200000 (0x23000 bytes), protm at the next MiB. */
            CHECK_EQ(sim_translate(&s, 0x4222000, 1, 0, &x), 0);
            CHECK_EQ(sim_translate(&s, 0x4300000, 1, 0, &x), 0);
            CHECK_EQ(sim_translate(&s, 0x4302000, 1, 0, &x), 0);
            CHECK(sim_translate(&s, 0x4303000, 0, 0, &x) != 0);
        }
        g610_m2_stop(&m);
        g610_probe_stop(&d);
        g610_m2_free(&m);
        CHECK(!s.freed_while_running);
        CHECK(!s.freed_while_as_live);
        CHECK_EQ(sim_live_allocs(&s), 0);
        CHECK_EQ(s.csg[0].running, 0);
        sim_free_all(&s);
    }
}

static u8 *slurp(const char *path, usize *size)
{
    FILE *f = fopen(path, "rb");
    u8 *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((usize)n);
    if (b && fread(b, 1, (usize)n, f) != (usize)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *size = (usize)n;
    return b;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : getenv("G610_FW");

    if (!path || !(fw = slurp(path, &fw_size))) {
        fprintf(stderr, "usage: %s path/to/arch10.8/mali_csffw.bin\n", argv[0]);
        return 2;
    }
    test_units();
    test_parser();
    test_pagetables();
    test_probe_ok();
    test_probe_failures();
    test_cs_encoding();
    test_m2_ok();
    test_m2_failures();
    free(fw);
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
