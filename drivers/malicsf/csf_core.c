// SPDX-License-Identifier: GPL-2.0
/*
 * malicsf core: bring-up on top of g610_core (M1), kernel objects in the
 * MCU's address space, user VMs (page tables, VM_BIND, the KMD VA
 * allocator of mesa-patches/0089, address spaces), BOs and tiler heaps.
 * Written from panthor_device.c, panthor_mmu.c, panthor_gem.c and
 * panthor_heap.c.
 */
#include "csf.h"

#define CTX(d)          ((d)->os->p.ctx)

void *csf_zalloc(struct csf_dev *d, usize n)
{
    return d->os->zalloc(CTX(d), n);
}

void csf_free(struct csf_dev *d, void *p)
{
    if (p)
        d->os->kfree(CTX(d), p);
}

void csf_log(struct csf_dev *d, const char *name, u64 v)
{
    d->os->p.log(CTX(d), name, v);
}

void csf_msg(struct csf_dev *d, const char *text)
{
    d->os->p.msg(CTX(d), text);
}

u32 csf_rd(struct csf_dev *d, u32 off)
{
    return d->os->p.rd(CTX(d), off);
}

void csf_wr(struct csf_dev *d, u32 off, u32 v)
{
    d->os->p.wr(CTX(d), off, v);
}

u64 csf_now_us(struct csf_dev *d)
{
    return d->os->p.now_us(CTX(d));
}

static void wr64(struct csf_dev *d, u32 off, u64 v)
{
    csf_wr(d, off, (u32)v);
    csf_wr(d, off + 4, (u32)(v >> 32));
}

static u64 rd64(struct csf_dev *d, u32 off)
{
    u32 lo = csf_rd(d, off), hi = csf_rd(d, off + 4);

    return lo | ((u64)hi << 32);
}

/* ---------------------------------------------------------------- */
/* MMU commands (panthor_mmu.c)                                      */
/* ---------------------------------------------------------------- */

static int as_wait(struct csf_dev *d, u32 as)
{
    if (d->gone)
        return 0;
    return g610_poll(&d->g, AS_BASE(as) + AS_STATUS, AS_STATUS_ACTIVE, 0, 100000);
}

static int as_cmd(struct csf_dev *d, u32 as, u32 cmd)
{
    if (d->gone)
        return 0;
    if (as_wait(d, as))
        return -1;
    csf_wr(d, AS_BASE(as) + AS_COMMAND, cmd);
    return as_wait(d, as);
}

/* panthor_gpu_flush_caches(): clean+invalidate L2 and LSC. */
int csf_gpu_flush(struct csf_dev *d)
{
    const struct g610_plat *p = &d->os->p;
    u32 got;

    if (d->gone)
        return 0;
    csf_wr(d, GPU_INT_CLEAR, GPU_IRQ_CLEAN_CACHES_COMPLETED);
    (void)p->wait_gpu_irq(p->ctx, 0, 0);
    p->barrier(p->ctx);
    csf_wr(d, GPU_CMD, GPU_CMD_FLUSH_CACHES(GPU_CACHE_CLEAN | GPU_CACHE_INV, GPU_CACHE_CLEAN | GPU_CACHE_INV, 0));
    got = p->wait_gpu_irq(p->ctx, GPU_IRQ_CLEAN_CACHES_COMPLETED, 100);
    if (got & GPU_IRQ_CLEAN_CACHES_COMPLETED)
        return 0;
    if (csf_rd(d, GPU_INT_RAWSTAT) & GPU_IRQ_CLEAN_CACHES_COMPLETED) {
        csf_wr(d, GPU_INT_CLEAR, GPU_IRQ_CLEAN_CACHES_COMPLETED);
        return 0;
    }
    csf_log(d, "FlushTimeouts", 1);
    return -1;
}

/* panthor_vm_lock_region(). */
static int as_lock(struct csf_dev *d, u32 as, u64 start, u64 size)
{
    if (d->gone)
        return 0;
    if (as_wait(d, as))
        return -1;
    wr64(d, AS_BASE(as) + AS_LOCKADDR, g610_lock_region(start, size));
    return as_cmd(d, as, AS_COMMAND_LOCK);
}

/* panthor_vm_unlock_region(): flush, then UNLOCK. */
static int as_unlock(struct csf_dev *d, u32 as)
{
    int ret = csf_gpu_flush(d);

    if (as_cmd(d, as, AS_COMMAND_UNLOCK))
        ret = -1;
    return ret;
}

/* panthor_mmu_as_enable(). */
static int as_enable(struct csf_dev *d, u32 as, struct csf_vm *vm)
{
    csf_wr(d, MMU_INT_CLEAR, MMU_IRQ_AS(as));
    csf_wr(d, MMU_INT_MASK, csf_rd(d, MMU_INT_MASK) | MMU_IRQ_AS(as));
    if (as_wait(d, as))
        return -1;
    wr64(d, AS_BASE(as) + AS_TRANSTAB, vm->root.pa);
    wr64(d, AS_BASE(as) + AS_MEMATTR, g610_mair_to_memattr(G610_S1_MAIR, 0));
    wr64(d, AS_BASE(as) + AS_TRANSCFG, g610_transcfg(vm->va_bits, 0));
    return as_cmd(d, as, AS_COMMAND_UPDATE);
}

/* panthor_mmu_as_disable(): flush, then point the AS nowhere. */
static int as_disable(struct csf_dev *d, u32 as)
{
    int ret;

    if (d->gone)
        return 0;
    ret = csf_gpu_flush(d);
    if (as_wait(d, as))
        ret = -1;
    wr64(d, AS_BASE(as) + AS_TRANSTAB, 0);
    wr64(d, AS_BASE(as) + AS_MEMATTR, 0);
    wr64(d, AS_BASE(as) + AS_TRANSCFG, AS_TRANSCFG_ADRMODE_UNMAPPED);
    if (as_cmd(d, as, AS_COMMAND_UPDATE))
        ret = -1;
    csf_wr(d, MMU_INT_MASK, csf_rd(d, MMU_INT_MASK) & ~MMU_IRQ_AS(as));
    return ret;
}

/* ---------------------------------------------------------------- */
/* Sorted ranges: the VA allocator of every address space             */
/* ---------------------------------------------------------------- */

/* Index of the first range that ends above va. */
static u32 vma_lower(const struct csf_vma *a, u32 n, u64 va)
{
    u32 lo = 0, hi = n;

    while (lo < hi) {
        u32 mid = (lo + hi) / 2;

        if (a[mid].va + a[mid].size <= va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

/* First fit in [lo, hi), align a power of two. 0 if it is full. */
static u64 vma_gap(const struct csf_vma *a, u32 n, u64 lo, u64 hi, u64 size, u64 align)
{
    u64 va = (lo + align - 1) & ~(align - 1);
    u32 i = vma_lower(a, n, va);

    for (;;) {
        if (va + size > hi || va + size < va)
            return 0;
        if (i >= n || a[i].va >= va + size)
            return va;
        va = (a[i].va + a[i].size + align - 1) & ~(align - 1);
        i++;
        while (i < n && a[i].va + a[i].size <= va)
            i++;
    }
}

static int vma_insert(struct csf_dev *d, struct csf_vma **a, u32 *n, u32 *cap, const struct csf_vma *e)
{
    u32 i;

    if (*n == *cap) {
        u32 nc = *cap ? *cap * 2 : 64;
        struct csf_vma *na = csf_zalloc(d, (usize)nc * sizeof(*na));

        if (!na)
            return -MK_ENOMEM;
        if (*n)
            memcpy(na, *a, (usize)*n * sizeof(*na));
        csf_free(d, *a);
        *a = na;
        *cap = nc;
    }
    i = vma_lower(*a, *n, e->va);
    memmove(&(*a)[i + 1], &(*a)[i], (usize)(*n - i) * sizeof(**a));
    (*a)[i] = *e;
    (*n)++;
    return 0;
}

static void vma_remove(struct csf_vma *a, u32 *n, u32 i)
{
    memmove(&a[i], &a[i + 1], (usize)(*n - i - 1) * sizeof(*a));
    (*n)--;
}

/* ---------------------------------------------------------------- */
/* Kernel objects in the MCU VM (AS0, live)                          */
/* ---------------------------------------------------------------- */

int csf_mcu_map(struct csf_dev *d, struct csf_mem *m, u32 prot, u32 *mcu_va)
{
    const struct g610_plat *p = &d->os->p;
    struct csf_vma e;
    u64 va = vma_gap(d->mcu_maps, d->nmcu, d->mcu_va_start, d->mcu_va_end, m->size, 4096);
    u64 i;
    int ret = 0;

    if (!va)
        return -MK_ENOMEM;
    memset(&e, 0, sizeof(e));
    e.va = va;
    e.size = m->size;
    if (vma_insert(d, &d->mcu_maps, &d->nmcu, &d->mcu_cap, &e))
        return -MK_ENOMEM;
    if (as_lock(d, 0, va, m->size))
        ret = -MK_EIO;
    for (i = 0; !ret && i < m->size / 4096; i++)
        if (g610_vm_map(p, &d->g.vm, va + i * 4096, m->pa[i], 4096, prot))
            ret = -MK_ENOMEM;
    p->barrier(p->ctx);
    if (as_unlock(d, 0) && !ret)
        ret = -MK_EIO;
    if (ret) {
        csf_mcu_unmap(d, (u32)va, m->size);
        return ret;
    }
    *mcu_va = (u32)va;
    return 0;
}

void csf_mcu_unmap(struct csf_dev *d, u32 mcu_va, u64 size)
{
    u32 i = vma_lower(d->mcu_maps, d->nmcu, mcu_va);

    (void)as_lock(d, 0, mcu_va, size);
    (void)g610_vm_unmap(&d->g.vm, mcu_va, size);
    d->os->p.barrier(CTX(d));
    (void)as_unlock(d, 0);
    if (i < d->nmcu && d->mcu_maps[i].va == mcu_va)
        vma_remove(d->mcu_maps, &d->nmcu, i);
}

/* ---------------------------------------------------------------- */
/* User VM page tables: AArch64 4K stage 1 (io-pgtable-arm)          */
/* ---------------------------------------------------------------- */

static u32 lvl_shift(u32 lvl)
{
    return 12 + 9 * (3 - lvl);
}

static u64 pa_limit(struct csf_dev *d)
{
    u32 pa_bits = (d->info.mmu_features >> 8) & 0xff;

    return pa_bits >= 64 ? ~0ull : (1ull << pa_bits) - 1;
}

static int ptn_init(struct csf_dev *d, struct csf_ptn *n, u32 lvl)
{
    n->kva = d->os->p.alloc(CTX(d), 4096, pa_limit(d), &n->pa);
    if (!n->kva)
        return -MK_ENOMEM;
    if (lvl < 3) {
        n->child = csf_zalloc(d, 512 * sizeof(*n->child));
        if (!n->child) {
            d->os->p.free(CTX(d), (void *)n->kva, 4096);
            n->kva = NULL;
            return -MK_ENOMEM;
        }
    }
    return 0;
}

static void ptn_free(struct csf_dev *d, struct csf_ptn *n, u32 lvl)
{
    u32 i;

    if (n->child) {
        for (i = 0; i < 512; i++)
            if (n->child[i]) {
                ptn_free(d, n->child[i], lvl + 1);
                csf_free(d, n->child[i]);
            }
        csf_free(d, n->child);
    }
    if (n->kva)
        d->os->p.free(CTX(d), (void *)n->kva, 4096);
    memset(n, 0, sizeof(*n));
}

/* The level 3 table for va, made if create. */
static struct csf_ptn *pt_leaf(struct csf_dev *d, struct csf_vm *vm, u64 va, int create)
{
    struct csf_ptn *n = &vm->root;
    u32 lvl;

    for (lvl = vm->start_level; lvl < 3; lvl++) {
        u32 idx = (u32)((va >> lvl_shift(lvl)) & 0x1ff);
        struct csf_ptn *c = n->child[idx];

        if (!c) {
            if (!create)
                return NULL;
            c = csf_zalloc(d, sizeof(*c));
            if (!c)
                return NULL;
            if (ptn_init(d, c, lvl + 1)) {
                csf_free(d, c);
                return NULL;
            }
            n->child[idx] = c;
            n->kva[idx] = (c->pa & PTE_ADDR_MASK) | PTE_TYPE_TABLE;
        }
        n = c;
    }
    return n;
}

static u32 bind_prot(u32 flags)
{
    u32 prot = G610_PROT_READ;

    if (!(flags & CSF_BIND_MAP_READONLY))
        prot |= G610_PROT_WRITE;
    if (flags & CSF_BIND_MAP_NOEXEC)
        prot |= G610_PROT_NOEXEC;
    if (!(flags & CSF_BIND_MAP_UNCACHED))
        prot |= G610_PROT_CACHE;
    return prot;
}

static int pt_map(struct csf_dev *d, struct csf_vm *vm, u64 va, const u64 *pa, u64 pages, u32 flags)
{
    u64 attrs = g610_prot_to_pte(bind_prot(flags)), i;
    struct csf_ptn *leaf = NULL;

    for (i = 0; i < pages; i++) {
        u64 a = va + i * 4096;

        if (!leaf || !(a & 0x1fffff)) {
            leaf = pt_leaf(d, vm, a, 1);
            if (!leaf)
                return -MK_ENOMEM;
        }
        leaf->kva[(a >> 12) & 0x1ff] = (pa[i] & PTE_ADDR_MASK) | attrs | PTE_TYPE_PAGE;
    }
    return 0;
}

static void pt_unmap(struct csf_dev *d, struct csf_vm *vm, u64 va, u64 pages)
{
    struct csf_ptn *leaf = NULL;
    u64 i;

    for (i = 0; i < pages; i++) {
        u64 a = va + i * 4096;

        if (!leaf || !(a & 0x1fffff))
            leaf = pt_leaf(d, vm, a, 0);
        if (leaf)
            leaf->kva[(a >> 12) & 0x1ff] = 0;
    }
}

/* Page table updates of a VM, inside a locked region when it is live. */
static int vm_update_begin(struct csf_dev *d, struct csf_vm *vm, u64 va, u64 size)
{
    if (vm->as < 0)
        return 0;
    return as_lock(d, (u32)vm->as, va, size) ? -MK_EIO : 0;
}

static int vm_update_end(struct csf_dev *d, struct csf_vm *vm)
{
    d->os->p.barrier(CTX(d));
    if (vm->as < 0)
        return 0;
    return as_unlock(d, (u32)vm->as) ? -MK_EIO : 0;
}

/* ---------------------------------------------------------------- */
/* VMs                                                               */
/* ---------------------------------------------------------------- */

struct csf_vm *csf_vm_get(struct csf_file *f, u32 id)
{
    if (!id || id > CSF_FILE_VMS)
        return NULL;
    return f->vms[id - 1];
}

static void bo_unref(struct csf_dev *d, struct csf_bo *bo);

static void vm_free(struct csf_dev *d, struct csf_vm *vm)
{
    u32 i;

    for (i = 0; i < vm->nmaps; i++)
        if (vm->maps[i].bo)
            bo_unref(d, vm->maps[i].bo);
    csf_free(d, vm->maps);
    if (vm->heap_ctx.size)
        d->os->mem_free(CTX(d), &vm->heap_ctx);
    ptn_free(d, &vm->root, vm->start_level);
    csf_free(d, vm);
}

void csf_vm_put(struct csf_dev *d, struct csf_vm *vm)
{
    if (vm && --vm->refs == 0)
        vm_free(d, vm);
}

/* Give the VM an address space (1..7) for a group. */
int csf_vm_as_get(struct csf_dev *d, struct csf_vm *vm)
{
    u32 as;

    if (vm->as >= 0) {
        vm->active_groups++;
        return 0;
    }
    for (as = 1; as < 8; as++)
        if (!d->as_owner[as] && (d->info.as_present & (1u << as)))
            break;
    if (as == 8)
        return -MK_EBUSY;
    if (as_enable(d, as, vm)) {
        (void)as_disable(d, as);
        return -MK_EIO;
    }
    d->as_owner[as] = vm;
    vm->as = (int)as;
    vm->active_groups = 1;
    return 0;
}

void csf_vm_as_put(struct csf_dev *d, struct csf_vm *vm)
{
    if (vm->as < 0 || --vm->active_groups)
        return;
    (void)as_disable(d, (u32)vm->as);
    d->as_owner[vm->as] = NULL;
    vm->as = -1;
}

/* An MMU fault: the VM is unusable from now on, its groups end. */
void csf_vm_fault(struct csf_dev *d, struct csf_vm *vm)
{
    struct csf_file *f;
    u32 i;

    if (vm->unusable)
        return;
    vm->unusable = 1;
    for (f = d->files; f; f = f->next)
        for (i = 0; i < CSF_FILE_GROUPS; i++)
            if (f->groups[i] && f->groups[i]->vm == vm)
                csf_group_kill(d, f->groups[i], CSF_GROUP_STATE_FATAL_FAULT, -MK_EIO);
}

/* panthor_vm_create_check_args(). */
s32 csf_vm_create(struct csf_dev *d, struct csf_file *f, u8 *b, usize len)
{
    struct csf_vm_create_args *a = (struct csf_vm_create_args *)b;
    u32 va_bits = d->info.mmu_features & 0xff, i;
    u64 full = 1ull << va_bits, user, kr;
    struct csf_vm *vm;
    int ret;

    if (len < sizeof(*a) || a->flags)
        return -MK_EINVAL;
    for (i = 0; i < CSF_FILE_VMS && f->vms[i]; i++)
        ;
    if (i == CSF_FILE_VMS)
        return -MK_ENOSPC;
    user = a->user_va_range ? a->user_va_range : (full > (1ull << 32) ? full / 2 : full - (256ull << 20));
    if (user > full - (256ull << 20)) {
        if (a->user_va_range)
            return -MK_EINVAL;
        user = full - (256ull << 20);
    }
    kr = full - user;
    while (kr & (kr - 1))
        kr &= kr - 1;                   /* rounddown_pow_of_two */

    vm = csf_zalloc(d, sizeof(*vm));
    if (!vm)
        return -MK_ENOMEM;
    vm->refs = 1;
    vm->as = -1;
    vm->va_bits = va_bits;
    vm->start_level = 4 - (va_bits - 12 + 8) / 9;
    vm->kernel_start = full - kr;
    vm->kernel_end = full;
    vm->user_start = 0x2000000ull;      /* Linux Panfrost's and Mesa's PAN_VA_USER_START */
    vm->user_end = CSF_MIN(user, vm->kernel_start);
    vm->heap_stride = CSF_HEAP_CTX_SIZE;
    {
        u32 line = 1u << ((d->info.l2_features & 0xff) ? (d->info.l2_features & 0xff) : 6);

        if (line > vm->heap_stride)
            vm->heap_stride = line;     /* panthor_heap_ctx_stride() */
    }
    ret = ptn_init(d, &vm->root, vm->start_level);
    if (ret) {
        csf_free(d, vm);
        return ret;
    }
    vm->id = i + 1;
    f->vms[i] = vm;
    a->id = vm->id;
    a->user_va_range = vm->kernel_start;
    return 0;
}

static void heap_free_all(struct csf_dev *d, struct csf_vm *vm);

s32 csf_vm_destroy(struct csf_dev *d, struct csf_file *f, u32 id)
{
    struct csf_vm *vm = csf_vm_get(f, id);
    u32 i;

    if (!vm)
        return -MK_EINVAL;
    /* Groups keep their VM; tear the user part down now, as panthor does
     * (panthor_vm_destroy unmaps everything). */
    f->vms[id - 1] = NULL;
    vm->destroyed = 1;
    for (i = 0; i < vm->nmaps;) {
        struct csf_vma *m = &vm->maps[i];

        if (!m->bo) {
            i++;
            continue;
        }
        if (!vm_update_begin(d, vm, m->va, m->size)) {
            pt_unmap(d, vm, m->va, m->size / 4096);
            (void)vm_update_end(d, vm);
        }
        bo_unref(d, m->bo);
        vma_remove(vm->maps, &vm->nmaps, i);
    }
    heap_free_all(d, vm);
    csf_vm_put(d, vm);
    return 0;
}

/* A kernel object in the VM's kernel range. */
int csf_vm_kmap(struct csf_dev *d, struct csf_vm *vm, struct csf_mem *m, u32 flags, u64 *va)
{
    struct csf_vma e;
    int ret;

    memset(&e, 0, sizeof(e));
    e.va = vma_gap(vm->maps, vm->nmaps, vm->kernel_start, vm->kernel_end, m->size, 4096);
    e.size = m->size;
    e.flags = flags;
    if (!e.va)
        return -MK_ENOMEM;
    ret = vma_insert(d, &vm->maps, &vm->nmaps, &vm->cap, &e);
    if (ret)
        return ret;
    ret = vm_update_begin(d, vm, e.va, e.size);
    if (!ret) {
        ret = pt_map(d, vm, e.va, m->pa, m->size / 4096, flags);
        if (vm_update_end(d, vm) && !ret)
            ret = -MK_EIO;
    }
    if (ret) {
        csf_vm_kunmap(d, vm, e.va, e.size);
        return ret;
    }
    *va = e.va;
    return 0;
}

void csf_vm_kunmap(struct csf_dev *d, struct csf_vm *vm, u64 va, u64 size)
{
    u32 i = vma_lower(vm->maps, vm->nmaps, va);

    if (!vm_update_begin(d, vm, va, size)) {
        pt_unmap(d, vm, va, size / 4096);
        (void)vm_update_end(d, vm);
    }
    if (i < vm->nmaps && vm->maps[i].va == va && !vm->maps[i].bo)
        vma_remove(vm->maps, &vm->nmaps, i);
}

/* Unmap [va, va + size) of the user range, cutting mappings that straddle
 * an end (drm_gpuvm's remap). */
static int vm_unmap_range(struct csf_dev *d, struct csf_vm *vm, u64 va, u64 size)
{
    u32 i;
    int ret = 0;

    if (!size)
        return 0;
    ret = vm_update_begin(d, vm, va, size);
    if (ret)
        return ret;
    pt_unmap(d, vm, va, size / 4096);
    i = vma_lower(vm->maps, vm->nmaps, va);
    while (i < vm->nmaps && vm->maps[i].va < va + size) {
        struct csf_vma *m = &vm->maps[i];
        u64 s = m->va, e = m->va + m->size;

        if (s < va && e > va + size) {
            /* A hole in the middle: two mappings of the same BO. */
            struct csf_vma tail = *m;

            tail.va = va + size;
            tail.size = e - tail.va;
            tail.bo_off += tail.va - s;
            m->size = va - s;
            if (tail.bo)
                tail.bo->refs++;
            if (vma_insert(d, &vm->maps, &vm->nmaps, &vm->cap, &tail)) {
                if (tail.bo)
                    tail.bo->refs--;
                ret = -MK_ENOMEM;
            }
            break;
        }
        if (s < va) {
            m->size = va - s;
            i++;
        } else if (e > va + size) {
            m->bo_off += va + size - s;
            m->size = e - (va + size);
            m->va = va + size;
            i++;
        } else {
            if (m->bo)
                bo_unref(d, m->bo);
            vma_remove(vm->maps, &vm->nmaps, i);
        }
    }
    if (vm_update_end(d, vm) && !ret)
        ret = -MK_EIO;
    return ret;
}

/* Wait for the fences of a bind op (ASYNC): drops the lock while waiting. */
static int wait_fences(struct csf_dev *d, struct csf_fence **fs, u32 n, u64 timeout_us)
{
    u64 end = csf_now_us(d) + timeout_us;
    u32 i;

    for (;;) {
        csf_service(d);
        for (i = 0; i < n && csf_fence_done(fs[i]); i++)
            ;
        if (i == n)
            return 0;
        if (csf_now_us(d) >= end)
            return -MK_ETIMEDOUT;
        d->os->unlock(CTX(d));
        d->os->wait(CTX(d), 1000);
        d->os->lock(CTX(d));
    }
}

/* Check one op's syncs; the wait fences, referenced, go into *out. */
static int bind_syncs(struct csf_dev *d, struct csf_file *f, const u8 *b, usize len,
                      const struct csf_obj_array *a, struct csf_fence ***out, u32 *nout)
{
    struct csf_fence **fs = NULL;
    u32 i, n = 0;

    *out = NULL;
    *nout = 0;
    if (!a->count)
        return 0;
    if (a->stride < sizeof(struct csf_sync_op) || !csf_in_buf(len, a->array, a->count, a->stride))
        return -MK_EINVAL;
    fs = csf_zalloc(d, (usize)a->count * sizeof(*fs));
    if (!fs)
        return -MK_ENOMEM;
    for (i = 0; i < a->count; i++) {
        const struct csf_sync_op *s = (const struct csf_sync_op *)(b + a->array + (usize)i * a->stride);
        u32 type = s->flags & CSF_SYNC_OP_TYPE_MASK;
        struct csf_syncobj *so = csf_so_get(f, s->handle);

        if (!so || type > CSF_SYNC_OP_TIMELINE || (s->flags & ~(CSF_SYNC_OP_TYPE_MASK | CSF_SYNC_OP_SIGNAL)) ||
            (type == CSF_SYNC_OP_SYNCOBJ && s->timeline_value))
            goto bad;
        if (!(s->flags & CSF_SYNC_OP_SIGNAL)) {
            fs[n] = csf_so_fence(d, so, type == CSF_SYNC_OP_TIMELINE ? s->timeline_value : 0);
            if (!fs[n])
                goto bad;       /* nothing will ever signal it */
            n++;
        }
    }
    *out = fs;
    *nout = n;
    return 0;
bad:
    for (i = 0; i < n; i++)
        csf_fence_put(d, fs[i]);
    csf_free(d, fs);
    return -MK_EINVAL;
}

static void bind_signal(struct csf_dev *d, struct csf_file *f, const u8 *b, const struct csf_obj_array *a)
{
    u32 i;

    for (i = 0; i < a->count; i++) {
        const struct csf_sync_op *s = (const struct csf_sync_op *)(b + a->array + (usize)i * a->stride);

        if (s->flags & CSF_SYNC_OP_SIGNAL) {
            struct csf_fence *fe = csf_fence_new(d);

            if (!fe)
                continue;
            csf_fence_signal(d, fe, 0);
            (void)csf_so_attach(d, csf_so_get(f, s->handle),
                                (s->flags & CSF_SYNC_OP_TYPE_MASK) == CSF_SYNC_OP_TIMELINE ? s->timeline_value : 0,
                                fe);
            csf_fence_put(d, fe);
        }
    }
}

#define BIND_WAIT_US    (10ull * 1000 * 1000)

/* One op, checked, then done. */
static s32 bind_op(struct csf_dev *d, struct csf_file *f, struct csf_vm *vm, u8 *b, usize len,
                   struct csf_vm_bind_op *op, int async)
{
    u32 type = op->flags & CSF_BIND_TYPE_MASK;
    struct csf_fence **waits = NULL;
    struct csf_bo *bo = NULL;
    u32 nwaits = 0, i;
    s32 ret;

    if (op->syncs.count && !async)
        return -MK_EINVAL;
    if (type == CSF_BIND_TYPE_MAP) {
        if (op->flags & ~(CSF_BIND_TYPE_MASK | CSF_BIND_MAP_READONLY | CSF_BIND_MAP_NOEXEC |
                          CSF_BIND_MAP_UNCACHED | MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA))
            return -MK_EINVAL;      /* sparse maps are uAPI 1.9 */
        bo = csf_bo_get(f, op->bo_handle);
        if (!bo || !op->size || (op->size & 4095) || (op->bo_offset & 4095) ||
            op->bo_offset > bo->mem.size || op->size > bo->mem.size - op->bo_offset)
            return -MK_EINVAL;
        if (bo->excl && bo->excl != vm)
            return -MK_EINVAL;
        if (op->flags & MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA) {
            u64 align = op->va < 4096 ? 4096 : op->va, va;

            if (align & (align - 1))
                return -MK_EINVAL;
            va = vma_gap(vm->maps, vm->nmaps, vm->user_start, vm->user_end, op->size, align);
            if (!va)
                return -MK_ENOMEM;
            op->va = va;
        } else if ((op->va & 4095) || op->va + op->size > vm->kernel_start || op->va + op->size < op->va) {
            return -MK_EINVAL;
        }
    } else if (type == CSF_BIND_TYPE_UNMAP) {
        if (op->flags & ~CSF_BIND_TYPE_MASK)
            return -MK_EINVAL;
        if ((op->va & 4095) || (op->size & 4095) || op->va + op->size > vm->kernel_start ||
            op->va + op->size < op->va)
            return -MK_EINVAL;
    } else if (type == CSF_BIND_TYPE_SYNC_ONLY) {
        if (op->flags & ~CSF_BIND_TYPE_MASK)
            return -MK_EINVAL;
    } else {
        return -MK_EINVAL;
    }

    ret = bind_syncs(d, f, b, len, &op->syncs, &waits, &nwaits);
    if (ret)
        return ret;
    if (nwaits) {
        /* A KMD_VA map's range is taken now, so a second map cannot get it. */
        struct csf_vma hold;

        memset(&hold, 0, sizeof(hold));
        if (type == CSF_BIND_TYPE_MAP && (op->flags & MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA)) {
            hold.va = op->va;
            hold.size = op->size;
            if (vma_insert(d, &vm->maps, &vm->nmaps, &vm->cap, &hold))
                hold.size = 0;
        }
        if (bo)
            bo->refs++;     /* the handle may go while we wait */
        ret = wait_fences(d, waits, nwaits, BIND_WAIT_US);
        if (hold.size) {
            i = vma_lower(vm->maps, vm->nmaps, hold.va);
            if (i < vm->nmaps && vm->maps[i].va == hold.va && !vm->maps[i].bo && !vm->maps[i].flags)
                vma_remove(vm->maps, &vm->nmaps, i);
        }
        for (i = 0; i < nwaits; i++)
            csf_fence_put(d, waits[i]);
        csf_free(d, waits);
        if (!ret && vm->unusable)
            ret = -MK_EINVAL;
        if (ret) {
            if (bo)
                bo_unref(d, bo);
            return ret;
        }
    } else {
        csf_free(d, waits);
        if (bo)
            bo->refs++;
    }

    if (type == CSF_BIND_TYPE_MAP) {
        struct csf_vma e;

        memset(&e, 0, sizeof(e));
        /* A map replaces what was there, as drm_gpuvm does. */
        ret = vm_unmap_range(d, vm, op->va, op->size);
        if (!ret) {
            memset(&e, 0, sizeof(e));
            e.va = op->va;
            e.size = op->size;
            e.bo = bo;
            e.bo_off = op->bo_offset;
            e.flags = op->flags & (CSF_BIND_MAP_READONLY | CSF_BIND_MAP_NOEXEC | CSF_BIND_MAP_UNCACHED);
            ret = vma_insert(d, &vm->maps, &vm->nmaps, &vm->cap, &e);
        }
        if (!ret) {
            ret = vm_update_begin(d, vm, op->va, op->size);
            if (!ret) {
                ret = pt_map(d, vm, op->va, bo->mem.pa + op->bo_offset / 4096, op->size / 4096, e.flags);
                if (vm_update_end(d, vm) && !ret)
                    ret = -MK_EIO;
            }
            if (ret)
                (void)vm_unmap_range(d, vm, op->va, op->size);   /* drops the reference */
            bo = NULL;
        }
        if (bo)
            bo_unref(d, bo);
    } else if (type == CSF_BIND_TYPE_UNMAP) {
        ret = vm_unmap_range(d, vm, op->va, op->size);
    }
    if (!ret)
        bind_signal(d, f, b, &op->syncs);
    return ret;
}

s32 csf_vm_bind(struct csf_dev *d, struct csf_file *f, u8 *b, usize len)
{
    struct csf_vm_bind_args *a = (struct csf_vm_bind_args *)b;
    struct csf_vm *vm;
    u32 i;

    if (len < sizeof(*a) || (a->flags & ~CSF_VM_BIND_ASYNC))
        return -MK_EINVAL;
    vm = csf_vm_get(f, a->vm_id);
    if (!vm || vm->unusable)
        return -MK_EINVAL;
    if (a->ops.count && (a->ops.stride < sizeof(struct csf_vm_bind_op) ||
                         !csf_in_buf(len, a->ops.array, a->ops.count, a->ops.stride)))
        return -MK_EINVAL;
    vm->refs++;     /* a wait may drop the lock */
    for (i = 0; i < a->ops.count; i++) {
        struct csf_vm_bind_op *op = (struct csf_vm_bind_op *)(b + a->ops.array + (usize)i * a->ops.stride);
        s32 r = bind_op(d, f, vm, b, len, op, (a->flags & CSF_VM_BIND_ASYNC) != 0);

        if (r) {
            csf_vm_put(d, vm);
            return r;
        }
    }
    csf_vm_put(d, vm);
    return 0;
}

/* ---------------------------------------------------------------- */
/* BOs                                                               */
/* ---------------------------------------------------------------- */

struct csf_bo *csf_bo_get(struct csf_file *f, u32 handle)
{
    return handle && handle <= f->nbos ? f->bos[handle - 1] : NULL;
}

static void bo_unref(struct csf_dev *d, struct csf_bo *bo)
{
    if (--bo->refs)
        return;
    d->os->mem_free(CTX(d), &bo->mem);
    if (bo->excl)
        csf_vm_put(d, bo->excl);
    csf_free(d, bo);
}

void csf_bo_put(struct csf_dev *d, struct csf_bo *bo)
{
    bo_unref(d, bo);
}

static s32 bo_create(struct csf_dev *d, struct csf_file *f, struct csf_bo_create_args *a)
{
    struct csf_vm *excl = NULL;
    struct csf_bo *bo;
    u64 size = (a->size + 4095) & ~4095ull;
    u32 h;

    if (!a->size || a->size > (4ull << 30) || (a->flags & ~(CSF_BO_NO_MMAP | CSF_BO_WB_MMAP)))
        return -MK_EINVAL;
    if (a->exclusive_vm_id) {
        excl = csf_vm_get(f, a->exclusive_vm_id);
        if (!excl)
            return -MK_EINVAL;
    }
    for (h = 0; h < f->nbos && f->bos[h]; h++)
        ;
    if (h == f->nbos) {
        u32 n = f->nbos ? f->nbos * 2 : 256;
        struct csf_bo **nb = csf_zalloc(d, (usize)n * sizeof(*nb));

        if (!nb)
            return -MK_ENOMEM;
        if (f->nbos)
            memcpy(nb, f->bos, (usize)f->nbos * sizeof(*nb));
        csf_free(d, f->bos);
        f->bos = nb;
        f->nbos = n;
    }
    bo = csf_zalloc(d, sizeof(*bo));
    if (!bo)
        return -MK_ENOMEM;
    if (d->os->mem_alloc(CTX(d), size, (a->flags & CSF_BO_WB_MMAP) ? CSF_MEM_CACHED : 0, &bo->mem)) {
        csf_free(d, bo);
        return -MK_ENOMEM;
    }
    bo->refs = 1;
    bo->flags = a->flags;
    if (excl) {
        bo->excl = excl;
        excl->refs++;
    }
    f->bos[h] = bo;
    a->handle = h + 1;
    a->size = size;
    return 0;
}

static s32 gem_close(struct csf_dev *d, struct csf_file *f, u32 handle)
{
    struct csf_bo *bo = csf_bo_get(f, handle);

    if (!bo)
        return -MK_EINVAL;
    f->bos[handle - 1] = NULL;
    bo_unref(d, bo);
    return 0;
}

s32 csf_bo_ioctl(struct csf_dev *d, struct csf_file *f, u32 nr, u8 *b, usize len)
{
    switch (nr) {
    case MALIKM_NR_PANTHOR_BO_CREATE:
        if (len < sizeof(struct csf_bo_create_args))
            return -MK_EINVAL;
        return bo_create(d, f, (struct csf_bo_create_args *)b);
    case MALIKM_NR_PANTHOR_BO_MMAP_OFFSET: {
        struct csf_bo_mmap_offset_args *a = (struct csf_bo_mmap_offset_args *)b;
        struct csf_bo *bo;

        if (len < sizeof(*a))
            return -MK_EINVAL;
        bo = csf_bo_get(f, a->handle);
        if (!bo || (bo->flags & CSF_BO_NO_MMAP))
            return -MK_EINVAL;
        a->offset = MALIKM_MMAP_OFFSET(a->handle);
        return 0;
    }
    case MALIKM_NR_GEM_CLOSE:
        if (len < sizeof(struct csf_gem_close_args))
            return -MK_EINVAL;
        return gem_close(d, f, ((struct csf_gem_close_args *)b)->handle);
    case MALIKM_NR_PANTHOR_BO_SET_LABEL: {
        struct csf_bo_set_label_args *a = (struct csf_bo_set_label_args *)b;

        if (len < sizeof(*a) || !csf_bo_get(f, a->handle))
            return -MK_EINVAL;
        if (a->label && (a->label >= len || b[len - 1] != 0))
            return -MK_EINVAL;
        return 0;   /* labels are for debugfs; there is none */
    }
    case MALIKM_NR_PANTHOR_BO_QUERY_INFO: {
        struct csf_bo_query_info_args *a = (struct csf_bo_query_info_args *)b;
        struct csf_bo *bo;

        if (len < sizeof(*a))
            return -MK_EINVAL;
        bo = csf_bo_get(f, a->handle);
        if (!bo)
            return -MK_EINVAL;
        a->extra_flags = 0;
        a->create_flags = bo->flags;
        a->pad = 0;
        return 0;
    }
    case MALIKM_NR_PANTHOR_BO_SYNC: {
        struct csf_bo_sync_args *a = (struct csf_bo_sync_args *)b;
        u32 i;

        if (len < sizeof(*a))
            return -MK_EINVAL;
        if (a->ops.count && (a->ops.stride < sizeof(struct csf_bo_sync_op) ||
                             !csf_in_buf(len, a->ops.array, a->ops.count, a->ops.stride)))
            return -MK_EINVAL;
        for (i = 0; i < a->ops.count; i++) {
            const struct csf_bo_sync_op *op =
                (const struct csf_bo_sync_op *)(b + a->ops.array + (usize)i * a->ops.stride);
            struct csf_bo *bo = csf_bo_get(f, op->handle);

            if (!bo || op->type > 1 || op->offset > bo->mem.size || op->size > bo->mem.size - op->offset)
                return -MK_EINVAL;
        }
        for (i = 0; i < a->ops.count; i++) {
            const struct csf_bo_sync_op *op =
                (const struct csf_bo_sync_op *)(b + a->ops.array + (usize)i * a->ops.stride);
            struct csf_bo *bo = csf_bo_get(f, op->handle);

            /* Only a write-back mapping has CPU cache lines to clean;
             * write-combined ones need just the barrier below. */
            if ((bo->mem.flags & CSF_MEM_CACHED) && op->size)
                d->os->mem_sync(CTX(d), &bo->mem, op->offset, op->size, op->type == 1);
        }
        d->os->p.barrier(CTX(d));
        return 0;
    }
    default:
        return -MK_ENOSYS;
    }
}

/* ---------------------------------------------------------------- */
/* Tiler heaps (panthor_heap.c)                                      */
/* ---------------------------------------------------------------- */

static void chunk_free(struct csf_dev *d, struct csf_vm *vm, struct csf_chunk *c)
{
    csf_vm_kunmap(d, vm, c->va, c->mem.size);
    d->os->mem_free(CTX(d), &c->mem);
    csf_free(d, c);
    vm->heap_chunks_live--;
}

/* A chunk, its header pointing at next (0 for none). */
static int chunk_new(struct csf_dev *d, struct csf_vm *vm, struct csf_heap *h, u64 next, struct csf_chunk **out)
{
    struct csf_chunk *c = csf_zalloc(d, sizeof(*c));

    if (!c)
        return -MK_ENOMEM;
    if (d->os->mem_alloc(CTX(d), h->chunk_size, 0, &c->mem)) {
        csf_free(d, c);
        return -MK_ENOMEM;
    }
    if (csf_vm_kmap(d, vm, &c->mem, CSF_BIND_MAP_NOEXEC, &c->va)) {
        d->os->mem_free(CTX(d), &c->mem);
        csf_free(d, c);
        return -MK_ENOMEM;
    }
    /* struct panthor_heap_chunk_header: next = VA | size in pages. */
    memset(c->mem.kva, 0, 64);
    *(volatile u64 *)c->mem.kva = next ? ((next & ~0xfffull) | (h->chunk_size >> 12)) : 0;
    d->os->p.barrier(CTX(d));
    c->next = h->chunks;
    h->chunks = c;
    h->chunk_count++;
    vm->heap_chunks_live++;
    *out = c;
    return 0;
}

static void heap_free(struct csf_dev *d, struct csf_vm *vm, struct csf_heap *h)
{
    while (h->chunks) {
        struct csf_chunk *c = h->chunks;

        h->chunks = c->next;
        chunk_free(d, vm, c);
    }
    memset(h, 0, sizeof(*h));
}

static void heap_free_all(struct csf_dev *d, struct csf_vm *vm)
{
    u32 i;

    for (i = 0; i < CSF_HEAP_MAX; i++)
        if (vm->heaps[i].used)
            heap_free(d, vm, &vm->heaps[i]);
    if (vm->heap_ctx.size) {
        csf_vm_kunmap(d, vm, vm->heap_ctx_va, vm->heap_ctx.size);
        d->os->mem_free(CTX(d), &vm->heap_ctx);
        memset(&vm->heap_ctx, 0, sizeof(vm->heap_ctx));
    }
}

/* Handles are vm_id << 16 | index, as the emulated G610 made them. */
s32 csf_heap_create(struct csf_dev *d, struct csf_file *f, u8 *b)
{
    struct csf_heap_create_args *a = (struct csf_heap_create_args *)b;
    struct csf_vm *vm = csf_vm_get(f, a->vm_id);
    struct csf_heap *h;
    struct csf_chunk *c = NULL;
    u32 i;
    int ret;

    if (!vm || vm->unusable)
        return -MK_EINVAL;
    if (!a->initial_chunk_count || a->initial_chunk_count > a->max_chunks || (a->chunk_size & 4095) ||
        a->chunk_size < (128u << 10) || a->chunk_size > (8u << 20))
        return -MK_EINVAL;
    if (!vm->heap_ctx.size) {
        u64 size = ((u64)CSF_HEAP_MAX * vm->heap_stride + 4095) & ~4095ull;

        if (d->os->mem_alloc(CTX(d), size, 0, &vm->heap_ctx))
            return -MK_ENOMEM;
        if (csf_vm_kmap(d, vm, &vm->heap_ctx, CSF_BIND_MAP_NOEXEC | CSF_BIND_MAP_UNCACHED, &vm->heap_ctx_va)) {
            d->os->mem_free(CTX(d), &vm->heap_ctx);
            memset(&vm->heap_ctx, 0, sizeof(vm->heap_ctx));
            return -MK_ENOMEM;
        }
    }
    for (i = 0; i < CSF_HEAP_MAX && vm->heaps[i].used; i++)
        ;
    if (i == CSF_HEAP_MAX)
        return -MK_ENOMEM;
    h = &vm->heaps[i];
    memset(h, 0, sizeof(*h));
    h->used = 1;
    h->chunk_size = a->chunk_size;
    h->max_chunks = a->max_chunks;
    h->target_in_flight = a->target_in_flight;
    /* Each initial chunk points at the one made before it. */
    for (u32 n = 0; n < a->initial_chunk_count; n++) {
        ret = chunk_new(d, vm, h, h->chunks ? h->chunks->va : 0, &c);
        if (ret) {
            heap_free(d, vm, h);
            return ret;
        }
    }
    memset((u8 *)vm->heap_ctx.kva + (usize)i * vm->heap_stride, 0, vm->heap_stride);
    d->os->p.barrier(CTX(d));
    a->handle = (a->vm_id << 16) | i;
    a->tiler_heap_ctx_gpu_va = vm->heap_ctx_va + (u64)i * vm->heap_stride;
    a->first_heap_chunk_gpu_va = h->chunks->va;
    return 0;
}

s32 csf_heap_destroy(struct csf_dev *d, struct csf_file *f, u32 handle)
{
    struct csf_vm *vm = csf_vm_get(f, handle >> 16);
    u32 i = handle & 0xffff;

    if (!vm || i >= CSF_HEAP_MAX || !vm->heaps[i].used)
        return -MK_EINVAL;
    heap_free(d, vm, &vm->heaps[i]);
    return 0;
}

/* panthor_heap_grow(): 0 and *chunk (VA | size in pages), -MK_ENOMEM when
 * the heap may not grow (the firmware then renders incrementally), or
 * -MK_EINVAL for a heap address that is none of this VM's. */
int csf_heap_grow(struct csf_dev *d, struct csf_vm *vm, u64 heap_ctx_va, u32 in_flight,
                  u32 pending_frag, u64 *chunk)
{
    struct csf_heap *h;
    struct csf_chunk *c;
    u64 off;
    u32 i;
    int ret;

    (void)pending_frag;
    *chunk = 0;
    if (!vm->heap_ctx.size || heap_ctx_va < vm->heap_ctx_va)
        return -MK_EINVAL;
    off = heap_ctx_va - vm->heap_ctx_va;
    i = (u32)(off / vm->heap_stride);
    if (off % vm->heap_stride || i >= CSF_HEAP_MAX || !vm->heaps[i].used)
        return -MK_EINVAL;
    h = &vm->heaps[i];
    if (in_flight > h->target_in_flight || h->chunk_count >= h->max_chunks)
        return -MK_ENOMEM;
    ret = chunk_new(d, vm, h, 0, &c);
    if (ret)
        return -MK_ENOMEM;
    *chunk = (c->va & ~0xfffull) | (h->chunk_size >> 12);
    return 0;
}

/* ---------------------------------------------------------------- */
/* DEV_QUERY                                                         */
/* ---------------------------------------------------------------- */

static void read_gpu_info(struct csf_dev *d)
{
    struct csf_gpu_info *g = &d->info;
    u32 i;

    g->gpu_id = csf_rd(d, GPU_ID);
    g->gpu_rev = csf_rd(d, GPU_REVID);
    g->csf_id = csf_rd(d, GPU_CSF_ID);
    g->l2_features = csf_rd(d, GPU_L2_FEATURES);
    g->tiler_features = csf_rd(d, GPU_TILER_FEATURES);
    g->mem_features = csf_rd(d, GPU_MEM_FEATURES);
    g->mmu_features = csf_rd(d, GPU_MMU_FEATURES);
    g->thread_features = csf_rd(d, GPU_THREAD_FEATURES);
    g->max_threads = csf_rd(d, GPU_THREAD_MAX_THREADS);
    g->thread_max_workgroup_size = csf_rd(d, GPU_THREAD_MAX_WORKGROUP_SIZE);
    g->thread_max_barrier_size = csf_rd(d, GPU_THREAD_MAX_BARRIER_SIZE);
    g->coherency_features = csf_rd(d, GPU_COHERENCY_FEATURES);
    for (i = 0; i < 4; i++)
        g->texture_features[i] = csf_rd(d, GPU_TEXTURE_FEATURES(i));
    g->as_present = csf_rd(d, GPU_AS_PRESENT);
    g->core_features = csf_rd(d, GPU_CORE_FEATURES);
    g->gpu_features = rd64(d, GPU_FEATURES);
    g->shader_present = rd64(d, GPU_SHADER_PRESENT);
    g->tiler_present = rd64(d, GPU_TILER_PRESENT);
    g->l2_present = rd64(d, GPU_L2_PRESENT);
}

/* GPU_TIMESTAMP, read so a carry between the halves is not torn. */
static u64 gpu_timestamp(struct csf_dev *d)
{
    u32 hi, lo, hi2;

    do {
        hi = csf_rd(d, GPU_TIMESTAMP + 4);
        lo = csf_rd(d, GPU_TIMESTAMP);
        hi2 = csf_rd(d, GPU_TIMESTAMP + 4);
    } while (hi != hi2);
    return lo | ((u64)hi << 32);
}

s32 csf_dev_query(struct csf_dev *d, u8 *b, usize len)
{
    struct csf_dev_query *a = (struct csf_dev_query *)b;
    union {
        u32 w[32];
        u64 q[16];
    } u;
    u32 n;

    if (len < sizeof(*a))
        return -MK_EINVAL;
    memset(&u, 0, sizeof(u));
    switch (a->type) {
    case CSF_QUERY_GPU_INFO: {
        const struct csf_gpu_info *g = &d->info;

        /* struct drm_panthor_gpu_info, field by field. */
        u.w[0] = g->gpu_id; u.w[1] = g->gpu_rev; u.w[2] = g->csf_id; u.w[3] = g->l2_features;
        u.w[4] = g->tiler_features; u.w[5] = g->mem_features; u.w[6] = g->mmu_features;
        u.w[7] = g->thread_features; u.w[8] = g->max_threads; u.w[9] = g->thread_max_workgroup_size;
        u.w[10] = g->thread_max_barrier_size; u.w[11] = g->coherency_features;
        u.w[12] = g->texture_features[0]; u.w[13] = g->texture_features[1];
        u.w[14] = g->texture_features[2]; u.w[15] = g->texture_features[3];
        u.w[16] = g->as_present; u.w[17] = GPU_COHERENCY_NONE;     /* selected_coherency */
        u.q[9] = g->shader_present; u.q[10] = g->l2_present; u.q[11] = g->tiler_present;
        u.w[24] = g->core_features; u.w[25] = 0;
        u.q[13] = g->gpu_features;
        n = 112;
        break;
    }
    case CSF_QUERY_CSIF_INFO:
        u.w[0] = d->csg_count;
        u.w[1] = d->cs_count;
        u.w[2] = d->cs_regs;
        u.w[3] = d->scoreboards;
        u.w[4] = CSF_UNPRESERVED_REGS;
        n = 24;
        break;
    case CSF_QUERY_TIMESTAMP_INFO:
        /* flags 0 (the shim passes no input): GPU, GPU offset and frequency. */
        u.q[0] = d->os->p.timer_hz;
        u.q[1] = gpu_timestamp(d);
        u.q[2] = rd64(d, GPU_TIMESTAMP_OFFSET);
        n = 56;
        break;
    case CSF_QUERY_GROUP_PRIORITIES_INFO:
        u.w[0] = 0x3;           /* LOW and MEDIUM: HIGH and REALTIME need CAP_SYS_NICE on Linux */
        n = 4;
        break;
    case CSF_QUERY_MMU_INFO:
        u.q[0] = 1ull << 12;    /* 4 KiB pages only */
        n = 8;
        break;
    default:
        return -MK_EINVAL;
    }
    if (!a->pointer) {
        a->size = n;
        return 0;
    }
    if (!csf_in_buf(len, a->pointer, a->size, 1))
        return -MK_EINVAL;
    /* An older caller's struct may be shorter, a newer one's longer. */
    memcpy(b + a->pointer, &u, CSF_MIN(a->size, n));
    if (a->size > n)
        memset(b + a->pointer + n, 0, a->size - n);
    return 0;
}

/* ---------------------------------------------------------------- */
/* Bring-up and teardown                                             */
/* ---------------------------------------------------------------- */

int csf_init(struct csf_dev *d, const struct csf_os *os, const u8 *fw, usize fw_size)
{
    struct g610_dev *g = &d->g;
    u32 i, j, top = 0;
    int r;

    memset(d, 0, sizeof(*d));
    d->os = os;
    r = g610_probe_run(g, &os->p, fw, fw_size);
    if (r != G610_RESULT_OK && r != G610_RESULT_NO_IRQ) {
        csf_msg(d, "malicsf: M1 bring-up failed, see FailStep");
        return -MK_ENODEV;
    }
    read_gpu_info(d);
    d->csg_count = CSF_MIN(g->glb.group_num, (u32)MAX_CSGS);
    d->cs_count = CSF_MIN(g->glb.csg_stream_num, (u32)CSF_MAX_QUEUES);
    d->cs_regs = (g->glb.cs_features & 0xff) + 1;
    d->scoreboards = (g->glb.cs_features >> 8) & 0xff;
    if (d->cs_regs < 32 + CSF_UNPRESERVED_REGS) {
        csf_msg(d, "malicsf: too few CS registers");
        return -MK_ENODEV;
    }

    /* The CSG and CS interfaces, as do_iface() checked them. */
    for (i = 0; i < d->csg_count; i++) {
        u32 off = CSF_GROUP_CONTROL_OFFSET + i * g->glb.group_stride;
        volatile const u32 *cc = (volatile const u32 *)(g->shared + off);
        struct csf_slot *s = &d->slots[i];

        if (i == 0) {
            d->suspend_size = cc[3];
            d->protm_size = cc[4];
        }
        s->csg_in = (volatile u32 *)(g->shared + (cc[1] - CSF_MCU_SHARED_REGION_START));
        s->csg_out = (volatile const u32 *)(g->shared + (cc[2] - CSF_MCU_SHARED_REGION_START));
        for (j = 0; j < d->cs_count; j++) {
            volatile const u32 *sc = (volatile const u32 *)(g->shared + off + CSF_STREAM_CONTROL_OFFSET +
                                                           j * g->glb.csg_stream_stride);

            s->cs_in[j] = (volatile u32 *)(g->shared + (sc[1] - CSF_MCU_SHARED_REGION_START));
            s->cs_out[j] = (volatile const u32 *)(g->shared + (sc[2] - CSF_MCU_SHARED_REGION_START));
        }
    }
    if (!d->suspend_size || d->suspend_size > (64u << 20)) {
        csf_msg(d, "malicsf: CSG suspend size 0 or absurd");
        return -MK_ENODEV;
    }

    /* Kernel objects go into the MCU VM above the firmware's sections,
     * inside panthor's shared region [0x04000000, 0x08000000). */
    for (i = 0; i < g->fw.nsections; i++)
        if (g->fw.sections[i].va_end <= 0x08000000u && g->fw.sections[i].va_end > top)
            top = g->fw.sections[i].va_end;
    d->mcu_va_start = CSF_MAX((top + 0xfffffu) & ~0xfffffu, 0x04100000u);
    d->mcu_va_end = 0x08000000u;

    /* Every CSG and global event goes to the job line from now on. */
    csf_wr(d, JOB_INT_CLEAR, 0xffffffffu);
    csf_wr(d, JOB_INT_MASK, 0xffffffffu);
    csf_wr(d, GPU_INT_MASK, GPU_IRQ_FAULT | GPU_IRQ_PROTM_FAULT | GPU_IRQ_CLEAN_CACHES_COMPLETED);

    csf_log(d, "CsfCsgSlots", d->csg_count);
    csf_log(d, "CsfCsPerCsg", d->cs_count);
    csf_log(d, "CsfCsRegs", d->cs_regs);
    csf_log(d, "CsfMcuVaStart", d->mcu_va_start);
    d->up = 1;
    csf_msg(d, "malicsf: up, Panthor uAPI 1.7");
    return 0;
}

/*
 * Stops the GPU. Files still open (a removal with handles open) keep their
 * objects; closing them later frees the memory without touching the GPU.
 */
void csf_fini(struct csf_dev *d)
{
    u32 i;

    if (!d->os || d->gone)
        return;
    for (i = 0; i < CSF_EXPORTS; i++)
        if (d->exports[i]) {
            csf_fence_put(d, d->exports[i]);
            d->exports[i] = NULL;
        }
    d->up = 0;
    g610_probe_stop(&d->g);
    d->gone = 1;
    if (d->files) {
        csf_msg(d, "malicsf: stopped with files open");
        return;
    }
    csf_free(d, d->mcu_maps);
    d->mcu_maps = NULL;
    d->nmcu = d->mcu_cap = 0;
}
