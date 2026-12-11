// SPDX-License-Identifier: GPL-2.0
/*
 * malicsf_loop.dll: drivers/malicsf compiled for Windows user mode, on the
 * simulated G610 with the real mali_csffw.bin, for the shim to load in
 * place of \\.\MaliG52 (MALIKM_LOOP=path\to\malicsf_loop.dll). Mesa, the
 * shim's Panthor marshalling and the driver's unmarshalling, VM, heap,
 * scheduling and syncobj code then run together in one process, and the
 * simulated GPU executes the command streams Mesa submits.
 *
 * MALICSF_LOOP_FW        the firmware (default: mali_csffw.bin next to this DLL)
 * MALICSF_SIM_TILER_BYTES tiler heap bytes each draw takes (default 4 KiB):
 *                        set it past the chunk size to make TILER_OOM happen
 *
 * When the process ends it prints one line with the driver's and the
 * sim's counters, and the first protocol error the sim saw, if any.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kmd_os.h"
#include <windows.h>

static struct kmd_host host;
static INIT_ONCE once = INIT_ONCE_STATIC_INIT;
static int up_result = -1;
static u32 opens;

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

static BOOL CALLBACK init(PINIT_ONCE o, PVOID p, PVOID *ctx)
{
    struct sim_cfg c;
    const char *fwp = getenv("MALICSF_LOOP_FW"), *tb = getenv("MALICSF_SIM_TILER_BYTES");
    char path[MAX_PATH];
    usize size = 0;
    u8 *fw;

    (void)o;
    (void)p;
    (void)ctx;
    if (!fwp || !*fwp) {
        HMODULE self = NULL;
        char *slash;

        GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)&init, &self);
        GetModuleFileNameA(self, path, sizeof(path));
        slash = strrchr(path, '\\');
        if (slash)
            strcpy(slash + 1, "mali_csffw.bin");
        fwp = path;
    }
    fw = slurp(fwp, &size);
    if (!fw) {
        fprintf(stderr, "malicsf-loop: cannot read the firmware %s\n", fwp);
        return TRUE;
    }
    memset(&c, 0, sizeof(c));
    c.gpu_id = 0xa8670005;              /* the TaishanPi 4M's G610 */
    c.mmu_features = 0x2830;
    c.shader_present = 0x50005;
    c.glb_version = 0x01050000;
    c.group_num = 8;
    c.tiler_bytes = tb ? strtoull(tb, NULL, 0) : 0;
    kmd_host_init(&host, &c);
    log_quiet = 1;
    up_result = csf_init(&host.dev, &host.os, fw, size);
    free(fw);
    fprintf(stderr, "malicsf-loop: driver %s (%d), firmware %s, %llu tiler bytes per draw\n",
            up_result ? "failed" : "up", up_result, fwp, (unsigned long long)c.tiler_bytes);
    return TRUE;
}

__declspec(dllexport) int malicsf_loop_open(void **file)
{
    struct csf_file *f;

    InitOnceExecuteOnce(&once, init, NULL, NULL);
    if (up_result)
        return -1;
    f = calloc(1, sizeof(*f));
    if (!f)
        return -1;
    host.os.lock(&host);
    csf_file_open(&host.dev, f);
    opens++;
    host.os.unlock(&host);
    *file = f;
    return 0;
}

/* DeviceIoControl, METHOD_BUFFERED, in place: 0 and *got, or -1. */
__declspec(dllexport) int malicsf_loop_ioctl(void *file, unsigned long code, void *buf, unsigned long len,
                                             unsigned long *got)
{
    usize info = 0;

    static volatile LONG submits;
    MALIKM_DRM_HEADER *h = buf;

    if (up_result || csf_transport(&host.dev, file, code, buf, len, len, &info))
        return -1;
    *got = (unsigned long)info;
    if (code == IOCTL_MALIKM_DRM && h->Nr == MALIKM_NR_PANTHOR_GROUP_SUBMIT) {
        LONG n = InterlockedIncrement(&submits);

        if (n <= 16 || !(n & 255))
            fprintf(stderr, "malicsf-loop: submit %ld -> %d (done %u, oom %u, sim error: %s)\n", n, h->Result,
                    host.dev.jobs_done, host.dev.oom_events, host.sim.error ? host.sim.error : "none");
    }
    return 0;
}

__declspec(dllexport) void malicsf_loop_close(void *file)
{
    host.os.lock(&host);
    csf_file_close(&host.dev, file);
    host.os.unlock(&host);
    free(file);
}

static void report(void)
{
    const struct csf_dev *d = &host.dev;
    u32 idvs = 0, frag = 0, comp = 0, calls = 0, inc = 0, ret = 0, host_chunks = 0, ooms = 0;

    if (up_result)
        return;
    for (u32 g = 0; g < SIM_GROUPS; g++)
        for (u32 c = 0; c < SIM_STREAMS; c++) {
            idvs += host.sim.csg[g].cs[c].idvs;
            frag += host.sim.csg[g].cs[c].fragments;
            comp += host.sim.csg[g].cs[c].computes;
            calls += host.sim.csg[g].cs[c].calls;
            ooms += host.sim.csg[g].cs[c].ooms;
        }
    for (u32 i = 0; i < host.sim.nheaps; i++) {
        inc += host.sim.heaps[i].incremental;
        ret += host.sim.heaps[i].returned;
        host_chunks += host.sim.heaps[i].from_host;
    }
    fprintf(stderr,
            "malicsf-loop: opens %u submitted %u done %u failed %u timedout %u sync_updates %u "
            "oom %u grown %u refused %u cs_faults %u cs_fatals %u mmu_faults %u groups_killed %u | "
            "sim calls %u idvs %u fragments %u computes %u ooms %u chunks_from_host %u incremental %u "
            "chunks_returned %u | sim error: %s\n",
            opens, d->jobs_submitted, d->jobs_done, d->jobs_failed, d->jobs_timed_out, d->sync_updates,
            d->oom_events, d->oom_grown, d->oom_refused, d->cs_faults, d->cs_fatals, d->mmu_faults,
            d->groups_killed, calls, idvs, frag, comp, ooms, host_chunks, inc, ret,
            host.sim.error ? host.sim.error : "none");
    fflush(stderr);
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID reserved)
{
    (void)inst;
    (void)reserved;
    if (reason == DLL_PROCESS_DETACH)
        report();
    return TRUE;
}
