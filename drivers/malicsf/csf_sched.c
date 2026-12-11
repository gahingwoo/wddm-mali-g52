// SPDX-License-Identifier: GPL-2.0
/*
 * malicsf scheduling: fences and syncobjs, groups (one CSG slot each),
 * jobs in the KMD ring (panthor's prepare_job_instrs() sequence), and the
 * firmware events: sync updates, CS faults and fatal errors, TILER_OOM.
 * Written from panthor_sched.c and drm_syncobj.c's documented semantics.
 */
#include "csf.h"

#define CTX(d)                  ((d)->os->p.ctx)
#define CSG_ACK_TIMEOUT_US      100000u     /* panthor's csgs_upd_ctx_apply_locked() */
#define JOB_TIMEOUT_US          5000000ull  /* panthor's JOB_TIMEOUT_MS */
#define SUBMIT_WAIT_US          (10ull * 1000 * 1000)

/* ---------------------------------------------------------------- */
/* Fences                                                            */
/* ---------------------------------------------------------------- */

struct csf_fence *csf_fence_new(struct csf_dev *d)
{
    struct csf_fence *f = csf_zalloc(d, sizeof(*f));

    if (f)
        f->refs = 1;
    return f;
}

struct csf_fence *csf_fence_get(struct csf_fence *f)
{
    if (f)
        f->refs++;
    return f;
}

void csf_fence_put(struct csf_dev *d, struct csf_fence *f)
{
    u32 i;

    if (!f || --f->refs)
        return;
    for (i = 0; i < f->ndeps; i++)
        csf_fence_put(d, f->deps[i]);
    csf_free(d, f->deps);
    csf_free(d, f);
}

int csf_fence_done(struct csf_fence *f)
{
    u32 i;

    if (f->signalled)
        return 1;
    if (f->q)
        return f->q->completed >= f->seqno;
    for (i = 0; i < f->ndeps; i++)
        if (!csf_fence_done(f->deps[i]))
            return 0;
    return 1;
}

void csf_fence_signal(struct csf_dev *d, struct csf_fence *f, s32 error)
{
    if (f->signalled)
        return;
    f->signalled = 1;
    f->error = error;
    f->q = NULL;
    d->progress++;
}

/* The queue fences of fs that are not done (into out, if given), looking through
 * joins: a join only ever holds queue fences, so chains stay one deep. */
static u32 live_leaves(struct csf_fence **fs, u32 n, struct csf_fence **out)
{
    u32 i, k, m = 0;

    for (i = 0; i < n; i++) {
        struct csf_fence *f = fs[i];

        if (csf_fence_done(f))
            continue;
        if (f->q) {
            if (out)
                out[m] = f;
            m++;
            continue;
        }
        for (k = 0; k < f->ndeps; k++)
            if (!csf_fence_done(f->deps[k])) {
                if (out)
                    out[m] = f->deps[k];
                m++;
            }
    }
    return m;
}

/* A fence that is done when all of fs are. */
static struct csf_fence *fence_join(struct csf_dev *d, struct csf_fence **fs, u32 n)
{
    struct csf_fence *f;
    u32 i, live = live_leaves(fs, n, NULL);

    if (live == 1) {
        struct csf_fence *only = NULL;

        (void)live_leaves(fs, n, &only);
        return csf_fence_get(only);
    }
    f = csf_fence_new(d);
    if (!f)
        return NULL;
    if (!live) {
        csf_fence_signal(d, f, 0);
        return f;
    }
    f->deps = csf_zalloc(d, (usize)live * sizeof(*f->deps));
    if (!f->deps) {
        csf_free(d, f);
        return NULL;
    }
    f->ndeps = live_leaves(fs, n, f->deps);
    for (i = 0; i < f->ndeps; i++)
        csf_fence_get(f->deps[i]);
    return f;
}

static struct csf_fence *fence_signalled(struct csf_dev *d)
{
    struct csf_fence *f = csf_fence_new(d);

    if (f)
        csf_fence_signal(d, f, 0);
    return f;
}

/* ---------------------------------------------------------------- */
/* Syncobjs                                                          */
/* ---------------------------------------------------------------- */

struct csf_syncobj *csf_so_get(struct csf_file *f, u32 handle)
{
    return handle && handle <= f->nsos ? f->sos[handle - 1] : NULL;
}

/* Drop the leading points that have signalled (a chain signals in order). */
static void so_gc(struct csf_dev *d, struct csf_syncobj *so)
{
    u32 n = 0;

    while (n < so->npoints && csf_fence_done(so->points[n].fence)) {
        so->last_signalled = CSF_MAX(so->last_signalled, so->points[n].value);
        csf_fence_put(d, so->points[n].fence);
        n++;
    }
    if (n) {
        memmove(so->points, so->points + n, (usize)(so->npoints - n) * sizeof(*so->points));
        so->npoints -= n;
    }
}

struct csf_fence *csf_so_fence(struct csf_dev *d, struct csf_syncobj *so, u64 point)
{
    struct csf_fence **fs;
    struct csf_fence *r;
    u32 i, n = 0, end;

    if (!so)
        return NULL;
    so_gc(d, so);
    if (!point) {
        if (!so->npoints)
            return so->fence ? csf_fence_get(so->fence) : (so->last_signalled ? fence_signalled(d) : NULL);
        end = so->npoints;
    } else {
        if (point <= so->last_signalled)
            return fence_signalled(d);
        for (end = 0; end < so->npoints && so->points[end].value < point; end++)
            ;
        if (end == so->npoints)
            return NULL;        /* not submitted yet */
        end++;
    }
    /* dma_fence_chain: the node signals once it and every earlier one did. */
    fs = csf_zalloc(d, (usize)end * sizeof(*fs));
    if (!fs)
        return NULL;
    for (i = 0; i < end; i++)
        fs[n++] = so->points[i].fence;
    r = fence_join(d, fs, n);
    csf_free(d, fs);
    return r;
}

int csf_so_attach(struct csf_dev *d, struct csf_syncobj *so, u64 point, struct csf_fence *f)
{
    u32 i;

    if (!so || !f)
        return -MK_EINVAL;
    if (!point) {
        /* drm_syncobj_replace_fence(): the chain goes too. */
        for (i = 0; i < so->npoints; i++)
            csf_fence_put(d, so->points[i].fence);
        so->npoints = 0;
        csf_fence_put(d, so->fence);
        so->fence = csf_fence_get(f);
        return 0;
    }
    if (so->npoints == so->cap) {
        u32 nc = so->cap ? so->cap * 2 : 8;
        struct csf_point *np = csf_zalloc(d, (usize)nc * sizeof(*np));

        if (!np)
            return -MK_ENOMEM;
        if (so->npoints)
            memcpy(np, so->points, (usize)so->npoints * sizeof(*np));
        csf_free(d, so->points);
        so->points = np;
        so->cap = nc;
    }
    for (i = so->npoints; i > 0 && so->points[i - 1].value > point; i--)
        so->points[i] = so->points[i - 1];
    so->points[i].value = point;
    so->points[i].fence = csf_fence_get(f);
    so->npoints++;
    csf_fence_put(d, so->fence);
    so->fence = NULL;
    so_gc(d, so);
    return 0;
}

static void so_reset(struct csf_dev *d, struct csf_syncobj *so)
{
    u32 i;

    for (i = 0; i < so->npoints; i++)
        csf_fence_put(d, so->points[i].fence);
    so->npoints = 0;
    csf_fence_put(d, so->fence);
    so->fence = NULL;
}

static void so_destroy(struct csf_dev *d, struct csf_syncobj *so)
{
    so_reset(d, so);
    csf_free(d, so->points);
    csf_free(d, so);
}

static s32 so_create(struct csf_dev *d, struct csf_file *f, struct csf_syncobj_create *a)
{
    struct csf_syncobj *so;
    u32 h;

    if (a->flags & ~CSF_SYNCOBJ_CREATE_SIGNALED)
        return -MK_EINVAL;
    for (h = 0; h < f->nsos && f->sos[h]; h++)
        ;
    if (h == f->nsos) {
        u32 n = f->nsos ? f->nsos * 2 : 256;
        struct csf_syncobj **ns = csf_zalloc(d, (usize)n * sizeof(*ns));

        if (!ns)
            return -MK_ENOMEM;
        if (f->nsos)
            memcpy(ns, f->sos, (usize)f->nsos * sizeof(*ns));
        csf_free(d, f->sos);
        f->sos = ns;
        f->nsos = n;
    }
    so = csf_zalloc(d, sizeof(*so));
    if (!so)
        return -MK_ENOMEM;
    if (a->flags & CSF_SYNCOBJ_CREATE_SIGNALED) {
        so->fence = fence_signalled(d);
        if (!so->fence) {
            csf_free(d, so);
            return -MK_ENOMEM;
        }
    }
    f->sos[h] = so;
    a->handle = h + 1;
    return 0;
}

/* Every queue's newest fence that is not done: "everything so far". */
static struct csf_fence *fence_latest(struct csf_dev *d)
{
    struct csf_fence *fs[64], *r;
    struct csf_file *f;
    u32 n = 0, i, q;

    for (f = d->files; f; f = f->next)
        for (i = 0; i < CSF_FILE_GROUPS; i++) {
            struct csf_group *g = f->groups[i];

            for (q = 0; g && q < g->nqueues; q++)
                if (g->queues[q]->last && !csf_fence_done(g->queues[q]->last) && n < 64)
                    fs[n++] = g->queues[q]->last;
        }
    r = fence_join(d, fs, n);
    return r;
}

/* Wait on a set of handles: the logic of drm_syncobj_array_wait_timeout(). */
static s32 so_wait(struct csf_dev *d, struct csf_file *f, const u32 *hs, const u64 *pts, u32 count,
                   u32 flags, s64 timeout_ns, u32 *first)
{
    u64 end = 0;
    u32 i;

    if (!count || (flags & ~(CSF_WAIT_ALL | CSF_WAIT_FOR_SUBMIT | CSF_WAIT_AVAILABLE | CSF_WAIT_DEADLINE)))
        return -MK_EINVAL;
    if (timeout_ns != MALIKM_TIMEOUT_INFINITE)
        end = csf_now_us(d) + (timeout_ns > 0 ? ((u64)timeout_ns + 999) / 1000 : 0);
    /* Without WAIT_FOR_SUBMIT, a point with no fence is an error now. */
    if (!(flags & CSF_WAIT_FOR_SUBMIT))
        for (i = 0; i < count; i++) {
            struct csf_fence *fe = csf_so_fence(d, csf_so_get(f, hs[i]), pts ? pts[i] : 0);

            if (!fe)
                return -MK_EINVAL;
            csf_fence_put(d, fe);
        }
    for (;;) {
        u32 ready = 0, fs = ~0u;

        csf_service(d);
        for (i = 0; i < count; i++) {
            struct csf_syncobj *so = csf_so_get(f, hs[i]);
            struct csf_fence *fe;

            if (!so)
                return -MK_EINVAL;
            fe = csf_so_fence(d, so, pts ? pts[i] : 0);
            if (fe && ((flags & CSF_WAIT_AVAILABLE) || csf_fence_done(fe))) {
                ready++;
                if (fs == ~0u)
                    fs = i;
            }
            csf_fence_put(d, fe);
        }
        if ((flags & CSF_WAIT_ALL) ? ready == count : ready > 0) {
            *first = fs;
            return 0;
        }
        if (timeout_ns != MALIKM_TIMEOUT_INFINITE && csf_now_us(d) >= end)
            return -MK_ETIME;
        d->os->unlock(CTX(d));
        d->os->wait(CTX(d), 2000);
        d->os->lock(CTX(d));
    }
}

s32 csf_syncobj_ioctl(struct csf_dev *d, struct csf_file *f, u32 nr, u8 *b, usize len)
{
    switch (nr) {
    case MALIKM_NR_SYNCOBJ_CREATE:
        if (len < sizeof(struct csf_syncobj_create))
            return -MK_EINVAL;
        return so_create(d, f, (struct csf_syncobj_create *)b);
    case MALIKM_NR_SYNCOBJ_DESTROY: {
        struct csf_syncobj *so;
        u32 h;

        if (len < sizeof(struct csf_syncobj_destroy))
            return -MK_EINVAL;
        h = ((struct csf_syncobj_destroy *)b)->handle;
        so = csf_so_get(f, h);
        if (!so)
            return -MK_EINVAL;
        f->sos[h - 1] = NULL;
        so_destroy(d, so);
        return 0;
    }
    case MALIKM_NR_SYNCOBJ_WAIT: {
        struct csf_syncobj_wait *a = (struct csf_syncobj_wait *)b;

        if (len < sizeof(*a) || !csf_in_buf(len, a->handles, a->count_handles, 4))
            return -MK_EINVAL;
        return so_wait(d, f, (const u32 *)(b + a->handles), NULL, a->count_handles, a->flags,
                       a->timeout_nsec, &a->first_signaled);
    }
    case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT: {
        struct csf_syncobj_timeline_wait *a = (struct csf_syncobj_timeline_wait *)b;

        if (len < sizeof(*a) || !csf_in_buf(len, a->handles, a->count_handles, 4) ||
            !csf_in_buf(len, a->points, a->count_handles, 8))
            return -MK_EINVAL;
        return so_wait(d, f, (const u32 *)(b + a->handles), (const u64 *)(b + a->points),
                       a->count_handles, a->flags, a->timeout_nsec, &a->first_signaled);
    }
    case MALIKM_NR_SYNCOBJ_RESET:
    case MALIKM_NR_SYNCOBJ_SIGNAL: {
        struct csf_syncobj_array *a = (struct csf_syncobj_array *)b;
        const u32 *hs;
        u32 i;

        if (len < sizeof(*a) || !csf_in_buf(len, a->handles, a->count_handles, 4))
            return -MK_EINVAL;
        hs = (const u32 *)(b + a->handles);
        for (i = 0; i < a->count_handles; i++)
            if (!csf_so_get(f, hs[i]))
                return -MK_EINVAL;
        for (i = 0; i < a->count_handles; i++) {
            struct csf_syncobj *so = csf_so_get(f, hs[i]);

            if (nr == MALIKM_NR_SYNCOBJ_RESET) {
                so_reset(d, so);
            } else {
                struct csf_fence *fe = fence_signalled(d);

                if (!fe)
                    return -MK_ENOMEM;
                (void)csf_so_attach(d, so, 0, fe);
                csf_fence_put(d, fe);
            }
        }
        return 0;
    }
    case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL:
    case MALIKM_NR_SYNCOBJ_QUERY: {
        struct csf_syncobj_timeline_array *a = (struct csf_syncobj_timeline_array *)b;
        const u32 *hs;
        u64 *pts;
        u32 i;

        if (len < sizeof(*a) || !csf_in_buf(len, a->handles, a->count_handles, 4) ||
            !csf_in_buf(len, a->points, a->count_handles, 8))
            return -MK_EINVAL;
        hs = (const u32 *)(b + a->handles);
        pts = (u64 *)(b + a->points);
        for (i = 0; i < a->count_handles; i++)
            if (!csf_so_get(f, hs[i]))
                return -MK_EINVAL;
        if (nr == MALIKM_NR_SYNCOBJ_QUERY)
            csf_service(d);
        for (i = 0; i < a->count_handles; i++) {
            struct csf_syncobj *so = csf_so_get(f, hs[i]);

            if (nr == MALIKM_NR_SYNCOBJ_QUERY) {
                so_gc(d, so);
                if ((a->flags & CSF_QUERY_LAST_SUBMITTED) && so->npoints)
                    pts[i] = so->points[so->npoints - 1].value;
                else
                    pts[i] = so->last_signalled;
            } else {
                struct csf_fence *fe = fence_signalled(d);

                if (!fe)
                    return -MK_ENOMEM;
                (void)csf_so_attach(d, so, pts[i], fe);
                csf_fence_put(d, fe);
            }
        }
        return 0;
    }
    case MALIKM_NR_SYNCOBJ_TRANSFER: {
        struct csf_syncobj_transfer *a = (struct csf_syncobj_transfer *)b;
        struct csf_syncobj *src, *dst;
        struct csf_fence *fe;
        u64 end;
        s32 r;

        if (len < sizeof(*a))
            return -MK_EINVAL;
        src = csf_so_get(f, a->src_handle);
        dst = csf_so_get(f, a->dst_handle);
        if (!src || !dst)
            return -MK_EINVAL;
        fe = csf_so_fence(d, src, a->src_point);
        end = csf_now_us(d) + SUBMIT_WAIT_US;
        while (!fe && (a->flags & CSF_WAIT_FOR_SUBMIT) && csf_now_us(d) < end) {
            d->os->unlock(CTX(d));
            d->os->wait(CTX(d), 2000);
            d->os->lock(CTX(d));
            src = csf_so_get(f, a->src_handle);
            dst = csf_so_get(f, a->dst_handle);
            if (!src || !dst)
                return -MK_EINVAL;
            fe = csf_so_fence(d, src, a->src_point);
        }
        if (!fe)
            return -MK_EINVAL;
        r = csf_so_attach(d, dst, a->dst_point, fe);
        csf_fence_put(d, fe);
        return r;
    }
    case MALIKM_NR_SYNCOBJ_EXPORT_SEQ: {
        MALIKM_SYNCOBJ_SEQ *q = (MALIKM_SYNCOBJ_SEQ *)b;
        struct csf_fence *fe;
        u32 slot;

        if (len < sizeof(*q))
            return -MK_EINVAL;
        fe = csf_so_fence(d, csf_so_get(f, q->Handle), 0);
        if (!fe)
            return -MK_EINVAL;      /* no fence to export, as on Linux */
        if (csf_fence_done(fe)) {
            q->Seq = 0;
            csf_fence_put(d, fe);
            return 0;
        }
        q->Seq = ++d->export_next;
        slot = (u32)(q->Seq % CSF_EXPORTS);
        csf_fence_put(d, d->exports[slot]);
        d->exports[slot] = fe;
        d->export_ids[slot] = q->Seq;
        return 0;
    }
    case MALIKM_NR_SYNCOBJ_IMPORT_SEQ: {
        MALIKM_SYNCOBJ_SEQ *q = (MALIKM_SYNCOBJ_SEQ *)b;
        struct csf_syncobj *so;
        struct csf_fence *fe;
        u32 slot;
        s32 r;

        if (len < sizeof(*q))
            return -MK_EINVAL;
        so = csf_so_get(f, q->Handle);
        if (!so)
            return -MK_EINVAL;
        slot = (u32)(q->Seq % CSF_EXPORTS);
        if (q->Seq == 0)
            fe = fence_signalled(d);
        else if (q->Seq != MALIKM_SEQ_LATEST && d->export_ids[slot] == q->Seq && d->exports[slot])
            fe = csf_fence_get(d->exports[slot]);
        else
            fe = fence_latest(d);   /* a number we no longer know: everything so far */
        if (!fe)
            return -MK_ENOMEM;
        r = csf_so_attach(d, so, 0, fe);
        csf_fence_put(d, fe);
        return r;
    }
    default:
        return -MK_ENOSYS;
    }
}

/* ---------------------------------------------------------------- */
/* Firmware interface helpers (panthor_fw.h)                         */
/* ---------------------------------------------------------------- */

static void toggle(volatile u32 *in, u32 in_idx, volatile const u32 *out, u32 out_idx, u32 mask)
{
    u32 cur = in[in_idx], ack = out[out_idx];

    in[in_idx] = ((ack ^ mask) & mask) | (cur & ~mask);
}

static void update(volatile u32 *in, u32 idx, u32 val, u32 mask)
{
    in[idx] = (in[idx] & ~mask) | (val & mask);
}

static void set64(volatile u32 *p, u32 idx, u64 v)
{
    p[idx] = (u32)v;
    p[idx + 1] = (u32)(v >> 32);
}

static u64 get64(volatile const u32 *p, u32 idx)
{
    return p[idx] | ((u64)p[idx + 1] << 32);
}

/* panthor_fw_ring_csg_doorbells(). */
static void ring_csg_doorbell(struct csf_dev *d, u32 slot)
{
    toggle(d->g.glb_in, GLB_IN_DOORBELL_REQ, d->g.glb_out, GLB_OUT_DOORBELL_ACK, 1u << slot);
    d->os->p.barrier(CTX(d));
    csf_wr(d, CSF_DOORBELL(0), 1);
}

/* Wait for the CSG to acknowledge mask; 0 or -1. */
static int csg_wait(struct csf_dev *d, u32 slot, u32 mask)
{
    struct csf_slot *s = &d->slots[slot];
    u64 end = csf_now_us(d) + CSG_ACK_TIMEOUT_US;

    for (;;) {
        if (!((s->csg_in[CSG_IN_REQ] ^ s->csg_out[CSG_OUT_ACK]) & mask))
            return 0;
        if (csf_now_us(d) >= end)
            return -1;
        (void)d->os->p.wait_job_irq(CTX(d), 1u << slot, 1);
    }
}

/* A CSG state request (TERMINATE, START, ...) and its ack. */
static int csg_request(struct csf_dev *d, u32 slot, u32 state, int endpoint)
{
    struct csf_slot *s = &d->slots[slot];
    u32 mask = CSG_STATE_MASK, val = state;

    if (endpoint) {
        mask |= CSG_ENDPOINT_CONFIG;
        val |= s->csg_out[CSG_OUT_ACK] ^ CSG_ENDPOINT_CONFIG;
    }
    update(s->csg_in, CSG_IN_REQ, val, mask);
    ring_csg_doorbell(d, slot);
    if (csg_wait(d, slot, mask))
        return -1;
    return (s->csg_out[CSG_OUT_ACK] & CSG_STATE_MASK) == state ? 0 : -1;
}

static u32 popcount64(u64 x)
{
    u32 n = 0;

    for (; x; x &= x - 1)
        n++;
    return n;
}

/* cs_slot_prog_locked() and csg_slot_prog_locked(), then START. */
static int group_start(struct csf_dev *d, struct csf_group *g, u32 slot)
{
    struct csf_slot *s = &d->slots[slot];
    u32 prio = (u32)g->priority * 4 + 3, ep, q, cs_mask = 0;
    u64 end;

    for (q = 0; q < g->nqueues; q++) {
        struct csf_queue *qu = g->queues[q];
        volatile u32 *in = s->cs_in[q];

        qu->cs_in = in;
        qu->cs_out = s->cs_out[q];
        qu->rb_in[RB_IN_EXTRACT] = qu->rb_out[RB_OUT_EXTRACT];
        set64(in, CS_IN_RINGBUF_BASE, qu->ring_va);
        in[CS_IN_RINGBUF_SIZE] = qu->ring_size;
        set64(in, CS_IN_RINGBUF_INPUT, qu->iface_mcu_va);
        set64(in, CS_IN_RINGBUF_OUTPUT, (u64)qu->iface_mcu_va + 4096);
        set64(in, CS_IN_HEAP_START, 0);
        set64(in, CS_IN_HEAP_END, 0);
        in[CS_IN_CONFIG] = CS_CONFIG_PRIORITY(qu->priority) | CS_CONFIG_DOORBELL(slot + 1);
        in[CS_IN_ACK_IRQ_MASK] = 0xffffffffu;
        update(in, CS_IN_REQ, CS_IDLE_SYNC_WAIT | CS_IDLE_EMPTY | CS_STATE_START,
               CS_IDLE_SYNC_WAIT | CS_IDLE_EMPTY | CS_STATE_MASK);
        cs_mask |= 1u << q;
    }
    ep = CSG_EP_REQ_COMPUTE(g->max_compute) | CSG_EP_REQ_FRAGMENT(g->max_fragment) |
         CSG_EP_REQ_TILER(g->max_tiler) | CSG_EP_REQ_PRIORITY(prio);
    set64(s->csg_in, CSG_IN_ALLOW_COMPUTE, g->compute_mask);
    set64(s->csg_in, CSG_IN_ALLOW_FRAGMENT, g->fragment_mask);
    s->csg_in[CSG_IN_ALLOW_OTHER] = (u32)g->tiler_mask;
    if (d->g.glb.version >= CSF_IFACE_VERSION(4, 0, 0))
        set64(s->csg_in, CSG_IN_ENDPOINT_REQ2, ep);
    else
        s->csg_in[CSG_IN_ENDPOINT_REQ] = ep;
    s->csg_in[CSG_IN_CONFIG] = (u32)g->vm->as;
    set64(s->csg_in, CSG_IN_SUSPEND_BUF, g->suspend_mcu_va);
    set64(s->csg_in, CSG_IN_PROTM_SUSPEND_BUF, g->protm.size ? g->protm_mcu_va : 0);
    s->csg_in[CSG_IN_ACK_IRQ_MASK] = 0xffffffffu;
    toggle(s->csg_in, CSG_IN_DOORBELL_REQ, s->csg_out, CSG_OUT_DOORBELL_ACK, cs_mask);
    if (csg_request(d, slot, CSG_STATE_START, 1))
        return -1;

    /* Each stream's START is acknowledged with the group's doorbell. */
    end = csf_now_us(d) + CSG_ACK_TIMEOUT_US;
    for (q = 0; q < g->nqueues; q++)
        while ((s->cs_out[q][CS_OUT_ACK] & CS_STATE_MASK) != CS_STATE_START) {
            if (csf_now_us(d) >= end)
                return -1;
            (void)d->os->p.wait_job_irq(CTX(d), 1u << slot, 1);
        }
    return 0;
}

/* TERMINATE, then the streams are stopped. -1 if the firmware never acked. */
static int group_terminate(struct csf_dev *d, struct csf_group *g)
{
    struct csf_slot *s;
    u32 q;
    int ret;

    if (g->slot < 0)
        return 0;
    s = &d->slots[g->slot];
    if (d->gone) {
        /* The MCU is stopped: nothing runs any more. */
        s->g = NULL;
        g->slot = -1;
        csf_vm_as_put(d, g->vm);
        return 0;
    }
    ret = csg_request(d, (u32)g->slot, CSG_STATE_TERMINATE, 0);
    for (q = 0; q < g->nqueues; q++)
        update(s->cs_in[q], CS_IN_REQ, CS_STATE_STOP, CS_STATE_MASK);
    if (ret) {
        csf_log(d, "CsgTerminateTimeouts", (u32)g->slot);
        csf_msg(d, "malicsf: CSG TERMINATE not acknowledged; the slot is kept out of use");
        return -1;
    }
    s->g = NULL;
    g->slot = -1;
    csf_vm_as_put(d, g->vm);
    return 0;
}

/* ---------------------------------------------------------------- */
/* Groups                                                            */
/* ---------------------------------------------------------------- */

static void job_free(struct csf_dev *d, struct csf_job *j)
{
    u32 i;

    for (i = 0; i < j->ndeps; i++)
        csf_fence_put(d, j->deps[i]);
    csf_free(d, j->deps);
    csf_fence_put(d, j->done);
    csf_free(d, j);
}

static void queue_fail_all(struct csf_dev *d, struct csf_queue *q, s32 error)
{
    struct csf_job *j;

    while (q->running) {
        j = q->running;
        q->running = j->next;
        csf_fence_signal(d, j->done, error);
        d->jobs_failed++;
        job_free(d, j);
    }
    q->running_tail = NULL;
    while (q->pending) {
        j = q->pending;
        q->pending = j->next;
        if (j->seqno)
            csf_fence_signal(d, j->done, error);
        d->jobs_failed++;
        job_free(d, j);
    }
    q->pending_tail = NULL;
}

/* End a group: every job fails, the CSG is terminated and its slot and
 * address space go back. Its memory stays until GROUP_DESTROY. */
void csf_group_kill(struct csf_dev *d, struct csf_group *g, u32 state, s32 error)
{
    u32 q;

    if (state) {
        if (g->state & (CSF_GROUP_STATE_FATAL_FAULT | CSF_GROUP_STATE_TIMEDOUT)) {
            g->state |= state;
            return;
        }
        g->state |= state;
        d->groups_killed++;
        csf_log(d, "CsfGroupsKilled", d->groups_killed);
        csf_log(d, "CsfLastKillState", state);
    }
    for (q = 0; q < g->nqueues; q++)
        queue_fail_all(d, g->queues[q], error);
    if (g->slot >= 0)
        (void)group_terminate(d, g);
    d->progress++;
    d->os->wake(CTX(d));
}

static void queue_free(struct csf_dev *d, struct csf_group *g, struct csf_queue *q, int leak)
{
    if (!leak) {
        if (q->ring_va)
            csf_vm_kunmap(d, g->vm, q->ring_va, q->ring.size);
        if (q->ring.size)
            d->os->mem_free(CTX(d), &q->ring);
        if (q->iface_mcu_va)
            csf_mcu_unmap(d, q->iface_mcu_va, q->iface.size);
        if (q->iface.size)
            d->os->mem_free(CTX(d), &q->iface);
    }
    csf_fence_put(d, q->last);
    csf_free(d, q);
}

static void group_free(struct csf_dev *d, struct csf_group *g)
{
    u32 q;

    if (g->slot >= 0) {
        /* Never terminated: the GPU may still use all of it, and the slot
         * keeps pointing here. Leak it rather than hand it back. */
        g->destroyed = 1;
        csf_log(d, "CsfGroupMemoryLeaked", 1);
        return;
    }

    for (q = 0; q < g->nqueues; q++)
        if (g->queues[q])
            queue_free(d, g, g->queues[q], 0);
    {
        if (g->syncobjs_va)
            csf_vm_kunmap(d, g->vm, g->syncobjs_va, g->syncobjs.size);
        if (g->syncobjs.size)
            d->os->mem_free(CTX(d), &g->syncobjs);
        if (g->suspend_mcu_va)
            csf_mcu_unmap(d, g->suspend_mcu_va, g->suspend.size);
        if (g->suspend.size)
            d->os->mem_free(CTX(d), &g->suspend);
        if (g->protm_mcu_va)
            csf_mcu_unmap(d, g->protm_mcu_va, g->protm.size);
        if (g->protm.size)
            d->os->mem_free(CTX(d), &g->protm);
    }
    csf_vm_put(d, g->vm);
    csf_free(d, g);
}

static u64 page_round(u64 x)
{
    return (x + 4095) & ~4095ull;
}

s32 csf_group_create(struct csf_dev *d, struct csf_file *f, u8 *b, usize len)
{
    struct csf_group_create_args *a = (struct csf_group_create_args *)b;
    const u32 rw_nc = G610_PROT_READ | G610_PROT_WRITE | G610_PROT_NOEXEC;
    struct csf_vm *vm;
    struct csf_group *g;
    u32 i, h, slot;
    int ret;

    if (len < sizeof(*a) || a->pad)
        return -MK_EINVAL;
    vm = csf_vm_get(f, a->vm_id);
    if (!vm || vm->unusable)
        return -MK_EINVAL;
    if (!a->queues.count || a->queues.count > d->cs_count ||
        a->queues.stride < sizeof(struct csf_queue_create) ||
        !csf_in_buf(len, a->queues.array, a->queues.count, a->queues.stride))
        return -MK_EINVAL;
    if (a->priority > 1)        /* LOW and MEDIUM, as GROUP_PRIORITIES_INFO says */
        return -MK_EINVAL;
    if ((a->compute_core_mask & ~d->info.shader_present) || (a->fragment_core_mask & ~d->info.shader_present) ||
        (a->tiler_core_mask & ~d->info.tiler_present) ||
        popcount64(a->compute_core_mask) < a->max_compute_cores ||
        popcount64(a->fragment_core_mask) < a->max_fragment_cores ||
        popcount64(a->tiler_core_mask) < a->max_tiler_cores)
        return -MK_EINVAL;
    for (i = 0; i < a->queues.count; i++) {
        const struct csf_queue_create *qc =
            (const struct csf_queue_create *)(b + a->queues.array + (usize)i * a->queues.stride);
        u32 rb = qc->ringbuf_size;

        if (qc->priority > 15 || qc->pad[0] || qc->pad[1] || qc->pad[2] ||
            rb < 4096 || rb > 65536 || (rb & (rb - 1)))
            return -MK_EINVAL;
    }
    for (h = 0; h < CSF_FILE_GROUPS && f->groups[h]; h++)
        ;
    if (h == CSF_FILE_GROUPS)
        return -MK_ENOSPC;
    for (slot = 0; slot < d->csg_count && d->slots[slot].g; slot++)
        ;
    if (slot == d->csg_count)
        return -MK_EBUSY;       /* one CSG per group, no rotation in M3 */

    g = csf_zalloc(d, sizeof(*g));
    if (!g)
        return -MK_ENOMEM;
    g->handle = h + 1;
    g->f = f;
    g->vm = vm;
    vm->refs++;
    g->slot = -1;
    g->priority = a->priority;
    g->compute_mask = a->compute_core_mask;
    g->fragment_mask = a->fragment_core_mask;
    g->tiler_mask = a->tiler_core_mask;
    g->max_compute = a->max_compute_cores;
    g->max_fragment = a->max_fragment_cores;
    g->max_tiler = a->max_tiler_cores;

    ret = -MK_ENOMEM;
    /* struct panthor_syncobj_64b per queue: seqno, status. */
    if (d->os->mem_alloc(CTX(d), page_round((u64)a->queues.count * 16), 0, &g->syncobjs) ||
        csf_vm_kmap(d, vm, &g->syncobjs, CSF_BIND_MAP_NOEXEC | CSF_BIND_MAP_UNCACHED, &g->syncobjs_va))
        goto fail;
    if (d->os->mem_alloc(CTX(d), page_round(d->suspend_size), 0, &g->suspend) ||
        csf_mcu_map(d, &g->suspend, rw_nc | G610_PROT_CACHE, &g->suspend_mcu_va))
        goto fail;
    if (d->protm_size &&
        (d->os->mem_alloc(CTX(d), page_round(d->protm_size), 0, &g->protm) ||
         csf_mcu_map(d, &g->protm, rw_nc | G610_PROT_CACHE, &g->protm_mcu_va)))
        goto fail;
    for (i = 0; i < a->queues.count; i++) {
        const struct csf_queue_create *qc =
            (const struct csf_queue_create *)(b + a->queues.array + (usize)i * a->queues.stride);
        struct csf_queue *q = csf_zalloc(d, sizeof(*q));

        if (!q)
            goto fail;
        g->queues[i] = q;
        g->nqueues = i + 1;
        q->g = g;
        q->index = i;
        q->priority = qc->priority;
        q->ring_size = qc->ringbuf_size;
        /* The ring in the group's VM, uncached; its interface in the MCU's. */
        if (d->os->mem_alloc(CTX(d), q->ring_size, 0, &q->ring) ||
            csf_vm_kmap(d, vm, &q->ring, CSF_BIND_MAP_NOEXEC | CSF_BIND_MAP_UNCACHED, &q->ring_va))
            goto fail;
        if (d->os->mem_alloc(CTX(d), 8192, 0, &q->iface) ||
            csf_mcu_map(d, &q->iface, rw_nc, &q->iface_mcu_va))
            goto fail;
        q->rb_in = (volatile u64 *)q->iface.kva;
        q->rb_out = (volatile const u64 *)((u8 *)q->iface.kva + 4096);
    }

    ret = csf_vm_as_get(d, vm);
    if (ret)
        goto fail;
    d->slots[slot].g = g;
    g->slot = (int)slot;
    if (group_start(d, g, slot)) {
        csf_log(d, "CsfGroupStartFailed", slot);
        (void)group_terminate(d, g);
        if (g->slot >= 0) {
            /* Never acknowledged: keep it all out of use. */
            f->groups[h] = NULL;
            return -MK_EIO;
        }
        ret = -MK_EIO;
        goto fail;
    }
    f->groups[h] = g;
    a->group_handle = g->handle;
    return 0;

fail:
    group_free(d, g);
    return ret;
}

s32 csf_group_destroy(struct csf_dev *d, struct csf_file *f, u32 handle)
{
    struct csf_group *g;

    if (!handle || handle > CSF_FILE_GROUPS || !f->groups[handle - 1])
        return -MK_EINVAL;
    g = f->groups[handle - 1];
    f->groups[handle - 1] = NULL;
    g->destroyed = 1;
    csf_group_kill(d, g, 0, -MK_ECANCELED);
    group_free(d, g);
    return 0;
}

s32 csf_group_get_state(struct csf_dev *d, struct csf_file *f, u8 *b)
{
    struct csf_group_get_state_args *a = (struct csf_group_get_state_args *)b;
    struct csf_group *g;

    if (!a->group_handle || a->group_handle > CSF_FILE_GROUPS || !f->groups[a->group_handle - 1])
        return -MK_EINVAL;
    g = f->groups[a->group_handle - 1];
    csf_service(d);
    a->state = g->state;
    a->fatal_queues = g->fatal_queues;
    a->pad = 0;
    return 0;
}

/* ---------------------------------------------------------------- */
/* Jobs                                                              */
/* ---------------------------------------------------------------- */

static int group_alive(const struct csf_group *g)
{
    return g->slot >= 0 && !(g->state & (CSF_GROUP_STATE_FATAL_FAULT | CSF_GROUP_STATE_TIMEDOUT));
}

/* A sync op of a submission: does the syncobj exist, is the op sane. */
static int sync_op_ok(struct csf_file *f, const struct csf_sync_op *s)
{
    u32 type = s->flags & CSF_SYNC_OP_TYPE_MASK;

    return csf_so_get(f, s->handle) && type <= CSF_SYNC_OP_TIMELINE &&
           !(s->flags & ~(CSF_SYNC_OP_TYPE_MASK | CSF_SYNC_OP_SIGNAL)) &&
           !(type == CSF_SYNC_OP_SYNCOBJ && s->timeline_value);
}

static u64 sync_point(const struct csf_sync_op *s)
{
    return (s->flags & CSF_SYNC_OP_TYPE_MASK) == CSF_SYNC_OP_TIMELINE ? s->timeline_value : 0;
}

/* Was (handle, point) signalled by one of the first n submissions? */
static int signalled_earlier(const u8 *b, const struct csf_group_submit_args *a, u32 n,
                             const struct csf_sync_op *w)
{
    u32 i, k;

    for (i = 0; i < n; i++) {
        const struct csf_queue_submit *qs =
            (const struct csf_queue_submit *)(b + a->queue_submits.array + (usize)i * a->queue_submits.stride);

        for (k = 0; k < qs->syncs.count; k++) {
            const struct csf_sync_op *s =
                (const struct csf_sync_op *)(b + qs->syncs.array + (usize)k * qs->syncs.stride);

            if ((s->flags & CSF_SYNC_OP_SIGNAL) && s->handle == w->handle && sync_point(s) >= sync_point(w))
                return 1;
        }
    }
    return 0;
}

s32 csf_group_submit(struct csf_dev *d, struct csf_file *f, u8 *b, usize len)
{
    struct csf_group_submit_args *a = (struct csf_group_submit_args *)b;
    struct csf_group *g;
    u32 i, k;

    if (len < sizeof(*a) || a->pad)
        return -MK_EINVAL;
    if (!a->group_handle || a->group_handle > CSF_FILE_GROUPS || !f->groups[a->group_handle - 1])
        return -MK_EINVAL;
    g = f->groups[a->group_handle - 1];
    if (!group_alive(g))
        return -MK_EINVAL;      /* panthor_job_create(): group_can_run() */
    if (a->queue_submits.count &&
        (a->queue_submits.stride < sizeof(struct csf_queue_submit) ||
         !csf_in_buf(len, a->queue_submits.array, a->queue_submits.count, a->queue_submits.stride)))
        return -MK_EINVAL;

    /* All of it is checked before any of it is done. */
    for (i = 0; i < a->queue_submits.count; i++) {
        const struct csf_queue_submit *qs =
            (const struct csf_queue_submit *)(b + a->queue_submits.array + (usize)i * a->queue_submits.stride);

        if (qs->pad || qs->queue_index >= g->nqueues || (qs->stream_size == 0) != (qs->stream_addr == 0) ||
            (qs->stream_addr & 63) || (qs->stream_size & 7) || (qs->latest_flush & 0x7f000000u))
            return -MK_EINVAL;
        if (qs->syncs.count && (qs->syncs.stride < sizeof(struct csf_sync_op) ||
                                !csf_in_buf(len, qs->syncs.array, qs->syncs.count, qs->syncs.stride)))
            return -MK_EINVAL;
        for (k = 0; k < qs->syncs.count; k++) {
            const struct csf_sync_op *s =
                (const struct csf_sync_op *)(b + qs->syncs.array + (usize)k * qs->syncs.stride);
            struct csf_fence *fe;

            if (!sync_op_ok(f, s))
                return -MK_EINVAL;
            if (s->flags & CSF_SYNC_OP_SIGNAL)
                continue;
            fe = csf_so_fence(d, csf_so_get(f, s->handle), sync_point(s));
            if (!fe && !signalled_earlier(b, a, i, s))
                return -MK_EINVAL;      /* nothing will ever signal it */
            csf_fence_put(d, fe);
        }
    }

    for (i = 0; i < a->queue_submits.count; i++) {
        const struct csf_queue_submit *qs =
            (const struct csf_queue_submit *)(b + a->queue_submits.array + (usize)i * a->queue_submits.stride);
        struct csf_queue *q = g->queues[qs->queue_index];
        struct csf_job *j = csf_zalloc(d, sizeof(*j));
        u32 nw = 0;

        if (!j)
            return -MK_ENOMEM;
        for (k = 0; k < qs->syncs.count; k++)
            if (!(((const struct csf_sync_op *)(b + qs->syncs.array + (usize)k * qs->syncs.stride))->flags &
                  CSF_SYNC_OP_SIGNAL))
                nw++;
        j->deps = csf_zalloc(d, (usize)(nw + 1) * sizeof(*j->deps));
        if (!j->deps) {
            csf_free(d, j);
            return -MK_ENOMEM;
        }
        for (k = 0; k < qs->syncs.count; k++) {
            const struct csf_sync_op *s =
                (const struct csf_sync_op *)(b + qs->syncs.array + (usize)k * qs->syncs.stride);

            if (!(s->flags & CSF_SYNC_OP_SIGNAL)) {
                struct csf_fence *fe = csf_so_fence(d, csf_so_get(f, s->handle), sync_point(s));

                if (fe)
                    j->deps[j->ndeps++] = fe;
            }
        }
        j->stream_addr = qs->stream_addr;
        j->stream_size = qs->stream_size;
        j->latest_flush = qs->latest_flush;
        if (qs->stream_size) {
            j->done = csf_fence_new(d);
            if (j->done) {
                j->seqno = ++q->submitted;
                j->done->q = q;
                j->done->seqno = j->seqno;
            }
        } else {
            /* An empty stream: done once its waits and the job before it are. */
            if (q->last)
                j->deps[j->ndeps++] = csf_fence_get(q->last);
            j->done = fence_join(d, j->deps, j->ndeps);
        }
        if (!j->done) {
            job_free(d, j);
            return -MK_ENOMEM;
        }
        csf_fence_put(d, q->last);
        q->last = csf_fence_get(j->done);
        if (q->pending_tail)
            q->pending_tail->next = j;
        else
            q->pending = j;
        q->pending_tail = j;
        d->jobs_submitted++;
        for (k = 0; k < qs->syncs.count; k++) {
            const struct csf_sync_op *s =
                (const struct csf_sync_op *)(b + qs->syncs.array + (usize)k * qs->syncs.stride);

            if (s->flags & CSF_SYNC_OP_SIGNAL)
                (void)csf_so_attach(d, csf_so_get(f, s->handle), sync_point(s), j->done);
        }
    }
    csf_sched_kick(d);
    return 0;
}

/* panthor's prepare_job_instrs(), without the profiling ones. */
static u32 job_instrs(struct csf_dev *d, struct csf_queue *q, const struct csf_job *j, u64 *s)
{
    u64 addr = d->cs_regs - CSF_UNPRESERVED_REGS, val = addr + 2;
    u64 sync = q->g->syncobjs_va + (u64)q->index * 16;
    u32 waitall = d->scoreboards >= 16 ? 0xffffu : (1u << d->scoreboards) - 1, n = 0;

    s[n++] = g610_cs_move32((u32)val, j->latest_flush);
    s[n++] = g610_cs_flush_cache2(CS_FLUSH_CLEAN_INV, CS_FLUSH_CLEAN_INV, CS_OTHER_FLUSH_INV, (u32)val, 0, 0);
    s[n++] = g610_cs_move48((u32)addr, j->stream_addr);
    s[n++] = g610_cs_move32((u32)val, j->stream_size);
    s[n++] = g610_cs_wait(1);
    s[n++] = ((u64)CS_OP_CALL << 56) | (addr << 40) | (val << 32);
    s[n++] = g610_cs_move48((u32)addr, sync);
    s[n++] = g610_cs_move48((u32)val, 1);
    s[n++] = g610_cs_wait(waitall);
    s[n++] = g610_cs_sync_add64((u32)addr, (u32)val, CS_SYNC_SCOPE_SYSTEM, 1, 0, 0);
    s[n++] = g610_cs_error_barrier();
    while (n < CSF_RING_JOB_INSTRS)
        s[n++] = g610_cs_nop();
    return n;
}

/* Jobs whose fences have signalled go into the ring, in order. */
static void queue_kick(struct csf_dev *d, struct csf_queue *q)
{
    struct csf_group *g = q->g;
    int pushed = 0;

    if (!group_alive(g))
        return;
    while (q->pending) {
        struct csf_job *j = q->pending;
        u32 i;

        for (i = 0; i < j->ndeps && csf_fence_done(j->deps[i]); i++)
            ;
        if (i < j->ndeps)
            break;
        if (j->seqno) {
            u64 s[CSF_RING_JOB_INSTRS];
            u64 extract = q->rb_out[RB_OUT_EXTRACT];
            volatile u64 *ring = (volatile u64 *)q->ring.kva;
            u32 n = job_instrs(d, q, j, s), k;

            if (q->insert - extract + (u64)n * 8 > q->ring_size)
                break;      /* ring full: the next completion makes room */
            for (k = 0; k < n; k++)
                ring[((q->insert / 8) + k) % (q->ring_size / 8)] = s[k];
            q->insert += (u64)n * 8;
            j->ring_end = q->insert;
            if (!q->running)
                j->start_us = csf_now_us(d);
        }
        q->pending = j->next;
        if (!q->pending)
            q->pending_tail = NULL;
        j->next = NULL;
        if (!j->seqno) {
            job_free(d, j);     /* its fence is a join; nothing runs */
            continue;
        }
        if (q->running_tail)
            q->running_tail->next = j;
        else
            q->running = j;
        q->running_tail = j;
        pushed = 1;
    }
    if (pushed) {
        d->os->p.barrier(CTX(d));
        q->rb_in[RB_IN_EXTRACT] = q->rb_out[RB_OUT_EXTRACT];
        q->rb_in[RB_IN_INSERT] = q->insert;
        d->os->p.barrier(CTX(d));
        csf_wr(d, CSF_DOORBELL((u32)g->slot + 1), 1);
    }
}

void csf_sched_kick(struct csf_dev *d)
{
    struct csf_file *f;
    u32 i, q;

    for (f = d->files; f; f = f->next)
        for (i = 0; i < CSF_FILE_GROUPS; i++)
            for (q = 0; f->groups[i] && q < f->groups[i]->nqueues; q++)
                queue_kick(d, f->groups[i]->queues[q]);
}

/* The sync object the ring's SYNC_ADD64 counts in. */
static void queue_complete(struct csf_dev *d, struct csf_queue *q)
{
    volatile u64 *so = (volatile u64 *)((u8 *)q->g->syncobjs.kva + (usize)q->index * 16);
    volatile u32 *status = (volatile u32 *)(so + 1);
    u64 seq = so[0];
    s32 err = 0;

    if (seq <= q->completed)
        return;
    if (*status) {
        /* The stream faulted; SYNC_ADD64 propagated it (CS_FAULT, ERROR_BARRIER). */
        err = -MK_EIO;
        *status = 0;
    }
    q->completed = seq;
    while (q->running && q->running->seqno <= seq) {
        struct csf_job *j = q->running;

        q->running = j->next;
        if (!q->running)
            q->running_tail = NULL;
        /* Which of the jobs completed together faulted is not known: all
         * of them carry the error. */
        csf_fence_signal(d, j->done, err);
        if (err)
            d->jobs_failed++;
        else
            d->jobs_done++;
        job_free(d, j);
        if (q->running)
            q->running->start_us = csf_now_us(d);
    }
}

/* ---------------------------------------------------------------- */
/* Firmware events                                                   */
/* ---------------------------------------------------------------- */

/* group_process_tiler_oom(). */
static void cs_tiler_oom(struct csf_dev *d, struct csf_group *g, u32 cs, struct csf_slot *s)
{
    struct csf_queue *q = g->queues[cs];
    volatile const u32 *out = s->cs_out[cs];
    u64 heap = get64(out, CS_OUT_HEAP_ADDRESS), chunk = 0;
    u32 vt_start = out[CS_OUT_HEAP_VT_START], vt_end = out[CS_OUT_HEAP_VT_END];
    u32 frag_end = out[CS_OUT_HEAP_FRAG_END];
    int ret;

    q->oom_events++;
    d->oom_events++;
    ret = heap ? csf_heap_grow(d, g->vm, heap, vt_start - frag_end, vt_end - frag_end, &chunk) : -MK_EINVAL;
    if (ret == -MK_ENOMEM) {
        /* No new chunk: the firmware runs the exception handler (incremental rendering). */
        q->oom_refused++;
        d->oom_refused++;
        chunk = 0;
    } else if (ret) {
        csf_log(d, "CsfOomBadHeap", heap);
        g->fatal_queues |= 1u << cs;
        csf_group_kill(d, g, CSF_GROUP_STATE_FATAL_FAULT, -MK_EINVAL);
        return;
    } else {
        q->oom_grown++;
        d->oom_grown++;
    }
    set64(s->cs_in[cs], CS_IN_HEAP_START, chunk);
    set64(s->cs_in[cs], CS_IN_HEAP_END, chunk);
    update(s->cs_in[cs], CS_IN_REQ, out[CS_OUT_ACK], CS_TILER_OOM);
    toggle(s->csg_in, CSG_IN_DOORBELL_REQ, s->csg_out, CSG_OUT_DOORBELL_ACK, 1u << cs);
}

/* sched_process_csg_irq_locked() and cs_slot_process_irq_locked(). */
static void process_slot(struct csf_dev *d, u32 slot)
{
    struct csf_slot *s = &d->slots[slot];
    struct csf_group *g = s->g;
    u32 req, ack, irq_req, irq_ack, evts, cs_irqs, cs, kill = 0;

    if (!g || g->destroyed)
        return;
    req = s->csg_in[CSG_IN_REQ];
    ack = s->csg_out[CSG_OUT_ACK];
    irq_req = s->csg_out[CSG_OUT_CS_IRQ_REQ];
    irq_ack = s->csg_in[CSG_IN_CS_IRQ_ACK];
    evts = (req ^ ack) & CSG_EVT_MASK;
    if (!evts && irq_req == irq_ack)
        return;
    /* Take the CS interrupts before looking at CS req/ack, as panthor. */
    s->csg_in[CSG_IN_CS_IRQ_ACK] = irq_req;
    update(s->csg_in, CSG_IN_REQ, ack, CSG_EVT_MASK);
    if (evts & CSG_SYNC_UPDATE)
        d->sync_updates++;
    if (evts & CSG_PROGRESS_TIMER_EVENT)
        kill |= CSF_GROUP_STATE_TIMEDOUT;

    cs_irqs = irq_req ^ irq_ack;
    for (cs = 0; cs < g->nqueues; cs++) {
        volatile u32 *in = s->cs_in[cs];
        volatile const u32 *out = s->cs_out[cs];
        u32 cack, cevts;

        if (!(cs_irqs & (1u << cs)))
            continue;
        cack = out[CS_OUT_ACK];
        cevts = (in[CS_IN_REQ] ^ cack) & CS_EVT_MASK;
        if (cevts & CS_FATAL) {
            d->cs_fatals++;
            csf_log(d, "CsfCsFatal", out[CS_OUT_FATAL]);
            csf_log(d, "CsfCsFatalInfo", get64(out, CS_OUT_FATAL_INFO));
            g->fatal_queues |= 1u << cs;
            kill |= CSF_GROUP_STATE_FATAL_FAULT;
        }
        if (cevts & CS_FAULT) {
            /* The stream goes on to its ERROR_BARRIER; the job's SYNC_ADD64
             * carries the error to its fence. */
            d->cs_faults++;
            g->queues[cs]->faults++;
            csf_log(d, "CsfCsFault", out[CS_OUT_FAULT]);
            csf_log(d, "CsfCsFaultInfo", get64(out, CS_OUT_FAULT_INFO));
            toggle(s->csg_in, CSG_IN_DOORBELL_REQ, s->csg_out, CSG_OUT_DOORBELL_ACK, 1u << cs);
        }
        update(in, CS_IN_REQ, cack, CS_FATAL | CS_FAULT);
        if ((cevts & CS_TILER_OOM) && !(cevts & CS_FATAL))
            cs_tiler_oom(d, g, cs, s);
        if (!s->g)
            return;     /* the OOM handler ended the group */
    }
    ring_csg_doorbell(d, slot);
    if (kill)
        csf_group_kill(d, g, kill, -MK_EIO);
}

static void process_global(struct csf_dev *d)
{
    u32 req = d->g.glb_in[GLB_IN_REQ], ack = d->g.glb_out[GLB_OUT_ACK];

    if ((req ^ ack) & GLB_IDLE)
        update(d->g.glb_in, GLB_IN_REQ, ack, GLB_IDLE);
}

void csf_service(struct csf_dev *d)
{
    u64 progress = d->progress, now;
    struct csf_file *f;
    u32 i, q, bits, status = 0;
    u64 addr = 0;

    if (!d->up)
        return;
    (void)d->os->p.wait_job_irq(CTX(d), 0, 0);  /* what the ISR saw; the interfaces say more */
    bits = d->os->take_mmu_irq(CTX(d), &status, &addr);
    for (i = 1; bits && i < 8; i++)
        if ((bits & (MMU_AS_FAULT(i) | MMU_AS_BUS_FAULT(i))) && d->as_owner[i]) {
            d->mmu_faults++;
            csf_log(d, "CsfMmuFaultAs", i);
            csf_log(d, "CsfMmuFaultStatus", status);
            csf_log(d, "CsfMmuFaultAddress", addr);
            csf_vm_fault(d, d->as_owner[i]);
        }
    process_global(d);
    for (i = 0; i < d->csg_count; i++)
        process_slot(d, i);

    now = csf_now_us(d);
    for (f = d->files; f; f = f->next)
        for (i = 0; i < CSF_FILE_GROUPS; i++) {
            struct csf_group *g = f->groups[i];

            if (!g || !group_alive(g))
                continue;
            for (q = 0; q < g->nqueues; q++)
                queue_complete(d, g->queues[q]);
            for (q = 0; q < g->nqueues; q++) {
                struct csf_job *j = g->queues[q]->running;

                if (j && now - j->start_us > JOB_TIMEOUT_US) {
                    d->jobs_timed_out++;
                    csf_log(d, "CsfJobsTimedOut", d->jobs_timed_out);
                    csf_group_kill(d, g, CSF_GROUP_STATE_TIMEDOUT, -MK_ETIMEDOUT);
                    break;
                }
            }
        }
    csf_sched_kick(d);
    if (d->progress != progress)
        d->os->wake(CTX(d));
}
