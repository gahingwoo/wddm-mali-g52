// SPDX-License-Identifier: GPL-2.0
/*
 * Simulated Mali-G610 for tests/g610-host. The walker follows the Arm
 * VMSAv8-64 stage 1 descriptor format with a 4K granule (table/page = 0b11,
 * AF bit 10, AP[2] bit 7, XN bits 54:53, AttrIndx bits 4:2) and the TRANSCFG
 * fields panthor_mmu_regs.h defines; it shares no code with g610_core.c.
 *
 * For M2 the fake MCU also runs command stream groups: CSG/CS req/ack, the
 * group and stream doorbells, suspend buffers, and a CS interpreter that
 * decodes the instructions from Mesa's genxml/v10.xml field table with its
 * own shifts, not with g610_m2.c's encoders.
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
    for (u32 i = 1; i < 8; i++)
        if ((s->as[i].act_transcfg & 0xf) != AS_TRANSCFG_ADRMODE_UNMAPPED)
            s->freed_while_as_live = 1;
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

static void sim_err(struct sim *s, const char *e)
{
    if (!s->error)
        s->error = e;
}

/* A GPU access of len bytes (within one page) through an address space. */
static int gpu_rw(struct sim *s, u32 as, u64 va, void *buf, u32 len, int write)
{
    struct sim_xlat x;

    if ((va & 0xfff) + len > 0x1000)
        return -1;
    if (sim_translate_as(s, as, va, write, 0, &x))
        return -1;
    if (write)
        memcpy(x.host, buf, len);
    else
        memcpy(buf, x.host, len);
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
    O_CS_RB_SIZE = 0x18, O_CS_RB_IN = 0x30, O_CS_RB_OUT = 0x38,
    O_CSO_ACK = 0x00, O_CSO_CMD_PTR = 0x40, O_CSO_BLOCKED = 0x60, O_CSO_FAULT = 0x80,
    O_CSO_FATAL = 0x84, O_CSO_FAULT_INFO = 0x88, O_CSO_FATAL_INFO = 0x90,
};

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

/* ---- command streams ---- */

static u64 reg64(struct sim_cs *cs, u32 r)
{
    return cs->regs[r] | ((u64)cs->regs[r + 1] << 32);
}

static int reg_ok(struct sim *s, u32 r, int pair)
{
    if (r + (pair ? 1 : 0) >= SIM_REGS || (pair && (r & 1))) {
        sim_err(s, "CS register index out of range or odd for a 64-bit pair");
        return 0;
    }
    return 1;
}

static void cs_write_reg(struct sim *s, struct sim_cs *cs, u32 r, u32 v)
{
    if (cs->pending_store & (1u << (r & 31)) && r < 32)
        sim_err(s, "CS register overwritten before its STORE_MULTIPLE was waited for");
    cs->regs[r] = v;
}

/* CS_FAULT or CS_FATAL (bit 30 / bit 31 of CS_ACK), reported through CS_IRQ_REQ. */
static void cs_raise(struct sim *s, u32 g, u32 c, int fatal, u32 type, u64 info)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    u32 bit = fatal ? (1u << 30) : (1u << 31), ack = 0, mask = 0, irq_req = 0;

    cs->dead = 1;
    mcu_wr(s, CS_OUT_VA(g, c) + (fatal ? O_CSO_FATAL : O_CSO_FAULT), type);
    mcu_wr(s, CS_OUT_VA(g, c) + (fatal ? O_CSO_FATAL_INFO : O_CSO_FAULT_INFO), (u32)info);
    mcu_wr(s, CS_OUT_VA(g, c) + (fatal ? O_CSO_FATAL_INFO : O_CSO_FAULT_INFO) + 4, (u32)(info >> 32));
    mcu_rd(s, CS_OUT_VA(g, c) + O_CSO_ACK, &ack);
    mcu_wr(s, CS_OUT_VA(g, c) + O_CSO_ACK, ack ^ bit);
    mcu_rd(s, CS_IN_VA(g, c) + O_CS_ACK_IRQ_MASK, &mask);
    if (mask & bit) {
        mcu_rd(s, CSG_OUT_VA(g) + O_CSGO_CS_IRQ_REQ, &irq_req);
        mcu_wr(s, CSG_OUT_VA(g) + O_CSGO_CS_IRQ_REQ, irq_req ^ (1u << c));
        s->job_raw |= 1u << g;
    }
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

/* Executes one instruction. Returns 0 to go on, -1 if the stream stopped. */
static int cs_exec(struct sim *s, u32 g, u32 c, u64 ins, u64 pc)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    u32 opc = (u32)(ins >> 56);
    u32 b48 = (u32)(ins >> 48) & 0xff, b40 = (u32)(ins >> 40) & 0xff, b32 = (u32)(ins >> 32) & 0xff;
    u32 wait = (u32)(ins >> 16) & 0xffff;

    cs->executed++;
    if (s->cfg.bad_opcode && opc == (u32)(s->cfg.bad_opcode - 1)) {
        cs_raise(s, g, c, 1, 0x49, pc);         /* CS_INSTR_INVALID */
        return -1;
    }
    switch (opc) {
    case 0:                                     /* NOP */
        cs->nops++;
        return 0;
    case 1:                                     /* MOVE48 */
        if (!reg_ok(s, b48, 1))
            return -1;
        cs_write_reg(s, cs, b48, (u32)ins);
        cs_write_reg(s, cs, b48 + 1, (u32)(ins >> 32) & 0xffff);
        return 0;
    case 2:                                     /* MOVE32 */
        if (!reg_ok(s, b48, 0))
            return -1;
        if ((ins >> 32) & 0xffff)
            sim_err(s, "MOVE32 with bits 47:32 set");
        cs_write_reg(s, cs, b48, (u32)ins);
        return 0;
    case 3:                                     /* WAIT */
        if (wait & ~0xffu)
            sim_err(s, "WAIT on a scoreboard slot that does not exist");
        /* Only a wait on every slot is taken as covering the stores. */
        if ((wait & 0xff) == 0xff)
            cs->pending_store = 0;
        return 0;
    case 21: {                                  /* STORE_MULTIPLE */
        s16 off = (s16)(u16)ins;
        u64 va;
        u32 i;

        if (!reg_ok(s, b40, 1))
            return -1;
        va = reg64(cs, b40) + (int64_t)off;
        if (va & 3) {
            cs_raise(s, g, c, 1, 0x5a, va);     /* ADDR_RANGE_FAULT */
            return -1;
        }
        for (i = 0; i < 16; i++) {
            if (!(wait & (1u << i)))
                continue;
            if (!reg_ok(s, b48 + i, 0))
                return -1;
            if (s->cfg.fault_store || gpu_rw(s, cs->as, va + 4 * i, &cs->regs[b48 + i], 4, 1)) {
                s->as[cs->as].fault_status = 0xc3;
                s->as[cs->as].fault_addr = va + 4 * i;
                s->mmu_raw |= 1u << cs->as;
                cs_raise(s, g, c, 0, 0xc3, va + 4 * i);
                return -1;
            }
            if (b48 + i < 32)
                cs->pending_store |= 1u << (b48 + i);
        }
        cs->stores++;
        return 0;
    }
    case 36: {                                  /* FLUSH_CACHE2 */
        u32 l2 = ins & 0xf, lsc = (ins >> 4) & 0xf, oth = (ins >> 8) & 0xf;

        if (!reg_ok(s, b40, 0))
            return -1;
        if (l2 == 2 || l2 > 3 || lsc == 2 || lsc > 3 || (oth != 0 && oth != 2)) {
            cs_raise(s, g, c, 1, 0x49, pc);
            return -1;
        }
        cs->flushes++;
        return 0;
    }
    case 47:                                    /* ERROR_BARRIER */
        cs->barriers++;
        return 0;
    case 51: {                                  /* SYNC_ADD64 */
        u64 va, val;

        if (!reg_ok(s, b40, 1) || !reg_ok(s, b32, 1))
            return -1;
        if (((ins >> 1) & 3) != 0 && ((ins >> 1) & 3) != 2)
            sim_err(s, "SYNC_ADD64 with a reserved scope");
        va = reg64(cs, b40);
        if ((va & 7) || gpu_rw(s, cs->as, va, &val, 8, 0)) {
            s->as[cs->as].fault_status = 0xc3;
            s->as[cs->as].fault_addr = va;
            s->mmu_raw |= 1u << cs->as;
            cs_raise(s, g, c, 0, 0xc3, va);
            return -1;
        }
        val += reg64(cs, b32);
        gpu_rw(s, cs->as, va, &val, 8, 1);
        cs->sync_adds++;
        csg_signal_sync(s, g);
        return 0;
    }
    default:
        cs_raise(s, g, c, 1, 0x49, pc);
        return -1;
    }
}

/* Runs a stream from the firmware's EXTRACT to the host's INSERT. */
static void cs_run(struct sim *s, u32 g, u32 c)
{
    struct sim_cs *cs = &s->csg[g].cs[c];
    u64 insert, extract;
    u32 n = 0;

    if (!s->csg[g].running || cs->state != 1 || cs->dead || s->cfg.cs_never_runs)
        return;
    insert = mcu_rd64(s, (u32)cs->ring_in);
    extract = mcu_rd64(s, (u32)cs->ring_out);
    if (insert < extract || insert - extract > cs->ring_size) {
        sim_err(s, "ring INSERT behind EXTRACT or more than a ring ahead");
        return;
    }
    if (insert & 63)
        sim_err(s, "ring INSERT not on a 64-byte line");
    while (extract < insert && n++ < 4096) {
        u64 ins, pc = cs->ring_base + (extract & (cs->ring_size - 1));

        if (gpu_rw(s, cs->as, pc, &ins, 8, 0)) {
            cs_raise(s, g, c, 1, 0x50, pc);     /* INSTR_INVALID_PC */
            break;
        }
        if (cs_exec(s, g, c, ins, pc))
            break;
        extract += 8;
    }
    mcu_wr(s, (u32)cs->ring_out, (u32)extract);
    mcu_wr(s, (u32)cs->ring_out + 4, (u32)(extract >> 32));
    mcu_wr(s, CS_OUT_VA(g, c) + O_CSO_CMD_PTR, (u32)(cs->ring_base + (extract & (cs->ring_size - 1))));
}

static int region_has(u64 base, u64 size, u64 va, u64 len)
{
    return size && va >= base && va + len <= base + size;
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
            if (!s->as[0].unlocked_after_boot ||
                !region_has(s->as[0].unlocked_base, s->as[0].unlocked_size, cs->ring_in, 16) ||
                !region_has(s->as[0].unlocked_base, s->as[0].unlocked_size, cs->ring_out, 16))
                sim_err(s, "ring interface mapped into the live MCU VM without LOCK/flush/UNLOCK");
            if (cs->doorbell == 0 || cs->doorbell > 24)
                sim_err(s, "CS doorbell 0 (the global one) or past the MMIO window");
            cs->dead = 0;
            cs->pending_store = 0;
        }
        cs->state = req & 7;
        nack = (nack & ~7u) | (req & 7);
    }
    /* Idle notification config is mirrored. */
    nack = (nack & ~0xf00u) | (req & 0xf00u);
    /* A fault the host acknowledged leaves the stream stopped until the next START. */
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

    /* The stream doorbells first: START has to see the stream's config. */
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
            for (c = 0; c < SIM_STREAMS; c++)
                cg->cs[c].state = 0;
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
    if ((nack ^ ack) & mask)
        s->job_raw |= 1u << g;

    mcu_rd(s, CSG_IN_VA(g) + O_CSG_DB_REQ, &db_req);
    mcu_rd(s, CSG_OUT_VA(g) + O_CSGO_DB_ACK, &db_ack);
    for (c = 0; c < SIM_STREAMS; c++)
        if ((db_req ^ db_ack) & (1u << c))
            cs_process(s, g, c);
    mcu_wr(s, CSG_OUT_VA(g) + O_CSGO_DB_ACK, db_req);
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
    for (g = 0; g < s->cfg.group_num && g < SIM_GROUPS; g++)
        if ((db_req ^ db_ack) & (1u << g))
            csg_process(s, g);
    if (db_req & ~((1u << s->cfg.group_num) - 1))
        sim_err(s, "GLB_DOORBELL_REQ for a group that does not exist");
    mcu_wr(s, GLB_OUT_VA + 0x08, db_req);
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

void sim_init(struct sim *s, const struct sim_cfg *cfg)
{
    u32 i;

    memset(s, 0, sizeof(*s));
    s->cfg = *cfg;
    s->next_pa = 0x120000000ull;        /* above 4 GiB, as on an 8/16 GB board */
    for (i = 0; i < 8; i++)
        s->as[i].act_transcfg = AS_TRANSCFG_ADRMODE_UNMAPPED;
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
