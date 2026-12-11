// SPDX-License-Identifier: GPL-2.0
/*
 * struct csf_os over the simulated G610. Memory is the sim's (host memory
 * with fake physical addresses its walker resolves); a user mapping is the
 * same host pointer; the LATEST_FLUSH_ID page is the sim's copy of the
 * register. Waiting advances the sim's clock and lets waiting streams run.
 */
#include <stdlib.h>
#include <string.h>
#include "kmd_os.h"

#ifdef _WIN32
#include <windows.h>
#endif

static struct kmd_host *H(void *ctx)
{
    return (struct kmd_host *)ctx;
}

static int mem_alloc(void *ctx, u64 size, u32 flags, struct csf_mem *m)
{
    struct kmd_host *h = H(ctx);
    u64 pa, i, n = size / 4096;

    memset(m, 0, sizeof(*m));
    m->pa = calloc((usize)n, sizeof(u64));
    if (!m->pa)
        return -MK_ENOMEM;
    m->kva = sim_mem_alloc(&h->sim, (usize)size, &pa);
    if (!m->kva) {
        free(m->pa);
        m->pa = NULL;
        return -MK_ENOMEM;
    }
    for (i = 0; i < n; i++)
        m->pa[i] = pa + i * 4096;
    m->size = size;
    m->flags = flags;
    return 0;
}

static void mem_free(void *ctx, struct csf_mem *m)
{
    if (m->kva)
        sim_mem_free(&H(ctx)->sim, m->kva);
    free(m->pa);
    memset(m, 0, sizeof(*m));
}

static int mem_map_user(void *ctx, struct csf_mem *m, u64 size, u64 *uva, void **cookie)
{
    (void)size;
    H(ctx)->user_maps++;
    *uva = (u64)(uintptr_t)m->kva;
    *cookie = NULL;
    return 0;
}

static void mem_unmap_user(void *ctx, struct csf_mem *m, void *cookie)
{
    (void)m;
    (void)cookie;
    H(ctx)->user_maps--;
}

static void mem_sync(void *ctx, struct csf_mem *m, u64 off, u64 size, int invalidate)
{
    (void)m;
    (void)off;
    (void)invalidate;
    H(ctx)->syncs++;
    H(ctx)->synced_bytes += size;
}

static int mmio_map_user(void *ctx, u64 *uva, void **cookie)
{
    H(ctx)->mmio_maps++;
    *uva = (u64)(uintptr_t)H(ctx)->sim.flush_page;
    *cookie = NULL;
    return 0;
}

static void mmio_unmap_user(void *ctx, void *cookie)
{
    (void)cookie;
    H(ctx)->mmio_maps--;
}

static void *zalloc(void *ctx, usize n)
{
    (void)ctx;
    return calloc(1, n ? n : 1);
}

static void kfree(void *ctx, void *p)
{
    (void)ctx;
    free(p);
}

#ifdef _WIN32
static SRWLOCK host_lock = SRWLOCK_INIT;
static void lock(void *ctx) { (void)ctx; AcquireSRWLockExclusive(&host_lock); }
static void unlock(void *ctx) { (void)ctx; ReleaseSRWLockExclusive(&host_lock); }
#else
static void lock(void *ctx) { (void)ctx; }
static void unlock(void *ctx) { (void)ctx; }
#endif

/* Unlocked: time passes, waiting streams look at memory again. */
static void wait(void *ctx, u32 us)
{
    struct kmd_host *h = H(ctx);

#ifdef _WIN32
    Sleep(0);
#endif
    lock(ctx);
    h->sim.now_us += us;
    sim_poll(&h->sim);
    unlock(ctx);
}

static void wake(void *ctx)
{
    H(ctx)->wakes++;
}

static u32 take_mmu(void *ctx, u32 *status, u64 *addr)
{
    return sim_take_mmu(&H(ctx)->sim, status, addr);
}

void kmd_host_init(struct kmd_host *h, const struct sim_cfg *cfg)
{
    memset(h, 0, sizeof(*h));
    sim_init(&h->sim, cfg);
    sim_plat(&h->sim, &h->os.p);
    /* One context for both: the sim is the host's first member, so the
     * sim's plat callbacks and these see the same pointer. */
    h->os.p.ctx = h;
    h->os.mem_alloc = mem_alloc;
    h->os.mem_free = mem_free;
    h->os.mem_map_user = mem_map_user;
    h->os.mem_unmap_user = mem_unmap_user;
    h->os.mem_sync = mem_sync;
    h->os.mmio_map_user = mmio_map_user;
    h->os.mmio_unmap_user = mmio_unmap_user;
    h->os.zalloc = zalloc;
    h->os.kfree = kfree;
    h->os.lock = lock;
    h->os.unlock = unlock;
    h->os.wait = wait;
    h->os.wake = wake;
    h->os.take_mmu_irq = take_mmu;
}
