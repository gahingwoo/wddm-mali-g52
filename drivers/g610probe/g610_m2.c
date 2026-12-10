// SPDX-License-Identifier: GPL-2.0
/*
 * g610_m2: milestone M2 for the Mali-G610. On top of the M1 probe (MCU up,
 * GLB_PING answered), bring up command stream group 0 with one command
 * stream on a user address space (AS1), and run streams the KMD writes into
 * the ring buffer:
 *
 *   1. NOP, then SYNC_ADD64 of the seqno to a GPU-visible sync object;
 *   2. STORE_MULTIPLE of known values into a buffer, a cache flush, then
 *      SYNC_ADD64;
 *   3. SUSPEND and RESUME the group, then one more SYNC_ADD64;
 *   4. TERMINATE the group.
 *
 * Completion is the CSG interrupt (CSG_SYNC_UPDATE on the job line) with
 * the sync object read back. Written from mainline panthor: panthor_sched.c
 * (cs_slot_prog_locked, csg_slot_prog_locked, csgs_upd_ctx_apply_locked,
 * sched_process_csg_irq_locked, prepare_job_instrs), panthor_fw.c/.h (the
 * interface layouts, req/ack toggling, doorbells) and panthor_mmu.c (AS
 * enable/disable, region lock). The CS instruction encodings are from
 * Mesa's genxml/v10.xml.
 */
#include "g610_core.h"

#define RD(d, o)        ((d)->p->rd((d)->p->ctx, (o)))
#define WR(d, o, v)     ((d)->p->wr((d)->p->ctx, (o), (v)))
#define LOG(d, n, v)    ((d)->p->log((d)->p->ctx, (n), (u64)(v)))
#define MSG(d, t)       ((d)->p->msg((d)->p->ctx, (t)))
#define NOW(d)          ((d)->p->now_us((d)->p->ctx))

#define ACK_TIMEOUT_MS  100     /* panthor's csgs_upd_ctx_apply_locked() */
#define JOB_TIMEOUT_MS  500

/* ---------------------------------------------------------------- */
/* CS instruction encoding                                           */
/* ---------------------------------------------------------------- */

static u64 op(u32 opcode)
{
    return (u64)(opcode & 0xff) << 56;
}

u64 g610_cs_nop(void)
{
    return op(CS_OP_NOP);
}

u64 g610_cs_move48(u32 reg, u64 imm)
{
    return op(CS_OP_MOVE48) | ((u64)(reg & 0xff) << 48) | (imm & 0xffffffffffffull);
}

u64 g610_cs_move32(u32 reg, u32 imm)
{
    return op(CS_OP_MOVE32) | ((u64)(reg & 0xff) << 48) | imm;
}

u64 g610_cs_wait(u32 sb_mask)
{
    return op(CS_OP_WAIT) | ((u64)(sb_mask & 0xffff) << 16);
}

u64 g610_cs_store_multiple(u32 base_reg, u32 addr_reg, u32 mask, s16 offset)
{
    return op(CS_OP_STORE_MULTIPLE) | ((u64)(base_reg & 0xff) << 48) |
           ((u64)(addr_reg & 0xff) << 40) | ((u64)(mask & 0xffff) << 16) | (u16)offset;
}

u64 g610_cs_flush_cache2(u32 l2, u32 lsc, u32 other, u32 flush_id_reg, u32 wait_mask, u32 signal_slot)
{
    return op(CS_OP_FLUSH_CACHE2) | ((u64)(signal_slot & 0xf) << 48) |
           ((u64)(flush_id_reg & 0xff) << 40) | ((u64)(wait_mask & 0xffff) << 16) |
           ((other & 0xf) << 8) | ((lsc & 0xf) << 4) | (l2 & 0xf);
}

u64 g610_cs_sync_add64(u32 addr_reg, u32 val_reg, u32 scope, int propagate_err, u32 wait_mask, u32 signal_slot)
{
    return op(CS_OP_SYNC_ADD64) | ((u64)(signal_slot & 0xf) << 48) |
           ((u64)(addr_reg & 0xff) << 40) | ((u64)(val_reg & 0xff) << 32) |
           ((u64)(wait_mask & 0xffff) << 16) | ((scope & 3) << 1) | (propagate_err ? 1u : 0u);
}

u64 g610_cs_error_barrier(void)
{
    return op(CS_OP_ERROR_BARRIER);
}

static u32 fls64(u64 x)
{
    u32 n = 0;

    while (x) {
        n++;
        x >>= 1;
    }
    return n;
}

u64 g610_lock_region(u64 start, u64 size)
{
    u64 end = start + size;
    u32 width = fls64(start ^ (end - 1));

    if (width < 15)             /* log2(AS_LOCK_REGION_MIN_SIZE) */
        width = 15;
    width -= 1;
    start &= ~((1ull << width) - 1);
    return start | width;
}

/* ---------------------------------------------------------------- */
/* Helpers                                                           */
/* ---------------------------------------------------------------- */

static void m2_fail(struct g610_m2 *m, const char *why)
{
    m->result = G610_RESULT_FAILED;
    LOG(m->d, "M2FailStep", m->step);
    MSG(m->d, why);
}

static void m2_step(struct g610_m2 *m, int s, const char *what)
{
    m->step = s;
    LOG(m->d, "Step", s);
    MSG(m->d, what);
}

static u64 in64(volatile const u32 *p, u32 idx)
{
    return p[idx] | ((u64)p[idx + 1] << 32);
}

static void set64(volatile u32 *p, u32 idx, u64 v)
{
    p[idx] = (u32)v;
    p[idx + 1] = (u32)(v >> 32);
}

static void wr64(struct g610_dev *d, u32 off, u64 v)
{
    WR(d, off, (u32)v);
    WR(d, off + 4, (u32)(v >> 32));
}

static u32 popcount64(u64 x)
{
    u32 n = 0;

    for (; x; x &= x - 1)
        n++;
    return n;
}

/* panthor_fw_toggle_reqs() and panthor_fw_update_reqs(). */
static void toggle(volatile u32 *in, u32 in_idx, volatile const u32 *out, u32 out_idx, u32 mask)
{
    u32 cur = in[in_idx], ack = out[out_idx];

    in[in_idx] = ((ack ^ mask) & mask) | (cur & ~mask);
}

static void update(volatile u32 *in, u32 idx, u32 val, u32 mask)
{
    in[idx] = (in[idx] & ~mask) | (val & mask);
}

/* panthor_fw_ring_csg_doorbells(): GLB doorbell_req for the group, then doorbell 0. */
static void ring_csg_doorbell(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;

    toggle(d->glb_in, GLB_IN_DOORBELL_REQ, d->glb_out, GLB_OUT_DOORBELL_ACK, G610_BIT(G610_M2_CSG));
    d->p->barrier(d->p->ctx);
    WR(d, CSF_DOORBELL(0), 1);
}

static int as_wait(struct g610_dev *d, u32 as)
{
    return g610_poll(d, AS_BASE(as) + AS_STATUS, AS_STATUS_ACTIVE, 0, 100000);
}

static int as_cmd(struct g610_dev *d, u32 as, u32 cmd)
{
    if (as_wait(d, as))
        return -1;
    WR(d, AS_BASE(as) + AS_COMMAND, cmd);
    return as_wait(d, as);
}

/* panthor_gpu_flush_caches(): clean+invalidate L2 and LSC. */
static int gpu_flush(struct g610_dev *d)
{
    u32 got;

    WR(d, GPU_INT_CLEAR, GPU_IRQ_CLEAN_CACHES_COMPLETED);
    (void)d->p->wait_gpu_irq(d->p->ctx, 0, 0);
    d->p->barrier(d->p->ctx);
    WR(d, GPU_CMD, GPU_CMD_FLUSH_CACHES(GPU_CACHE_CLEAN | GPU_CACHE_INV, GPU_CACHE_CLEAN | GPU_CACHE_INV, 0));
    got = d->p->wait_gpu_irq(d->p->ctx, GPU_IRQ_CLEAN_CACHES_COMPLETED, 100);
    if (got & GPU_IRQ_CLEAN_CACHES_COMPLETED)
        return 0;
    if (RD(d, GPU_INT_RAWSTAT) & GPU_IRQ_CLEAN_CACHES_COMPLETED) {
        WR(d, GPU_INT_CLEAR, GPU_IRQ_CLEAN_CACHES_COMPLETED);
        return 0;
    }
    return -1;
}

static void log_cs_state(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;

    LOG(d, "CsgReq", m->csg_in[CSG_IN_REQ]);
    LOG(d, "CsgAck", m->csg_out[CSG_OUT_ACK]);
    LOG(d, "CsgStatusState", m->csg_out[CSG_OUT_STATUS_STATE]);
    LOG(d, "CsgStatusEpCurrent", m->csg_out[CSG_OUT_STATUS_EP_CURRENT]);
    LOG(d, "CsgStatusEpReq", m->csg_out[CSG_OUT_STATUS_EP_REQ]);
    LOG(d, "CsReq", m->cs_in[CS_IN_REQ]);
    LOG(d, "CsAck", m->cs_out[CS_OUT_ACK]);
    LOG(d, "CsStatusCmdPtr", in64(m->cs_out, CS_OUT_STATUS_CMD_PTR));
    LOG(d, "CsStatusWait", m->cs_out[CS_OUT_STATUS_WAIT]);
    LOG(d, "CsStatusScoreboards", m->cs_out[CS_OUT_STATUS_SCOREBOARDS]);
    LOG(d, "CsStatusBlockedReason", m->cs_out[CS_OUT_STATUS_BLOCKED_REASON]);
    LOG(d, "RingInsert", m->rb_in[RB_IN_INSERT]);
    LOG(d, "RingExtract", m->rb_out[RB_OUT_EXTRACT]);
    LOG(d, "SyncSeqno", m->syncobj[0]);
    LOG(d, "SyncStatus", (u32)m->syncobj[1]);
    LOG(d, "As1FaultStatus", RD(d, AS_BASE(G610_M2_AS) + AS_FAULTSTATUS));
    LOG(d, "As1FaultAddress", RD(d, AS_BASE(G610_M2_AS) + AS_FAULTADDRESS) |
                              ((u64)RD(d, AS_BASE(G610_M2_AS) + AS_FAULTADDRESS + 4) << 32));
    LOG(d, "MmuIntRawstat", RD(d, MMU_INT_RAWSTAT));
}

/*
 * The CSF half of the job interrupt: panthor_sched_report_fw_events(),
 * sched_process_global_irq_locked() and sched_process_csg_irq_locked() for
 * the one group and stream there is. The ISR has already cleared
 * JOB_INT; this reads and acknowledges the interface. Returns 1 if a CS
 * fault, fatal error or tiler OOM is pending.
 */
static int process_events(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;
    u32 greq = d->glb_in[GLB_IN_REQ], gack = d->glb_out[GLB_OUT_ACK];
    u32 req, ack, irq_req, irq_ack, evts, cs_irqs;

    if ((greq ^ gack) & GLB_EVT_MASK & GLB_IDLE) {
        update(d->glb_in, GLB_IN_REQ, gack, GLB_IDLE);
        m->glb_idles++;
    }

    req = m->csg_in[CSG_IN_REQ];
    ack = m->csg_out[CSG_OUT_ACK];
    irq_req = m->csg_out[CSG_OUT_CS_IRQ_REQ];
    irq_ack = m->csg_in[CSG_IN_CS_IRQ_ACK];
    evts = (req ^ ack) & CSG_EVT_MASK;
    if (!evts && irq_req == irq_ack)
        return (m->cs_fault_seen | m->cs_fatal_seen | m->cs_oom) != 0;

    /* As panthor: take the CS interrupts before looking at CS req/ack. */
    m->csg_in[CSG_IN_CS_IRQ_ACK] = irq_req;
    update(m->csg_in, CSG_IN_REQ, ack, CSG_EVT_MASK);
    if (evts & CSG_SYNC_UPDATE)
        m->sync_updates++;
    if (evts & CSG_IDLE)
        m->csg_idles++;
    if (evts & CSG_PROGRESS_TIMER_EVENT)
        m->progress_events++;

    cs_irqs = irq_req ^ irq_ack;
    if (cs_irqs & G610_BIT(G610_M2_CS)) {
        u32 creq = m->cs_in[CS_IN_REQ], cack = m->cs_out[CS_OUT_ACK];
        u32 cevts = (creq ^ cack) & CS_EVT_MASK;

        if (cevts & CS_FATAL) {
            m->cs_fatal_seen = 1;
            m->cs_fatal = m->cs_out[CS_OUT_FATAL];
            m->cs_fatal_info = in64(m->cs_out, CS_OUT_FATAL_INFO);
        }
        if (cevts & CS_FAULT) {
            m->cs_fault_seen = 1;
            m->cs_fault = m->cs_out[CS_OUT_FAULT];
            m->cs_fault_info = in64(m->cs_out, CS_OUT_FAULT_INFO);
        }
        if (cevts & CS_TILER_OOM)
            m->cs_oom = 1;      /* nothing here uses a heap: never acked, the group is terminated */
        update(m->cs_in, CS_IN_REQ, cack, CS_FATAL | CS_FAULT);
        if (cevts & (CS_FAULT | CS_TILER_OOM))
            toggle(m->csg_in, CSG_IN_DOORBELL_REQ, m->csg_out, CSG_OUT_DOORBELL_ACK, G610_BIT(G610_M2_CS));
    }
    if (cs_irqs & ~G610_BIT(G610_M2_CS))
        LOG(d, "UnexpectedCsIrqs", cs_irqs & ~G610_BIT(G610_M2_CS));

    ring_csg_doorbell(m);
    return (m->cs_fault_seen | m->cs_fatal_seen | m->cs_oom) != 0;
}

/* Wait up to ms on the job line for the group or the global interface; returns 1 if the group's bit came. */
static int wait_irq(struct g610_m2 *m, u32 ms)
{
    struct g610_dev *d = m->d;
    u32 got = d->p->wait_job_irq(d->p->ctx, G610_BIT(G610_M2_CSG) | JOB_INT_GLOBAL_IF, ms);

    if (got & G610_BIT(G610_M2_CSG)) {
        m->csg_irqs++;
        return 1;
    }
    return 0;
}

/* panthor_fw_csg_wait_acks(), with the events handled while waiting. */
static int csg_wait_acks(struct g610_m2 *m, u32 mask, u32 ms, int *irq)
{
    u64 end = NOW(m->d) + (u64)ms * 1000;

    for (;;) {
        (void)process_events(m);
        if (!((m->csg_in[CSG_IN_REQ] ^ m->csg_out[CSG_OUT_ACK]) & mask)) {
            if (!*irq)
                *irq = wait_irq(m, 5);
            return 0;
        }
        if (NOW(m->d) >= end)
            return -1;
        if (wait_irq(m, 1))
            *irq = 1;
    }
}

/* csgs_upd_ctx_queue_reqs() + csgs_upd_ctx_apply_locked() for one group. */
static int csg_request(struct g610_m2 *m, u32 state, int endpoint, const char *name)
{
    struct g610_dev *d = m->d;
    u32 mask = CSG_STATE_MASK, val = state, got;
    int irq = 0;
    u64 t0;
    char key[32];
    u32 i = 0;

    if (endpoint) {
        mask |= CSG_ENDPOINT_CONFIG;
        val |= m->csg_out[CSG_OUT_ACK] ^ CSG_ENDPOINT_CONFIG;
    }
    (void)d->p->wait_job_irq(d->p->ctx, 0, 0);
    update(m->csg_in, CSG_IN_REQ, val, mask);
    ring_csg_doorbell(m);
    t0 = NOW(d);
    if (csg_wait_acks(m, mask, ACK_TIMEOUT_MS, &irq)) {
        log_cs_state(m);
        return -1;
    }
    got = m->csg_out[CSG_OUT_ACK] & CSG_STATE_MASK;

    /* name + "Us", name + "Irq" */
    while (name[i] && i < 24) {
        key[i] = name[i];
        i++;
    }
    key[i] = 'U'; key[i + 1] = 's'; key[i + 2] = 0;
    LOG(d, key, NOW(d) - t0);
    key[i] = 'I'; key[i + 1] = 'r'; key[i + 2] = 'q'; key[i + 3] = 0;
    LOG(d, key, (u32)irq);
    if (got != state) {
        LOG(d, "CsgAckState", got);
        return -1;
    }
    return 0;
}

/* cs_slot_prog_locked(). */
static void cs_prog(struct g610_m2 *m)
{
    m->rb_in[RB_IN_EXTRACT] = m->rb_out[RB_OUT_EXTRACT];
    set64(m->cs_in, CS_IN_RINGBUF_BASE, G610_M2_UVA_RING);
    m->cs_in[CS_IN_RINGBUF_SIZE] = G610_M2_RING_SIZE;
    set64(m->cs_in, CS_IN_RINGBUF_INPUT, G610_M2_MVA_QIFACE);
    set64(m->cs_in, CS_IN_RINGBUF_OUTPUT, G610_M2_MVA_QIFACE + 4096);
    set64(m->cs_in, CS_IN_HEAP_START, 0);
    set64(m->cs_in, CS_IN_HEAP_END, 0);
    m->cs_in[CS_IN_CONFIG] = CS_CONFIG_PRIORITY(1) | CS_CONFIG_DOORBELL(G610_M2_DOORBELL);
    m->cs_in[CS_IN_ACK_IRQ_MASK] = 0xffffffffu;
    update(m->cs_in, CS_IN_REQ, CS_IDLE_SYNC_WAIT | CS_IDLE_EMPTY | CS_STATE_START,
           CS_IDLE_SYNC_WAIT | CS_IDLE_EMPTY | CS_STATE_MASK);
}

/* csg_slot_prog_locked(). */
static void csg_prog(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;
    u32 cores = popcount64(d->shader_present);
    u32 ep = CSG_EP_REQ_COMPUTE(cores) | CSG_EP_REQ_FRAGMENT(cores) |
             CSG_EP_REQ_TILER(1) | CSG_EP_REQ_PRIORITY(0xf);

    cs_prog(m);
    set64(m->csg_in, CSG_IN_ALLOW_COMPUTE, d->shader_present);
    set64(m->csg_in, CSG_IN_ALLOW_FRAGMENT, d->shader_present);
    m->csg_in[CSG_IN_ALLOW_OTHER] = (u32)d->tiler_present;
    if (d->glb.version >= CSF_IFACE_VERSION(4, 0, 0))
        set64(m->csg_in, CSG_IN_ENDPOINT_REQ2, ep);
    else
        m->csg_in[CSG_IN_ENDPOINT_REQ] = ep;
    m->csg_in[CSG_IN_CONFIG] = G610_M2_AS;
    set64(m->csg_in, CSG_IN_SUSPEND_BUF, G610_M2_MVA_SUSPEND);
    set64(m->csg_in, CSG_IN_PROTM_SUSPEND_BUF, m->protm_size ? m->protm_va : 0);
    m->csg_in[CSG_IN_ACK_IRQ_MASK] = 0xffffffffu;
    toggle(m->csg_in, CSG_IN_DOORBELL_REQ, m->csg_out, CSG_OUT_DOORBELL_ACK, G610_BIT(G610_M2_CS));
    LOG(d, "CsgEndpointReq", ep);
}

/* ---------------------------------------------------------------- */
/* Steps                                                             */
/* ---------------------------------------------------------------- */

static volatile u32 *mcu_ptr(struct g610_dev *d, u32 va, u32 size)
{
    u32 off;

    if (va < CSF_MCU_SHARED_REGION_START)
        return 0;
    off = va - CSF_MCU_SHARED_REGION_START;
    if (off > d->shared_size || size > d->shared_size - off)
        return 0;
    return (volatile u32 *)(d->shared + off);
}

/* Allocate, map at va in vm, record in *a. */
static int buf(struct g610_m2 *m, struct g610_vm *vm, u64 va, usize size, u32 prot, struct g610_alloc *a)
{
    const struct g610_plat *p = m->d->p;

    if (g610_vm_alloc(p, vm, size, a))
        return -1;
    return g610_vm_map(p, vm, va, a->pa, a->size, prot);
}

static u32 round_up(u32 x, u32 a)
{
    return (x + a - 1) & ~(a - 1);
}

static int do_setup(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;
    const u32 rw_nc = G610_PROT_READ | G610_PROT_WRITE | G610_PROT_NOEXEC;
    volatile const u32 *cc, *sc;
    u32 csg_off, cs_off, nregs, sb, mcu_end;
    u64 lock;

    m2_step(m, G610_STEP_M2_SETUP, "m2 setup: CSG 0 / CS 0 interfaces, user VM buffers, MCU-side buffers");

    /* The group and stream interfaces, as do_iface() checked them. */
    csg_off = CSF_GROUP_CONTROL_OFFSET + G610_M2_CSG * d->glb.group_stride;
    cc = (volatile const u32 *)(d->shared + csg_off);
    cs_off = csg_off + CSF_STREAM_CONTROL_OFFSET + G610_M2_CS * d->glb.csg_stream_stride;
    sc = (volatile const u32 *)(d->shared + cs_off);
    m->csg_in = mcu_ptr(d, cc[1], CSG_IN_SIZE);
    m->csg_out = mcu_ptr(d, cc[2], CSG_OUT_SIZE);
    m->cs_in = mcu_ptr(d, sc[1], CS_IN_SIZE);
    m->cs_out = mcu_ptr(d, sc[2], CS_OUT_SIZE);
    if (!m->csg_in || !m->csg_out || !m->cs_in || !m->cs_out) {
        m2_fail(m, "m2: group or stream interface outside the shared section");
        return -1;
    }
    m->suspend_size = cc[3];
    m->protm_size = cc[4];
    nregs = (d->glb.cs_features & 0xff) + 1;
    sb = (d->glb.cs_features >> 8) & 0xff;
    m->wait_all = sb >= 16 ? 0xffffu : (1u << sb) - 1;
    LOG(d, "M2SuspendSize", m->suspend_size);
    LOG(d, "M2ProtmSuspendSize", m->protm_size);
    LOG(d, "M2WaitAllMask", m->wait_all);
    if (nregs < G610_M2_MIN_REGS) {
        m2_fail(m, "m2: fewer CS work registers than the streams use");
        return -1;
    }
    if (!m->suspend_size || m->suspend_size > 0x4000000u) {
        m2_fail(m, "m2: CSG suspend size 0 or absurd");
        return -1;
    }

    /* The user VM: same format as the MCU's, its own tables. */
    if (g610_vm_init(d->p, &m->uvm, d->vm.va_bits, d->vm.pa_bits)) {
        m2_fail(m, "m2: could not allocate the user VM root");
        return -1;
    }
    m->started = 1;
    if (buf(m, &m->uvm, G610_M2_UVA_RING, G610_M2_RING_SIZE, rw_nc, &m->ring) ||
        buf(m, &m->uvm, G610_M2_UVA_SYNC, 4096, rw_nc, &m->sync) ||
        buf(m, &m->uvm, G610_M2_UVA_FILL, 4096, rw_nc, &m->fill)) {
        m2_fail(m, "m2: out of memory for the user VM buffers");
        return -1;
    }
    m->syncobj = (volatile u64 *)m->sync.va;
    {
        volatile u32 *f = (volatile u32 *)m->fill.va;
        u32 i;

        for (i = 0; i < 1024; i++)
            f[i] = G610_M2_CANARY;
    }

    /*
     * MCU side: the ring buffer interface (8 KiB, uncached, as
     * panthor_fw_alloc_queue_iface_mem()) and the suspend buffers (as
     * panthor_fw_alloc_suspend_buf_mem()). AS0 is live, so the new
     * mappings go in under a region lock, as panthor_vm_lock_region()
     * and panthor_vm_unlock_region() do.
     */
    m->protm_va = G610_M2_MVA_SUSPEND + round_up(m->suspend_size, 0x100000u);
    mcu_end = m->protm_size ? m->protm_va + round_up(m->protm_size, 4096) :
                              G610_M2_MVA_SUSPEND + round_up(m->suspend_size, 4096);
    lock = g610_lock_region(G610_M2_MVA_QIFACE, mcu_end - G610_M2_MVA_QIFACE);
    LOG(d, "As0LockAddr", lock);
    if (as_wait(d, 0)) {
        m2_fail(m, "m2: AS0 busy before LOCK");
        return -1;
    }
    wr64(d, AS_BASE(0) + AS_LOCKADDR, lock);
    if (as_cmd(d, 0, AS_COMMAND_LOCK)) {
        m2_fail(m, "m2: AS0 LOCK did not finish in 100 ms");
        return -1;
    }
    if (buf(m, &d->vm, G610_M2_MVA_QIFACE, 8192, rw_nc, &m->qiface) ||
        buf(m, &d->vm, G610_M2_MVA_SUSPEND, round_up(m->suspend_size, 4096),
            G610_PROT_READ | G610_PROT_WRITE | G610_PROT_NOEXEC | G610_PROT_CACHE, &m->suspend) ||
        (m->protm_size && buf(m, &d->vm, m->protm_va, round_up(m->protm_size, 4096),
            G610_PROT_READ | G610_PROT_WRITE | G610_PROT_NOEXEC | G610_PROT_CACHE, &m->protm))) {
        (void)as_cmd(d, 0, AS_COMMAND_UNLOCK);
        m2_fail(m, "m2: out of memory for the MCU-side buffers");
        return -1;
    }
    d->p->barrier(d->p->ctx);
    if (gpu_flush(d)) {
        (void)as_cmd(d, 0, AS_COMMAND_UNLOCK);
        m2_fail(m, "m2: cache flush under the AS0 lock did not complete");
        return -1;
    }
    if (as_cmd(d, 0, AS_COMMAND_UNLOCK)) {
        m2_fail(m, "m2: AS0 UNLOCK did not finish in 100 ms");
        return -1;
    }
    m->rb_in = (volatile u64 *)m->qiface.va;
    m->rb_out = (volatile const u64 *)((u8 *)m->qiface.va + 4096);
    LOG(d, "M2RingPa", m->ring.pa);
    LOG(d, "M2SyncPa", m->sync.pa);
    LOG(d, "M2FillPa", m->fill.pa);
    LOG(d, "M2QifacePa", m->qiface.pa);
    return 0;
}

/* panthor_mmu_as_enable() for AS1. */
static int do_as1(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;
    u32 base = AS_BASE(G610_M2_AS);
    u64 memattr = g610_mair_to_memattr(G610_S1_MAIR, 0);
    u64 transcfg = g610_transcfg(m->uvm.va_bits, 0);

    m2_step(m, G610_STEP_M2_AS1, "m2 as1: the user VM on AS1");
    LOG(d, "As1Transtab", m->uvm.pgd.pa);
    WR(d, MMU_INT_CLEAR, MMU_IRQ_AS(G610_M2_AS));
    WR(d, MMU_INT_MASK, RD(d, MMU_INT_MASK) | MMU_IRQ_AS(G610_M2_AS));
    if (as_wait(d, G610_M2_AS)) {
        m2_fail(m, "m2: AS1 busy before UPDATE");
        return -1;
    }
    wr64(d, base + AS_TRANSTAB, m->uvm.pgd.pa);
    wr64(d, base + AS_MEMATTR, memattr);
    wr64(d, base + AS_TRANSCFG, transcfg);
    m->as1_enabled = 1;
    if (as_cmd(d, G610_M2_AS, AS_COMMAND_UPDATE)) {
        m2_fail(m, "m2: AS1 UPDATE did not finish in 100 ms");
        return -1;
    }
    return 0;
}

static int do_start(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;
    u64 end;

    m2_step(m, G610_STEP_M2_CSG_START, "m2 start: program CS 0 and CSG 0, CSG_STATE_START");
    csg_prog(m);
    m->csg_live = 1;
    if (csg_request(m, CSG_STATE_START, 1, "CsgStart")) {
        LOG(d, "CsgStarted", 0);
        m2_fail(m, "m2: CSG START not acknowledged in 100 ms");
        return -1;
    }
    LOG(d, "CsgStarted", 1);
    LOG(d, "CsgStatusEpCurrent", m->csg_out[CSG_OUT_STATUS_EP_CURRENT]);

    /* The stream's own START is acknowledged with the group's doorbell. */
    end = NOW(d) + ACK_TIMEOUT_MS * 1000ull;
    while ((m->cs_out[CS_OUT_ACK] & CS_STATE_MASK) != CS_STATE_START) {
        (void)process_events(m);
        if (NOW(d) >= end) {
            LOG(d, "CsStarted", 0);
            log_cs_state(m);
            m2_fail(m, "m2: CS START not acknowledged in 100 ms");
            return -1;
        }
        (void)wait_irq(m, 1);
    }
    LOG(d, "CsStarted", 1);
    return 0;
}

/* copy_instrs_to_ringbuf() + the INSERT update and doorbell of queue_run_job(). */
static int submit(struct g610_m2 *m, const u64 *instrs, u32 n)
{
    struct g610_dev *d = m->d;
    u32 padded = round_up(n, 8), i;     /* whole 64-byte lines, for the prefetcher */
    u64 bytes = (u64)padded * 8, extract = m->rb_out[RB_OUT_EXTRACT];
    volatile u64 *ring = (volatile u64 *)m->ring.va;

    if (m->insert - extract + bytes > G610_M2_RING_SIZE) {
        LOG(d, "RingFull", m->insert - extract);
        return -1;
    }
    for (i = 0; i < padded; i++)
        ring[((m->insert / 8) + i) % (G610_M2_RING_SIZE / 8)] = i < n ? instrs[i] : g610_cs_nop();
    d->p->barrier(d->p->ctx);
    m->insert += bytes;
    m->rb_in[RB_IN_EXTRACT] = extract;
    m->rb_in[RB_IN_INSERT] = m->insert;
    d->p->barrier(d->p->ctx);
    WR(d, CSF_DOORBELL(G610_M2_DOORBELL), 1);
    return 0;
}

/*
 * Wait for the sync object to reach seqno. Completion is judged by the
 * memory; whether the CSG interrupt came with it is recorded apart, so a
 * miswired line shows up as such rather than as a hang.
 */
static int wait_seqno(struct g610_m2 *m, u64 seqno, const char *name)
{
    struct g610_dev *d = m->d;
    u64 t0 = NOW(d), end = t0 + JOB_TIMEOUT_MS * 1000ull;
    u32 irqs0 = m->csg_irqs, upd0 = m->sync_updates;
    char key[32];
    u32 i = 0;
    int ret = 0;

    for (;;) {
        if (process_events(m)) {
            ret = -2;
            break;
        }
        if (m->syncobj[0] >= seqno)
            break;
        if (NOW(d) >= end) {
            ret = -1;
            break;
        }
        (void)wait_irq(m, 1);
    }
    if (!ret && m->csg_irqs == irqs0) {
        /* The interrupt may trail the memory a little. */
        (void)wait_irq(m, 5);
        (void)process_events(m);
    }
    while (name[i] && i < 22) {
        key[i] = name[i];
        i++;
    }
    key[i] = 'U'; key[i + 1] = 's'; key[i + 2] = 0;
    LOG(d, key, NOW(d) - t0);
    key[i] = 'I'; key[i + 1] = 'r'; key[i + 2] = 'q'; key[i + 3] = 0;
    LOG(d, key, m->csg_irqs != irqs0);
    key[i] = 'S'; key[i + 1] = 'y'; key[i + 2] = 'n'; key[i + 3] = 'c'; key[i + 4] = 'U';
    key[i + 5] = 'p'; key[i + 6] = 'd'; key[i + 7] = 0;
    LOG(d, key, m->sync_updates - upd0);
    if (!ret && m->csg_irqs == irqs0)
        m->irq_missing = 1;
    if (ret) {
        log_cs_state(m);
        if (m->cs_fault_seen) {
            LOG(d, "CsFault", m->cs_fault);
            LOG(d, "CsFaultInfo", m->cs_fault_info);
        }
        if (m->cs_fatal_seen) {
            LOG(d, "CsFatal", m->cs_fatal);
            LOG(d, "CsFatalInfo", m->cs_fatal_info);
        }
        if (m->cs_oom)
            LOG(d, "CsTilerOom", 1);
        LOG(d, "CsgIdleEvents", m->csg_idles);
        LOG(d, "ProgressTimerEvents", m->progress_events);
    }
    return ret;
}

/* NOP, then the seqno: panthor's job epilogue, minus the CALL. */
static u32 emit_seqno(struct g610_m2 *m, u64 *s, u32 n)
{
    s[n++] = g610_cs_move48(G610_M2_REG_ADDR, G610_M2_UVA_SYNC);
    s[n++] = g610_cs_move48(G610_M2_REG_VAL, 1);
    s[n++] = g610_cs_wait(m->wait_all);
    s[n++] = g610_cs_sync_add64(G610_M2_REG_ADDR, G610_M2_REG_VAL, CS_SYNC_SCOPE_SYSTEM, 1, 0, 0);
    s[n++] = g610_cs_error_barrier();
    return n;
}

static int run_seqno_job(struct g610_m2 *m, u64 seqno, const char *name)
{
    u64 s[8];
    u32 n = 0;
    int r;

    s[n++] = g610_cs_nop();
    n = emit_seqno(m, s, n);
    if (submit(m, s, n)) {
        m2_fail(m, "m2: ring buffer full");
        return -1;
    }
    r = wait_seqno(m, seqno, name);
    if (r == -2) {
        m2_fail(m, "m2: the stream raised a CS fault or fatal error");
        return -1;
    }
    if (r) {
        m2_fail(m, "m2: the sync object did not reach the seqno in 500 ms");
        return -1;
    }
    return 0;
}

static int do_nop(struct g610_m2 *m)
{
    m2_step(m, G610_STEP_M2_NOP, "m2 nop: NOP + SYNC_ADD64 seqno 1");
    if (run_seqno_job(m, 1, "Nop")) {
        LOG(m->d, "StreamDone", 0);
        return -1;
    }
    LOG(m->d, "StreamDone", 1);
    LOG(m->d, "SyncSeqno", m->syncobj[0]);
    LOG(m->d, "SyncStatus", (u32)m->syncobj[1]);
    return 0;
}

/* The fill pattern; tests/g610-host has its own copy of the formula. */
static u32 fill_value(u32 i)
{
    return 0xc5f00000u | ((i & 0xff) << 8) | ((i * 7u + 0x5au) & 0xff);
}

static int do_fill(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;
    volatile const u32 *f = (volatile const u32 *)m->fill.va;
    u64 s[96];
    u32 n = 0, blk, i, bad = 0, first_bad = 0xffffffffu;
    int r;

    m2_step(m, G610_STEP_M2_FILL, "m2 fill: STORE_MULTIPLE 64 words, FLUSH_CACHE2, SYNC_ADD64 seqno 2");
    s[n++] = g610_cs_move48(G610_M2_REG_ADDR, G610_M2_UVA_FILL);
    for (blk = 0; blk < G610_M2_FILL_WORDS / 16; blk++) {
        for (i = 0; i < 16; i++)
            s[n++] = g610_cs_move32(i, fill_value(blk * 16 + i));
        s[n++] = g610_cs_store_multiple(0, G610_M2_REG_ADDR, 0xffff, (s16)(blk * 64));
        /* Stores are asynchronous: wait before the registers are reused. */
        s[n++] = g610_cs_wait(m->wait_all);
    }
    /* panthor's FLUSH_CACHE2.clean_inv_all, flush id 0 (unconditional), then WAIT on its slot. */
    s[n++] = g610_cs_move32(G610_M2_REG_FLUSH, 0);
    s[n++] = g610_cs_flush_cache2(CS_FLUSH_CLEAN_INV, CS_FLUSH_CLEAN_INV, CS_OTHER_FLUSH_INV,
                                  G610_M2_REG_FLUSH, 0, 0);
    s[n++] = g610_cs_wait(1);
    n = emit_seqno(m, s, n);
    if (submit(m, s, n)) {
        m2_fail(m, "m2: ring buffer full");
        return -1;
    }
    LOG(d, "FillInstrs", n);
    r = wait_seqno(m, 2, "Fill");
    if (r) {
        LOG(d, "FillOk", 0);
        m2_fail(m, r == -2 ? "m2: the fill stream raised a CS fault or fatal error" :
                             "m2: the fill stream did not reach seqno 2 in 500 ms");
        return -1;
    }
    for (i = 0; i < G610_M2_FILL_WORDS; i++)
        if (f[i] != fill_value(i)) {
            if (!bad)
                first_bad = i;
            bad++;
        }
    LOG(d, "FillWord0", f[0]);
    LOG(d, "FillWord1", f[1]);
    LOG(d, "FillWord63", f[63]);
    LOG(d, "FillWord64", f[64]);         /* past the end: still the canary */
    LOG(d, "FillBadWords", bad);
    if (bad)
        LOG(d, "FillFirstBad", first_bad);
    LOG(d, "RingExtract", m->rb_out[RB_OUT_EXTRACT]);
    if (bad || f[64] != G610_M2_CANARY) {
        LOG(d, "FillOk", 0);
        m2_fail(m, "m2: the filled buffer does not hold the stored values");
        return -1;
    }
    LOG(d, "FillOk", 1);
    LOG(d, "SyncSeqno", m->syncobj[0]);
    return 0;
}

static int do_suspend(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;

    m2_step(m, G610_STEP_M2_SUSPEND, "m2 suspend: CSG_STATE_SUSPEND");
    if (csg_request(m, CSG_STATE_SUSPEND, 0, "CsgSuspend")) {
        LOG(d, "CsgSuspended", 0);
        m2_fail(m, "m2: CSG SUSPEND not acknowledged in 100 ms");
        return -1;
    }
    LOG(d, "CsgSuspended", 1);
    LOG(d, "CsStatusBlockedReason", m->cs_out[CS_OUT_STATUS_BLOCKED_REASON]);
    LOG(d, "CsStatusCmdPtr", in64(m->cs_out, CS_OUT_STATUS_CMD_PTR));
    /* csg_slot_sync_state_locked(): leaving ACTIVE stops the stream slots. */
    update(m->cs_in, CS_IN_REQ, CS_STATE_STOP, CS_STATE_MASK);
    return 0;
}

static int do_resume(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;

    m2_step(m, G610_STEP_M2_RESUME, "m2 resume: CSG_STATE_RESUME, then SYNC_ADD64 seqno 3");
    csg_prog(m);
    if (csg_request(m, CSG_STATE_RESUME, 1, "CsgResume")) {
        LOG(d, "CsgResumed", 0);
        m2_fail(m, "m2: CSG RESUME not acknowledged in 100 ms");
        return -1;
    }
    LOG(d, "CsgResumed", 1);
    if (run_seqno_job(m, 3, "Resume")) {
        LOG(d, "ResumeStreamDone", 0);
        return -1;
    }
    LOG(d, "ResumeStreamDone", 1);
    LOG(d, "SyncSeqno", m->syncobj[0]);
    return 0;
}

static int terminate(struct g610_m2 *m)
{
    if (csg_request(m, CSG_STATE_TERMINATE, 0, "CsgTerminate"))
        return -1;
    update(m->cs_in, CS_IN_REQ, CS_STATE_STOP, CS_STATE_MASK);
    m->csg_live = 0;
    return 0;
}

static int do_terminate(struct g610_m2 *m)
{
    m2_step(m, G610_STEP_M2_TERMINATE, "m2 terminate: CSG_STATE_TERMINATE");
    if (terminate(m)) {
        LOG(m->d, "CsgTerminated", 0);
        m2_fail(m, "m2: CSG TERMINATE not acknowledged in 100 ms");
        return -1;
    }
    LOG(m->d, "CsgTerminated", 1);
    return 0;
}

int g610_m2_run(struct g610_m2 *m, struct g610_dev *d)
{
    memset(m, 0, sizeof(*m));
    m->d = d;
    LOG(d, "M2Result", G610_RESULT_NONE);
    if (!d->p || !d->glb_in || !d->mcu_started || d->stopped ||
        (d->result != G610_RESULT_OK && d->result != G610_RESULT_NO_IRQ)) {
        m->result = G610_RESULT_FAILED;
        MSG(d, "m2: M1 did not finish; not starting M2");
        LOG(d, "M2Result", m->result);
        return m->result;
    }

    if (do_setup(m) || do_as1(m) || do_start(m) || do_nop(m) || do_fill(m) ||
        do_suspend(m) || do_resume(m) || do_terminate(m))
        goto out;
    m2_step(m, G610_STEP_M2_DONE, "m2 done: streams ran, group suspended, resumed and terminated");
    m->result = m->irq_missing ? G610_RESULT_NO_IRQ : G610_RESULT_OK;
    if (m->irq_missing)
        MSG(d, "m2: streams completed, but a CSG interrupt was missing");
out:
    LOG(d, "CsgIrqCount", m->csg_irqs);
    LOG(d, "SyncUpdateEvents", m->sync_updates);
    LOG(d, "GlbIdleEvents", m->glb_idles);
    LOG(d, "M2Result", m->result);
    return m->result;
}

void g610_m2_stop(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;

    if (!d || !m->started)
        return;
    if (m->csg_live && d->glb_in && d->mcu_started) {
        if (terminate(m)) {
            /* g610_probe_stop() halts the MCU, and resets the GPU if it must. */
            LOG(d, "M2StopTerminateFailed", 1);
            MSG(d, "m2 stop: CSG TERMINATE not acknowledged; the MCU stop will end it");
        } else {
            LOG(d, "M2StopTerminated", 1);
        }
    }
    /* panthor_mmu_as_disable(). */
    if (m->as1_enabled) {
        u32 base = AS_BASE(G610_M2_AS);

        if (!as_wait(d, G610_M2_AS)) {
            wr64(d, base + AS_TRANSTAB, 0);
            wr64(d, base + AS_MEMATTR, 0);
            wr64(d, base + AS_TRANSCFG, AS_TRANSCFG_ADRMODE_UNMAPPED);
            if (!as_cmd(d, G610_M2_AS, AS_COMMAND_UPDATE)) {
                m->as1_enabled = 0;
                (void)gpu_flush(d);
            }
        }
        if (m->as1_enabled) {
            m->as1_stuck = 1;
            LOG(d, "As1Stuck", 1);
        }
    }
    WR(d, MMU_INT_MASK, RD(d, MMU_INT_MASK) & ~MMU_IRQ_AS(G610_M2_AS));
}

void g610_m2_free(struct g610_m2 *m)
{
    struct g610_dev *d = m->d;

    if (!d || !m->started)
        return;
    /* A soft reset in g610_probe_stop() turned AS1 off too. */
    if (d->gpu_quiet && (!m->as1_stuck || d->stop_reset)) {
        g610_vm_free(d->p, &m->uvm);
    } else {
        LOG(d, "M2LeakedMemory", 1);
    }
    m->started = 0;
    m->syncobj = 0;
    m->rb_in = 0;
    m->rb_out = 0;
}
