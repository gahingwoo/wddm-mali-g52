/* SPDX-License-Identifier: GPL-2.0 */
/*
 * malicsf: the Mali-G610 (Valhall CSF, RK3588) kernel driver for milestone
 * M3. It gives Mesa's Panfrost the Linux Panthor uAPI (1.7) through the
 * same transport as the G52's malikm: \\.\MaliG52, IOCTL_MALIKM_DRM, the
 * arrays appended to the message (include/malikm_ioctl.h, "Panthor").
 *
 * This header and csf_*.c are the driver without the WDK, the way
 * g610_core is: everything Windows provides comes through struct csf_os,
 * so tests/g610-host runs the same code against a simulated G610 and the
 * real mali_csffw.bin, and the shim's MALIKM_LOOP loads it into a process
 * with Mesa. device.c is the KMDF side.
 *
 * Written from mainline panthor (panthor_drv.c, panthor_sched.c,
 * panthor_mmu.c, panthor_heap.c, panthor_fw.c) and the Panthor uAPI
 * header. The M1/M2 bring-up (firmware, MCU, global interface, CSG/CS
 * programming) is g610_core.c and the M2 sequences.
 *
 * Simplifications against panthor, all of them limits rather than
 * shortcuts in correctness:
 *  - a group owns one CSG slot from GROUP_CREATE to GROUP_DESTROY and its
 *    VM one address space while it has groups (no slot or AS rotation, no
 *    suspend/resume of idle groups: that is M5). GROUP_CREATE fails with
 *    EBUSY when the slots (the firmware's CSG count) or the seven user
 *    address spaces are taken;
 *  - job dependencies are resolved on the CPU: a job goes into its ring
 *    once every fence it waits for has signalled (drm_sched does the same);
 *  - an asynchronous VM_BIND waits for its fences inside the ioctl, then
 *    runs. The VA of a KMD_VA map is chosen before the wait, as 0089 says;
 *  - pages are 4 KiB only (MMU_INFO says so); no sparse maps (1.7);
 *  - no GPU reset: a job that runs past its timeout, a fatal CS error or an
 *    MMU fault ends its group (and an MMU fault, the VM), as in panthor;
 *    other groups go on.
 */
#ifndef MALICSF_CSF_H
#define MALICSF_CSF_H

#include "../g610probe/g610_core.h"
#include "malikm_ioctl.h"

#define CSF_VERSION_MAJOR       1
#define CSF_VERSION_MINOR       7

/* ---------------------------------------------------------------- */
/* What the OS provides                                              */
/* ---------------------------------------------------------------- */

/* Pages for a BO or a kernel object. Not contiguous. */
struct csf_mem {
    u64 size;                   /* bytes, a multiple of 4 KiB */
    void *kva;                  /* kernel mapping of the whole object */
    u64 *pa;                    /* size / 4096 physical addresses */
    void *os;                   /* the OS's own */
    u32 flags;                  /* CSF_MEM_* */
};
#define CSF_MEM_CACHED          1u  /* CPU write-back (DRM_PANTHOR_BO_WB_MMAP); else write-combined */

struct csf_os {
    struct g610_plat p;         /* registers, contiguous memory, time, log */

    /* Zeroed. 0 or -MK_ENOMEM. */
    int (*mem_alloc)(void *ctx, u64 size, u32 flags, struct csf_mem *m);
    void (*mem_free)(void *ctx, struct csf_mem *m);
    /* Map size bytes of m into the calling process. 0 or a negative errno. */
    int (*mem_map_user)(void *ctx, struct csf_mem *m, u64 size, u64 *uva, void **cookie);
    void (*mem_unmap_user)(void *ctx, struct csf_mem *m, void *cookie);
    /* CPU cache maintenance on [off, off + size) of a cached object. */
    void (*mem_sync)(void *ctx, struct csf_mem *m, u64 off, u64 size, int invalidate);
    /* The LATEST_FLUSH_ID page (GPU registers + 0x10000), read-only for the process. */
    int (*mmio_map_user)(void *ctx, u64 *uva, void **cookie);
    void (*mmio_unmap_user)(void *ctx, void *cookie);

    /* Small kernel allocations, zeroed. */
    void *(*zalloc)(void *ctx, usize size);
    void (*kfree)(void *ctx, void *p);

    /* The device lock. Every csf_* entry point but csf_wait_* runs under it. */
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    /* Called unlocked: sleep until an interrupt or csf_service() may have
     * changed something, or us microseconds. */
    void (*wait)(void *ctx, u32 us);
    /* Something completed: wake the waiters. */
    void (*wake)(void *ctx);
    /* MMU_INT bits the ISR saw since the last call, with the fault status
     * and address of the lowest AS in them, as the ISR read them. */
    u32 (*take_mmu_irq)(void *ctx, u32 *status, u64 *addr);
};

/* ---------------------------------------------------------------- */
/* Objects                                                           */
/* ---------------------------------------------------------------- */

struct csf_dev;
struct csf_vm;
struct csf_group;
struct csf_queue;

/* A fence: complete when its queue's seqno reaches seqno, or when every
 * dependency is complete (a timeline point taken from a chain, an empty
 * job), or now. A queue fence that has not signalled always belongs to a
 * job on its queue, and a group's end signals them all, so q stays valid. */
struct csf_fence {
    u32 refs;
    u8 signalled;
    s32 error;                  /* 0, or a negative errno once signalled */
    struct csf_queue *q;        /* NULL once signalled */
    u64 seqno;
    u32 ndeps;
    struct csf_fence **deps;
};

struct csf_point {
    u64 value;
    struct csf_fence *fence;
};

struct csf_syncobj {
    struct csf_fence *fence;    /* binary payload, NULL = no fence */
    struct csf_point *points;   /* timeline, ascending */
    u32 npoints, cap;
    u64 last_signalled;         /* points at or below this are all signalled and gone */
};

struct csf_bo {
    u32 refs;                   /* handle, VM mappings, user mappings */
    u32 flags;                  /* DRM_PANTHOR_BO_* */
    struct csf_mem mem;
    struct csf_vm *excl;        /* exclusive_vm_id, holds a VM reference */
};

struct csf_vma {
    u64 va, size;
    struct csf_bo *bo;          /* NULL for a kernel object */
    u64 bo_off;
    u32 flags;                  /* DRM_PANTHOR_VM_BIND_OP_MAP_* */
};

/* Page table node: 512 entries, and the nodes below it. */
struct csf_ptn {
    u64 pa;
    volatile u64 *kva;
    struct csf_ptn **child;     /* 512, NULL at the leaf level */
};

#define CSF_HEAP_MAX            128     /* panthor's MAX_HEAPS_PER_POOL */
#define CSF_HEAP_CTX_SIZE       32

struct csf_chunk {
    struct csf_mem mem;
    u64 va;
    struct csf_chunk *next;
};

struct csf_heap {
    u32 used;
    u32 chunk_size, max_chunks, target_in_flight, chunk_count;
    struct csf_chunk *chunks;   /* newest first */
};

struct csf_vm {
    u32 id;                     /* handle in its file */
    u32 refs;                   /* handle, groups, exclusive BOs */
    u8 destroyed;
    u8 unusable;                /* an MMU fault: VM_GET_STATE says UNUSABLE */
    struct csf_ptn root;
    u32 va_bits, start_level;
    u64 user_start, user_end;   /* KMD_VA maps go here */
    u64 kernel_start, kernel_end;
    struct csf_vma *maps;       /* sorted by va, user and kernel objects */
    u32 nmaps, cap;
    int as;                     /* -1, or 1..7 */
    u32 active_groups;
    /* Tiler heaps: one page of contexts, mapped in the kernel range. */
    struct csf_mem heap_ctx;
    u64 heap_ctx_va;
    u32 heap_stride;
    struct csf_heap heaps[CSF_HEAP_MAX];
    u32 heap_chunks_live;
};

struct csf_job {
    struct csf_job *next;
    u64 stream_addr;
    u32 stream_size, latest_flush;
    struct csf_fence *done;     /* signalled at seqno */
    u64 seqno;                  /* 0: no instructions (an empty stream) */
    u32 ndeps;
    struct csf_fence **deps;
    u64 start_us;               /* when it went into the ring */
    u64 ring_end;               /* INSERT after its instructions */
};

#define CSF_RING_JOB_INSTRS     16      /* panthor's sequence, padded to two 64-byte lines */

struct csf_queue {
    struct csf_group *g;
    u32 index;
    u8 priority;
    u32 ring_size;
    struct csf_mem ring;        /* in the group's VM, kernel range */
    u64 ring_va;
    struct csf_mem iface;       /* ring input (page 0) and output (page 1), in the MCU VM */
    u32 iface_mcu_va;
    volatile u64 *rb_in;
    volatile const u64 *rb_out;
    volatile u32 *cs_in;
    volatile const u32 *cs_out;
    u64 insert;
    u64 submitted;              /* last seqno given out */
    u64 completed;              /* last seqno seen in the sync object */
    struct csf_job *pending, *pending_tail;     /* waiting for deps or ring space */
    struct csf_job *running, *running_tail;     /* in the ring */
    struct csf_fence *last;     /* fence of the last job (empty streams reuse it) */
    u32 oom_events, oom_grown, oom_refused, faults;
};

#define CSF_MAX_QUEUES          32      /* MAX_CS_PER_CSG */

struct csf_group {
    u32 handle;
    struct csf_file *f;
    struct csf_vm *vm;
    u32 nqueues;
    struct csf_queue *queues[CSF_MAX_QUEUES];
    int slot;                   /* CSG slot, -1 when not resident */
    u8 priority;
    u64 compute_mask, fragment_mask, tiler_mask;
    u8 max_compute, max_fragment, max_tiler;
    struct csf_mem syncobjs;    /* struct panthor_syncobj_64b per queue, in the VM's kernel range */
    u64 syncobjs_va;
    struct csf_mem suspend, protm;  /* in the MCU VM */
    u32 suspend_mcu_va, protm_mcu_va;
    u32 state;                  /* DRM_PANTHOR_GROUP_STATE_* */
    u32 fatal_queues;
    u8 destroyed;
};

struct csf_umap {
    struct csf_umap *next;
    u64 uva;
    struct csf_bo *bo;          /* NULL: the user MMIO page */
    void *cookie;
};

#define CSF_FILE_VMS            32
#define CSF_FILE_GROUPS         64

struct csf_file {
    struct csf_dev *dev;
    struct csf_file *next;
    struct csf_bo **bos;
    u32 nbos;
    struct csf_syncobj **sos;
    u32 nsos;
    struct csf_vm *vms[CSF_FILE_VMS];
    struct csf_group *groups[CSF_FILE_GROUPS];
    struct csf_umap *umaps;
    u64 user_mmio_offset;
};

struct csf_slot {
    volatile u32 *csg_in;
    volatile const u32 *csg_out;
    volatile u32 *cs_in[CSF_MAX_QUEUES];
    volatile const u32 *cs_out[CSF_MAX_QUEUES];
    struct csf_group *g;
};

#define CSF_EXPORTS             4096

struct csf_gpu_info {
    u32 gpu_id, gpu_rev, csf_id, l2_features, tiler_features, mem_features, mmu_features;
    u32 thread_features, max_threads, thread_max_workgroup_size, thread_max_barrier_size;
    u32 coherency_features, texture_features[4], as_present, core_features;
    u64 shader_present, l2_present, tiler_present, gpu_features;
};

struct csf_dev {
    const struct csf_os *os;
    struct g610_dev g;          /* M1: MCU VM, firmware, global interface */
    int up;                     /* bring-up finished; the ioctls work */
    int gone;                   /* csf_fini ran: the GPU is not touched any more */
    struct csf_gpu_info info;
    u32 csg_count, cs_count, cs_regs, scoreboards;
    u32 suspend_size, protm_size;
    struct csf_slot slots[MAX_CSGS];
    struct csf_vm *as_owner[8];
    u32 mcu_va_start, mcu_va_end;
    struct csf_vma *mcu_maps;   /* kernel objects in the MCU VM, sorted */
    u32 nmcu, mcu_cap;
    struct csf_file *files;
    struct csf_fence *exports[CSF_EXPORTS];
    u64 export_ids[CSF_EXPORTS], export_next;
    u32 next_group_handle;
    u64 progress;               /* bumped whenever a fence signals */
    /* Counters, logged by name. */
    u32 jobs_submitted, jobs_done, jobs_failed, jobs_timed_out;
    u32 sync_updates, oom_events, oom_grown, oom_refused, cs_faults, cs_fatals, mmu_faults;
    u32 groups_killed;
};

/* ---------------------------------------------------------------- */
/* Entry points                                                      */
/* ---------------------------------------------------------------- */

/* Bring-up: M1 (g610_probe_run) and the driver's own state. 0, or the
 * negative errno; the reason is in the log. Not under the lock. */
int csf_init(struct csf_dev *d, const struct csf_os *os, const u8 *fw, usize fw_size);
/* Tear down: every file must be closed. */
void csf_fini(struct csf_dev *d);

/* Interrupts and timeouts: read the firmware's interfaces, complete jobs,
 * grow heaps, start jobs whose fences have signalled. Under the lock. */
void csf_service(struct csf_dev *d);

/* The transport. Under the lock, except where they wait (they drop it). */
void csf_file_open(struct csf_dev *d, struct csf_file *f);
void csf_file_close(struct csf_dev *d, struct csf_file *f);
s32 csf_ioctl(struct csf_dev *d, struct csf_file *f, u32 nr, u8 *buf, usize len);
s32 csf_map(struct csf_dev *d, struct csf_file *f, MALIKM_MAP *m);
s32 csf_unmap(struct csf_dev *d, struct csf_file *f, u64 uva);
/* IOCTL_MALIKM_* as a METHOD_BUFFERED request: 0 and *info, or -1 if malformed. */
int csf_transport(struct csf_dev *d, struct csf_file *f, u32 code, void *buf, usize in_len, usize out_len,
                  usize *info);

/* Inside the driver (csf_core.c, csf_sched.c, csf_uapi.c). */
void *csf_zalloc(struct csf_dev *d, usize n);
void csf_free(struct csf_dev *d, void *p);
void csf_log(struct csf_dev *d, const char *name, u64 v);
void csf_msg(struct csf_dev *d, const char *text);
u32 csf_rd(struct csf_dev *d, u32 off);
void csf_wr(struct csf_dev *d, u32 off, u32 v);
u64 csf_now_us(struct csf_dev *d);

int csf_gpu_flush(struct csf_dev *d);
int csf_mcu_map(struct csf_dev *d, struct csf_mem *m, u32 prot, u32 *mcu_va);
void csf_mcu_unmap(struct csf_dev *d, u32 mcu_va, u64 size);

struct csf_vm *csf_vm_get(struct csf_file *f, u32 id);
void csf_vm_put(struct csf_dev *d, struct csf_vm *vm);
int csf_vm_kmap(struct csf_dev *d, struct csf_vm *vm, struct csf_mem *m, u32 flags, u64 *va);
void csf_vm_kunmap(struct csf_dev *d, struct csf_vm *vm, u64 va, u64 size);
int csf_vm_as_get(struct csf_dev *d, struct csf_vm *vm);
void csf_vm_as_put(struct csf_dev *d, struct csf_vm *vm);
void csf_vm_fault(struct csf_dev *d, struct csf_vm *vm);
s32 csf_vm_create(struct csf_dev *d, struct csf_file *f, u8 *b, usize len);
s32 csf_vm_destroy(struct csf_dev *d, struct csf_file *f, u32 id);
s32 csf_vm_bind(struct csf_dev *d, struct csf_file *f, u8 *b, usize len);
s32 csf_heap_create(struct csf_dev *d, struct csf_file *f, u8 *b);
s32 csf_heap_destroy(struct csf_dev *d, struct csf_file *f, u32 handle);
int csf_heap_grow(struct csf_dev *d, struct csf_vm *vm, u64 heap_ctx_va, u32 in_flight,
                  u32 pending_frag, u64 *chunk);
void csf_bo_put(struct csf_dev *d, struct csf_bo *bo);
struct csf_bo *csf_bo_get(struct csf_file *f, u32 handle);

struct csf_fence *csf_fence_new(struct csf_dev *d);
struct csf_fence *csf_fence_get(struct csf_fence *f);
void csf_fence_put(struct csf_dev *d, struct csf_fence *f);
int csf_fence_done(struct csf_fence *f);
void csf_fence_signal(struct csf_dev *d, struct csf_fence *f, s32 error);
struct csf_syncobj *csf_so_get(struct csf_file *f, u32 handle);
/* The fence of a point (0: the binary payload), referenced; NULL if none. */
struct csf_fence *csf_so_fence(struct csf_dev *d, struct csf_syncobj *so, u64 point);
int csf_so_attach(struct csf_dev *d, struct csf_syncobj *so, u64 point, struct csf_fence *f);
s32 csf_syncobj_ioctl(struct csf_dev *d, struct csf_file *f, u32 nr, u8 *b, usize len);
s32 csf_bo_ioctl(struct csf_dev *d, struct csf_file *f, u32 nr, u8 *b, usize len);
s32 csf_dev_query(struct csf_dev *d, u8 *b, usize len);

s32 csf_group_create(struct csf_dev *d, struct csf_file *f, u8 *b, usize len);
s32 csf_group_destroy(struct csf_dev *d, struct csf_file *f, u32 handle);
s32 csf_group_submit(struct csf_dev *d, struct csf_file *f, u8 *b, usize len);
s32 csf_group_get_state(struct csf_dev *d, struct csf_file *f, u8 *b);
void csf_group_kill(struct csf_dev *d, struct csf_group *g, u32 state, s32 error);
void csf_sched_kick(struct csf_dev *d);

/* An array a message carries: its bytes lie inside the buffer. */
static inline int csf_in_buf(usize len, u64 off, u64 count, u64 stride)
{
    if (!count)
        return 1;
    if (!off || off > len || stride == 0 || count > (1ull << 32) || stride > (1ull << 20))
        return 0;
    return count * stride <= len - off;
}

#define CSF_MIN(a, b)   ((a) < (b) ? (a) : (b))
#define CSF_MAX(a, b)   ((a) > (b) ? (a) : (b))

/* ---------------------------------------------------------------- */
/* The Linux structures, as the shim marshals them                   */
/* ---------------------------------------------------------------- */

struct csf_obj_array { u32 stride, count; u64 array; };
struct csf_sync_op { u32 flags, handle; u64 timeline_value; };
#define CSF_SYNC_OP_TYPE_MASK           0xffu
#define CSF_SYNC_OP_SYNCOBJ             0u
#define CSF_SYNC_OP_TIMELINE            1u
#define CSF_SYNC_OP_SIGNAL              0x80000000u

struct csf_dev_query { u32 type, size; u64 pointer; };
struct csf_vm_create_args { u32 flags, id; u64 user_va_range; };
struct csf_vm_destroy_args { u32 id, pad; };
struct csf_vm_bind_op { u32 flags, bo_handle; u64 bo_offset, va, size; struct csf_obj_array syncs; };
struct csf_vm_bind_args { u32 vm_id, flags; struct csf_obj_array ops; };
struct csf_vm_get_state_args { u32 vm_id, state; };
struct csf_bo_create_args { u64 size; u32 flags, exclusive_vm_id, handle, pad; };
struct csf_bo_mmap_offset_args { u32 handle, pad; u64 offset; };
struct csf_queue_create { u8 priority, pad[3]; u32 ringbuf_size; };
struct csf_group_create_args {
    struct csf_obj_array queues;
    u8 max_compute_cores, max_fragment_cores, max_tiler_cores, priority;
    u32 pad;
    u64 compute_core_mask, fragment_core_mask, tiler_core_mask;
    u32 vm_id, group_handle;
};
struct csf_group_destroy_args { u32 group_handle, pad; };
struct csf_queue_submit { u32 queue_index, stream_size; u64 stream_addr; u32 latest_flush, pad;
                          struct csf_obj_array syncs; };
struct csf_group_submit_args { u32 group_handle, pad; struct csf_obj_array queue_submits; };
struct csf_group_get_state_args { u32 group_handle, state, fatal_queues, pad; };
struct csf_heap_create_args { u32 vm_id, initial_chunk_count, chunk_size, max_chunks, target_in_flight,
                              handle; u64 tiler_heap_ctx_gpu_va, first_heap_chunk_gpu_va; };
struct csf_heap_destroy_args { u32 handle, pad; };
struct csf_bo_set_label_args { u32 handle, pad; u64 label; };
struct csf_set_user_mmio_offset_args { u64 offset; };
struct csf_bo_sync_op { u32 handle, type; u64 offset, size; };
struct csf_bo_sync_args { struct csf_obj_array ops; };
struct csf_bo_query_info_args { u32 handle, extra_flags, create_flags, pad; };
struct csf_gem_close_args { u32 handle, pad; };
struct csf_get_cap_args { u64 capability, value; };

struct csf_syncobj_create { u32 handle, flags; };
struct csf_syncobj_destroy { u32 handle, pad; };
struct csf_syncobj_wait { u64 handles; s64 timeout_nsec; u32 count_handles, flags, first_signaled, pad; };
struct csf_syncobj_timeline_wait { u64 handles, points; s64 timeout_nsec; u32 count_handles, flags,
                                   first_signaled, pad; };
struct csf_syncobj_array { u64 handles; u32 count_handles, pad; };
struct csf_syncobj_timeline_array { u64 handles, points; u32 count_handles, flags; };
struct csf_syncobj_transfer { u32 src_handle, dst_handle; u64 src_point, dst_point; u32 flags, pad; };

#define CSF_BO_NO_MMAP                  1u
#define CSF_BO_WB_MMAP                  2u
#define CSF_BIND_MAP_READONLY           (1u << 0)
#define CSF_BIND_MAP_NOEXEC             (1u << 1)
#define CSF_BIND_MAP_UNCACHED           (1u << 2)
#define CSF_BIND_MAP_SPARSE             (1u << 3)
#define CSF_BIND_TYPE_MASK              (0xfu << 28)
#define CSF_BIND_TYPE_MAP               (0u << 28)
#define CSF_BIND_TYPE_UNMAP             (1u << 28)
#define CSF_BIND_TYPE_SYNC_ONLY         (2u << 28)
#define CSF_VM_BIND_ASYNC               1u
#define CSF_GROUP_STATE_TIMEDOUT        1u
#define CSF_GROUP_STATE_FATAL_FAULT     2u
#define CSF_GROUP_STATE_INNOCENT        4u
#define CSF_SYNCOBJ_CREATE_SIGNALED     1u
#define CSF_WAIT_ALL                    1u
#define CSF_WAIT_FOR_SUBMIT             2u
#define CSF_WAIT_AVAILABLE              4u
#define CSF_WAIT_DEADLINE               8u
#define CSF_QUERY_LAST_SUBMITTED        1u
#define CSF_CAP_SYNCOBJ                 0x13u
#define CSF_CAP_SYNCOBJ_TIMELINE        0x14u
#define CSF_USER_MMIO_OFFSET_32BIT      (1ull << 43)
#define CSF_USER_MMIO_OFFSET_64BIT      (1ull << 56)
#define CSF_GPU_LATEST_FLUSH_ID         0x10000u

/* DEV_QUERY answers. */
#define CSF_QUERY_GPU_INFO              0
#define CSF_QUERY_CSIF_INFO             1
#define CSF_QUERY_TIMESTAMP_INFO        2
#define CSF_QUERY_GROUP_PRIORITIES_INFO 3
#define CSF_QUERY_MMU_INFO              4

/* GPU registers past g610_core.h's. */
#define GPU_TIMESTAMP_OFFSET            0x88
#define GPU_CYCLE_COUNT                 0x90
#define GPU_TIMESTAMP                   0x98
#define GPU_THREAD_MAX_THREADS          0xa0
#define GPU_THREAD_MAX_WORKGROUP_SIZE   0xa4
#define GPU_THREAD_MAX_BARRIER_SIZE     0xa8
#define GPU_THREAD_FEATURES             0xac
#define GPU_TEXTURE_FEATURES(n)         (0xb0 + (n) * 4)

/* CS interface fields past g610_core.h's. */
#define CS_OUT_HEAP_VT_START            (0xc0 / 4)
#define CS_OUT_HEAP_VT_END              (0xc4 / 4)
#define CS_OUT_HEAP_FRAG_END            (0xcc / 4)
#define CS_OUT_HEAP_ADDRESS             (0xd0 / 4)  /* u64 */
#define CS_EXCEPTION_TYPE(x)            ((x) & 0xffu)
#define CSF_UNPRESERVED_REGS            4u
#define CS_OP_CALL                      32

#define MMU_AS_FAULT(as)                (1u << (as))
#define MMU_AS_BUS_FAULT(as)            (1u << ((as) + 16))


#endif
