// SPDX-License-Identifier: GPL-2.0
/*
 * Simulated Mali-G610 for tests/g610-host. The walker follows the Arm
 * VMSAv8-64 stage 1 descriptor format with a 4K granule (table/page = 0b11,
 * AF bit 10, AP[2] bit 7, XN bits 54:53, AttrIndx bits 4:2) and the TRANSCFG
 * fields panthor_mmu_regs.h defines; it shares no code with g610_core.c.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sim.h"

/* ---- log capture ---- */

#define LOG_MAX 512
static struct { char name[40]; u64 val; } logv[LOG_MAX];
static int nlog;
int log_quiet;

void log_reset(void)
{
    nlog = 0;
}

int log_get(const char *name, u64 *val)
{
    for (int i = nlog - 1; i >= 0; i--)
        if (!strcmp(logv[i].name, name)) {
            *val = logv[i].val;
            return 1;
        }
    return 0;
}

static void plat_log(void *ctx, const char *name, u64 val)
{
    (void)ctx;
    if (nlog < LOG_MAX) {
        snprintf(logv[nlog].name, sizeof(logv[nlog].name), "%s", name);
        logv[nlog++].val = val;
    }
    if (!log_quiet)
        printf("    %-22s 0x%llx\n", name, (unsigned long long)val);
}

static void plat_msg(void *ctx, const char *text)
{
    (void)ctx;
    if (!log_quiet)
        printf("    # %s\n", text);
}

/* ---- memory ---- */

static struct sim_mem *mem_by_pa(struct sim *s, u64 pa)
{
    for (u32 i = 0; i < s->nmem; i++)
        if (s->mem[i].live && pa >= s->mem[i].pa && pa < s->mem[i].pa + s->mem[i].size)
            return &s->mem[i];
    return NULL;
}

static u8 *pa_to_host(struct sim *s, u64 pa, usize len)
{
    struct sim_mem *m = mem_by_pa(s, pa);

    if (!m || pa + len > m->pa + m->size)
        return NULL;
    return (u8 *)m->va + (pa - m->pa);
}

static void *plat_alloc(void *ctx, usize size, u64 pa_limit, u64 *pa)
{
    struct sim *s = ctx;
    usize sz = (size + 4095) & ~(usize)4095;
    void *va;

    if (s->nmem >= SIM_MAX_MEM)
        return NULL;
    if (s->next_pa + sz - 1 > pa_limit)
        return NULL;
    va = aligned_alloc(4096, sz);
    if (!va)
        return NULL;
    /* The plat contract: zeroed (the kernel side zeroes it too). */
    memset(va, 0, sz);
    s->mem[s->nmem].pa = s->next_pa;
    s->mem[s->nmem].va = va;
    s->mem[s->nmem].size = sz;
    s->mem[s->nmem].live = 1;
    s->nmem++;
    *pa = s->next_pa;
    /* A gap between allocations, so contiguity is never assumed by accident. */
    s->next_pa += sz + 0x10000;
    return va;
}

static void plat_free(void *ctx, void *va, usize size)
{
    struct sim *s = ctx;

    (void)size;
    if (s->mcu_status != MCU_STATUS_DISABLED)
        s->freed_while_running = 1;
    for (u32 i = 0; i < s->nmem; i++)
        if (s->mem[i].live && s->mem[i].va == va) {
            s->mem[i].live = 0;
            free(va);
            return;
        }
    if (!s->error)
        s->error = "free of memory that was not allocated";
}

void sim_free_all(struct sim *s)
{
    for (u32 i = 0; i < s->nmem; i++)
        if (s->mem[i].live) {
            free(s->mem[i].va);
            s->mem[i].live = 0;
        }
}

u32 sim_live_allocs(struct sim *s)
{
    u32 n = 0;

    for (u32 i = 0; i < s->nmem; i++)
        n += s->mem[i].live;
    return n;
}

/* ---- walker ---- */

int sim_translate(struct sim *s, u64 va, int write, int exec, struct sim_xlat *x)
{
    u64 cfg = s->act_transcfg, table = s->act_transtab;
    u32 ina = (u32)((cfg >> 6) & 0xff), va_bits = 55 - ina;
    int lvl;

    memset(x, 0, sizeof(*x));
    if ((cfg & 0xf) != 6) {             /* ADRMODE AArch64 4K */
        x->fault = 1;
        return -1;
    }
    if (va_bits > 48 || (va >> va_bits)) {
        x->fault = 1;
        return -1;
    }
    /* Each level resolves 9 bits; level 3 resolves bits 20:12. */
    lvl = va_bits > 39 ? 0 : va_bits > 30 ? 1 : 2;
    for (;; lvl++) {
        u32 shift = 39 - 9 * lvl;
        u64 idx = (va >> shift) & 0x1ff;
        u8 *t = pa_to_host(s, (table & 0xfffffffff000ull) + idx * 8, 8);
        u64 e;

        if (!t) {
            x->fault = lvl + 1;
            return -1;
        }
        memcpy(&e, t, 8);
        if ((e & 3) != 3) {             /* invalid, or a block: none expected here */
            x->fault = lvl + 1;
            return -1;
        }
        if (lvl == 3) {
            if (!(e & (1ull << 10))) {  /* access flag */
                x->fault = 4;
                return -1;
            }
            if (write && (e & (1ull << 7))) {
                x->fault = 4;
                return -1;
            }
            if (exec && (e & (1ull << 54))) {
                x->fault = 4;
                return -1;
            }
            x->pte = e;
            x->pa = (e & 0xfffffffff000ull) | (va & 0xfff);
            x->host = pa_to_host(s, x->pa, 1);
            if (!x->host) {
                x->fault = 5;
                return -1;
            }
            return 0;
        }
        table = e;
    }
}

static int mcu_rd(struct sim *s, u32 va, u32 *v)
{
    struct sim_xlat x;

    if (sim_translate(s, va, 0, 0, &x))
        return -1;
    memcpy(v, x.host, 4);
    return 0;
}

static int mcu_wr(struct sim *s, u32 va, u32 v)
{
    struct sim_xlat x;

    if (sim_translate(s, va, 1, 0, &x))
        return -1;
    memcpy(x.host, &v, 4);
    return 0;
}

/* ---- the fake MCU ---- */

#define SH 0x04000000u
#define GLB_IN_VA  (SH + 0x8000)
#define GLB_OUT_VA (SH + 0x8100)

static void mcu_boot(struct sim *s)
{
    struct sim_xlat x;
    u32 g, c, ok = 1;

    s->mcu_status = MCU_STATUS_ENABLED;
    s->mcu_ever_ran = 1;
    if (s->cfg.mcu_never_boots)
        return;
    if (!(s->l2_ready & 1)) {
        s->error = s->error ? s->error : "MCU started with L2 off";
        return;
    }
    if (s->as_updates == 0) {
        s->error = s->error ? s->error : "MCU started before AS0 UPDATE";
        return;
    }
    /* The reset vector must be readable. */
    s->boot_va0_ok = sim_translate(s, 0, 0, 0, &x) == 0;
    if (!s->boot_va0_ok) {
        s->error = s->error ? s->error : "MCU VA 0 not mapped";
        return;
    }

    ok &= !mcu_wr(s, SH + 0x00, s->cfg.glb_version);
    ok &= !mcu_wr(s, SH + 0x04, 0x3);
    ok &= !mcu_wr(s, SH + 0x08, GLB_IN_VA);
    ok &= !mcu_wr(s, SH + 0x0c, GLB_OUT_VA);
    ok &= !mcu_wr(s, SH + 0x10, s->cfg.group_num);
    ok &= !mcu_wr(s, SH + 0x14, 0x200);
    ok &= !mcu_wr(s, SH + 0x18, 0x1000);
    ok &= !mcu_wr(s, SH + 0x1c, 0);
    for (g = 0; g < s->cfg.group_num && g < 8; g++) {
        u32 b = SH + 0x1000 + g * 0x200;

        ok &= !mcu_wr(s, b + 0x00, 0x1);
        ok &= !mcu_wr(s, b + 0x04, SH + 0x9000 + g * 0x100);
        ok &= !mcu_wr(s, b + 0x08, SH + 0x9000 + g * 0x100 + 0x80);
        ok &= !mcu_wr(s, b + 0x0c, 0x1000);
        ok &= !mcu_wr(s, b + 0x10, 0);
        ok &= !mcu_wr(s, b + 0x14, 8);
        ok &= !mcu_wr(s, b + 0x18, 0x20);
        for (c = 0; c < 8; c++) {
            u32 cb = b + 0x40 + c * 0x20, io = SH + 0xa000 + (g * 8 + c) * 0x180;

            ok &= !mcu_wr(s, cb + 0x00, 0x0007085f);
            ok &= !mcu_wr(s, cb + 0x04, io);
            ok &= !mcu_wr(s, cb + 0x08, io + 0x60);
        }
    }
    ok &= !mcu_wr(s, GLB_OUT_VA, 0);
    if (!ok) {
        s->error = s->error ? s->error : "shared section not writable by the MCU";
        return;
    }
    s->mcu_booted = 1;
    s->job_raw |= JOB_INT_GLOBAL_IF;
}

static void mcu_doorbell(struct sim *s)
{
    u32 req, ack, irqmask, m = GLB_REQ_MASK & ~GLB_HALT, nack, lo, hi;

    s->doorbells++;
    if (!s->mcu_booted || s->cfg.no_glb_ack)
        return;
    if (mcu_rd(s, GLB_IN_VA, &req) || mcu_rd(s, GLB_OUT_VA, &ack) ||
        mcu_rd(s, GLB_IN_VA + 4, &irqmask)) {
        s->error = s->error ? s->error : "global interface unreadable";
        return;
    }
    mcu_rd(s, GLB_IN_VA + 0x18, &lo);
    mcu_rd(s, GLB_IN_VA + 0x1c, &hi);
    s->seen_core_en_mask = lo | ((u64)hi << 32);
    mcu_rd(s, GLB_IN_VA + 0x14, &s->seen_poweroff_timer);
    mcu_rd(s, GLB_IN_VA + 0x10, &s->seen_progress_timer);
    mcu_rd(s, GLB_IN_VA + 0x80, &s->seen_idle_timer);
    s->seen_ack_irq_mask = irqmask;

    nack = (ack & ~m) | (req & m);
    if ((nack ^ ack) & GLB_PING)
        s->pings_acked++;
    if (mcu_wr(s, GLB_OUT_VA, nack)) {
        s->error = s->error ? s->error : "global output not writable";
        return;
    }
    if ((nack ^ ack) & irqmask)
        s->job_raw |= JOB_INT_GLOBAL_IF;
}

/* ---- registers ---- */

static void reset_done(struct sim *s)
{
    s->resets++;
    if (s->cfg.reset_never || (s->cfg.reset_stuck_after_boot && s->mcu_ever_ran))
        return;
    s->gpu_mask = s->job_mask = s->mmu_mask = 0;
    s->l2_ready = 0;
    s->mcu_status = MCU_STATUS_DISABLED;
    s->mcu_booted = 0;
    s->act_transtab = s->act_memattr = 0;
    s->act_transcfg = AS_TRANSCFG_ADRMODE_UNMAPPED;
    s->gpu_raw |= GPU_IRQ_RESET_COMPLETED;
}

static u32 plat_rd(void *ctx, u32 off)
{
    struct sim *s = ctx;

    switch (off) {
    case GPU_ID: return s->cfg.gpu_id;
    case GPU_L2_FEATURES: return 0x07120306;
    case GPU_CORE_FEATURES: return 0x4;
    case GPU_TILER_FEATURES: return 0x809;
    case GPU_MEM_FEATURES: return 0x301;
    case GPU_MMU_FEATURES: return s->cfg.mmu_features;
    case GPU_AS_PRESENT: return 0xff;
    case GPU_CSF_ID: return 0x40a00000;
    case GPU_INT_RAWSTAT: return s->gpu_raw;
    case GPU_INT_MASK: return s->gpu_mask;
    case GPU_INT_STAT: return s->gpu_raw & s->gpu_mask;
    case GPU_STATUS: return 0;
    case GPU_SHADER_PRESENT: return (u32)s->cfg.shader_present;
    case GPU_SHADER_PRESENT + 4: return (u32)(s->cfg.shader_present >> 32);
    case GPU_TILER_PRESENT: return 1;
    case GPU_L2_PRESENT: return 1;
    case GPU_L2_READY: return s->l2_ready;
    case GPU_L2_PWRTRANS: return s->l2_pwrtrans;
    case GPU_COHERENCY_FEATURES: return 0x80000001u;
    case GPU_COHERENCY_PROTOCOL: return s->coherency;
    case MCU_STATUS: return s->mcu_status;
    case JOB_INT_RAWSTAT: return s->job_raw;
    case JOB_INT_MASK: return s->job_mask;
    case JOB_INT_STAT: return s->job_raw & s->job_mask;
    case MMU_INT_RAWSTAT: return s->mmu_raw;
    case MMU_INT_MASK: return s->mmu_mask;
    case MMU_INT_STAT: return s->mmu_raw & s->mmu_mask;
    case AS_BASE(0) + AS_STATUS: return 0;
    case AS_BASE(0) + AS_TRANSTAB: return (u32)s->as_transtab;
    case AS_BASE(0) + AS_TRANSTAB + 4: return (u32)(s->as_transtab >> 32);
    default: return 0;
    }
}

static void set64(u64 *r, u32 off, u32 base, u32 v)
{
    if (off == base)
        *r = (*r & ~0xffffffffull) | v;
    else
        *r = (*r & 0xffffffffull) | ((u64)v << 32);
}

static void plat_wr(void *ctx, u32 off, u32 v)
{
    struct sim *s = ctx;

    switch (off) {
    case GPU_INT_CLEAR: s->gpu_raw &= ~v; return;
    case GPU_INT_MASK: s->gpu_mask = v; return;
    case JOB_INT_CLEAR: s->job_raw &= ~v; return;
    case JOB_INT_MASK: s->job_mask = v; return;
    case MMU_INT_CLEAR: s->mmu_raw &= ~v; return;
    case MMU_INT_MASK: s->mmu_mask = v; return;
    case GPU_CMD:
        if (v == GPU_CMD_SOFT_RESET)
            reset_done(s);
        else if ((v & 0xff) == 4)
            s->gpu_raw |= GPU_IRQ_CLEAN_CACHES_COMPLETED;
        else if (!s->error)
            s->error = "unknown GPU_CMD";
        return;
    case GPU_COHERENCY_PROTOCOL: s->coherency = v; return;
    case GPU_L2_PWRON:
        if ((v & 1) && !s->cfg.l2_never)
            s->l2_ready |= 1;
        return;
    case GPU_L2_PWRON + 4: return;
    case GPU_L2_PWROFF:
        s->l2_ready &= ~v;
        return;
    case GPU_L2_PWROFF + 4: return;
    case AS_BASE(0) + AS_TRANSTAB:
    case AS_BASE(0) + AS_TRANSTAB + 4:
        set64(&s->as_transtab, off, AS_BASE(0) + AS_TRANSTAB, v);
        return;
    case AS_BASE(0) + AS_MEMATTR:
    case AS_BASE(0) + AS_MEMATTR + 4:
        set64(&s->as_memattr, off, AS_BASE(0) + AS_MEMATTR, v);
        return;
    case AS_BASE(0) + AS_TRANSCFG:
    case AS_BASE(0) + AS_TRANSCFG + 4:
        set64(&s->as_transcfg, off, AS_BASE(0) + AS_TRANSCFG, v);
        return;
    case AS_BASE(0) + AS_COMMAND:
        if (v == AS_COMMAND_UPDATE) {
            s->act_transtab = s->as_transtab;
            s->act_memattr = s->as_memattr;
            s->act_transcfg = s->as_transcfg;
            s->as_updates++;
        }
        return;
    case MCU_CONTROL:
        if (v == MCU_CONTROL_AUTO || v == MCU_CONTROL_ENABLE)
            mcu_boot(s);
        else if (v == MCU_CONTROL_DISABLE && !s->cfg.mcu_wont_stop) {
            s->mcu_status = MCU_STATUS_DISABLED;
            s->mcu_booted = 0;
        }
        return;
    case CSF_DOORBELL(0):
        mcu_doorbell(s);
        return;
    default:
        if (!s->error)
            s->error = "write to a register the sim does not know";
        fprintf(stderr, "sim: unexpected write 0x%x = 0x%x\n", off, v);
        return;
    }
}

/* ---- time and interrupts ---- */

static void plat_udelay(void *ctx, u32 us)
{
    ((struct sim *)ctx)->now_us += us;
}

static u64 plat_now(void *ctx)
{
    return ((struct sim *)ctx)->now_us;
}

static void plat_barrier(void *ctx)
{
    (void)ctx;
}

/* The ISR: read STAT, clear it, remember it. Returns 1 if it ran. */
static int isr_job(struct sim *s)
{
    u32 st = s->job_raw & s->job_mask;

    if (s->cfg.job_irq_unwired || !st)
        return 0;
    s->job_raw &= ~st;
    s->job_pending |= st;
    return 1;
}

static int isr_gpu(struct sim *s)
{
    u32 st = s->gpu_raw & s->gpu_mask;

    if (s->cfg.gpu_irq_unwired || !st)
        return 0;
    s->gpu_raw &= ~st;
    s->gpu_pending |= st;
    return 1;
}

static u32 plat_wait_job(void *ctx, u32 mask, u32 ms)
{
    struct sim *s = ctx;
    u32 r;

    isr_job(s);
    if (!(s->job_pending & mask) && mask)
        s->now_us += (u64)ms * 1000;    /* nothing comes later in this sim */
    r = s->job_pending;
    s->job_pending = 0;
    return r;
}

static u32 plat_wait_gpu(void *ctx, u32 mask, u32 ms)
{
    struct sim *s = ctx;
    u32 r;

    isr_gpu(s);
    if (!(s->gpu_pending & mask) && mask)
        s->now_us += (u64)ms * 1000;
    r = s->gpu_pending;
    s->gpu_pending = 0;
    return r;
}

void sim_init(struct sim *s, const struct sim_cfg *cfg)
{
    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    s->next_pa = 0x120000000ull;        /* above 4 GiB, as on an 8/16 GB board */
    s->act_transcfg = AS_TRANSCFG_ADRMODE_UNMAPPED;
    s->mcu_status = MCU_STATUS_DISABLED;
}

void sim_plat(struct sim *s, struct g610_plat *p)
{
    memset(p, 0, sizeof(*p));
    p->ctx = s;
    p->rd = plat_rd;
    p->wr = plat_wr;
    p->udelay = plat_udelay;
    p->alloc = plat_alloc;
    p->free = plat_free;
    p->barrier = plat_barrier;
    p->wait_job_irq = plat_wait_job;
    p->wait_gpu_irq = plat_wait_gpu;
    p->now_us = plat_now;
    p->timer_hz = 24000000;
    p->log = plat_log;
    p->msg = plat_msg;
}
