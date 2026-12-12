// SPDX-License-Identifier: GPL-2.0
/*
 * malikm on the host: drivers/malikm/gpu.c and uapi.c built against a mock
 * WDK (mock/), driving a simulated G52 (sim.c) that walks the driver's own
 * page tables and runs WRITE_VALUE jobs. Run under ASan/UBSan, so a buffer
 * freed while a job still uses it, a leak at file cleanup or a wrong PTE
 * shows up here rather than as a bugcheck on the board.
 */
#include <stdio.h>
#include <unistd.h>
#include "mock/ntddk.h"
#include "../../drivers/malikm/malikm.h"
#include "sim.h"

static DEVICE_CONTEXT dev;
static FILE_CONTEXT file;
static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: %s: ", __FILE__, __LINE__, #cond);             \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* As the shim marshals: the struct, then its arrays, offsets in the struct. */
static int drm(ULONG nr, void *arg, size_t size, const void *extra, size_t elen)
{
    unsigned char *buf = calloc(1, size + elen + 8);
    memcpy(buf, arg, size);
    if (elen)
        memcpy(buf + size, extra, elen);
    int r = MkDrmIoctl(&dev, &file, nr, buf, size + elen);
    memcpy(arg, buf, size);
    free(buf);
    return r;
}

static int create_bo(ULONG size, ULONG flags, mk_u32 *h, mk_u64 *va)
{
    MK_CREATE_BO c = {size, flags, 0, 0, 0};
    int r = drm(MALIKM_NR_PANFROST_CREATE_BO, &c, sizeof(c), NULL, 0);
    *h = c.handle;
    *va = c.offset;
    return r;
}

static volatile ULONG *map_bo(mk_u32 h, mk_u64 size)
{
    MK_MMAP_BO m = {h, 0, 0};
    if (drm(MALIKM_NR_PANFROST_MMAP_BO, &m, sizeof(m), NULL, 0))
        return NULL;
    MALIKM_MAP map = {m.offset, size, 0};
    if (MkMap(&dev, &file, &map))
        return NULL;
    return (volatile ULONG *)(uintptr_t)map.Address;
}

static void write_job(volatile ULONG *job, mk_u64 target, ULONG value)
{
    memset((void *)job, 0, 64);
    job[4] = 1u | (2u << 1) | (1u << 16);
    job[8] = (ULONG)target;
    job[9] = (ULONG)(target >> 32);
    job[10] = 6;
    job[12] = value;
}

static int submit(mk_u64 jc, const mk_u32 *bos, ULONG nbos, mk_u32 out, ULONG reqs)
{
    MK_SUBMIT s = {0};
    s.jc = jc;
    s.bo_handles = sizeof(s);
    s.bo_handle_count = nbos;
    s.out_sync = out;
    s.requirements = reqs;
    return drm(MALIKM_NR_PANFROST_SUBMIT, &s, sizeof(s), bos, nbos * 4);
}

static int sync_wait(mk_u32 h, mk_s64 timeout_ns, ULONG flags)
{
    MK_SYNCOBJ_WAIT w = {0};
    w.handles = sizeof(w);
    w.count_handles = 1;
    w.flags = flags;
    w.timeout_nsec = timeout_ns;
    return drm(MALIKM_NR_SYNCOBJ_WAIT, &w, sizeof(w), &h, 4);
}

static mk_u32 sync_create(ULONG flags)
{
    MK_SYNCOBJ_CREATE c = {0, flags};
    drm(MALIKM_NR_SYNCOBJ_CREATE, &c, sizeof(c), NULL, 0);
    return c.handle;
}

static int gem_close(mk_u32 h)
{
    MK_GEM_CLOSE c = {h, 0};
    return drm(MALIKM_NR_GEM_CLOSE, &c, sizeof(c), NULL, 0);
}

static mk_u64 param(ULONG p, int *r)
{
    MK_GET_PARAM g = {p, 0, 0};
    *r = drm(MALIKM_NR_PANFROST_GET_PARAM, &g, sizeof(g), NULL, 0);
    return g.value;
}

#define SEC 1000000000LL

/* The whole of it on one SoC's GPU: EvtDeviceAdd and PrepareHardware as
 * the driver does them, then every check. The RK3576 run is the test as it
 * was before the SoC table, with the same expectations. */
static void suite(const MK_SOC *soc)
{
    int r;
    ULONG shaders = soc->Id == MK_SOC_RK3566 ? 0x1 : 0x7;
    int maps0, reads0;

    printf("== %ls (%ls)\n", soc->Name, soc->Hid);
    memset(&dev, 0, sizeof(dev));
    memset(&file, 0, sizeof(file));
    sim_reset_soc(soc->Id);
    mock_log_reset();
    dev.Gpu.Soc = soc;
    dev.Gpu.Regs = sim_regs;
    dev.Gpu.RegsLength = sizeof(sim_regs);
    ExInitializeFastMutex(&dev.Lock);
    KeInitializeSpinLock(&dev.QueueLock);
    InitializeListHead(&dev.Queue);
    InitializeListHead(&dev.Zombies);
    KeInitializeEvent(&dev.QueueEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&dev.JobIrqEvent, SynchronizationEvent, FALSE);
    KeInitializeEvent(&dev.ProgressEvent, NotificationEvent, FALSE);
    InitializeListHead(&file.Mappings);
    CHECK(MkMmuInit(&dev.Gpu) == STATUS_SUCCESS, "MmuInit");
    maps0 = mock_maps;
    reads0 = mock_reads;
    CHECK(MkGpuInit(&dev.Gpu) == STATUS_SUCCESS, "GpuInit");
    /* Power-up looked at this SoC's PMU and nothing else: one page, read
     * at its PD_GPU status and bus idle registers (malisoc.c's row; for
     * the RK3576 the page and the two reads it always made). */
    CHECK(mock_maps == maps0 + 1 && mock_map_pa[maps0] == soc->PmuPa, "maps %d, first 0x%llx",
          mock_maps - maps0, (unsigned long long)mock_map_pa[maps0]);
    if (soc->Id == MK_SOC_RK3576)
        CHECK(mock_reads == reads0 + 2 && mock_read_pa[reads0] == 0x27380230ull &&
              mock_read_pa[reads0 + 1] == 0x27380120ull, "RK3576 PMU reads %d", mock_reads - reads0);
    else
        CHECK(mock_reads == reads0 + 3 && mock_read_pa[reads0] == 0xFDD90098ull &&
              mock_read_pa[reads0 + 1] == 0xFDD90060ull && mock_read_pa[reads0 + 2] == 0xFDD90068ull,
              "RK3566 PMU reads %d", mock_reads - reads0);
    CHECK(dev.Gpu.Ready, "not ready");
    CHECK(MkWorkerStart(&dev) == STATUS_SUCCESS, "WorkerStart");
    CHECK(sim.as_updates == 1, "AS0 programmed %u times", sim.as_updates);

    /* GET_PARAM, as Linux reports this G52. */
    CHECK(param(0, &r) == 0x7402 && r == 0, "prod id");
    CHECK(param(1, &r) == 0x1000, "revision");
    CHECK(param(2, &r) == shaders, "shader present");
    CHECK(param(12, &r) == 0x2823, "mmu features");
    CHECK(param(38, &r) == 1, "core groups");
    param(41, &r);
    CHECK(r == -MK_EINVAL, "timestamp is past 1.1: %d", r);

    /* One BO, one WRITE_VALUE job on each slot. */
    mk_u32 bo, s = sync_create(0);
    mk_u64 va;
    CHECK(create_bo(4096, 0, &bo, &va) == 0, "create_bo");
    CHECK(va >= MK_VA_START && va < MK_VA_END, "va 0x%llx", (unsigned long long)va);
    volatile ULONG *cpu = map_bo(bo, 4096);
    CHECK(cpu != NULL, "map");
    for (ULONG reqs = 0; reqs < 2; reqs++) {
        write_job(cpu, va + 0x100, 0xC0FFEE00 | reqs);
        CHECK(submit(va, &bo, 1, s, reqs) == 0, "submit");
        CHECK(sync_wait(s, SEC, DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) == 0, "wait");
        CHECK(cpu[0x40] == (0xC0FFEE00 | reqs), "value 0x%x", cpu[0x40]);
        CHECK(cpu[0] == 1, "exception status %u", cpu[0]);
    }
    CHECK(sim.jobs[0] == 1 && sim.jobs[1] == 1, "slots %u %u (FS must go to 0)", sim.jobs[0], sim.jobs[1]);

    MK_WAIT_BO wb = {bo, 0, 0};
    CHECK(drm(MALIKM_NR_PANFROST_WAIT_BO, &wb, sizeof(wb), NULL, 0) == 0, "WAIT_BO idle");

    /* 1000 jobs back to back. */
    int bad = 0;
    for (ULONG i = 0; i < 1000; i++) {
        write_job(cpu, va + 0x100, i);
        if (submit(va, &bo, 1, s, 0) || sync_wait(s, SEC, 1) || cpu[0x40] != i)
            bad++;
    }
    CHECK(bad == 0, "%d of 1000 jobs wrong", bad);

    /* Executable BOs stay inside one 16 MB window; NOEXEC ones get XN. */
    for (int i = 0; i < 24; i++) {
        mk_u32 h;
        mk_u64 v;
        CHECK(create_bo(3 << 20, 0, &h, &v) == 0, "exec bo %d", i);
        CHECK((v >> 24) == ((v + (3 << 20) - 1) >> 24), "exec bo at 0x%llx crosses 16 MB",
              (unsigned long long)v);
        ULONG64 leaf = 0;
        CHECK(sim_translate(v, 0, &leaf) && !(leaf & MK_PTE_XN), "exec leaf 0x%llx", (unsigned long long)leaf);
    }
    {
        mk_u32 h;
        mk_u64 v;
        ULONG64 leaf = 0;
        CHECK(create_bo(8192, PANFROST_BO_NOEXEC, &h, &v) == 0, "noexec");
        CHECK(sim_translate(v + 4096, 1, &leaf) && (leaf & MK_PTE_XN), "noexec leaf 0x%llx",
              (unsigned long long)leaf);
    }

    /* Heap BOs: must be NOEXEC, rounded to 2 MB, not mappable. */
    {
        mk_u32 h;
        mk_u64 v;
        CHECK(create_bo(5000, PANFROST_BO_HEAP, &h, &v) == -MK_EINVAL, "heap without noexec");
        CHECK(create_bo(5000, PANFROST_BO_HEAP | PANFROST_BO_NOEXEC, &h, &v) == 0, "heap");
        CHECK(sim_translate(v + 0x1FF000, 1, NULL) != NULL, "heap rounded to 2 MB");
        MK_MMAP_BO m = {h, 0, 0};
        CHECK(drm(MALIKM_NR_PANFROST_MMAP_BO, &m, sizeof(m), NULL, 0) == -MK_EINVAL, "heap mmap");
    }

    /* A BO closed while a queued job still uses it lives until the job ran:
     * the job ahead of it is slow, so the second is still queued at close. */
    {
        mk_u32 x, sx = sync_create(0);
        mk_u64 vx;
        CHECK(create_bo(4096, 0, &x, &vx) == 0, "zombie bo");
        volatile ULONG *cx = map_bo(x, 4096);
        write_job(cx, vx + 0x100, 0x5A5A5A5A);
        sim_delay_us = 50000;
        write_job(cpu, va + 0x100, 1);
        CHECK(submit(va, &bo, 1, 0, 0) == 0, "slow job");
        CHECK(submit(vx, &x, 1, sx, 0) == 0, "zombie job");
        CHECK(MkUnmap(&dev, &file, (PVOID)cx) == 0, "unmap");
        CHECK(gem_close(x) == 0, "close while queued");
        CHECK(!IsListEmpty(&dev.Zombies), "BO freed while a queued job uses it");
        CHECK(sync_wait(sx, 2 * SEC, 1) == 0, "zombie job wait");
        sim_delay_us = 0;
        /* The worker publishes the fence, then reaps (gpu.c Complete):
         * give it the moment in between. */
        BOOLEAN empty = FALSE;
        for (int i = 0; i < 200 && !empty; i++) {
            ExAcquireFastMutex(&dev.Lock);
            empty = IsListEmpty(&dev.Zombies);
            ExReleaseFastMutex(&dev.Lock);
            if (!empty)
                usleep(1000);
        }
        CHECK(empty, "zombie never reaped");
    }

    /* A job that faults: the driver times out, resets, and carries on. */
    {
        mk_u32 sf = sync_create(0);
        write_job(cpu, 0xF0000000ull, 7);       /* nothing mapped there */
        CHECK(submit(va, &bo, 1, sf, 0) == 0, "faulting submit");
        CHECK(sync_wait(sf, 5 * SEC, 1) == 0, "faulting job completes");
        CHECK(dev.JobsTimedOut == 1 && dev.Gpu.Resets == 1, "timed out %u resets %u",
              dev.JobsTimedOut, dev.Gpu.Resets);
        CHECK(sim.faults >= 1, "no MMU fault seen");
        write_job(cpu, va + 0x100, 0xAB);
        CHECK(submit(va, &bo, 1, sf, 0) == 0 && sync_wait(sf, SEC, 1) == 0 && cpu[0x40] == 0xAB,
              "job after reset: 0x%x", cpu[0x40]);
    }

    /* Syncobj semantics, as drm_syncobj.c. */
    {
        mk_u32 a = sync_create(0), b = sync_create(DRM_SYNCOBJ_CREATE_SIGNALED);
        CHECK(sync_wait(a, 0, 1) == -MK_EINVAL, "no fence, no WAIT_FOR_SUBMIT");
        CHECK(sync_wait(a, 0, 1 | DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) == -MK_ETIME, "wait for submit, poll");
        CHECK(sync_wait(b, 0, 1) == 0, "created signalled");
        MK_SYNCOBJ_ARRAY arr = {sizeof(arr), 1, 0};
        CHECK(drm(MALIKM_NR_SYNCOBJ_SIGNAL, &arr, sizeof(arr), &a, 4) == 0 && sync_wait(a, 0, 1) == 0, "signal");
        CHECK(drm(MALIKM_NR_SYNCOBJ_RESET, &arr, sizeof(arr), &a, 4) == 0 && sync_wait(a, 0, 1) == -MK_EINVAL, "reset");
        MALIKM_SYNCOBJ_SEQ q = {a, 0, 0};
        CHECK(drm(MALIKM_NR_SYNCOBJ_EXPORT_SEQ, &q, sizeof(q), NULL, 0) == -MK_EINVAL, "export without fence");
        q.Seq = MALIKM_SEQ_LATEST;
        CHECK(drm(MALIKM_NR_SYNCOBJ_IMPORT_SEQ, &q, sizeof(q), NULL, 0) == 0, "import latest");
        CHECK(drm(MALIKM_NR_SYNCOBJ_EXPORT_SEQ, &q, sizeof(q), NULL, 0) == 0 &&
              q.Seq == (ULONG64)dev.SubmittedSeq, "export %llu", (unsigned long long)q.Seq);
        CHECK(sync_wait(a, SEC, 1) == 0, "imported fence signalled");
    }

    /* Bad input. */
    {
        mk_u32 none = 999;
        CHECK(submit(va, &none, 1, 0, 0) == -MK_ENOENT, "unknown BO");
        CHECK(submit(0, &bo, 1, 0, 0) == -MK_EINVAL, "jc 0");
        CHECK(gem_close(999) == -MK_EINVAL, "close unknown");
        MK_SUBMIT sb = {0};
        sb.jc = va;
        sb.bo_handle_count = 4;
        sb.bo_handles = sizeof(sb);            /* but no array sent */
        CHECK(drm(MALIKM_NR_PANFROST_SUBMIT, &sb, sizeof(sb), NULL, 0) == -MK_EFAULT, "array outside the buffer");
        CHECK(drm(0x77, &sb, sizeof(sb), NULL, 0) == -MK_ENOSYS, "unknown ioctl");
    }

    /* Soft-stop and resume, with maligpu's job helpers and nothing else on
     * the slots (the worker is idle and touches them only for its own jobs): a long fragment job is stopped
     * part way, another chain runs, the first resumes from JS_TAIL and
     * finishes, and every tile ran exactly once. maliwddm's scheduler
     * (command.c) is not built here; this is the hardware side it uses. */
    {
        const ULONG tiles = 100;
        volatile ULONG *count = cpu + 0x400 / 4;
        ULONG bits, ignored0 = sim.stops_ignored, soft0 = sim.soft_stops, hard0 = sim.hard_stops;

        memset((void *)cpu, 0, 4096);
        cpu[4] = 1u | (9u << 1) | (1u << 16);  /* fragment, as the simulator has it */
        cpu[8] = (ULONG)(va + 0x400);
        cpu[9] = (ULONG)((va + 0x400) >> 32);
        cpu[10] = tiles;
        write_job(cpu + 0x200 / 4, va + 0x300, 0x600DF00D);
        (void)MkJobTakeStatus(&dev.Gpu, 0);

        sim_tile_budget = 10;
        MkJobStart(&dev.Gpu, 0, va, FALSE);
        CHECK(MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_ACTIVE, "long job not active: 0x%x",
              MkJobSlotStatus(&dev.Gpu, 0));
        CHECK(MkJobTakeStatus(&dev.Gpu, 0) == 0, "long job finished early");
        MkJobSoftStop(&dev.Gpu, 0, TRUE);      /* the other chain flag: no effect */
        CHECK(sim.stops_ignored == ignored0 + 1 && MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_ACTIVE,
              "stop for the other chain flag acted (ignored %u)", sim.stops_ignored - ignored0);
        sim_run(0, 15);
        MkJobSoftStop(&dev.Gpu, 0, FALSE);
        bits = MkJobTakeStatus(&dev.Gpu, 0);
        CHECK(bits == (1u << 16), "soft-stop: job irq bits 0x%x, want the error bit", bits);
        CHECK(MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_STOPPED, "status 0x%x after soft-stop",
              MkJobSlotStatus(&dev.Gpu, 0));
        ULONG64 tail = MkJobTail(&dev.Gpu, 0);
        CHECK(tail == va && MkJobHead(&dev.Gpu, 0) == tail, "tail 0x%llx head 0x%llx",
              (unsigned long long)tail, (unsigned long long)MkJobHead(&dev.Gpu, 0));
        CHECK(cpu[0] == JS_STATUS_STOPPED && cpu[1] == 25, "header status %u first incomplete %u",
              cpu[0], cpu[1]);
        int ran = 0;
        for (ULONG t = 0; t < tiles; t++)
            ran += count[t];
        CHECK(ran == 25 && count[24] == 1 && count[25] == 0, "%d tiles ran before the stop", ran);

        /* The waiting chain, with the other chain flag. */
        MkJobStart(&dev.Gpu, 0, va + 0x200, TRUE);
        bits = MkJobTakeStatus(&dev.Gpu, 0);
        CHECK(bits == 1u && cpu[0x300 / 4] == 0x600DF00D, "second chain: bits 0x%x value 0x%x",
              bits, cpu[0x300 / 4]);

        /* Resume the first from its tail. */
        sim_tile_budget = 0;
        MkJobStart(&dev.Gpu, 0, tail, FALSE);
        bits = MkJobTakeStatus(&dev.Gpu, 0);
        CHECK(bits == 1u && MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_DONE, "resume: bits 0x%x status 0x%x",
              bits, MkJobSlotStatus(&dev.Gpu, 0));
        int once = 0;
        for (ULONG t = 0; t < tiles; t++)
            once += count[t] == 1;
        CHECK(once == (int)tiles && cpu[0] == JS_STATUS_DONE, "%d of %u tiles ran exactly once", once, tiles);

        /* A stop that arrives after the chain finished does nothing. */
        MkJobSoftStop(&dev.Gpu, 0, FALSE);
        CHECK(MkJobTakeStatus(&dev.Gpu, 0) == 0 && sim.stops_ignored == ignored0 + 2, "late stop acted");

        /* A hard stop ends the chain for good. */
        cpu[0] = cpu[1] = 0;
        sim_tile_budget = 5;
        MkJobStart(&dev.Gpu, 0, va, TRUE);
        MkJobHardStop(&dev.Gpu, 0);
        bits = MkJobTakeStatus(&dev.Gpu, 0);
        CHECK(bits == (1u << 16) && MkJobSlotStatus(&dev.Gpu, 0) == JS_STATUS_TERMINATED,
              "hard stop: bits 0x%x status 0x%x", bits, MkJobSlotStatus(&dev.Gpu, 0));
        sim_tile_budget = 0;
        CHECK(sim.soft_stops == soft0 + 1 && sim.hard_stops == hard0 + 1 && sim.started_while_active == 0,
              "stops %u/%u, started while active %u", sim.soft_stops - soft0, sim.hard_stops - hard0,
              sim.started_while_active);
    }

    /* The process exits with BOs, a mapping and syncobjs still open. */
    MkFileCleanup(&dev, &file);
    MkWorkerStop(&dev);
    CHECK(IsListEmpty(&dev.Zombies), "zombies left after cleanup and idle");
    MkGpuStop(&dev.Gpu);
    MkMmuFree(&dev.Gpu);

    CHECK(sim.bad_config == 0, "bad JS config/affinity %u", sim.bad_config);
    CHECK(sim.flush_without_lock == 0, "FLUSH_PT without LOCK %u", sim.flush_without_lock);
    CHECK(sim.started_while_locked == 0, "job started with AS locked %u", sim.started_while_locked);
    CHECK(sim.started_unpowered == 0, "job started unpowered %u", sim.started_unpowered);

    /* Nothing of the other SoC was ever mapped: on the RK3566 no 0x27xxxxxx
     * page (DRAM there), on the RK3576 no 0xFDxxxxxx one. */
    for (int i = 0; i < mock_maps; i++)
        CHECK(mock_map_pa[i] == soc->PmuPa, "mapped 0x%llx on %ls", (unsigned long long)mock_map_pa[i], soc->Name);
    printf("%ls: jobs %u/%u, writes %u, MMU flushes %u, resets %u\n", soc->Name,
           sim.jobs[0], sim.jobs[1], sim.writes, sim.flushes, sim.resets);
}

static const wchar_t ids3566[] = L"ACPI\\VEN_RKCP&DEV_6402\0ACPI\\RKCP6402\0*RKCP6402\0";
static const wchar_t ids3576[] = L"ACPI\\RKCP7402\0*RKCP7402\0";
static const wchar_t idsOther[] = L"ACPI\\RKCP7403\0*RKCP7403\0";
static const wchar_t idsLong[] = L"ACPI\\RKCP64020\0ACPI\\XRKCP6402\0";

/* The table, and refusing what it does not know before touching anything. */
static void socs(void)
{
    const MK_SOC *a = MkSocById(MK_SOC_RK3576), *b = MkSocById(MK_SOC_RK3566);
    int maps0;

    printf("== the SoC table\n");
    CHECK(a && b && a != b, "rows");
    CHECK(MkSocByHardwareIds(ids3566, sizeof(ids3566)) == b, "RKCP6402 is the RK3566");
    CHECK(MkSocByHardwareIds(ids3576, sizeof(ids3576)) == a, "RKCP7402 is the RK3576");
    CHECK(MkSocByHardwareIds(idsOther, sizeof(idsOther)) == NULL, "RKCP7403 is no GPU");
    CHECK(MkSocByHardwareIds(idsLong, sizeof(idsLong)) == NULL, "no prefix or suffix match");
    CHECK(MkSocByHardwareIds(L"acpi\\rkcp6402\0", sizeof(L"acpi\\rkcp6402\0")) == b, "case");
    mock_hwids = ids3566;
    mock_hwids_bytes = sizeof(ids3566);
    CHECK(MkSocFromPdo((PDEVICE_OBJECT)1) == b, "from the PDO");
    mock_hwids = NULL;
    CHECK(MkSocFromPdo((PDEVICE_OBJECT)1) == NULL, "no hardware ID");

    /* mainline: gpu@fde60000 size 0x4000, GIC_SPI 40/41/39; rk3576 gpu@27800000. */
    CHECK(b->GpuPa == 0xFDE60000ull && b->GpuSize == 0x4000, "RK3566 GPU block");
    CHECK(b->Gsiv[0] == 40 + 32 && b->Gsiv[1] == 41 + 32 && b->Gsiv[2] == 39 + 32, "RK3566 GSIVs");
    CHECK(MkSocGpuRegsOk(b, 0xFDE60000ull, 0x4000) && !MkSocGpuRegsOk(b, 0x27800000ull, 0x4000) &&
          !MkSocGpuRegsOk(a, 0xFDE60000ull, 0x4000) && MkSocGpuRegsOk(a, 0x27800000ull, 0x20000) &&
          !MkSocGpuRegsOk(NULL, 0xFDE60000ull, 0x4000), "GPU blocks");
    CHECK(MkSocGpuIdOk(a, 0x74021000) && !MkSocGpuIdOk(a, 0x72120000) && !MkSocGpuIdOk(a, 0x70021000),
          "RK3576 takes 0x7402 only, as before");
    CHECK(MkSocGpuIdOk(b, 0x74021000) && MkSocGpuIdOk(b, 0x72120000) && !MkSocGpuIdOk(b, 0x70010000) &&
          !MkSocGpuIdOk(b, 0x90010000), "RK3566 takes a G52 as Panfrost does");
    CHECK(MkSocMaxHz(b) == 800000000u && MkSocMaxHz(a) == 950000000u, "OPP maxima");
    CHECK(MkSocHas(a, MK_SOC_CAP_RK3576_DISPLAY | MK_SOC_CAP_RK3576_GPUCLK | MK_SOC_CAP_VDPU383) &&
          !MkSocHas(b, MK_SOC_CAP_RK3576_DISPLAY) && !MkSocHas(b, MK_SOC_CAP_RK3576_GPUCLK) &&
          !MkSocHas(b, MK_SOC_CAP_VDPU383) && MkSocHas(b, MK_SOC_CAP_RK3568_DISPLAY) &&
          !MkSocHas(a, MK_SOC_CAP_RK3568_DISPLAY) && !MkSocHas(NULL, 0), "capabilities");

    /* No SoC: refused, nothing mapped, no GPU register touched. */
    memset(&dev, 0, sizeof(dev));
    sim_reset_soc(MK_SOC_RK3576);
    mock_log_reset();
    dev.Gpu.Regs = sim_regs;
    maps0 = mock_maps;
    CHECK(MkGpuInit(&dev.Gpu) == STATUS_NOT_SUPPORTED && mock_maps == maps0 && !dev.Gpu.Ready,
          "unknown SoC accepted");

    /* PD_GPU off, or its bus idle: refused after the PMU read alone. */
    for (int s = 0; s < 2; s++) {
        const MK_SOC *soc = s ? b : a;
        for (int what = 0; what < 3; what++) {
            ULONG *pmu = s ? mock_pmu_rk3568 : mock_pmu_rk3576;
            if (what == 2 && soc->PmuBusMask[1] == 0)
                continue;
            mock_log_reset();
            sim_reset_soc(soc->Id);
            memset(&dev, 0, sizeof(dev));
            dev.Gpu.Regs = sim_regs;
            dev.Gpu.Soc = soc;
            if (what == 0)
                pmu[soc->PmuStatus / 4] = soc->PmuStatusMask;
            else
                pmu[soc->PmuBus[what - 1] / 4] = soc->PmuBusMask[what - 1];
            CHECK(MkGpuInit(&dev.Gpu) == STATUS_DEVICE_NOT_READY && sim.resets == 0 && sim.writes == 0,
                  "%ls: GPU touched with the PMU saying %d", soc->Name, what);
        }
    }
    /* A GPU_ID the row does not take: refused before a reset. */
    mock_log_reset();
    sim_reset_soc(MK_SOC_RK3566);
    sim_regs[GPU_ID / 4] = 0x90010000;
    memset(&dev, 0, sizeof(dev));
    dev.Gpu.Regs = sim_regs;
    dev.Gpu.Soc = b;
    CHECK(MkGpuInit(&dev.Gpu) == STATUS_DEVICE_CONFIGURATION_ERROR && sim.resets == 0, "G57 on the RK3566");
}

int main(void)
{
    socs();
    suite(MkSocById(MK_SOC_RK3576));
    suite(MkSocById(MK_SOC_RK3566));
    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
