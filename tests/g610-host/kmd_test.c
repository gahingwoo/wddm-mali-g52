// SPDX-License-Identifier: GPL-2.0
/*
 * malicsf-host: drivers/malicsf (the G610 Panthor-uAPI kernel driver) on
 * Linux, against the real arch10.8 mali_csffw.bin and the simulated G610.
 * Every call goes through csf_transport() as IOCTL_MALIKM_DRM, marshalled
 * the way win32-compat/malikm_panthor.c does it: the Linux struct, then its
 * arrays appended 8-byte aligned, pointers rewritten to body offsets.
 *
 * The command streams here are built with encoders of this file, from
 * Mesa's genxml/v10.xml, and shaped like the ones Mesa's CSF backend
 * submits for a draw (see the CI's pandecode dump): heap setup and the
 * tiler OOM handler, then REQ_RESOURCE, HEAP_OPERATION, RUN_IDVS,
 * FINISH_TILING, RUN_FRAGMENT, FINISH_FRAGMENT, FLUSH_CACHE2.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kmd_os.h"

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); \
    checks++; if (_a != _b) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s == 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static u8 *fw;
static usize fw_size;

static struct sim_cfg good_cfg(void)
{
    struct sim_cfg c;

    memset(&c, 0, sizeof(c));
    c.gpu_id = 0xa8670005;
    c.mmu_features = 0x2830;
    c.shader_present = 0x50005;
    c.glb_version = 0x01050000;
    c.group_num = 8;
    c.check_frees = 1;
    return c;
}

/* ---- the transport, as the shim marshals ---- */

struct msg {
    u8 *p;
    usize len, cap;
};

#define HDR sizeof(MALIKM_DRM_HEADER)

static u64 put(struct msg *m, const void *src, usize n)
{
    usize at = (m->len + 7) & ~(usize)7;

    if (at + n > m->cap) {
        usize cap = m->cap ? m->cap : 256;

        while (cap < at + n)
            cap *= 2;
        m->p = realloc(m->p, cap);
        memset(m->p + m->cap, 0, cap - m->cap);
        m->cap = cap;
    }
    if (src && n)
        memcpy(m->p + at, src, n);
    else if (n)
        memset(m->p + at, 0, n);
    m->len = at + n;
    return at - HDR;
}

static void msg_init(struct msg *m, u32 nr, const void *body, usize size)
{
    memset(m, 0, sizeof(*m));
    put(m, NULL, HDR);
    put(m, body, size);
    ((MALIKM_DRM_HEADER *)m->p)->Nr = nr;
    ((MALIKM_DRM_HEADER *)m->p)->Size = (u32)size;
}

#define BODY(m, off, T) ((T *)((m)->p + HDR + (off)))

struct tctx {
    struct kmd_host h;
    struct csf_file f;
};

static s32 send(struct tctx *t, struct msg *m)
{
    usize info = 0;

    if (csf_transport(&t->h.dev, &t->f, IOCTL_MALIKM_DRM, m->p, m->len, m->len, &info))
        return -9999;
    return ((MALIKM_DRM_HEADER *)m->p)->Result;
}

/* A plain call: the struct goes in and comes back. */
static s32 drm(struct tctx *t, u32 nr, void *arg, usize size)
{
    struct msg m;
    s32 r;

    msg_init(&m, nr, arg, size);
    r = send(t, &m);
    memcpy(arg, m.p + HDR, size);
    free(m.p);
    return r;
}

static void *map_bo(struct tctx *t, u32 handle, u64 size)
{
    struct { MALIKM_DRM_HEADER h; MALIKM_MAP m; } a;
    usize info;

    memset(&a, 0, sizeof(a));
    a.m.Offset = MALIKM_MMAP_OFFSET(handle);
    a.m.Size = size;
    if (csf_transport(&t->h.dev, &t->f, IOCTL_MALIKM_MAP, &a, sizeof(a), sizeof(a), &info) || a.h.Result)
        return NULL;
    return (void *)(uintptr_t)a.m.Address;
}

static s32 unmap_user(struct tctx *t, void *p)
{
    struct { MALIKM_DRM_HEADER h; MALIKM_UNMAP u; } a;
    usize info;

    memset(&a, 0, sizeof(a));
    a.u.Address = (u64)(uintptr_t)p;
    if (csf_transport(&t->h.dev, &t->f, IOCTL_MALIKM_UNMAP, &a, sizeof(a), sizeof(a), &info))
        return -9999;
    return a.h.Result;
}

static u32 vm_create(struct tctx *t, u64 *kstart)
{
    struct csf_vm_create_args a = {0, 0, 1ull << 47};

    CHECK_EQ(drm(t, MALIKM_NR_PANTHOR_VM_CREATE, &a, sizeof(a)), 0);
    if (kstart)
        *kstart = a.user_va_range;
    return a.id;
}

static u32 bo_create(struct tctx *t, u64 size, u32 flags, u32 excl)
{
    struct csf_bo_create_args a = {size, flags, excl, 0, 0};

    if (drm(t, MALIKM_NR_PANTHOR_BO_CREATE, &a, sizeof(a)))
        return 0;
    return a.handle;
}

/* VM_BIND of one op with optional syncs; returns the result, *va in/out. */
static s32 bind1(struct tctx *t, u32 vm, u32 flags, u32 type_flags, u32 bo, u64 off, u64 *va, u64 size,
                 const struct csf_sync_op *syncs, u32 nsyncs)
{
    struct csf_vm_bind_args a = {vm, flags, {sizeof(struct csf_vm_bind_op), 1, 0}};
    struct csf_vm_bind_op op = {type_flags, bo, off, *va, size, {sizeof(struct csf_sync_op), nsyncs, 0}};
    struct msg m;
    u64 ops, so = 0;
    s32 r;

    msg_init(&m, MALIKM_NR_PANTHOR_VM_BIND, &a, sizeof(a));
    ops = put(&m, &op, sizeof(op));
    if (nsyncs)
        so = put(&m, syncs, nsyncs * sizeof(*syncs));
    BODY(&m, 0, struct csf_vm_bind_args)->ops.array = ops;
    BODY(&m, ops, struct csf_vm_bind_op)->syncs.array = so;
    r = send(t, &m);
    if (!r)
        *va = BODY(&m, ops, struct csf_vm_bind_op)->va;
    free(m.p);
    return r;
}

/* A BO mapped at a KMD-chosen VA, and its CPU view. */
struct buf {
    u32 handle;
    u64 va, size;
    void *cpu;
};

static struct buf mkbuf(struct tctx *t, u32 vm, u64 size, u32 bo_flags, u32 map_flags)
{
    struct buf b;

    memset(&b, 0, sizeof(b));
    b.size = size;
    b.handle = bo_create(t, size, bo_flags, 0);
    CHECK(b.handle != 0);
    b.va = 4096;
    CHECK_EQ(bind1(t, vm, 0, CSF_BIND_TYPE_MAP | MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA | map_flags,
                   b.handle, 0, &b.va, size, NULL, 0), 0);
    if (!(bo_flags & CSF_BO_NO_MMAP))
        b.cpu = map_bo(t, b.handle, size);
    return b;
}

static u32 group_create(struct tctx *t, u32 vm, u32 nq, s32 *ret)
{
    struct csf_group_create_args a;
    struct csf_queue_create q[4];
    struct msg m;
    u64 off;
    s32 r;

    memset(&a, 0, sizeof(a));
    memset(q, 0, sizeof(q));
    for (u32 i = 0; i < nq; i++)
        q[i].ringbuf_size = 64 * 1024;
    a.queues.stride = sizeof(q[0]);
    a.queues.count = nq;
    a.max_compute_cores = 4;
    a.max_fragment_cores = 4;
    a.max_tiler_cores = 1;
    a.priority = 1;
    a.compute_core_mask = 0x50005;
    a.fragment_core_mask = 0x50005;
    a.tiler_core_mask = 1;
    a.vm_id = vm;
    msg_init(&m, MALIKM_NR_PANTHOR_GROUP_CREATE, &a, sizeof(a));
    off = put(&m, q, nq * sizeof(q[0]));
    BODY(&m, 0, struct csf_group_create_args)->queues.array = off;
    r = send(t, &m);
    if (ret)
        *ret = r;
    a.group_handle = BODY(&m, 0, struct csf_group_create_args)->group_handle;
    free(m.p);
    return r ? 0 : a.group_handle;
}

static s32 submit(struct tctx *t, u32 group, u32 queue, u64 addr, u32 size, const struct csf_sync_op *syncs,
                  u32 nsyncs)
{
    struct csf_group_submit_args a = {group, 0, {sizeof(struct csf_queue_submit), 1, 0}};
    struct csf_queue_submit qs;
    struct msg m;
    u64 off, so = 0;
    s32 r;

    memset(&qs, 0, sizeof(qs));
    qs.queue_index = queue;
    qs.stream_addr = addr;
    qs.stream_size = size;
    qs.latest_flush = t->h.sim.flush_page ? *t->h.sim.flush_page : 0;
    qs.syncs.stride = sizeof(struct csf_sync_op);
    qs.syncs.count = nsyncs;
    msg_init(&m, MALIKM_NR_PANTHOR_GROUP_SUBMIT, &a, sizeof(a));
    off = put(&m, &qs, sizeof(qs));
    if (nsyncs)
        so = put(&m, syncs, nsyncs * sizeof(*syncs));
    BODY(&m, 0, struct csf_group_submit_args)->queue_submits.array = off;
    BODY(&m, off, struct csf_queue_submit)->syncs.array = so;
    r = send(t, &m);
    free(m.p);
    return r;
}

static u32 so_create(struct tctx *t, u32 flags)
{
    struct csf_syncobj_create a = {0, flags};

    CHECK_EQ(drm(t, MALIKM_NR_SYNCOBJ_CREATE, &a, sizeof(a)), 0);
    return a.handle;
}

/* Timeline wait (points) or binary wait (points NULL); timeout relative ns. */
static s32 so_wait(struct tctx *t, const u32 *hs, const u64 *pts, u32 n, u32 flags, s64 timeout, u32 *first)
{
    struct msg m;
    s32 r;

    if (pts) {
        struct csf_syncobj_timeline_wait a = {0, 0, timeout, n, flags, 0, 0};
        u64 o1, o2;

        msg_init(&m, MALIKM_NR_SYNCOBJ_TIMELINE_WAIT, &a, sizeof(a));
        o1 = put(&m, hs, n * 4);
        o2 = put(&m, pts, n * 8);
        BODY(&m, 0, struct csf_syncobj_timeline_wait)->handles = o1;
        BODY(&m, 0, struct csf_syncobj_timeline_wait)->points = o2;
        r = send(t, &m);
        if (first)
            *first = BODY(&m, 0, struct csf_syncobj_timeline_wait)->first_signaled;
    } else {
        struct csf_syncobj_wait a = {0, timeout, n, flags, 0, 0};
        u64 o1;

        msg_init(&m, MALIKM_NR_SYNCOBJ_WAIT, &a, sizeof(a));
        o1 = put(&m, hs, n * 4);
        BODY(&m, 0, struct csf_syncobj_wait)->handles = o1;
        r = send(t, &m);
        if (first)
            *first = BODY(&m, 0, struct csf_syncobj_wait)->first_signaled;
    }
    free(m.p);
    return r;
}

static s32 so_array(struct tctx *t, u32 nr, const u32 *hs, u64 *pts, u32 n, u32 flags)
{
    struct msg m;
    s32 r;

    if (nr == MALIKM_NR_SYNCOBJ_QUERY || nr == MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL) {
        struct csf_syncobj_timeline_array a = {0, 0, n, flags};
        u64 o1, o2;

        msg_init(&m, nr, &a, sizeof(a));
        o1 = put(&m, hs, n * 4);
        o2 = put(&m, pts, n * 8);
        BODY(&m, 0, struct csf_syncobj_timeline_array)->handles = o1;
        BODY(&m, 0, struct csf_syncobj_timeline_array)->points = o2;
        r = send(t, &m);
        memcpy(pts, BODY(&m, o2, u64), n * 8);
    } else {
        struct csf_syncobj_array a = {0, n, 0};
        u64 o1;

        msg_init(&m, nr, &a, sizeof(a));
        o1 = put(&m, hs, n * 4);
        BODY(&m, 0, struct csf_syncobj_array)->handles = o1;
        r = send(t, &m);
    }
    free(m.p);
    return r;
}

static u64 so_point(struct tctx *t, u32 h)
{
    u64 p = 0;

    CHECK_EQ(so_array(t, MALIKM_NR_SYNCOBJ_QUERY, &h, &p, 1, 0), 0);
    return p;
}

static struct csf_group *grp(struct tctx *t, u32 handle)
{
    return t->f.groups[handle - 1];
}

/* ---- CS encoders (genxml/v10.xml) ---- */

static u64 op(u32 o) { return (u64)o << 56; }
static u64 i_move48(u32 r, u64 v) { return g610_cs_move48(r, v); }
static u64 i_move32(u32 r, u32 v) { return g610_cs_move32(r, v); }
static u64 i_wait(u32 m) { return g610_cs_wait(m); }
static u64 i_load(u32 base, u32 addr, u32 mask, s16 off)
{
    return op(20) | ((u64)base << 48) | ((u64)addr << 40) | ((u64)(mask & 0xffff) << 16) | (u16)off;
}
static u64 i_store(u32 base, u32 addr, u32 mask, s16 off) { return g610_cs_store_multiple(base, addr, mask, off); }
static u64 i_add32(u32 dst, u32 src, s32 imm) { return op(16) | ((u64)dst << 48) | ((u64)src << 40) | (u32)imm; }
static u64 i_sb(u32 ep, u32 other) { return op(23) | (other << 4) | ep; }
static u64 i_heap_set(u32 r) { return op(48) | ((u64)r << 40); }
static u64 i_heap_op(u32 o) { return op(49) | ((u64)o << 32); }
static u64 i_exc(u32 addr, u32 len) { return op(25) | ((u64)addr << 40) | ((u64)len << 32) | 2; }
static u64 i_req_res(void) { return op(34) | 0xf; }
static u64 i_idvs(void) { return op(6) | (1ull << 33) | 0x4000c; }
static u64 i_fragment(void) { return op(7); }
static u64 i_finish_tiling(void) { return op(9); }
static u64 i_finish_frag(int inc, u32 last, u32 first)
{
    return op(11) | ((u64)first << 40) | ((u64)last << 32) | (inc ? 1 : 0);
}
static u64 i_flush(u32 idreg) { return g610_cs_flush_cache2(1, 1, 2, idreg, 0, 0); }
static u64 i_sync_wait64(u32 addr, u32 val, u32 cond) { return op(53) | ((u64)addr << 40) | ((u64)val << 32) | ((u64)cond << 28); }
static u64 i_trace(void) { return op(50); }
static u64 i_branch(u32 reg, u32 cond, s16 off) { return op(22) | ((u64)reg << 40) | ((u64)cond << 28) | (u16)off; }

/* ---- the tests ---- */

static int start(struct tctx *t, struct sim_cfg c)
{
    memset(t, 0, sizeof(*t));
    kmd_host_init(&t->h, &c);
    log_reset();
    log_quiet = 1;
    if (csf_init(&t->h.dev, &t->h.os, fw, fw_size))
        return -1;
    csf_file_open(&t->h.dev, &t->f);
    return 0;
}

static void stop(struct tctx *t)
{
    t->h.os.lock(&t->h);
    csf_file_close(&t->h.dev, &t->f);
    t->h.os.unlock(&t->h);
    csf_fini(&t->h.dev);
    CHECK(t->h.sim.error == NULL);
    if (t->h.sim.error)
        fprintf(stderr, "  sim error: %s\n", t->h.sim.error);
    CHECK_EQ(sim_live_allocs(&t->h.sim), 0);
    CHECK_EQ(t->h.user_maps, 0);
    CHECK_EQ(t->h.mmio_maps, 0);
    sim_free_all(&t->h.sim);
}

static void test_query(void)
{
    struct tctx t;
    u32 w[32];
    u64 q[8];

    puts("== malicsf: bring-up, VERSION, DEV_QUERY from the registers");
    CHECK_EQ(start(&t, good_cfg()), 0);
    {
        MALIKM_VERSION v;
        usize info;

        memset(&v, 0, sizeof(v));
        CHECK_EQ(csf_transport(&t.h.dev, &t.f, IOCTL_MALIKM_VERSION, &v, sizeof(v), sizeof(v), &info), 0);
        CHECK(!strcmp(v.Name, "panthor"));
        CHECK_EQ(v.Major, 1);
        CHECK_EQ(v.Minor, 7);
    }
    {
        struct csf_dev_query a = {CSF_QUERY_GPU_INFO, 0, 0};
        struct msg m;
        u64 off;

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_DEV_QUERY, &a, sizeof(a)), 0);
        CHECK_EQ(a.size, 112);
        msg_init(&m, MALIKM_NR_PANTHOR_DEV_QUERY, &a, sizeof(a));
        off = put(&m, NULL, 112);
        BODY(&m, 0, struct csf_dev_query)->pointer = off;
        CHECK_EQ(send(&t, &m), 0);
        memcpy(w, BODY(&m, off, u8), 112);
        free(m.p);
        CHECK_EQ(w[0], 0xa8670005);             /* gpu_id */
        CHECK_EQ(w[2], 0x40a00000);             /* csf_id */
        CHECK_EQ(w[3], 0x07120306);             /* l2_features */
        CHECK_EQ(w[6], 0x2830);                 /* mmu_features */
        CHECK_EQ(w[8], 2048);                   /* max_threads */
        CHECK_EQ(w[12], 0xc1ffff9e);            /* texture_features[0] */
        CHECK_EQ(w[16], 0xff);                  /* as_present */
        CHECK_EQ(w[17], 31);                    /* selected_coherency: none */
        CHECK_EQ(w[18] | ((u64)w[19] << 32), 0x50005);  /* shader_present */
        CHECK_EQ(w[20], 1);                     /* l2_present */
        CHECK_EQ(w[22], 1);                     /* tiler_present */
        CHECK_EQ(w[24], 0);                     /* core_features: Mesa's "G610" variant */
    }
    {
        struct csf_dev_query a = {CSF_QUERY_CSIF_INFO, 24, 0};
        struct msg m;
        u64 off;

        msg_init(&m, MALIKM_NR_PANTHOR_DEV_QUERY, &a, sizeof(a));
        off = put(&m, NULL, 24);
        BODY(&m, 0, struct csf_dev_query)->pointer = off;
        CHECK_EQ(send(&t, &m), 0);
        memcpy(w, BODY(&m, off, u8), 24);
        free(m.p);
        CHECK_EQ(w[0], 8);      /* CSG slots */
        CHECK_EQ(w[1], 8);      /* streams per group */
        CHECK_EQ(w[2], 96);     /* registers */
        CHECK_EQ(w[3], 8);      /* scoreboards */
        CHECK_EQ(w[4], 4);
    }
    {
        struct csf_dev_query a = {CSF_QUERY_TIMESTAMP_INFO, 56, 0};
        struct msg m;
        u64 off;

        t.h.sim.now_us = 1000000;
        msg_init(&m, MALIKM_NR_PANTHOR_DEV_QUERY, &a, sizeof(a));
        off = put(&m, NULL, 56);
        BODY(&m, 0, struct csf_dev_query)->pointer = off;
        CHECK_EQ(send(&t, &m), 0);
        memcpy(q, BODY(&m, off, u8), 56);
        free(m.p);
        CHECK_EQ(q[0], 24000000);
        CHECK_EQ(q[1], 24000000);               /* the sim's GPU_TIMESTAMP at 1 s */
    }
    {
        struct csf_dev_query a = {CSF_QUERY_MMU_INFO, 16, 0};     /* a newer, longer struct */
        struct msg m;
        u64 off;

        msg_init(&m, MALIKM_NR_PANTHOR_DEV_QUERY, &a, sizeof(a));
        off = put(&m, NULL, 16);
        memset(BODY(&m, off, u8), 0xee, 16);
        BODY(&m, 0, struct csf_dev_query)->pointer = off;
        CHECK_EQ(send(&t, &m), 0);
        memcpy(q, BODY(&m, off, u8), 16);
        free(m.p);
        CHECK_EQ(q[0], 0x1000);
        CHECK_EQ(q[1], 0);
    }
    {
        struct csf_dev_query a = {CSF_QUERY_GPU_INFO, 112, 4000};  /* past the message */

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_DEV_QUERY, &a, sizeof(a)), -MK_EINVAL);
        a.type = 9;
        a.pointer = 0;
        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_DEV_QUERY, &a, sizeof(a)), -MK_EINVAL);
    }
    {
        struct csf_get_cap_args c = {MALIKM_CAP_PANTHOR_KMD_VA, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_GET_CAP, &c, sizeof(c)), 0);
        CHECK_EQ(c.value, 1);
        c.capability = 0x14;
        CHECK_EQ(drm(&t, MALIKM_NR_GET_CAP, &c, sizeof(c)), 0);
        c.capability = 0x99;
        CHECK_EQ(drm(&t, MALIKM_NR_GET_CAP, &c, sizeof(c)), -MK_EINVAL);
    }
    stop(&t);
}

static void test_vm_bo(void)
{
    struct tctx t;
    u64 kstart, va, va2;
    u32 vm, bo, bo2;
    struct sim_xlat x;

    puts("== malicsf: VMs, BOs, KMD-assigned VAs (mesa-patches/0089), user mappings, BO_SYNC");
    CHECK_EQ(start(&t, good_cfg()), 0);
    vm = vm_create(&t, &kstart);
    CHECK_EQ(vm, 1);
    CHECK_EQ(kstart, 1ull << 47);           /* panthor: the kernel takes the top half */
    bo = bo_create(&t, 10000, 0, 0);
    CHECK(bo != 0);
    {
        struct csf_bo_mmap_offset_args a = {bo, 0, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_BO_MMAP_OFFSET, &a, sizeof(a)), 0);
        CHECK_EQ(a.offset, MALIKM_MMAP_OFFSET(bo));
    }
    /* KMD VA: the alignment in, the VA out. */
    va = 0x10000;
    CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP | MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA, bo, 0, &va, 12288, NULL, 0), 0);
    CHECK_EQ(va, 0x2000000);                /* PAN_VA_USER_START, 64 KiB aligned */
    va2 = 0x200000;
    bo2 = bo_create(&t, 0x400000, CSF_BO_WB_MMAP, 0);
    CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP | MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA, bo2, 0, &va2, 0x400000, NULL, 0), 0);
    CHECK_EQ(va2, 0x2200000);               /* past the first, 2 MiB aligned */
    /* Bad alignment, bad sizes, explicit maps past the user range. */
    va = 0x3000;
    CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP | MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA, bo, 0, &va, 4096, NULL, 0), -MK_EINVAL);
    va = 0x10000000;
    CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP, bo, 0, &va, 16384, NULL, 0), -MK_EINVAL);
    va = 1ull << 47;
    CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP, bo, 0, &va, 4096, NULL, 0), -MK_EINVAL);
    va = 0x10000000;
    CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP | CSF_BIND_MAP_SPARSE, bo, 0, &va, 4096, NULL, 0), -MK_EINVAL);
    /* Explicit map, then a partial unmap that cuts it in two. */
    CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP | CSF_BIND_MAP_READONLY, bo, 0, &va, 12288, NULL, 0), 0);
    va = 0x10001000;
    CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_UNMAP, 0, 0, &va, 4096, NULL, 0), 0);
    {
        struct csf_vm *v = csf_vm_get(&t.f, vm);
        u32 n = 0;

        for (u32 i = 0; i < v->nmaps; i++)
            n += v->maps[i].bo && v->maps[i].va >= 0x10000000 && v->maps[i].va < 0x10003000;
        CHECK_EQ(n, 2);
    }
    /* Syncs on a synchronous bind: EINVAL, as Linux. */
    {
        u32 so = so_create(&t, 0);
        struct csf_sync_op s = {CSF_SYNC_OP_SIGNAL, so, 0};

        va = 0x20000000;
        CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP, bo, 0, &va, 4096, &s, 1), -MK_EINVAL);
        CHECK_EQ(bind1(&t, vm, CSF_VM_BIND_ASYNC, CSF_BIND_TYPE_MAP, bo, 0, &va, 4096, &s, 1), 0);
        CHECK_EQ(so_wait(&t, &so, NULL, 1, 0, 0, NULL), 0);    /* signalled when done */
    }
    /* The user mapping and BO_SYNC of a write-back BO. */
    {
        u32 *p = map_bo(&t, bo2, 0x400000);
        struct csf_bo_sync_args a = {{sizeof(struct csf_bo_sync_op), 2, 0}};
        struct csf_bo_sync_op ops[2] = {{bo2, 0, 0, 0x1000}, {bo2, 1, 0x3ff000, 0x1000}};
        struct msg m;
        u64 off;

        CHECK(p != NULL);
        p[0] = 0x1234;
        msg_init(&m, MALIKM_NR_PANTHOR_BO_SYNC, &a, sizeof(a));
        off = put(&m, ops, sizeof(ops));
        BODY(&m, 0, struct csf_bo_sync_args)->ops.array = off;
        CHECK_EQ(send(&t, &m), 0);
        free(m.p);
        CHECK_EQ(t.h.syncs, 2);
        CHECK_EQ(t.h.synced_bytes, 0x2000);
        ops[1].offset = 0x3ff001;
        msg_init(&m, MALIKM_NR_PANTHOR_BO_SYNC, &a, sizeof(a));
        off = put(&m, ops, sizeof(ops));
        BODY(&m, 0, struct csf_bo_sync_args)->ops.array = off;
        CHECK_EQ(send(&t, &m), -MK_EINVAL);
        free(m.p);
        CHECK_EQ(t.h.syncs, 2);
        CHECK_EQ(unmap_user(&t, p), 0);
        CHECK_EQ(unmap_user(&t, p), -MK_EINVAL);
    }
    /* BO_QUERY_INFO, labels, NO_MMAP, closing a BO still mapped. */
    {
        struct csf_bo_query_info_args q = {bo2, 0, 0, 0};
        u32 nommap = bo_create(&t, 4096, CSF_BO_NO_MMAP, 0);
        struct csf_bo_mmap_offset_args a = {nommap, 0, 0};
        struct csf_gem_close_args c = {bo, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_BO_QUERY_INFO, &q, sizeof(q)), 0);
        CHECK_EQ(q.create_flags, CSF_BO_WB_MMAP);
        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_BO_MMAP_OFFSET, &a, sizeof(a)), -MK_EINVAL);
        CHECK(map_bo(&t, nommap, 4096) == NULL);
        CHECK_EQ(drm(&t, MALIKM_NR_GEM_CLOSE, &c, sizeof(c)), 0);
        CHECK_EQ(drm(&t, MALIKM_NR_GEM_CLOSE, &c, sizeof(c)), -MK_EINVAL);
        /* Still mapped in the VM: its pages live on until the unmap. */
        CHECK(csf_vm_get(&t.f, vm)->maps[0].bo != NULL);
    }
    /* Exclusive BOs only map into their VM. */
    {
        u32 vm2 = vm_create(&t, NULL);
        u32 ex = bo_create(&t, 4096, 0, vm2);

        CHECK(ex != 0);
        va = 0x30000000;
        CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_MAP, ex, 0, &va, 4096, NULL, 0), -MK_EINVAL);
        CHECK_EQ(bind1(&t, vm2, 0, CSF_BIND_TYPE_MAP, ex, 0, &va, 4096, NULL, 0), 0);
        CHECK_EQ(bo_create(&t, 4096, 0, 9), 0);
    }
    /* The VM gets an address space with its first group: its tables walk. */
    CHECK(group_create(&t, vm, 1, NULL) != 0);
    CHECK_EQ(csf_vm_get(&t.f, vm)->as, 1);
    CHECK_EQ(sim_translate_as(&t.h.sim, 1, 0x2200000, 1, 0, &x), 0);
    CHECK_EQ(sim_translate_as(&t.h.sim, 1, 0x10000000, 0, 0, &x), 0);
    CHECK(sim_translate_as(&t.h.sim, 1, 0x10000000, 1, 0, &x) != 0);    /* READONLY */
    CHECK(sim_translate_as(&t.h.sim, 1, 0x10001000, 0, 0, &x) != 0);    /* the hole */
    CHECK_EQ(sim_translate_as(&t.h.sim, 1, 0x10002000, 0, 0, &x), 0);
    /* A live VM: changes go in under LOCK, flush, UNLOCK. */
    {
        u32 locks = t.h.sim.as[1].locks;

        va = 0x10000000;
        CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_UNMAP, 0, 0, &va, 0x3000, NULL, 0), 0);
        CHECK_EQ(t.h.sim.as[1].locks, locks + 1);
        CHECK_EQ(t.h.sim.as[1].unlocks, locks + 1);
        CHECK(sim_translate_as(&t.h.sim, 1, 0x10002000, 0, 0, &x) != 0);
    }
    {
        struct csf_vm_get_state_args s = {vm, 7};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_VM_GET_STATE, &s, sizeof(s)), 0);
        CHECK_EQ(s.state, 0);
    }
    /* A malformed array is refused, never read. */
    {
        struct csf_vm_bind_args a = {vm, 0, {sizeof(struct csf_vm_bind_op), 4, 8}};
        struct msg m;

        msg_init(&m, MALIKM_NR_PANTHOR_VM_BIND, &a, sizeof(a));
        CHECK_EQ(send(&t, &m), -MK_EINVAL);
        free(m.p);
    }
    stop(&t);
}

/* Stream helpers: a stream BO and a data BO in one VM. */
struct stream {
    struct buf cs;
    u64 *w;
    u32 n;
};

static void s_begin(struct stream *s)
{
    s->w = s->cs.cpu;
    s->n = 0;
}

static void s_put(struct stream *s, u64 ins)
{
    s->w[s->n++] = ins;
}

static void test_submit(void)
{
    struct tctx t;
    struct stream s;
    struct buf data;
    u32 vm, g, so, n0;
    u64 pt;

    puts("== malicsf: GROUP_CREATE, GROUP_SUBMIT through the KMD ring, timeline syncobjs, LATEST_FLUSH_ID");
    CHECK_EQ(start(&t, good_cfg()), 0);
    vm = vm_create(&t, NULL);
    s.cs = mkbuf(&t, vm, 0x10000, 0, CSF_BIND_MAP_NOEXEC);
    data = mkbuf(&t, vm, 0x1000, 0, CSF_BIND_MAP_NOEXEC);
    g = group_create(&t, vm, 2, NULL);
    CHECK_EQ(g, 1);
    CHECK_EQ(grp(&t, g)->slot, 0);
    CHECK_EQ(t.h.sim.csg[0].starts, 1);
    CHECK_EQ(t.h.sim.csg[0].as, 1);
    CHECK_EQ(t.h.sim.csg[0].ep_req, 0x70010404);    /* 4+4 cores, 1 tiler, MEDIUM */
    CHECK_EQ(t.h.sim.csg[0].cs[0].doorbell, 1);
    CHECK_EQ(t.h.sim.csg[0].cs[1].doorbell, 1);
    CHECK_EQ(t.h.sim.csg[0].cs[0].ring_size, 0x10000);
    CHECK_EQ(t.h.sim.csg[0].cs[0].ring_base, 1ull << 47 | 0x1000);   /* after the sync objects */

    /* LATEST_FLUSH_ID, read-only in the process. */
    {
        struct { MALIKM_DRM_HEADER h; MALIKM_MAP m; } a;
        usize info;

        memset(&a, 0, sizeof(a));
        a.m.Offset = MALIKM_MMAP_USER_MMIO;
        a.m.Size = 4096;
        CHECK_EQ(csf_transport(&t.h.dev, &t.f, IOCTL_MALIKM_MAP, &a, sizeof(a), sizeof(a), &info), 0);
        CHECK_EQ(a.h.Result, 0);
        CHECK_EQ(a.m.Address, (u64)(uintptr_t)t.h.sim.flush_page);
        a.m.Size = 8192;
        CHECK_EQ(csf_transport(&t.h.dev, &t.f, IOCTL_MALIKM_MAP, &a, sizeof(a), sizeof(a), &info), 0);
        CHECK_EQ(a.h.Result, -MK_EINVAL);
    }

    /* A stream: load a word, add, store three, as Mesa's streams do (LS slot 0). */
    ((u32 *)data.cpu)[0] = 41;
    s_begin(&s);
    s_put(&s, i_sb(2, 0));
    s_put(&s, i_move48(80, data.va));
    s_put(&s, i_load(10, 80, 0x1, 0));
    s_put(&s, i_wait(1));
    s_put(&s, i_add32(11, 10, 1));
    s_put(&s, i_move32(12, 0xc0ffee));
    s_put(&s, i_branch(11, 1, 1));              /* r11 > 0: skip the next one */
    s_put(&s, i_move32(12, 0xbad));
    s_put(&s, i_store(10, 80, 0x6, 0x100));
    s_put(&s, i_wait(1));
    s_put(&s, i_move32(74, 0));
    s_put(&s, i_flush(74));
    s_put(&s, i_wait(1));
    so = so_create(&t, 0);
    {
        struct csf_sync_op sig = {CSF_SYNC_OP_SIGNAL | CSF_SYNC_OP_TIMELINE, so, 1};
        u32 fl = *t.h.sim.flush_page;

        CHECK_EQ(submit(&t, g, 0, s.cs.va, s.n * 8, &sig, 1), 0);
        CHECK_EQ(so_wait(&t, &so, (u64[]){1}, 1, 0, 1000000000, NULL), 0);
        CHECK_EQ(((u32 *)data.cpu)[0x40], 42);          /* r11, r12: consecutive words */
        CHECK_EQ(((u32 *)data.cpu)[0x41], 0xc0ffee);
        CHECK_EQ(so_point(&t, so), 1);
        /* The KMD ring flushed (a stale id: skipped) and the stream flushed (id 0: forced). */
        CHECK_EQ(t.h.sim.csg[0].cs[0].flushes_skipped + t.h.sim.csg[0].cs[0].flushes, 2);
        CHECK(*t.h.sim.flush_page > fl);
        CHECK_EQ(t.h.sim.csg[0].cs[0].calls, 1);
        CHECK_EQ(t.h.sim.csg[0].cs[0].sync_adds, 1);
        CHECK_EQ(grp(&t, g)->queues[0]->completed, 1);
        CHECK_EQ(t.h.dev.jobs_done, 1);
    }
    /* The KMD ring holds panthor's sequence: 16 instructions per job. */
    CHECK_EQ(grp(&t, g)->queues[0]->insert, 128);
    {
        u64 *ring = grp(&t, g)->queues[0]->ring.kva;

        CHECK_EQ(ring[5] >> 56, 32);        /* CALL */
        CHECK_EQ(ring[9] >> 56, 51);        /* SYNC_ADD64 */
        CHECK_EQ(ring[10] >> 56, 47);       /* ERROR_BARRIER */
        CHECK_EQ(ring[5], 0x20005c5e00000000ull);   /* CALL d92, r94 */
    }

    /* Dependencies across queues: queue 1 waits on memory the CPU writes;
     * queue 0's next job waits on queue 1's fence and stays out of its ring. */
    {
        struct stream s1;
        struct csf_sync_op sig1 = {CSF_SYNC_OP_SIGNAL | CSF_SYNC_OP_TIMELINE, so, 2};
        struct csf_sync_op wait1 = {CSF_SYNC_OP_TIMELINE, so, 2};
        struct csf_sync_op sig0 = {CSF_SYNC_OP_SIGNAL | CSF_SYNC_OP_TIMELINE, so, 3};
        u32 first = 9;

        s1.cs = s.cs;
        s1.w = (u64 *)s.cs.cpu + 64;
        s1.n = 0;
        s_put(&s1, i_move48(80, data.va + 0x800));
        s_put(&s1, i_move48(82, 5));
        s_put(&s1, i_sync_wait64(80, 82, 1));       /* until [data+0x800] > 5 */
        ((u64 *)data.cpu)[0x100] = 0;
        CHECK_EQ(submit(&t, g, 1, s.cs.va + 512, s1.n * 8, &sig1, 1), 0);
        CHECK_EQ(t.h.sim.csg[0].cs[1].blocked, SIM_BLOCK_SYNC);
        n0 = t.h.sim.csg[0].cs[0].executed;
        CHECK_EQ(submit(&t, g, 0, s.cs.va, s.n * 8, (struct csf_sync_op[]){wait1, sig0}, 2), 0);
        CHECK_EQ(grp(&t, g)->queues[0]->insert, 128);           /* held back */
        CHECK_EQ(t.h.sim.csg[0].cs[0].executed, n0);
        pt = 3;
        CHECK_EQ(so_wait(&t, &so, &pt, 1, 0, 0, NULL), -MK_ETIME);
        CHECK_EQ(so_wait(&t, &so, &pt, 1, CSF_WAIT_AVAILABLE, 0, &first), 0);   /* submitted */
        CHECK_EQ(so_point(&t, so), 1);
        {
            struct csf_syncobj_timeline_array a;
            u64 p = 0;

            (void)a;
            CHECK_EQ(so_array(&t, MALIKM_NR_SYNCOBJ_QUERY, &so, &p, 1, CSF_QUERY_LAST_SUBMITTED), 0);
            CHECK_EQ(p, 3);
        }
        ((u64 *)data.cpu)[0x100] = 6;           /* the CPU lets queue 1 go */
        CHECK_EQ(so_wait(&t, &so, &pt, 1, 0, 2000000000ll, NULL), 0);
        CHECK_EQ(so_point(&t, so), 3);
        CHECK_EQ(grp(&t, g)->queues[0]->insert, 256);
        CHECK_EQ(t.h.sim.csg[0].cs[1].sync_waits, 1);
    }
    /* An empty stream: its fence is the previous job's (and its waits). */
    {
        struct csf_sync_op sig = {CSF_SYNC_OP_SIGNAL | CSF_SYNC_OP_TIMELINE, so, 4};

        CHECK_EQ(submit(&t, g, 0, 0, 0, &sig, 1), 0);
        CHECK_EQ(so_point(&t, so), 4);
        CHECK_EQ(grp(&t, g)->queues[0]->insert, 256);
    }
    /* Checked before anything is done: bad queue, unaligned stream, a wait
     * on a point nothing signals, a bad handle. */
    {
        struct csf_sync_op w9 = {CSF_SYNC_OP_TIMELINE, so, 9};
        struct csf_sync_op bad = {0, 77, 0};

        CHECK_EQ(submit(&t, g, 2, s.cs.va, 8, NULL, 0), -MK_EINVAL);
        CHECK_EQ(submit(&t, g, 0, s.cs.va + 8, 8, NULL, 0), -MK_EINVAL);
        CHECK_EQ(submit(&t, g, 0, s.cs.va, 12, NULL, 0), -MK_EINVAL);
        CHECK_EQ(submit(&t, g, 0, s.cs.va, 8, &w9, 1), -MK_EINVAL);
        CHECK_EQ(submit(&t, g, 0, s.cs.va, 8, &bad, 1), -MK_EINVAL);
        CHECK_EQ(submit(&t, 9, 0, s.cs.va, 8, NULL, 0), -MK_EINVAL);
        CHECK_EQ(grp(&t, g)->queues[0]->submitted, 2);
    }
    /* Binary syncobjs: signal, reset, a wait with no fence. */
    {
        u32 b = so_create(&t, CSF_SYNCOBJ_CREATE_SIGNALED), c = so_create(&t, 0), first = 7;
        u32 hs[2] = {c, b};

        CHECK_EQ(so_wait(&t, &b, NULL, 1, 0, 0, NULL), 0);
        CHECK_EQ(so_wait(&t, &c, NULL, 1, 0, 0, NULL), -MK_EINVAL);
        CHECK_EQ(so_wait(&t, &c, NULL, 1, CSF_WAIT_FOR_SUBMIT, 1000, NULL), -MK_ETIME);
        CHECK_EQ(so_wait(&t, hs, NULL, 2, CSF_WAIT_FOR_SUBMIT, 0, &first), 0);
        CHECK_EQ(first, 1);
        CHECK_EQ(so_wait(&t, hs, NULL, 2, CSF_WAIT_FOR_SUBMIT | CSF_WAIT_ALL, 0, NULL), -MK_ETIME);
        CHECK_EQ(so_array(&t, MALIKM_NR_SYNCOBJ_SIGNAL, &c, NULL, 1, 0), 0);
        CHECK_EQ(so_wait(&t, hs, NULL, 2, CSF_WAIT_ALL, 0, NULL), 0);
        CHECK_EQ(so_array(&t, MALIKM_NR_SYNCOBJ_RESET, &b, NULL, 1, 0), 0);
        CHECK_EQ(so_wait(&t, &b, NULL, 1, 0, 0, NULL), -MK_EINVAL);
        /* Transfer a timeline point into a binary syncobj, and back. */
        {
            struct csf_syncobj_transfer tr = {so, b, 3, 0, 0, 0};

            CHECK_EQ(drm(&t, MALIKM_NR_SYNCOBJ_TRANSFER, &tr, sizeof(tr)), 0);
            CHECK_EQ(so_wait(&t, &b, NULL, 1, 0, 0, NULL), 0);
            tr.src_handle = b;
            tr.src_point = 0;
            tr.dst_handle = so;
            tr.dst_point = 10;
            CHECK_EQ(drm(&t, MALIKM_NR_SYNCOBJ_TRANSFER, &tr, sizeof(tr)), 0);
            CHECK_EQ(so_point(&t, so), 10);
            tr.src_handle = so;
            tr.src_point = 11;
            CHECK_EQ(drm(&t, MALIKM_NR_SYNCOBJ_TRANSFER, &tr, sizeof(tr)), -MK_EINVAL);
        }
        /* TIMELINE_SIGNAL from the CPU. */
        {
            u64 p = 12;

            CHECK_EQ(so_array(&t, MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL, &so, &p, 1, 0), 0);
            CHECK_EQ(so_point(&t, so), 12);
        }
        /* The sync-file stand-in: export a pending fence, import it elsewhere. */
        {
            struct stream s2;
            MALIKM_SYNCOBJ_SEQ q = {so, 0, 0};
            struct csf_sync_op sig = {CSF_SYNC_OP_SIGNAL | CSF_SYNC_OP_TIMELINE, so, 13};

            s2.cs = s.cs;
            s2.w = (u64 *)s.cs.cpu + 128;
            s2.n = 0;
            s_put(&s2, i_move48(80, data.va + 0x800));
            s_put(&s2, i_move48(82, 6));
            s_put(&s2, i_sync_wait64(80, 82, 1));   /* until [data+0x800] > 6 */
            CHECK_EQ(submit(&t, g, 1, s.cs.va + 1024, s2.n * 8, &sig, 1), 0);
            CHECK_EQ(drm(&t, MALIKM_NR_SYNCOBJ_EXPORT_SEQ, &q, sizeof(q)), 0);
            CHECK(q.Seq != 0);
            q.Handle = c;
            CHECK_EQ(drm(&t, MALIKM_NR_SYNCOBJ_IMPORT_SEQ, &q, sizeof(q)), 0);
            CHECK_EQ(so_wait(&t, &c, NULL, 1, 0, 0, NULL), -MK_ETIME);
            q.Seq = MALIKM_SEQ_LATEST;
            q.Handle = b;
            CHECK_EQ(drm(&t, MALIKM_NR_SYNCOBJ_IMPORT_SEQ, &q, sizeof(q)), 0);
            CHECK_EQ(so_wait(&t, &b, NULL, 1, 0, 0, NULL), -MK_ETIME);
            ((u64 *)data.cpu)[0x100] = 7;
            CHECK_EQ(so_wait(&t, &c, NULL, 1, 0, 1000000000, NULL), 0);
            CHECK_EQ(so_wait(&t, &b, NULL, 1, 0, 0, NULL), 0);
            q.Handle = c;
            CHECK_EQ(drm(&t, MALIKM_NR_SYNCOBJ_EXPORT_SEQ, &q, sizeof(q)), 0);
            CHECK_EQ(q.Seq, 0);                 /* already done */
        }
    }
    /* GET_STATE of a healthy group; destroy; the slot and AS come back. */
    {
        struct csf_group_get_state_args st = {g, 9, 9, 0};
        struct csf_group_destroy_args gd = {g, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_GROUP_GET_STATE, &st, sizeof(st)), 0);
        CHECK_EQ(st.state, 0);
        CHECK_EQ(st.fatal_queues, 0);
        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_GROUP_DESTROY, &gd, sizeof(gd)), 0);
        CHECK_EQ(t.h.sim.csg[0].terminates, 1);
        CHECK(t.h.dev.as_owner[1] == NULL);
        CHECK_EQ(t.h.sim.as[1].act_transcfg, AS_TRANSCFG_ADRMODE_UNMAPPED);
        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_GROUP_DESTROY, &gd, sizeof(gd)), -MK_EINVAL);
    }
    stop(&t);
}

/*
 * The tiler heap the way Mesa drives it (pan_csf.c): an init stream that
 * sets the heap context and the tiler OOM handler, draw streams with
 * HEAP_OPERATION, RUN_IDVS, FINISH_TILING, RUN_FRAGMENT and
 * FINISH_FRAGMENT of the chunks the tiler context reports.
 */
struct heapcase {
    struct tctx t;
    u32 vm, g, heap;
    u64 ctx_va, chunk0;
    struct stream s;
    struct buf desc;            /* tiler context at 0, heap descriptor at 0x100, FBD at 0x200 */
    u32 so;
    u64 point;
};

static void heap_setup(struct heapcase *hc, struct sim_cfg c, u32 init_chunks, u32 max_chunks)
{
    struct tctx *t = &hc->t;
    struct csf_heap_create_args a;

    CHECK_EQ(start(t, c), 0);
    hc->vm = vm_create(t, NULL);
    hc->s.cs = mkbuf(t, hc->vm, 0x10000, 0, CSF_BIND_MAP_NOEXEC);
    hc->desc = mkbuf(t, hc->vm, 0x1000, 0, CSF_BIND_MAP_NOEXEC);
    hc->g = group_create(t, hc->vm, 1, NULL);
    memset(&a, 0, sizeof(a));
    a.vm_id = hc->vm;
    a.initial_chunk_count = init_chunks;
    a.chunk_size = 256 * 1024;
    a.max_chunks = max_chunks;
    a.target_in_flight = 65535;
    CHECK_EQ(drm(t, MALIKM_NR_PANTHOR_TILER_HEAP_CREATE, &a, sizeof(a)), 0);
    hc->heap = a.handle;
    hc->ctx_va = a.tiler_heap_ctx_gpu_va;
    hc->chunk0 = a.first_heap_chunk_gpu_va;
    /* Mesa's TILER_HEAP descriptor and tiler context. */
    {
        u8 *d = hc->desc.cpu;
        u64 v;

        *(u32 *)(d + 0x104) = 256 * 1024;
        v = hc->chunk0;
        memcpy(d + 0x108, &v, 8);
        v = hc->chunk0 + 64;
        memcpy(d + 0x110, &v, 8);
        v = hc->chunk0 + 256 * 1024;
        memcpy(d + 0x118, &v, 8);
        v = hc->desc.va + 0x100;
        memcpy(d + 24, &v, 8);
    }
    hc->so = so_create(t, 0);
    hc->point = 0;
}

static void heap_init_stream(struct heapcase *hc)
{
    struct stream *s = &hc->s;
    u64 *handler;
    u32 hn = 0;

    /* The OOM handler at +0x800: render what was tiled, give the chunks back. */
    handler = (u64 *)s->cs.cpu + 256;
    /* Save the draw's registers it uses (Mesa's handler saves more). */
    handler[hn++] = i_move48(94, hc->desc.va + 0x300);
    handler[hn++] = i_store(40, 94, 0x3, 0);
    handler[hn++] = i_wait(1);
    handler[hn++] = i_move48(40, hc->desc.va + 0x200);
    handler[hn++] = i_sb(4, 0);
    handler[hn++] = i_fragment();
    handler[hn++] = i_wait(0x10);
    handler[hn++] = i_move48(60, hc->desc.va);
    handler[hn++] = i_load(64, 60, 0xf, 40);
    handler[hn++] = i_wait(1);
    handler[hn++] = i_finish_frag(0, 66, 64);
    handler[hn++] = i_move48(56, 0);
    handler[hn++] = i_store(56, 60, 0x3, 40);
    handler[hn++] = i_store(56, 60, 0x3, 48);
    handler[hn++] = i_wait(1);
    handler[hn++] = i_load(40, 94, 0x3, 0);
    handler[hn++] = i_wait(1);
    s_begin(s);
    s_put(s, i_move48(72, hc->ctx_va));
    s_put(s, i_heap_set(72));
    s_put(s, i_move48(86, hc->s.cs.va + 0x800));
    s_put(s, i_move32(88, hn * 8));
    s_put(s, i_exc(86, 88));
}

static void heap_draw_stream(struct heapcase *hc, u32 at, u32 draws)
{
    struct stream *s = &hc->s;

    s->w = (u64 *)s->cs.cpu + at;
    s->n = 0;
    s_put(s, i_req_res());
    s_put(s, i_sb(2, 0));
    s_put(s, i_heap_op(0));                             /* vt_start */
    s_put(s, i_move48(40, hc->desc.va));                /* TILER_CTX */
    for (u32 i = 0; i < draws; i++)
        s_put(s, i_idvs());
    s_put(s, i_finish_tiling());
    s_put(s, i_heap_op(1));                             /* vt_end */
    s_put(s, i_move48(40, hc->desc.va + 0x200));        /* FBD */
    s_put(s, i_sb(4, 0));
    s_put(s, i_fragment());
    s_put(s, i_wait(0x10));
    s_put(s, i_move48(90, hc->desc.va));
    s_put(s, i_load(86, 90, 0xf, 40));
    s_put(s, i_wait(1));
    s_put(s, i_finish_frag(1, 88, 86));
    s_put(s, i_move48(56, 0));
    s_put(s, i_store(56, 90, 0x3, 40));
    s_put(s, i_store(56, 90, 0x3, 48));
    s_put(s, i_wait(1));
    s_put(s, i_move32(74, 0));
    s_put(s, i_flush(74));
    s_put(s, i_wait(1));
}

static s32 heap_submit(struct heapcase *hc, u32 at, u32 n)
{
    struct csf_sync_op sig = {CSF_SYNC_OP_SIGNAL | CSF_SYNC_OP_TIMELINE, hc->so, ++hc->point};

    return submit(&hc->t, hc->g, 0, hc->s.cs.va + at * 8, n * 8, &sig, 1);
}

static void test_heap(void)
{
    struct heapcase hc;
    struct sim_cfg c = good_cfg();
    struct sim_heap *h;
    struct csf_queue *q;
    u32 n;

    puts("== malicsf: tiler heap, TILER_OOM grows it, then incremental rendering past max_chunks");
    c.tiler_bytes = 640 * 1024;     /* 2.5 chunks of 256 KiB per draw */
    heap_setup(&hc, c, 1, 2);
    CHECK_EQ(hc.heap, hc.vm << 16);
    CHECK_EQ(hc.ctx_va >> 47, 1);                       /* the kernel's half of the VM */
    heap_init_stream(&hc);
    n = hc.s.n;
    CHECK_EQ(heap_submit(&hc, 0, n), 0);
    heap_draw_stream(&hc, 64, 1);
    CHECK_EQ(heap_submit(&hc, 64, hc.s.n), 0);
    CHECK_EQ(so_wait(&hc.t, &hc.so, &hc.point, 1, 0, 1000000000, NULL), 0);
    h = &hc.t.h.sim.heaps[0];
    q = grp(&hc.t, hc.g)->queues[0];
    CHECK_EQ(hc.t.h.sim.nheaps, 1);
    CHECK_EQ(h->ctx, hc.ctx_va);
    /* Chunk 1 initial, chunk 2 grown on the first OOM; the second OOM is
     * past max_chunks: 0, the handler renders, the chunks come back. */
    CHECK_EQ(q->oom_events, 2);
    CHECK_EQ(q->oom_grown, 1);
    CHECK_EQ(q->oom_refused, 1);
    CHECK_EQ(h->from_host, 1);
    CHECK_EQ(h->incremental, 1);
    CHECK_EQ(hc.t.h.sim.csg[0].cs[0].handlers, 1);
    CHECK_EQ(hc.t.h.sim.csg[0].cs[0].idvs, 1);
    CHECK_EQ(hc.t.h.sim.csg[0].cs[0].fragments, 2);     /* incremental + final */
    CHECK_EQ(h->vt_start, 1);
    CHECK_EQ(h->vt_end, 1);
    CHECK_EQ(h->frag_end, 1);
    CHECK_EQ(h->ndone, 0);                              /* every chunk handed back */
    CHECK_EQ(h->nfree + (h->cur ? 1 : 0), 2);
    CHECK_EQ(csf_vm_get(&hc.t.f, hc.vm)->heaps[0].chunk_count, 2);
    /* Another draw: the two chunks are reused, the third half-chunk is OOM again. */
    heap_draw_stream(&hc, 160, 1);
    CHECK_EQ(heap_submit(&hc, 160, hc.s.n), 0);
    CHECK_EQ(so_wait(&hc.t, &hc.so, &hc.point, 1, 0, 1000000000, NULL), 0);
    CHECK_EQ(q->oom_grown, 1);
    CHECK_EQ(q->oom_refused, 2);
    CHECK_EQ(hc.t.h.sim.error, NULL);
    /* A heap address that is not this VM's ends the group. */
    {
        u64 got = 0;

        CHECK_EQ(csf_heap_grow(&hc.t.h.dev, csf_vm_get(&hc.t.f, hc.vm), hc.ctx_va + 8, 0, 0, &got), -MK_EINVAL);
        CHECK_EQ(csf_heap_grow(&hc.t.h.dev, csf_vm_get(&hc.t.f, hc.vm), hc.ctx_va + 64, 0, 0, &got), -MK_EINVAL);
    }
    /* Destroy: chunks unmapped before they are freed (check_frees). */
    {
        struct csf_heap_destroy_args d = {hc.heap, 0};

        CHECK_EQ(drm(&hc.t, MALIKM_NR_PANTHOR_TILER_HEAP_DESTROY, &d, sizeof(d)), 0);
        CHECK_EQ(drm(&hc.t, MALIKM_NR_PANTHOR_TILER_HEAP_DESTROY, &d, sizeof(d)), -MK_EINVAL);
        CHECK_EQ(csf_vm_get(&hc.t.f, hc.vm)->heap_chunks_live, 0);
    }
    stop(&hc.t);

    puts("== malicsf: tiler heap, growth within max_chunks, no incremental rendering");
    c.tiler_bytes = 640 * 1024;
    heap_setup(&hc, c, 1, 8);
    heap_init_stream(&hc);
    CHECK_EQ(heap_submit(&hc, 0, hc.s.n), 0);
    heap_draw_stream(&hc, 64, 2);
    CHECK_EQ(heap_submit(&hc, 64, hc.s.n), 0);
    CHECK_EQ(so_wait(&hc.t, &hc.so, &hc.point, 1, 0, 1000000000, NULL), 0);
    q = grp(&hc.t, hc.g)->queues[0];
    /* 2 draws of 2.5 chunks, less each chunk's 64-byte header: 6 chunks, 5 grown. */
    CHECK_EQ(q->oom_grown, 5);
    CHECK_EQ(q->oom_refused, 0);
    CHECK_EQ(hc.t.h.sim.heaps[0].incremental, 0);
    stop(&hc.t);
}

static void test_faults(void)
{
    struct tctx t;
    struct stream s;
    struct buf data;
    struct sim_cfg c;
    u32 vm, g, so;
    u64 pt;

    puts("== malicsf: a CS fault the group survives (ERROR_BARRIER), a fatal error it does not");
    c = good_cfg();
    c.fault_opcode = 50 + 1;        /* TRACE_POINT raises a recoverable fault */
    CHECK_EQ(start(&t, c), 0);
    vm = vm_create(&t, NULL);
    s.cs = mkbuf(&t, vm, 0x10000, 0, CSF_BIND_MAP_NOEXEC);
    data = mkbuf(&t, vm, 0x1000, 0, CSF_BIND_MAP_NOEXEC);
    g = group_create(&t, vm, 1, NULL);
    so = so_create(&t, 0);
    s_begin(&s);
    s_put(&s, i_trace());
    s_put(&s, i_move48(80, data.va));
    s_put(&s, i_move32(10, 1));
    s_put(&s, i_store(10, 80, 1, 0));           /* skipped: error state */
    s_put(&s, i_wait(1));
    pt = 1;
    CHECK_EQ(submit(&t, g, 0, s.cs.va, s.n * 8, (struct csf_sync_op[]){{CSF_SYNC_OP_SIGNAL | 1, so, 1}}, 1), 0);
    CHECK_EQ(so_wait(&t, &so, &pt, 1, 0, 1000000000, NULL), 0);
    CHECK_EQ(t.h.dev.cs_faults, 1);
    CHECK_EQ(t.h.dev.jobs_failed, 1);
    CHECK_EQ(t.h.sim.csg[0].cs[0].faults_recovered, 1);
    CHECK_EQ(t.h.sim.csg[0].cs[0].error_syncs, 1);
    CHECK_EQ(((u32 *)data.cpu)[0], 0);
    {
        struct csf_group_get_state_args st = {g, 0, 0, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_GROUP_GET_STATE, &st, sizeof(st)), 0);
        CHECK_EQ(st.state, 0);
    }
    /* The next job runs normally. */
    s_begin(&s);
    s_put(&s, i_move48(80, data.va));
    s_put(&s, i_move32(10, 2));
    s_put(&s, i_store(10, 80, 1, 0));
    s_put(&s, i_wait(1));
    pt = 2;
    CHECK_EQ(submit(&t, g, 0, s.cs.va, s.n * 8, (struct csf_sync_op[]){{CSF_SYNC_OP_SIGNAL | 1, so, 2}}, 1), 0);
    CHECK_EQ(so_wait(&t, &so, &pt, 1, 0, 1000000000, NULL), 0);
    CHECK_EQ(((u32 *)data.cpu)[0], 2);
    CHECK_EQ(t.h.dev.jobs_done, 1);
    stop(&t);

    puts("== malicsf: a fatal CS error ends the group (FATAL_FAULT, fatal_queues)");
    c = good_cfg();
    c.bad_opcode = 13 + 1;          /* an opcode v10 does not have */
    CHECK_EQ(start(&t, c), 0);
    vm = vm_create(&t, NULL);
    s.cs = mkbuf(&t, vm, 0x10000, 0, CSF_BIND_MAP_NOEXEC);
    g = group_create(&t, vm, 1, NULL);
    so = so_create(&t, 0);
    s_begin(&s);
    s_put(&s, op(13));
    pt = 1;
    CHECK_EQ(submit(&t, g, 0, s.cs.va, 8, (struct csf_sync_op[]){{CSF_SYNC_OP_SIGNAL | 1, so, 1}}, 1), 0);
    CHECK_EQ(so_wait(&t, &so, &pt, 1, 0, 1000000000, NULL), 0);    /* signalled, with an error */
    {
        struct csf_group_get_state_args st = {g, 0, 0, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_GROUP_GET_STATE, &st, sizeof(st)), 0);
        CHECK_EQ(st.state, CSF_GROUP_STATE_FATAL_FAULT);
        CHECK_EQ(st.fatal_queues, 1);
    }
    CHECK_EQ(submit(&t, g, 0, s.cs.va, 8, NULL, 0), -MK_EINVAL);
    CHECK_EQ(t.h.sim.csg[0].terminates, 1);
    CHECK(t.h.dev.slots[0].g == NULL);
    /* The slot is free for a new group. */
    CHECK(group_create(&t, vm, 1, NULL) != 0);
    stop(&t);

    puts("== malicsf: an MMU fault makes the VM unusable and ends its groups");
    CHECK_EQ(start(&t, good_cfg()), 0);
    vm = vm_create(&t, NULL);
    s.cs = mkbuf(&t, vm, 0x10000, 0, CSF_BIND_MAP_NOEXEC);
    g = group_create(&t, vm, 1, NULL);
    so = so_create(&t, 0);
    s_begin(&s);
    s_put(&s, i_move48(80, 0x7000000000ull));   /* nothing there */
    s_put(&s, i_store(10, 80, 1, 0));
    s_put(&s, i_wait(1));
    pt = 1;
    CHECK_EQ(submit(&t, g, 0, s.cs.va, s.n * 8, (struct csf_sync_op[]){{CSF_SYNC_OP_SIGNAL | 1, so, 1}}, 1), 0);
    CHECK_EQ(so_wait(&t, &so, &pt, 1, 0, 1000000000, NULL), 0);
    CHECK_EQ(t.h.dev.mmu_faults, 1);
    {
        struct csf_vm_get_state_args st = {vm, 0};
        struct csf_group_get_state_args gs = {g, 0, 0, 0};
        u64 va = 0x40000000;

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_VM_GET_STATE, &st, sizeof(st)), 0);
        CHECK_EQ(st.state, 1);
        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_GROUP_GET_STATE, &gs, sizeof(gs)), 0);
        CHECK_EQ(gs.state, CSF_GROUP_STATE_FATAL_FAULT);
        CHECK_EQ(bind1(&t, vm, 0, CSF_BIND_TYPE_UNMAP, 0, 0, &va, 4096, NULL, 0), -MK_EINVAL);
        CHECK(t.h.dev.as_owner[1] == NULL);
    }
    stop(&t);

    puts("== malicsf: a job that never finishes times out (TIMEDOUT), the group ends");
    c = good_cfg();
    c.stall_runs = 1;
    CHECK_EQ(start(&t, c), 0);
    vm = vm_create(&t, NULL);
    s.cs = mkbuf(&t, vm, 0x10000, 0, CSF_BIND_MAP_NOEXEC);
    g = group_create(&t, vm, 1, NULL);
    so = so_create(&t, 0);
    s_begin(&s);
    s_put(&s, op(4));               /* RUN_COMPUTE, which never ends here */
    pt = 1;
    CHECK_EQ(submit(&t, g, 0, s.cs.va, 8, (struct csf_sync_op[]){{CSF_SYNC_OP_SIGNAL | 1, so, 1}}, 1), 0);
    CHECK_EQ(so_wait(&t, &so, &pt, 1, 0, 1000000000ll, NULL), -MK_ETIME);
    CHECK_EQ(so_wait(&t, &so, &pt, 1, 0, 10000000000ll, NULL), 0);
    {
        struct csf_group_get_state_args gs = {g, 0, 0, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_GROUP_GET_STATE, &gs, sizeof(gs)), 0);
        CHECK_EQ(gs.state, CSF_GROUP_STATE_TIMEDOUT);
        CHECK_EQ(t.h.dev.jobs_timed_out, 1);
    }
    stop(&t);
}

static void test_limits(void)
{
    struct tctx t;
    u32 vm, vms[8], i;
    s32 r = 0;

    puts("== malicsf: one CSG per group (8 slots), seven user address spaces");
    CHECK_EQ(start(&t, good_cfg()), 0);
    vm = vm_create(&t, NULL);
    for (i = 0; i < 8; i++)
        CHECK(group_create(&t, vm, 1, NULL) != 0);
    CHECK_EQ(group_create(&t, vm, 1, &r), 0);
    CHECK_EQ(r, -MK_EBUSY);
    CHECK_EQ(t.h.dev.as_owner[1] == csf_vm_get(&t.f, vm), 1);
    for (i = 0; i < 8; i++) {
        struct csf_group_destroy_args gd = {i + 1, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_GROUP_DESTROY, &gd, sizeof(gd)), 0);
    }
    CHECK(t.h.dev.as_owner[1] == NULL);
    for (i = 0; i < 8; i++)
        vms[i] = vm_create(&t, NULL);
    for (i = 0; i < 7; i++)
        CHECK(group_create(&t, vms[i], 1, NULL) != 0);
    CHECK_EQ(group_create(&t, vms[7], 1, &r), 0);
    CHECK_EQ(r, -MK_EBUSY);
    /* Priorities and masks GROUP_PRIORITIES_INFO and GPU_INFO allow. */
    {
        struct csf_vm_destroy_args d = {vms[0], 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_VM_DESTROY, &d, sizeof(d)), 0);
        /* Its group still holds it and its AS. */
        CHECK(t.h.dev.as_owner[1] != NULL);
    }
    stop(&t);
}

static void test_fini_open(void)
{
    struct tctx t;
    struct stream s;
    u32 vm, g;

    puts("== malicsf: stopped with a file open (removal), the file closed afterwards");
    CHECK_EQ(start(&t, good_cfg()), 0);
    vm = vm_create(&t, NULL);
    s.cs = mkbuf(&t, vm, 0x10000, CSF_BO_WB_MMAP, CSF_BIND_MAP_NOEXEC);
    g = group_create(&t, vm, 2, NULL);
    CHECK(g != 0);
    CHECK(s.cs.cpu != NULL);
    {
        struct csf_heap_create_args a = {vm, 1, 256 * 1024, 4, 1, 0, 0, 0};

        CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_TILER_HEAP_CREATE, &a, sizeof(a)), 0);
    }
    csf_fini(&t.h.dev);
    CHECK_EQ(t.h.dev.gone, 1);
    CHECK_EQ(t.h.sim.mcu_status, MCU_STATUS_DISABLED);
    CHECK_EQ(drm(&t, MALIKM_NR_PANTHOR_VM_CREATE, &(struct csf_vm_create_args){0, 0, 0}, sizeof(struct csf_vm_create_args)),
             -MK_ENODEV);
    t.h.os.lock(&t.h);
    csf_file_close(&t.h.dev, &t.f);
    t.h.os.unlock(&t.h);
    CHECK(t.h.sim.error == NULL);
    CHECK_EQ(sim_live_allocs(&t.h.sim), 0);
    CHECK_EQ(t.h.user_maps, 0);
    CHECK(t.h.dev.mcu_maps == NULL);
    sim_free_all(&t.h.sim);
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
    test_query();
    test_vm_bo();
    test_submit();
    test_heap();
    test_faults();
    test_limits();
    test_fini_open();
    free(fw);
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
