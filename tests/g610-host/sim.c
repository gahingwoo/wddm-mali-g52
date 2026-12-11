// SPDX-License-Identifier: GPL-2.0
/*
 * Simulated Mali-G610 for tests/g610-host. The walker follows the Arm
 * VMSAv8-64 stage 1 descriptor format with a 4K granule (table/page = 0b11,
 * AF bit 10, AP[2] bit 7, XN bits 54:53, AttrIndx bits 4:2) and the TRANSCFG
 * fields panthor_mmu_regs.h defines; it shares no code with g610_core.c.
 *
 * The fake MCU runs command stream groups: CSG/CS req/ack, the group and
 * stream doorbells, suspend buffers, and a CS interpreter that decodes the
 * instructions from Mesa's genxml/v10.xml field table with its own shifts,
 * not with g610_m2.c's or malicsf's encoders. Control flow (CALL, JUMP,
 * BRANCH, the return at the end of a called stream) follows Mesa's
 * decode_csf.c interpreter; the tiler heap, TILER_OOM and the exception
 * handler follow what panthor_sched.c and pan_csf.c expect of the firmware.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "sim.h"

#ifdef _WIN32
#include <malloc.h>
static void *page_alloc(usize n) { return _aligned_malloc(n, 4096); }
static void page_free(void *p) { _aligned_free(p); }
#else
static void *page_alloc(usize n) { return aligned_alloc(4096, n); }
static void page_free(void *p) { free(p); }
#endif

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
    int i;

    (void)ctx;
    /* Keep the newest value of each name; the table never overflows. */
    for (i = nlog - 1; i >= 0; i--)
        if (!strcmp(logv[i].name, name))
            break;
    if (i < 0 && nlog < LOG_MAX)
        i = nlog++;
    if (i >= 0) {
        snprintf(logv[i].name, sizeof(logv[i].name), "%s", name);
        logv[i].val = val;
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

static void sim_err(struct sim *s, const char *e)
{
    if (!s->error)
        s->error = e;
}

static void sim_errf(struct sim *s, const char *e, u64 a, u64 b)
{
    if (s->error)
        return;
    snprintf(s->error_buf, sizeof(s->error_buf), "%s (0x%llx, 0x%llx)", e, (unsigned long long)a,
             (unsigned long long)b);
    s->error = s->error_buf;
}

/* ---- memory: sorted by pa, which only grows ---- */

static struct sim_mem *mem_by_pa(struct sim *s, u64 pa)
{
    u32 lo = 0, hi = s->nmem;

    while (lo < hi) {
        u32 mid = (lo + hi) / 2;
        struct sim_mem *m = &s->mem[mid];

        if (pa < m->pa)
            hi = mid;
        else if (pa >= m->pa + m->size)
            lo = mid + 1;
        else
            return m->live ? m : NULL;
    }
    return NULL;
}

static u8 *pa_to_host(struct sim *s, u64 pa, usize len)
{
    struct sim_mem *m = mem_by_pa(s, pa);

    if (!m || pa + len > m->pa + m->size)
        return NULL;
    return (u8 *)m->va + (pa - m->pa);
}

void *sim_mem_alloc(struct sim *s, usize size, u64 *pa)
{
    usize sz = (size + 4095) & ~(usize)4095;
    void *va;

    if (s->nmem == s->mem_cap) {
        u32 nc = s->mem_cap ? s->mem_cap * 2 : 256;
        struct sim_mem *n = realloc(s->mem, nc * sizeof(*n));

        if (!n)
            return NULL;
        s->mem = n;
        s->mem_cap = nc;
    }
    va = page_alloc(sz);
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

static void *plat_alloc(void *ctx, usize size, u64 pa_limit, u64 *pa)
{
    struct sim *s = ctx;

    if (s->next_pa + ((size + 4095) & ~(usize)4095) - 1 > pa_limit)
        return NULL;
    return sim_mem_alloc(s, size, pa);
}

/* Does any live AS map a page of [pa, pa + size)? Walks the tables. */
static int walk_maps(struct sim *s, u64 table, int lvl, u64 pa, u64 size)
{
    u8 *t = pa_to_host(s, table & 0xfffffffff000ull, 4096);
    u32 i;

    if (!t)
        return 0;
    for (i = 0; i < 512; i++) {
        u64 e;

        memcpy(&e, t + i * 8, 8);
        if ((e & 3) != 3)
            continue;
        if (lvl == 3) {
            u64 p = e & 0xfffffffff000ull;

            if (p >= pa && p < pa + size)
                return 1;
        } else if (walk_maps(s, e, lvl + 1, pa, size)) {
            return 1;
        }
    }
    return 0;
}

static void check_unmapped(struct sim *s, struct sim_mem *m)
{
    u32 i;

    for (i = 0; i < 8; i++) {
        u64 cfg = s->as[i].act_transcfg;
        u32 va_bits = 55 - (u32)((cfg >> 6) & 0xff);

        if ((cfg & 0xf) != 6)
            continue;
        if (walk_maps(s, s->as[i].act_transtab, va_bits > 39 ? 0 : va_bits > 30 ? 1 : 2, m->pa, m->size)) {
            s->freed_still_mapped++;
            sim_errf(s, "memory freed while a live address space still maps it", i, m->pa);
        }
    }
}

void sim_mem_free(struct sim *s, void *va)
{
    for (u32 i = 0; i < s->nmem; i++)
        if (s->mem[i].live && s->mem[i].va == va) {
            s->mem[i].live = 0;
            if (s->cfg.check_frees)
                check_unmapped(s, &s->mem[i]);
            page_free(va);
            return;
        }
    sim_err(s, "free of memory that was not allocated");
}

static void plat_free(void *ctx, void *va, usize size)
{
    struct sim *s = ctx;

    (void)size;
    if (s->mcu_status != MCU_STATUS_DISABLED)
        s->freed_while_running = 1;
    for (u32 i = 1; i < 8; i++)
        if ((s->as[i].act_transcfg & 0xf) != AS_TRANSCFG_ADRMODE_UNMAPPED)
            s->freed_while_as_live = 1;
    sim_mem_free(s, va);
}

void sim_free_all(struct sim *s)
{
    for (u32 i = 0; i < s->nmem; i++)
        if (s->mem[i].live) {
            page_free(s->mem[i].va);
            s->mem[i].live = 0;
        }
    free(s->mem);
    s->mem = NULL;
    s->nmem = s->mem_cap = 0;
    free((void *)s->flush_page);
    s->flush_page = NULL;
}

u32 sim_live_allocs(struct sim *s)
{
    u32 n = 0;

    for (u32 i = 0; i < s->nmem; i++)
        n += s->mem[i].live;
    return n;
}

/* ---- walker ---- */

int sim_translate_as(struct sim *s, u32 as, u64 va, int write, int exec, struct sim_xlat *x)
{
    u64 cfg = s->as[as].act_transcfg, table = s->as[as].act_transtab;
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

int sim_translate(struct sim *s, u64 va, int write, int exec, struct sim_xlat *x)
{
    return sim_translate_as(s, 0, va, write, exec, x);
}

/* A GPU access of len bytes through an address space, any alignment. */
static int gpu_rw(struct sim *s, u32 as, u64 va, void *buf, u32 len, int write)
{
    u8 *b = buf;

    while (len) {
        u32 n = 0x1000 - (u32)(va & 0xfff);
        struct sim_xlat x;

        if (n > len)
            n = len;
        if (sim_translate_as(s, as, va, write, 0, &x))
            return -1;
        if (write)
            memcpy(x.host, b, n);
        else
            memcpy(b, x.host, n);
        va += n;
        b += n;
        len -= n;
    }
    return 0;
}

static int mcu_rd(struct sim *s, u32 va, u32 *v)
{
    return gpu_rw(s, 0, va, v, 4, 0);
}

static int mcu_wr(struct sim *s, u32 va, u32 v)
{
    return gpu_rw(s, 0, va, &v, 4, 1);
}

static u64 mcu_rd64(struct sim *s, u32 va)
{
    u32 lo = 0, hi = 0;

    mcu_rd(s, va, &lo);
    mcu_rd(s, va + 4, &hi);
    return lo | ((u64)hi << 32);
}

static void mcu_wr64(struct sim *s, u32 va, u64 v)
{
    mcu_wr(s, va, (u32)v);
    mcu_wr(s, va + 4, (u32)(v >> 32));
}

/* ---- the fake MCU ---- */

#define SH 0x04000000u
#define GLB_IN_VA  (SH + 0x8000)
#define GLB_OUT_VA (SH + 0x8100)
#define CSG_IN_VA(g)  (SH + 0x9000 + (g) * 0x100)
#define CSG_OUT_VA(g) (CSG_IN_VA(g) + 0x80)
#define CS_IN_VA(g, c)  (SH + 0xa000 + ((g) * 8 + (c)) * 0x180)
#define CS_OUT_VA(g, c) (CS_IN_VA(g, c) + 0x60)
#define CS_FEATURES 0x0007085fu        /* 96 registers, 8 scoreboard slots, compute/fragment/tiler */

/*
 * Byte offsets in the firmware's interface blocks, from the field order of
 * the CSF interface (Arm's CSF documentation as panthor_fw.h transcribes it).
 */
enum {
    O_CSG_REQ = 0x00, O_CSG_ACK_IRQ_MASK = 0x04, O_CSG_DB_REQ = 0x08, O_CSG_CS_IRQ_ACK = 0x0c,
    O_CSG_ALLOW_COMPUTE = 0x20, O_CSG_ALLOW_FRAGMENT = 0x28, O_CSG_ALLOW_OTHER = 0x30,
    O_CSG_EP_REQ = 0x34, O_CSG_EP_REQ2 = 0x38, O_CSG_SUSPEND_BUF = 0x40, O_CSG_PROTM_BUF = 0x48,
    O_CSG_CONFIG = 0x50,
    O_CSGO_ACK = 0x00, O_CSGO_DB_ACK = 0x08, O_CSGO_CS_IRQ_REQ = 0x0c, O_CSGO_EP_CUR = 0x10,
    O_CS_REQ = 0x00, O_CS_CONFIG = 0x04, O_CS_ACK_IRQ_MASK = 0x0c, O_CS_RB_BASE = 0x10,
    O_CS_RB_SIZE = 0x18, O_CS_HEAP_START = 0x20, O_CS_HEAP_END = 0x28, O_CS_RB_IN = 0x30, O_CS_RB_OUT = 0x38,
    O_CSO_ACK = 0x00, O_CSO_CMD_PTR = 0x40, O_CSO_BLOCKED = 0x60, O_CSO_FAULT = 0x80,
    O_CSO_FATAL = 0x84, O_CSO_FAULT_INFO = 0x88, O_CSO_FATAL_INFO = 0x90,
    O_CSO_HEAP_VT_START = 0xc0, O_CSO_HEAP_VT_END = 0xc4, O_CSO_HEAP_FRAG_END = 0xcc,
    O_CSO_HEAP_ADDRESS = 0xd0,
};

/* CS_ACK / CS_REQ event bits. */
#define EV_OOM          (1u << 26)
#define EV_FATAL        (1u << 30)
#define EV_FAULT        (1u << 31)

static void mcu_boot(struct sim *s)
{
    struct sim_xlat x;
    u32 g, c, ok = 1;

    s->mcu_status = MCU_STATUS_ENABLED;
    s->mcu_ever_ran = 1;
    if (s->cfg.mcu_never_boots)
        return;
    if (!(s->l2_ready & 1)) {
        sim_err(s, "MCU started with L2 off");
        return;
    }
    if (s->as[0].updates == 0) {
        sim_err(s, "MCU started before AS0 UPDATE");
        return;
    }
    /* The reset vector must be readable. */
    s->boot_va0_ok = sim_translate(s, 0, 0, 0, &x) == 0;
    if (!s->boot_va0_ok) {
        sim_err(s, "MCU VA 0 not mapped");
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
    for (g = 0; g < s->cfg.group_num && g < SIM_GROUPS; g++) {
        u32 b = SH + 0x1000 + g * 0x200;

        ok &= !mcu_wr(s, b + 0x00, 0x1);
        ok &= !mcu_wr(s, b + 0x04, CSG_IN_VA(g));
        ok &= !mcu_wr(s, b + 0x08, CSG_OUT_VA(g));
        ok &= !mcu_wr(s, b + 0x0c, s->cfg.csg_suspend_size ? s->cfg.csg_suspend_size : 0x1000);
        ok &= !mcu_wr(s, b + 0x10, s->cfg.csg_protm_suspend_size);
        ok &= !mcu_wr(s, b + 0x14, 8);
        ok &= !mcu_wr(s, b + 0x18, 0x20);
        for (c = 0; c < SIM_STREAMS; c++) {
            u32 cb = b + 0x40 + c * 0x20;

            ok &= !mcu_wr(s, cb + 0x00, CS_FEATURES);
            ok &= !mcu_wr(s, cb + 0x04, CS_IN_VA(g, c));
            ok &= !mcu_wr(s, cb + 0x08, CS_OUT_VA(g, c));
        }
    }
    ok &= !mcu_wr(s, GLB_OUT_VA, 0);
    if (!ok) {
        sim_err(s, "shared section not writable by the MCU");
        return;
    }
    memset(s->csg, 0, sizeof(s->csg));
    s->mcu_booted = 1;
    s->job_raw |= JOB_INT_GLOBAL_IF;
}

/* ---- command streams: registers and the scoreboard ---- */

static int reg_ok(struct sim *s, u32 r, int pair)
{
    if (r + (pair ? 1 : 0) >= SIM_REGS || (pair && (r & 1))) {
        sim_errf(s, "CS register index out of range or odd for a 64-bit pair", r, pair);
        return 0;
    }
    return 1;
}

/* A register the instruction reads: no LOAD_MULTIPLE may still be filling it. */
static u32 R(struct sim *s, struct sim_cs *cs, u32 r)
{
    if (r >= SIM_REGS)
        return 0;
    if (cs->ld_slot[r])
        sim_errf(s, "CS register read before the LOAD_MULTIPLE that fills it was waited for", r,
                 cs->ld_slot[r] - 1u);
    return cs->regs[r];
}

static u64 R64(struct sim *s, struct sim_cs *cs, u32 r)
{
    return R(s, cs, r) | ((u64)R(s, cs, r + 1) << 32);
}

static void W(struct sim *s, struct sim_cs *cs, u32 r, u32 v)
{
    if (r >= SIM_REGS)
        return;
    if (cs->st_slot[r])
        sim_errf(s, "CS register overwritten before its STORE_MULTIPLE was waited for", r, cs->st_slot[r] - 1u);
    if (cs->ld_slot[r])
        sim_errf(s, "CS register overwritten while a LOAD_MULTIPLE still fills it", r, cs->ld_slot[r] - 1u);
    cs->regs[r] = v;
}

static void W64(struct sim *s, struct sim_cs *cs, u32 r, u64 v)
{
    W(s, cs, r, (u32)v);
    W(s, cs, r + 1, (u32)(v >> 32));
}

/* RUN_* read their staging registers: none may be in flight. */
static void check_regs(struct sim *s, struct sim_cs *cs, u32 first, u32 last)
{
    for (u32 r = first; r <= last && r < SIM_REGS; r++)
        if (cs->ld_slot[r]) {
            sim_errf(s, "RUN_* with a staging register still being loaded", r, cs->ld_slot[r] - 1u);
            return;
        }
}

static void sb_wait(struct sim_cs *cs, u32 mask)
{
    for (u32 r = 0; r < SIM_REGS; r++) {
        if (cs->ld_slot[r] && (mask & (1u << (cs->ld_slot[r] - 1))))
            cs->ld_slot[r] = 0;
        if (cs->st_slot[r] && (mask & (1u << (cs->st_slot[r] - 1))))
            cs->st_slot[r] = 0;
    }
}

/* ---- command streams: events to the host ---- */

static void cs_event(struct sim *s, u32 g, u32 c, u32 bit)
{
    u32 ack = 0, mask = 0, irq_req = 0;

    mcu_rd(s, CS_OUT_VA(g, c) + O_CSO_ACK, &ack);
    mcu_wr(s, CS_OUT_VA(g, c) + O_CSO_ACK, ack ^ bit);
    mcu_rd(s, CS_IN_VA(g, c) + O_CS_ACK_IRQ_MASK, &mask);
    if (mask & bit) {
        mcu_rd(s, CSG_OUT_VA(g) + O_CSGO_CS_IRQ_REQ, &irq_req);
        mcu_wr(s, CSG_OUT_VA(g) + O_CSGO_CS_IRQ_REQ, irq_req ^ (1u << c));
        s->job_raw |= 1u << g;
    }
}

/* Is an event the stream raised still unacknowledged by the host? */
static int cs_event_pending(struct sim *s, u32 g, u32 c, u32 bit)
{
    u32 req = 0, ack = 0;

    mcu_rd(s, CS_IN_VA(g, c) + O_CS_REQ, &req);
    mcu_rd(s, CS_OUT_VA(g, c) + O_CSO_ACK, &ack);
    return ((req ^ ack) & bit) != 0;
}

/* CS_FATAL (the stream is dead until the next START) or CS_FAULT (it
 * waits for the ack, then goes on in error state to an ERROR_BARRIER). */
static void cs_raise(struct sim *s, u32 g, u32 c, int fatal, u32 type, u64 info)
{
    struct sim_cs *cs = &s->csg[g].cs[c];

    if (fatal)
        cs->dead = 1;
    else
        cs->blocked = SIM_BLOCK_FAULT;
    mcu_wr(s, CS_OUT_VA(g, c) + (fatal ? O_CSO_FATAL : O_CSO_FAULT), type);
    mcu_wr64(s, CS_OUT_VA(g, c) + (fatal ? O_CSO_FATAL_INFO : O_CSO_FAULT_INFO), info);
    cs_event(s, g, c, fatal ? EV_FATAL : EV_FAULT);
}

/* A translation fault of a stream's access: the MMU line and a CS fault. */
static void cs_xlat_fault(struct sim *s, u32 g, u32 c, u64 va)
{
    struct sim_cs *cs = &s->csg[g].cs[c];

    s->as[cs->as].fault_status = 0xc3;
    s->as[cs->as].fault_addr = va;
    s->mmu_raw |= 1u << cs->as;
    cs_raise(s, g, c, 0, 0xc3, va);
}

static void csg_signal_sync(struct sim *s, u32 g)
{
    u32 req = 0, ack = 0, mask = 0;

    if (s->cfg.no_sync_irq)
        return;
    mcu_rd(s, CSG_IN_VA(g) + O_CSG_REQ, &req);
    mcu_rd(s, CSG_OUT_VA(g) + O_CSGO_ACK, &ack);
    /* Still pending (not acknowledged by the host): nothing new to say. */
    if ((req ^ ack) & (1u << 28))
        return;
    mcu_wr(s, CSG_OUT_VA(g) + O_CSGO_ACK, ack ^ (1u << 28));
    mcu_rd(s, CSG_IN_VA(g) + O_CSG_ACK_IRQ_MASK, &mask);
    if (mask & (1u << 28)) {
        s->job_raw |= 1u << g;
        s->sync_irqs++;
    }
}

/* ---- the tiler heap ---- */

static struct sim_heap *heap_of(struct sim *s, u64 ctx)
{
    for (u32 i = 0; i < s->nheaps; i++)
        if (s->heaps[i].ctx == ctx)
            return &s->heaps[i];
    return NULL;
}

static int mem64(struct sim *s, u32 as, u64 va, u64 *v)
{
    *v = 0;
    return gpu_rw(s, as, va, v, 8, 0);
}

/* First use of a heap: its chunks, from the tiler descriptor's heap, as the
 * KMD linked them (each header's next = VA | size in pages). */
static struct sim_heap *heap_new(struct sim *s, u64 ctx)
{
    struct sim_heap *h;

    if (s->nheaps == SIM_HEAPS) {
        sim_err(s, "more tiler heaps than the sim keeps");
        return NULL;
    }
    h = &s->heaps[s->nheaps++];
    memset(h, 0, sizeof(*h));
    h->ctx = ctx;
    return h;
}

static struct sim_heap *heap_init(struct sim *s, struct sim_cs *cs, struct sim_heap *h, u64 tiler_ctx)
{
    u64 desc = 0, base = 0, chunk;
    u32 size = 0, n = 0;

    if (mem64(s, cs->as, tiler_ctx + 24, &desc) || gpu_rw(s, cs->as, desc + 4, &size, 4, 0) ||
        mem64(s, cs->as, desc + 8, &base)) {
        sim_errf(s, "tiler context or heap descriptor not mapped", tiler_ctx, desc);
        return NULL;
    }
    if (!h)
        h = heap_new(s, cs->heap_ctx);
    if (!h)
        return NULL;
    h->chunk_size = size;
    if (!size || (size & 4095)) {
        sim_errf(s, "tiler heap descriptor size is not whole pages", desc, size);
        return h;
    }
    for (chunk = base; chunk && n < SIM_HEAP_CHUNKS; n++) {
        u64 next;
        struct sim_xlat x;

        if (mem64(s, cs->as, chunk, &next) || sim_translate_as(s, cs->as, chunk + size - 1, 1, 0, &x)) {
            sim_errf(s, "a tiler heap chunk is not mapped writable", chunk, size);
            break;
        }
        if (chunk == base) {
            h->cur = chunk;
            h->cur_used = 64;
            h->pass[h->npass++] = chunk;
        } else {
            h->free[h->nfree++] = chunk;
        }
        if (next && (next & 0xfff) != size >> 12)
            sim_errf(s, "a tiler heap chunk header's size is not the heap's", chunk, next);
        chunk = next & ~0xfffull;
    }
    return h;
}

/* A render pass's chunks go to the tiler context for FINISH_FRAGMENT. */
static void heap_publish(struct sim *s, struct sim_cs *cs, struct sim_heap *h, u64 tiler_ctx)
{
    u64 first = 0, last = 0;

    if (h->npass) {
        if (h->ndone == 8) {
            sim_err(s, "render passes finished but never handed back with FINISH_FRAGMENT");
            return;
        }
        first = h->pass[0];
        last = h->pass[h->npass - 1];
        h->done[h->ndone].first = first;
        h->done[h->ndone].last = last;
        h->done[h->ndone].n = h->npass;
        memcpy(h->done[h->ndone].chunks, h->pass, h->npass * sizeof(u64));
        h->ndone++;
        h->npass = 0;
        h->cur = 0;
    }
    /* Tiler context: completed top at +40, completed bottom at +48. */
    if (tiler_ctx && (gpu_rw(s, cs->as, tiler_ctx + 40, &first, 8, 1) ||
                      gpu_rw(s, cs->as, tiler_ctx + 48, &last, 8, 1)))
        sim_errf(s, "tiler context not writable", tiler_ctx, 0);
}

/* RUN_IDVS / RUN_TILING: take heap memory. 0 done, -1 the stream stalls on OOM. */
static int heap_take(struct sim *s, u32 g, u32 c, u64 tiler_ctx)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    struct sim_heap *h;
    u64 need = s->cfg.tiler_bytes ? s->cfg.tiler_bytes : 4096;

    if (!cs->heap_ctx) {
        sim_err(s, "RUN_IDVS with no HEAP_SET");
        return 0;
    }
    h = heap_of(s, cs->heap_ctx);
    if (!h || !h->chunk_size)
        h = heap_init(s, cs, h, tiler_ctx);
    if (!h || !h->chunk_size)
        return 0;
    if (!cs->idvs_left)
        cs->idvs_left = need;
    while (cs->idvs_left) {
        if (h->cur && h->cur_used < h->chunk_size) {
            u64 take = h->chunk_size - h->cur_used;

            if (take > cs->idvs_left)
                take = cs->idvs_left;
            h->cur_used += take;
            cs->idvs_left -= take;
            continue;
        }
        if (h->nfree && h->npass < SIM_HEAP_CHUNKS) {
            h->cur = h->free[--h->nfree];
            h->cur_used = 64;
            h->pass[h->npass++] = h->cur;
            continue;
        }
        /* Out of memory: ask the host (panthor's group_process_tiler_oom). */
        cs->ooms++;
        cs->oom_tiler_ctx = tiler_ctx;
        if (++cs->oom_spins > 16) {
            sim_err(s, "TILER_OOM over and over with no progress");
            cs_raise(s, g, c, 1, 0x4a, cs->heap_ctx);
            return -1;
        }
        mcu_wr(s, CS_OUT_VA(g, c) + O_CSO_HEAP_VT_START, h->vt_start);
        mcu_wr(s, CS_OUT_VA(g, c) + O_CSO_HEAP_VT_END, h->vt_end);
        mcu_wr(s, CS_OUT_VA(g, c) + O_CSO_HEAP_FRAG_END, h->frag_end);
        mcu_wr64(s, CS_OUT_VA(g, c) + O_CSO_HEAP_ADDRESS, cs->heap_ctx);
        cs->blocked = SIM_BLOCK_OOM;
        cs_event(s, g, c, EV_OOM);
        return -1;
    }
    cs->oom_spins = 0;
    return 0;
}

/* The host answered TILER_OOM: a chunk in HEAP_START, or 0 for "render
 * what you have" (the exception handler, if the stream set one). */
static void oom_answered(struct sim *s, u32 g, u32 c)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    struct sim_heap *h = heap_of(s, cs->heap_ctx);
    u64 start = mcu_rd64(s, CS_IN_VA(g, c) + O_CS_HEAP_START);
    u64 end = mcu_rd64(s, CS_IN_VA(g, c) + O_CS_HEAP_END);

    cs->blocked = SIM_BLOCK_NONE;
    if (!h)
        return;
    if (start) {
        u64 va = start & ~0xfffull, size = (start & 0xfff) << 12, hdr = 1;
        struct sim_xlat x;

        if (end != start)
            sim_errf(s, "TILER_OOM answered with HEAP_END != HEAP_START", start, end);
        if (size != h->chunk_size)
            sim_errf(s, "a grown chunk's size is not the heap's", start, h->chunk_size);
        if (mem64(s, cs->as, va, &hdr) || sim_translate_as(s, cs->as, va + size - 1, 1, 0, &x))
            sim_errf(s, "a grown chunk is not mapped writable in the group's VM", va, size);
        else if (hdr)
            sim_errf(s, "a grown chunk's header is not empty", va, hdr);
        if (h->nfree < SIM_HEAP_CHUNKS)
            h->free[h->nfree++] = va;
        h->from_host++;
        return;
    }
    if (!cs->exc_len) {
        cs_raise(s, g, c, 1, 0x4a, cs->heap_ctx);       /* no memory and no handler */
        return;
    }
    if (cs->depth + 1 >= SIM_FRAMES) {
        sim_err(s, "no call stack left for the tiler OOM handler");
        cs_raise(s, g, c, 1, 0x49, cs->exc_addr);
        return;
    }
    /* Incremental rendering: what the pass tiled so far is published, the
     * handler renders and frees it, then the stalled RUN_IDVS goes on. */
    heap_publish(s, cs, h, cs->oom_tiler_ctx);
    h->incremental++;
    cs->handlers++;
    cs->depth++;
    cs->fr[cs->depth].pc = cs->exc_addr;
    cs->fr[cs->depth].end = cs->exc_addr + cs->exc_len;
    cs->fr[cs->depth].handler = 1;
}

/* FINISH_FRAGMENT: the chunks from first to last go back to the heap. */
static void heap_finish_fragment(struct sim *s, struct sim_cs *cs, int inc, u64 first, u64 last)
{
    struct sim_heap *h = heap_of(s, cs->heap_ctx);
    u32 i;

    if (!h) {
        if (first || last)
            sim_errf(s, "FINISH_FRAGMENT with chunks but no heap in use", first, last);
        return;
    }
    if (inc)
        h->frag_end++;
    if (!first && !last)
        return;
    for (i = 0; i < h->ndone; i++)
        if (h->done[i].first == first && h->done[i].last == last)
            break;
    if (i == h->ndone) {
        sim_errf(s, "FINISH_FRAGMENT of chunks the tiler never handed out", first, last);
        return;
    }
    for (u32 k = 0; k < h->done[i].n && h->nfree < SIM_HEAP_CHUNKS; k++)
        h->free[h->nfree++] = h->done[i].chunks[k];
    h->returned += h->done[i].n;
    memmove(&h->done[i], &h->done[i + 1], (h->ndone - i - 1) * sizeof(h->done[0]));
    h->ndone--;
}

/* ---- command streams: the interpreter ---- */

static int cond_true(u32 cond, s32 v)
{
    switch (cond) {
    case 0: return v <= 0;
    case 1: return v > 0;
    case 2: return v == 0;
    case 3: return v != 0;
    case 4: return v < 0;
    case 5: return v >= 0;
    case 6: return 1;
    default: return -1;
    }
}

static int cond_true64(u32 cond, u64 mem, u64 ref)
{
    switch (cond) {
    case 0: return mem <= ref;
    case 1: return mem > ref;
    case 2: return mem == ref;
    case 3: return mem != ref;
    case 4: return mem < ref;
    case 5: return mem >= ref;
    case 6: return 1;
    default: return -1;
    }
}

/* SYNC_ADD/SET 32/64: memory, the error it carries, the CSG event. */
static int cs_sync(struct sim *s, u32 g, u32 c, u64 ins, int is64, int set)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    u32 b40 = (u32)(ins >> 40) & 0xff, b32 = (u32)(ins >> 32) & 0xff;
    u64 va, val = 0, data;
    u32 sz = is64 ? 8 : 4;

    if (!reg_ok(s, b40, 1) || !reg_ok(s, b32, is64))
        return -1;
    if (((ins >> 1) & 3) != 0 && ((ins >> 1) & 3) != 2)
        sim_err(s, "SYNC with a reserved scope");
    va = R64(s, cs, b40);
    data = is64 ? R64(s, cs, b32) : R(s, cs, b32);
    if ((va & (sz - 1)) || gpu_rw(s, cs->as, va, &val, sz, 0)) {
        cs_xlat_fault(s, g, c, va);
        return -1;
    }
    val = set ? data : val + data;
    gpu_rw(s, cs->as, va, &val, sz, 1);
    if ((ins & 1) && cs->error) {
        /* Error propagation: the sync object's error word. */
        u32 err = 1;

        gpu_rw(s, cs->as, va + sz, &err, 4, 1);
        cs->error_syncs++;
    }
    if (set)
        cs->sync_sets++;
    else if (is64)
        cs->sync_adds++;
    csg_signal_sync(s, g);
    return 0;
}

/*
 * One instruction at pc. 0: done, go to the next one; 1: it moved the
 * program counter itself; -1: the stream stopped (blocked, faulted, dead).
 */
static int cs_exec(struct sim *s, u32 g, u32 c, u64 ins, u64 pc)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    u32 opc = (u32)(ins >> 56);
    u32 b48 = (u32)(ins >> 48) & 0xff, b40 = (u32)(ins >> 40) & 0xff, b32 = (u32)(ins >> 32) & 0xff;
    u32 m16 = (u32)(ins >> 16) & 0xffff;
    s16 off16 = (s16)(u16)ins;

    cs->executed++;
    if (s->cfg.bad_opcode && opc == (u32)(s->cfg.bad_opcode - 1)) {
        cs_raise(s, g, c, 1, 0x49, pc);         /* CS_INSTR_INVALID */
        return -1;
    }
    if (s->cfg.fault_opcode && opc == (u32)(s->cfg.fault_opcode - 1) && !cs->error) {
        cs_raise(s, g, c, 0, 0x5a, pc);
        return -1;
    }
    /* In error state work is skipped; moves, syncs and the barrier run. */
    if (cs->error) {
        switch (opc) {
        case 4: case 5: case 6: case 7: case 8: case 9: case 11: case 20: case 21: case 32: case 44: case 49:
            return 0;
        default:
            break;
        }
    }
    switch (opc) {
    case 0:                                     /* NOP */
        cs->nops++;
        return 0;
    case 1:                                     /* MOVE48 */
        if (!reg_ok(s, b48, 1))
            return -1;
        W64(s, cs, b48, ins & 0xffffffffffffull);
        return 0;
    case 2:                                     /* MOVE32 */
        if (!reg_ok(s, b48, 0))
            return -1;
        if ((ins >> 32) & 0xffff)
            sim_err(s, "MOVE32 with bits 47:32 set");
        W(s, cs, b48, (u32)ins);
        return 0;
    case 3:                                     /* WAIT */
        if (m16 & ~0xffu)
            sim_err(s, "WAIT on a scoreboard slot that does not exist");
        sb_wait(cs, m16);
        return 0;
    case 4:                                     /* RUN_COMPUTE */
    case 44:                                    /* RUN_COMPUTE_INDIRECT */
        check_regs(s, cs, 0, 39);
        if (s->cfg.stall_runs) {
            cs->blocked = SIM_BLOCK_STALL;
            return -1;
        }
        cs->computes++;
        return 0;
    case 5:                                     /* RUN_TILING */
    case 6: {                                   /* RUN_IDVS */
        u64 tiler_ctx;

        check_regs(s, cs, 0, 60);
        if (s->cfg.stall_runs) {
            cs->blocked = SIM_BLOCK_STALL;
            return -1;
        }
        tiler_ctx = R64(s, cs, 40);
        /* Resumed after the OOM handler: it must have put the draw's
         * staging registers back, as Mesa's handler does. */
        if (cs->idvs_left && tiler_ctx != cs->tiler_ctx)
            sim_errf(s, "the tiler OOM handler did not restore the draw's registers", tiler_ctx, cs->tiler_ctx);
        cs->tiler_ctx = tiler_ctx;
        if (heap_take(s, g, c, tiler_ctx))
            return -1;
        cs->idvs++;
        return 0;
    }
    case 7:                                     /* RUN_FRAGMENT */
    case 8: {                                   /* RUN_FULLSCREEN */
        u64 fbd = R64(s, cs, 40) & ~63ull, v;

        check_regs(s, cs, 40, 47);
        if (s->cfg.stall_runs) {
            cs->blocked = SIM_BLOCK_STALL;
            return -1;
        }
        if (opc == 7 && mem64(s, cs->as, fbd, &v)) {
            cs_xlat_fault(s, g, c, fbd);
            return -1;
        }
        cs->fragments++;
        return 0;
    }
    case 9: {                                   /* FINISH_TILING */
        struct sim_heap *h = heap_of(s, cs->heap_ctx);

        cs->finish_tiling++;
        /* The tiler context of the pass's draws, not whatever r40 holds now. */
        if (h)
            heap_publish(s, cs, h, cs->tiler_ctx);
        return 0;
    }
    case 11:                                    /* FINISH_FRAGMENT */
        if (!reg_ok(s, b40, 1) || !reg_ok(s, b32, 1))
            return -1;
        cs->finish_fragment++;
        heap_finish_fragment(s, cs, (int)(ins & 1), R64(s, cs, b40), R64(s, cs, b32));
        return 0;
    case 16:                                    /* ADD_IMMEDIATE32 */
        if (!reg_ok(s, b48, 0) || !reg_ok(s, b40, 0))
            return -1;
        W(s, cs, b48, R(s, cs, b40) + (u32)ins);
        return 0;
    case 17:                                    /* ADD_IMMEDIATE64 */
        if (!reg_ok(s, b48, 1) || !reg_ok(s, b40, 1))
            return -1;
        W64(s, cs, b48, R64(s, cs, b40) + (u64)(int64_t)(s32)(u32)ins);
        return 0;
    case 18: {                                  /* UMIN32 */
        u32 a, b;

        if (!reg_ok(s, b48, 0) || !reg_ok(s, b40, 0) || !reg_ok(s, b32, 0))
            return -1;
        a = R(s, cs, b40);
        b = R(s, cs, b32);
        W(s, cs, b48, a < b ? a : b);
        return 0;
    }
    case 20:                                    /* LOAD_MULTIPLE */
    case 21: {                                  /* STORE_MULTIPLE */
        u64 va;
        u32 i, k = 0;

        if (!reg_ok(s, b40, 1))
            return -1;
        va = R64(s, cs, b40) + (int64_t)off16;
        if (va & 3) {
            cs_raise(s, g, c, 1, 0x5a, va);     /* ADDR_RANGE_FAULT */
            return -1;
        }
        /* The registers the mask picks go to consecutive words: Mesa's
         * tiler OOM handler saves r31, r40-r46 at +0 and the next eight
         * at +32. */
        for (i = 0; i < 16; i++) {
            u32 v;
            u64 a;

            if (!(m16 & (1u << i)))
                continue;
            a = va + 4 * k++;
            if (!reg_ok(s, b48 + i, 0))
                return -1;
            if (opc == 21) {
                v = R(s, cs, b48 + i);
                if (s->cfg.fault_store || gpu_rw(s, cs->as, a, &v, 4, 1)) {
                    cs_xlat_fault(s, g, c, a);
                    return -1;
                }
                cs->st_slot[b48 + i] = (u8)(cs->sb_other + 1);
            } else {
                if (gpu_rw(s, cs->as, a, &v, 4, 0)) {
                    cs_xlat_fault(s, g, c, a);
                    return -1;
                }
                W(s, cs, b48 + i, v);
                cs->ld_slot[b48 + i] = (u8)(cs->sb_other + 1);
            }
        }
        if (opc == 21)
            cs->stores++;
        else
            cs->loads++;
        return 0;
    }
    case 22: {                                  /* BRANCH */
        int t;

        if (!reg_ok(s, b40, 0))
            return -1;
        t = cond_true((u32)(ins >> 28) & 0xf, (s32)R(s, cs, b40));
        if (t < 0) {
            cs_raise(s, g, c, 1, 0x49, pc);
            return -1;
        }
        if (!t)
            return 0;
        if (cs->depth)
            cs->fr[cs->depth].pc = pc + 8 + (int64_t)off16 * 8;
        else
            cs->extract += 8 + (int64_t)off16 * 8;
        return 1;
    }
    case 23:                                    /* SET_SB_ENTRY */
        cs->sb_endpoint = (u32)ins & 0xf;
        cs->sb_other = ((u32)ins >> 4) & 0xf;
        if (cs->sb_endpoint >= 8 || cs->sb_other >= 8)
            sim_err(s, "SET_SB_ENTRY past the 8 scoreboard slots");
        return 0;
    case 24:                                    /* PROGRESS_WAIT */
    case 34:                                    /* REQ_RESOURCE */
    case 41:                                    /* PROT_REGION */
    case 42:                                    /* PROGRESS_STORE */
    case 50:                                    /* TRACE_POINT */
        return 0;
    case 43:                                    /* PROGRESS_LOAD */
        if (!reg_ok(s, b48, 1))
            return -1;
        W64(s, cs, b48, 0);
        return 0;
    case 25:                                    /* SET_EXCEPTION_HANDLER */
        if (!reg_ok(s, b40, 1) || !reg_ok(s, b32, 0))
            return -1;
        if ((ins & 0xff) != 2) {
            sim_err(s, "SET_EXCEPTION_HANDLER for an exception other than tiler OOM");
            return 0;
        }
        cs->exc_addr = R64(s, cs, b40);
        cs->exc_len = R(s, cs, b32);
        return 0;
    case 32:                                    /* CALL */
    case 33: {                                  /* JUMP */
        u64 addr, len;

        if (!reg_ok(s, b40, 1) || !reg_ok(s, b32, 0))
            return -1;
        addr = R64(s, cs, b40);
        len = R(s, cs, b32);
        if ((addr & 7) || (len & 7)) {
            cs_raise(s, g, c, 1, 0x49, pc);
            return -1;
        }
        if (opc == 33) {
            if (!cs->depth) {
                sim_err(s, "JUMP in the ring");
                cs_raise(s, g, c, 1, 0x49, pc);
                return -1;
            }
            cs->jumps++;
            cs->fr[cs->depth].pc = addr;
            cs->fr[cs->depth].end = addr + len;
            return 1;
        }
        cs->calls++;
        if (cs->depth)
            cs->fr[cs->depth].pc = pc + 8;
        else
            cs->extract += 8;
        if (!len)
            return 1;
        if (cs->depth + 1 >= SIM_FRAMES) {
            cs_raise(s, g, c, 1, 0x49, pc);     /* call stack overflow */
            return -1;
        }
        cs->depth++;
        cs->fr[cs->depth].pc = addr;
        cs->fr[cs->depth].end = addr + len;
        cs->fr[cs->depth].handler = 0;
        return 1;
    }
    case 36: {                                  /* FLUSH_CACHE2 */
        u32 l2 = ins & 0xf, lsc = (ins >> 4) & 0xf, oth = (ins >> 8) & 0xf, id;

        if (!reg_ok(s, b40, 0))
            return -1;
        if (l2 == 2 || l2 > 3 || lsc == 2 || lsc > 3 || (oth != 0 && oth != 2)) {
            cs_raise(s, g, c, 1, 0x49, pc);
            return -1;
        }
        /* Skipped when a flush happened since the stream read the flush ID;
         * 0 always flushes (what Mesa passes to force one). */
        id = R(s, cs, b40);
        if (id && (s32)(s->flush_id - id) > 0) {
            cs->flushes_skipped++;
            return 0;
        }
        cs->flushes++;
        s->flush_id++;
        if (s->flush_page)
            *s->flush_page = s->flush_id;
        return 0;
    }
    case 37: return cs_sync(s, g, c, ins, 0, 0);    /* SYNC_ADD32 */
    case 38: return cs_sync(s, g, c, ins, 0, 1);    /* SYNC_SET32 */
    case 51: return cs_sync(s, g, c, ins, 1, 0);    /* SYNC_ADD64 */
    case 52: return cs_sync(s, g, c, ins, 1, 1);    /* SYNC_SET64 */
    case 39:                                    /* SYNC_WAIT32 */
    case 53: {                                  /* SYNC_WAIT64 */
        int is64 = opc == 53, t;
        u64 va, mem = 0, ref;

        if (!reg_ok(s, b40, 1) || !reg_ok(s, b32, is64))
            return -1;
        va = R64(s, cs, b40);
        ref = is64 ? R64(s, cs, b32) : R(s, cs, b32);
        if (gpu_rw(s, cs->as, va, &mem, is64 ? 8 : 4, 0)) {
            cs_xlat_fault(s, g, c, va);
            return -1;
        }
        t = cond_true64((u32)(ins >> 28) & 0xf, mem, ref);
        if (t < 0) {
            cs_raise(s, g, c, 1, 0x49, pc);
            return -1;
        }
        if (!t) {
            cs->blocked = SIM_BLOCK_SYNC;
            return -1;
        }
        cs->blocked = SIM_BLOCK_NONE;
        cs->sync_waits++;
        return 0;
    }
    case 40: {                                  /* STORE_STATE */
        u64 va, v;

        if (!reg_ok(s, b40, 1))
            return -1;
        va = R64(s, cs, b40) + (int64_t)off16;
        switch (b32) {
        case 0: v = s->now_us * 24; break;      /* the 24 MHz system timer */
        case 1: v = s->now_us * 800; break;     /* cycles at 800 MHz */
        case 3: v = cs->error ? 1 : 0; break;
        default: v = 0; break;
        }
        if ((va & 7) || gpu_rw(s, cs->as, va, &v, 8, 1)) {
            cs_xlat_fault(s, g, c, va);
            return -1;
        }
        return 0;
    }
    case 47:                                    /* ERROR_BARRIER */
        cs->barriers++;
        cs->error = 0;
        return 0;
    case 48:                                    /* HEAP_SET */
        if (!reg_ok(s, b40, 1))
            return -1;
        cs->heap_ctx = R64(s, cs, b40);
        return 0;
    case 49: {                                  /* HEAP_OPERATION */
        struct sim_heap *h = heap_of(s, cs->heap_ctx);
        u32 op = (u32)(ins >> 32) & 7;

        cs->heap_ops++;
        if (!cs->heap_ctx) {
            sim_err(s, "HEAP_OPERATION with no HEAP_SET");
            return 0;
        }
        if (!h && !(h = heap_new(s, cs->heap_ctx)))
            return 0;
        if (op == 0)
            h->vt_start++;
        else if (op == 1)
            h->vt_end++;
        else if (op == 3)
            h->frag_end++;
        else
            sim_err(s, "HEAP_OPERATION with a reserved operation");
        return 0;
    }
    default:
        cs_raise(s, g, c, 1, 0x49, pc);
        return -1;
    }
}

/* Runs a stream: the ring from the firmware's EXTRACT to the host's INSERT,
 * and whatever it calls. Picks up where a stall left it. */
static void cs_run(struct sim *s, u32 g, u32 c)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    u64 insert;
    u32 n = 0;

    if (!s->csg[g].running || cs->state != 1 || cs->dead || s->cfg.cs_never_runs)
        return;
    switch (cs->blocked) {
    case SIM_BLOCK_OOM:
        if (cs_event_pending(s, g, c, EV_OOM))
            return;
        oom_answered(s, g, c);
        if (cs->dead)
            return;
        break;
    case SIM_BLOCK_FAULT:
        if (cs_event_pending(s, g, c, EV_FAULT))
            return;
        /* Acknowledged: back to the ring, in error state until ERROR_BARRIER. */
        cs->blocked = SIM_BLOCK_NONE;
        cs->depth = 0;
        cs->error = 1;
        cs->idvs_left = 0;
        cs->faults_recovered++;
        break;
    case SIM_BLOCK_STALL:
        return;
    default:
        break;
    }
    insert = mcu_rd64(s, (u32)cs->ring_in);
    if (insert < cs->extract || insert - cs->extract > cs->ring_size) {
        sim_errf(s, "ring INSERT behind EXTRACT or more than a ring ahead", insert, cs->extract);
        return;
    }
    if (insert & 63)
        sim_err(s, "ring INSERT not on a 64-byte line");
    while (n++ < 1000000) {
        u64 ins, pc;
        int r;

        if (cs->depth) {
            struct sim_frame *f = &cs->fr[cs->depth];

            if (f->pc >= f->end) {
                cs->depth--;    /* the end of a called stream returns */
                continue;
            }
            pc = f->pc;
        } else {
            if (cs->extract >= insert)
                break;
            pc = cs->ring_base + (cs->extract & (cs->ring_size - 1));
        }
        if (gpu_rw(s, cs->as, pc, &ins, 8, 0)) {
            cs_raise(s, g, c, 1, 0x50, pc);     /* INSTR_INVALID_PC */
            break;
        }
        r = cs_exec(s, g, c, ins, pc);
        if (r < 0)
            break;
        if (r == 0) {
            if (cs->depth)
                cs->fr[cs->depth].pc += 8;
            else
                cs->extract += 8;
        }
    }
    if (n >= 1000000)
        sim_err(s, "a stream ran a million instructions without stopping");
    mcu_wr64(s, (u32)cs->ring_out, cs->extract);
    mcu_wr64(s, CS_OUT_VA(g, c) + O_CSO_CMD_PTR,
             cs->depth ? cs->fr[cs->depth].pc : cs->ring_base + (cs->extract & (cs->ring_size - 1)));
    mcu_wr(s, CS_OUT_VA(g, c) + O_CSO_BLOCKED, cs->blocked == SIM_BLOCK_SYNC ? 3 : 0);
}

static int region_has(u64 base, u64 size, u64 va, u64 len)
{
    return size && va >= base && va + len <= base + size;
}

static int unlocked_has(struct sim *s, u64 va, u64 len)
{
    for (u32 i = 0; i < s->as[0].nul; i++)
        if (region_has(s->as[0].ul_base[i], s->as[0].ul_size[i], va, len))
            return 1;
    return 0;
}

/* CS_REQ against CS_ACK, after the group's doorbell for this stream. */
static void cs_process(struct sim *s, u32 g, u32 c)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    u32 req = 0, ack = 0, nack;

    mcu_rd(s, CS_IN_VA(g, c) + O_CS_REQ, &req);
    mcu_rd(s, CS_OUT_VA(g, c) + O_CSO_ACK, &ack);
    nack = ack;
    if ((req & 7) != (ack & 7)) {
        if ((req & 7) == 1) {
            u32 cfg = 0, size = 0;
            struct sim_xlat x;

            mcu_rd(s, CS_IN_VA(g, c) + O_CS_CONFIG, &cfg);
            mcu_rd(s, CS_IN_VA(g, c) + O_CS_RB_SIZE, &size);
            cs->ring_base = mcu_rd64(s, CS_IN_VA(g, c) + O_CS_RB_BASE);
            cs->ring_in = mcu_rd64(s, CS_IN_VA(g, c) + O_CS_RB_IN);
            cs->ring_out = mcu_rd64(s, CS_IN_VA(g, c) + O_CS_RB_OUT);
            cs->ring_size = size;
            cs->doorbell = (cfg >> 8) & 0xff;
            cs->as = s->csg[g].as;
            if (size < 4096 || (size & (size - 1)))
                sim_err(s, "ring size not a power of two of at least 4 KiB");
            if (sim_translate_as(s, cs->as, cs->ring_base, 0, 0, &x) ||
                sim_translate_as(s, cs->as, cs->ring_base + size - 1, 0, 0, &x))
                sim_err(s, "ring buffer not mapped in the group's address space");
            if (sim_translate(s, cs->ring_in, 1, 0, &x) || sim_translate(s, cs->ring_out, 1, 0, &x))
                sim_err(s, "ring input/output interface not mapped writable in the MCU VM");
            if (!unlocked_has(s, cs->ring_in, 16) || !unlocked_has(s, cs->ring_out, 16))
                sim_err(s, "ring interface mapped into the live MCU VM without LOCK/flush/UNLOCK");
            if (cs->doorbell == 0 || cs->doorbell > 24)
                sim_err(s, "CS doorbell 0 (the global one) or past the MMIO window");
            cs->extract = mcu_rd64(s, (u32)cs->ring_out);
            cs->dead = 0;
            cs->error = 0;
            cs->blocked = SIM_BLOCK_NONE;
            cs->depth = 0;
            cs->idvs_left = 0;
            cs->exc_len = 0;
            cs->heap_ctx = 0;
            memset(cs->ld_slot, 0, sizeof(cs->ld_slot));
            memset(cs->st_slot, 0, sizeof(cs->st_slot));
        }
        cs->state = req & 7;
        nack = (nack & ~7u) | (req & 7);
    }
    /* Idle notification config is mirrored. */
    nack = (nack & ~0xf00u) | (req & 0xf00u);
    mcu_wr(s, CS_OUT_VA(g, c) + O_CSO_ACK, nack);
    if (cs->state == 1)
        cs_run(s, g, c);
}

static void csg_process(struct sim *s, u32 g)
{
    struct sim_csg *cg = &s->csg[g];
    u32 req = 0, ack = 0, nack, mask = 0, db_req = 0, db_ack = 0, c;
    struct sim_xlat x;

    if (s->cfg.csg_no_ack)
        return;
    mcu_rd(s, CSG_IN_VA(g) + O_CSG_REQ, &req);
    mcu_rd(s, CSG_OUT_VA(g) + O_CSGO_ACK, &ack);
    nack = ack;

    if ((req & 7) != (ack & 7)) {
        u32 st = req & 7, cfg = 0;
        u64 susp;

        switch (st) {
        case 1:                                 /* START */
        case 3:                                 /* RESUME */
            mcu_rd(s, CSG_IN_VA(g) + O_CSG_CONFIG, &cfg);
            cg->as = cfg & 0xf;
            if (cg->as == 0 || cg->as >= 8 || (s->as[cg->as].act_transcfg & 0xf) != 6)
                sim_err(s, "group started on AS0 or on an address space that is not enabled");
            cg->allow_compute = mcu_rd64(s, CSG_IN_VA(g) + O_CSG_ALLOW_COMPUTE);
            cg->allow_fragment = mcu_rd64(s, CSG_IN_VA(g) + O_CSG_ALLOW_FRAGMENT);
            if (!cg->allow_compute || !cg->allow_fragment)
                sim_err(s, "group allowed no cores");
            if ((cg->allow_compute | cg->allow_fragment) & ~s->cfg.shader_present)
                sim_err(s, "group allowed cores that are not present");
            mcu_rd(s, CSG_IN_VA(g) + (s->cfg.glb_version >= 0x04000000u ? O_CSG_EP_REQ2 : O_CSG_EP_REQ),
                   &cg->ep_req);
            if (!(cg->ep_req & 0xff) || (cg->ep_req & 0xff) > (u32)__builtin_popcountll(s->cfg.shader_present))
                sim_err(s, "endpoint request asks for no or too many compute cores");
            susp = mcu_rd64(s, CSG_IN_VA(g) + O_CSG_SUSPEND_BUF);
            cg->suspend_buf = susp;
            if (!susp || sim_translate(s, susp, 1, 0, &x))
                sim_err(s, "suspend buffer not mapped writable in the MCU VM");
            if (st == 3) {
                u32 mark = 0;

                if (!cg->suspended)
                    sim_err(s, "RESUME of a group that was not suspended");
                mcu_rd(s, (u32)susp, &mark);
                if (mark != 0x5a5a0000u + g)
                    sim_err(s, "suspend buffer changed between SUSPEND and RESUME");
                cg->resumes++;
            } else {
                if (cg->running || cg->suspended)
                    sim_err(s, "START of a group that is running or suspended");
                cg->starts++;
            }
            cg->running = 1;
            cg->suspended = 0;
            break;
        case 2:                                 /* SUSPEND */
            if (s->cfg.csg_no_suspend_ack)
                return;
            if (!cg->running)
                sim_err(s, "SUSPEND of a group that is not running");
            if (mcu_wr(s, (u32)cg->suspend_buf, 0x5a5a0000u + g))
                sim_err(s, "could not write the suspend buffer");
            cg->running = 0;
            cg->suspended = 1;
            cg->suspends++;
            break;
        case 0:                                 /* TERMINATE */
            if (s->cfg.csg_no_terminate_ack)
                return;
            cg->running = 0;
            cg->suspended = 0;
            cg->terminates++;
            for (c = 0; c < SIM_STREAMS; c++) {
                cg->cs[c].state = 0;
                cg->cs[c].blocked = SIM_BLOCK_NONE;
                cg->cs[c].depth = 0;
            }
            break;
        default:
            sim_err(s, "reserved CSG state requested");
            return;
        }
        nack = (nack & ~7u) | st;
        cg->state = st;
    }
    /* ENDPOINT_CONFIG and STATUS_UPDATE: acknowledged by copying. */
    nack = (nack & ~0x30u) | (req & 0x30u);
    mcu_wr(s, CSG_OUT_VA(g) + O_CSGO_ACK, nack);
    mcu_wr(s, CSG_OUT_VA(g) + O_CSGO_EP_CUR, cg->ep_req);
    mcu_rd(s, CSG_IN_VA(g) + O_CSG_ACK_IRQ_MASK, &mask);
    if ((nack ^ ack) & mask & 0x37u)
        s->job_raw |= 1u << g;

    mcu_rd(s, CSG_IN_VA(g) + O_CSG_DB_REQ, &db_req);
    mcu_rd(s, CSG_OUT_VA(g) + O_CSGO_DB_ACK, &db_ack);
    mcu_wr(s, CSG_OUT_VA(g) + O_CSGO_DB_ACK, db_req);
    for (c = 0; c < SIM_STREAMS; c++)
        if ((db_req ^ db_ack) & (1u << c))
            cs_process(s, g, c);
    /* After a RESUME, streams with work pending go on. */
    for (c = 0; c < SIM_STREAMS; c++)
        if (cg->running && cg->cs[c].state == 1)
            cs_run(s, g, c);
}

static void mcu_doorbell(struct sim *s)
{
    u32 req, ack, irqmask, m = GLB_REQ_MASK & ~GLB_HALT, nack, lo, hi, db_req = 0, db_ack = 0, g;

    s->doorbells++;
    if (!s->mcu_booted || s->cfg.no_glb_ack)
        return;
    if (mcu_rd(s, GLB_IN_VA, &req) || mcu_rd(s, GLB_OUT_VA, &ack) ||
        mcu_rd(s, GLB_IN_VA + 4, &irqmask)) {
        sim_err(s, "global interface unreadable");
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
        sim_err(s, "global output not writable");
        return;
    }
    if ((nack ^ ack) & irqmask)
        s->job_raw |= JOB_INT_GLOBAL_IF;

    /* Group doorbells requested through GLB_DOORBELL_REQ. */
    mcu_rd(s, GLB_IN_VA + 0x08, &db_req);
    mcu_rd(s, GLB_OUT_VA + 0x08, &db_ack);
    mcu_wr(s, GLB_OUT_VA + 0x08, db_req);
    for (g = 0; g < s->cfg.group_num && g < SIM_GROUPS; g++)
        if ((db_req ^ db_ack) & (1u << g))
            csg_process(s, g);
    if (db_req & ~((1u << s->cfg.group_num) - 1))
        sim_err(s, "GLB_DOORBELL_REQ for a group that does not exist");
}

static void user_doorbell(struct sim *s, u32 n)
{
    u32 g, c, hit = 0;

    s->user_doorbells++;
    if (!s->mcu_booted)
        return;
    for (g = 0; g < SIM_GROUPS; g++)
        for (c = 0; c < SIM_STREAMS; c++)
            if (s->csg[g].cs[c].state == 1 && s->csg[g].cs[c].doorbell == n) {
                hit = 1;
                cs_run(s, g, c);
            }
    if (!hit)
        s->stray_doorbells++;
}

void sim_poll(struct sim *s)
{
    if (!s->mcu_booted)
        return;
    for (u32 g = 0; g < SIM_GROUPS; g++)
        for (u32 c = 0; c < SIM_STREAMS; c++)
            if (s->csg[g].running && s->csg[g].cs[c].state == 1 &&
                s->csg[g].cs[c].blocked == SIM_BLOCK_SYNC)
                cs_run(s, g, c);
}

/* ---- registers ---- */

static void reset_done(struct sim *s)
{
    u32 i;

    s->resets++;
    if (s->cfg.reset_never || (s->cfg.reset_stuck_after_boot && s->mcu_ever_ran))
        return;
    s->gpu_mask = s->job_mask = s->mmu_mask = 0;
    s->l2_ready = 0;
    s->mcu_status = MCU_STATUS_DISABLED;
    s->mcu_booted = 0;
    for (i = 0; i < 8; i++) {
        s->as[i].act_transtab = s->as[i].act_memattr = 0;
        s->as[i].act_transcfg = AS_TRANSCFG_ADRMODE_UNMAPPED;
        s->as[i].locked = 0;
    }
    memset(s->csg, 0, sizeof(s->csg));
    s->gpu_raw |= GPU_IRQ_RESET_COMPLETED;
}

static u32 as_rd(struct sim *s, u32 as, u32 r)
{
    struct sim_as *a = &s->as[as];

    switch (r) {
    case AS_TRANSTAB: return (u32)a->transtab;
    case AS_TRANSTAB + 4: return (u32)(a->transtab >> 32);
    case AS_FAULTSTATUS: return a->fault_status;
    case AS_FAULTADDRESS: return (u32)a->fault_addr;
    case AS_FAULTADDRESS + 4: return (u32)(a->fault_addr >> 32);
    case AS_STATUS: return 0;
    default: return 0;
    }
}

static void set64(u64 *r, int hi, u32 v)
{
    if (!hi)
        *r = (*r & ~0xffffffffull) | v;
    else
        *r = (*r & 0xffffffffull) | ((u64)v << 32);
}

static void as_wr(struct sim *s, u32 as, u32 r, u32 v)
{
    struct sim_as *a = &s->as[as];

    switch (r & ~4u) {
    case AS_TRANSTAB: set64(&a->transtab, r & 4, v); return;
    case AS_MEMATTR: set64(&a->memattr, r & 4, v); return;
    case AS_TRANSCFG: set64(&a->transcfg, r & 4, v); return;
    case AS_LOCKADDR: set64(&a->lockaddr, r & 4, v); return;
    }
    if (r != AS_COMMAND) {
        sim_err(s, "write to an AS register the sim does not know");
        return;
    }
    switch (v) {
    case AS_COMMAND_UPDATE:
        if (a->locked)
            sim_err(s, "AS UPDATE while a region is locked");
        a->act_transtab = a->transtab;
        a->act_memattr = a->memattr;
        a->act_transcfg = a->transcfg;
        a->updates++;
        return;
    case AS_COMMAND_LOCK: {
        u32 w = (u32)(a->lockaddr & 0x3f);

        if (w < 14 || w > 47)
            sim_err(s, "AS LOCKADDR size field out of range");
        a->lock_size = 2ull << w;
        a->lock_base = a->lockaddr & ~(a->lock_size - 1) & ~0xfffull;
        a->locked = 1;
        a->locks++;
        a->flushes_at_lock = s->flushes;
        return;
    }
    case AS_COMMAND_UNLOCK:
        if (!a->locked) {
            sim_err(s, "AS UNLOCK without a LOCK");
            return;
        }
        if (s->flushes == a->flushes_at_lock)
            sim_err(s, "AS UNLOCK with no cache flush since the LOCK");
        a->locked = 0;
        a->unlocks++;
        a->unlocked_base = a->lock_base;
        a->unlocked_size = a->lock_size;
        a->unlocked_after_boot = s->mcu_booted;
        if (s->mcu_booted) {
            u32 i = a->nul < 64 ? a->nul++ : (memmove(a->ul_base, a->ul_base + 1, 63 * 8),
                                               memmove(a->ul_size, a->ul_size + 1, 63 * 8), 63);

            a->ul_base[i] = a->lock_base;
            a->ul_size[i] = a->lock_size;
        }
        return;
    default:
        sim_err(s, "unknown AS command");
    }
}

static u32 plat_rd(void *ctx, u32 off)
{
    struct sim *s = ctx;

    if (off >= AS_BASE(0) && off < AS_BASE(8))
        return as_rd(s, (off - AS_BASE(0)) >> 6, off & 0x3f);
    switch (off) {
    case GPU_ID: return s->cfg.gpu_id;
    case GPU_L2_FEATURES: return 0x07120306;
    case GPU_CORE_FEATURES: return 0;                       /* variant 0: "G610" in Mesa's pan_model.c */
    case GPU_TILER_FEATURES: return 0x809;
    case GPU_MEM_FEATURES: return 0x301;
    case GPU_MMU_FEATURES: return s->cfg.mmu_features;
    case GPU_AS_PRESENT: return 0xff;
    case GPU_CSF_ID: return 0x40a00000;
    case GPU_INT_RAWSTAT: return s->gpu_raw;
    case GPU_INT_MASK: return s->gpu_mask;
    case GPU_INT_STAT: return s->gpu_raw & s->gpu_mask;
    case GPU_STATUS: return 0;
    case 0x88: case 0x8c: return 0;                         /* GPU_TIMESTAMP_OFFSET */
    case 0x98: return (u32)(s->now_us * 24);                /* GPU_TIMESTAMP, 24 MHz */
    case 0x9c: return (u32)((s->now_us * 24) >> 32);
    case 0xa0: return 2048;                                 /* THREAD_MAX_THREADS */
    case 0xa4: return 1024;                                 /* THREAD_MAX_WORKGROUP_SIZE */
    case 0xa8: return 1024;                                 /* THREAD_MAX_BARRIER_SIZE */
    case 0xac: return 0x04010000;                           /* THREAD_FEATURES */
    case 0xb0: return 0xc1ffff9e;                           /* TEXTURE_FEATURES_0 */
    case 0xb4: return 0x00000000;
    case 0xb8: return 0x00000000;
    case 0xbc: return 0x00000000;
    case GPU_SHADER_PRESENT: return (u32)s->cfg.shader_present;
    case GPU_SHADER_PRESENT + 4: return (u32)(s->cfg.shader_present >> 32);
    case GPU_TILER_PRESENT: return 1;
    case GPU_L2_PRESENT: return 1;
    case GPU_L2_READY: return s->l2_ready;
    case GPU_L2_PWRTRANS: return s->l2_pwrtrans;
    case GPU_REVID: return 0;
    case GPU_COHERENCY_FEATURES: return 0x80000001u;
    case GPU_COHERENCY_PROTOCOL: return s->coherency;
    case MCU_STATUS: return s->mcu_status;
    case JOB_INT_RAWSTAT: return s->job_raw;
    case JOB_INT_MASK: return s->job_mask;
    case JOB_INT_STAT: return s->job_raw & s->job_mask;
    case MMU_INT_RAWSTAT: return s->mmu_raw;
    case MMU_INT_MASK: return s->mmu_mask;
    case MMU_INT_STAT: return s->mmu_raw & s->mmu_mask;
    case 0x10000: return s->flush_id;                       /* CSF_GPU_LATEST_FLUSH_ID */
    default: return 0;
    }
}

static void plat_wr(void *ctx, u32 off, u32 v)
{
    struct sim *s = ctx;

    if (off >= AS_BASE(0) && off < AS_BASE(8)) {
        as_wr(s, (off - AS_BASE(0)) >> 6, off & 0x3f, v);
        return;
    }
    if (off >= CSF_DOORBELL(1) && off < 0x200000 && !(off & 0xffff)) {
        user_doorbell(s, (off - CSF_DOORBELL(0)) >> 16);
        return;
    }
    switch (off) {
    case GPU_INT_CLEAR: s->gpu_raw &= ~v; return;
    case GPU_INT_MASK: s->gpu_mask = v; return;
    case JOB_INT_CLEAR: s->job_raw &= ~v; return;
    case JOB_INT_MASK: s->job_mask = v; return;
    case MMU_INT_CLEAR: s->mmu_raw &= ~v; return;
    case MMU_INT_MASK: s->mmu_mask = v; return;
    case GPU_CMD:
        if (v == GPU_CMD_SOFT_RESET) {
            reset_done(s);
        } else if ((v & 0xff) == 4) {
            s->flushes++;
            s->flush_id++;
            if (s->flush_page)
                *s->flush_page = s->flush_id;
            s->gpu_raw |= GPU_IRQ_CLEAN_CACHES_COMPLETED;
        } else {
            sim_err(s, "unknown GPU_CMD");
        }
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
    case MCU_CONTROL:
        if (v == MCU_CONTROL_AUTO || v == MCU_CONTROL_ENABLE) {
            mcu_boot(s);
        } else if (v == MCU_CONTROL_DISABLE && !s->cfg.mcu_wont_stop) {
            s->mcu_status = MCU_STATUS_DISABLED;
            s->mcu_booted = 0;
            memset(s->csg, 0, sizeof(s->csg));
        }
        return;
    case CSF_DOORBELL(0):
        mcu_doorbell(s);
        return;
    default:
        sim_err(s, "write to a register the sim does not know");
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

u32 sim_take_mmu(struct sim *s, u32 *status, u64 *addr)
{
    u32 st = s->mmu_raw & s->mmu_mask;

    *status = 0;
    *addr = 0;
    for (u32 i = 0; i < 8; i++)
        if (st & (1u << i | 1u << (i + 16))) {
            *status = s->as[i].fault_status;
            *addr = s->as[i].fault_addr;
            break;
        }
    s->mmu_raw &= ~st;
    return st;
}

void sim_init(struct sim *s, const struct sim_cfg *cfg)
{
    u32 i;

    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    s->next_pa = 0x120000000ull;        /* above 4 GiB, as on an 8/16 GB board */
    for (i = 0; i < 8; i++)
        s->as[i].act_transcfg = AS_TRANSCFG_ADRMODE_UNMAPPED;
    s->mcu_status = MCU_STATUS_DISABLED;
    s->flush_page = calloc(1, 4096);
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
