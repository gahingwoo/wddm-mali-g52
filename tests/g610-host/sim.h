/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A simulated Mali-G610 for g610_core and malicsf: registers, a page table
 * walker of its own (written from the Arm VMSAv8-64 descriptor format, not
 * from g610_core.c), a fake MCU that publishes the global interface and
 * acks GLB requests, and interrupt lines the test can unplug.
 *
 * The fake MCU runs command stream groups: CSG/CS req/ack, the group and
 * stream doorbells, suspend buffers, and a CS interpreter that decodes the
 * instructions from Mesa's genxml/v10.xml field table with its own shifts.
 * It executes what Mesa's CSF backend and the KMD's ring submit (calls,
 * jumps, branches, loads and stores, syncs, the RUN_* instructions as
 * counted work), checks the scoreboard discipline of loads and stores, and
 * models the tiler heap: chunks handed out per draw, TILER_OOM to the host
 * when none is left, the exception handler (incremental rendering) when
 * the host has none to give, and FINISH_FRAGMENT handing chunks back.
 * Nothing renders: pixels are never checked.
 */
#ifndef G610_SIM_H
#define G610_SIM_H

#include "g610_core.h"

struct sim_cfg {
    u32 gpu_id;
    u32 mmu_features;
    u64 shader_present;
    int reset_never;            /* soft reset never completes */
    int l2_never;               /* L2 never ready */
    int mcu_never_boots;        /* MCU_CONTROL auto does nothing */
    int mcu_wont_stop;          /* MCU_CONTROL disable is ignored */
    int reset_stuck_after_boot; /* soft reset never completes once the MCU ran */
    int no_glb_ack;             /* doorbell is ignored */
    int job_irq_unwired;        /* the ISR never sees the job line */
    int gpu_irq_unwired;
    u32 glb_version;
    u32 group_num;
    /* M2 */
    int csg_no_ack;             /* CSG requests are never acknowledged */
    int csg_no_suspend_ack;     /* CSG SUSPEND is never acknowledged */
    int csg_no_terminate_ack;   /* CSG TERMINATE is never acknowledged */
    int cs_never_runs;          /* user doorbells are ignored */
    int fault_store;            /* every STORE_MULTIPLE takes a translation fault */
    int bad_opcode;             /* opcode + 1 that the CS treats as invalid (CS_FATAL); 0 none */
    int no_sync_irq;            /* SYNC_UPDATE is never signalled (memory still updated) */
    u32 csg_suspend_size;       /* 0: 0x1000 */
    u32 csg_protm_suspend_size;
    /* M3 */
    u64 tiler_bytes;            /* heap bytes each RUN_IDVS takes; 0: 4 KiB */
    int check_frees;            /* a freed page must not be mapped in a live AS */
    int stall_runs;             /* RUN_* never finish (a hung job, for timeouts) */
    int fault_opcode;           /* opcode + 1 that raises a CS_FAULT (recoverable) instead; 0 none */
};

/* An MMU address space as the hardware latches it. */
struct sim_as {
    u64 transtab, memattr, transcfg, lockaddr;      /* written */
    u64 act_transtab, act_memattr, act_transcfg;    /* latched by UPDATE */
    u32 updates, locks, unlocks;
    int locked;
    u64 lock_base, lock_size;
    u32 flushes_at_lock;
    u64 unlocked_base, unlocked_size;               /* last region LOCKed and UNLOCKed */
    int unlocked_after_boot;
    u64 ul_base[64], ul_size[64];                   /* regions LOCKed and UNLOCKed after boot */
    u32 nul;
    u32 fault_status;
    u64 fault_addr;
};

#define SIM_GROUPS 8
#define SIM_STREAMS 8
#define SIM_REGS 96
#define SIM_FRAMES 8

struct sim_frame {
    u64 pc, end;
    int handler;                /* the tiler OOM exception handler */
};

struct sim_cs {
    u32 state;
    u32 regs[SIM_REGS];
    u8 ld_slot[SIM_REGS];       /* slot + 1 of a LOAD_MULTIPLE not yet waited for */
    u8 st_slot[SIM_REGS];       /* slot + 1 of a STORE_MULTIPLE not yet waited for */
    u32 sb_endpoint, sb_other;  /* SET_SB_ENTRY */
    int dead;                   /* stopped by a fatal error */
    int error;                  /* a fault: until the next ERROR_BARRIER */
    int blocked;                /* SIM_BLOCK_* */
    u32 doorbell;
    u64 ring_base, ring_in, ring_out;
    u32 ring_size, as;
    u64 extract;
    u32 depth;
    struct sim_frame fr[SIM_FRAMES];
    u64 heap_ctx;               /* HEAP_SET */
    u64 exc_addr;               /* SET_EXCEPTION_HANDLER, tiler OOM */
    u32 exc_len;
    u64 idvs_left;              /* heap bytes the stalled RUN_IDVS still needs */
    u64 oom_tiler_ctx;
    u64 tiler_ctx;              /* of the last RUN_IDVS */
    u32 oom_spins;
    u32 executed, stores, loads, flushes, flushes_skipped, sync_adds, sync_sets, sync_waits;
    u32 nops, barriers, calls, jumps, idvs, fragments, computes, finish_tiling, finish_fragment;
    u32 heap_ops, ooms, handlers, faults_recovered, error_syncs;
};

enum {
    SIM_BLOCK_NONE = 0,
    SIM_BLOCK_OOM,              /* TILER_OOM raised, waiting for the host */
    SIM_BLOCK_FAULT,            /* CS_FAULT raised, waiting for the ack */
    SIM_BLOCK_SYNC,             /* SYNC_WAIT not satisfied */
    SIM_BLOCK_STALL,            /* cfg.stall_runs */
};

struct sim_csg {
    u32 state;
    int running, suspended;
    u32 as;
    u64 suspend_buf;
    u32 ep_req;
    u64 allow_compute, allow_fragment;
    u32 starts, suspends, resumes, terminates;
    struct sim_cs cs[SIM_STREAMS];
};

struct sim_mem {
    u64 pa;
    void *va;
    usize size;
    int live;
};

#define SIM_HEAP_CHUNKS 256

/* The tiler's view of one heap context (HEAP_SET). */
struct sim_heap {
    u64 ctx;
    u64 chunk_size;
    u64 free[SIM_HEAP_CHUNKS];
    u32 nfree;
    u64 cur, cur_used;
    u64 pass[SIM_HEAP_CHUNKS];  /* chunks of the render pass so far */
    u32 npass;
    struct {
        u64 first, last;
        u32 n;
        u64 chunks[SIM_HEAP_CHUNKS];
    } done[8];                  /* handed back by FINISH_TILING / incremental rendering */
    u32 ndone;
    u32 vt_start, vt_end, frag_end;
    u32 from_host, returned, incremental;
};

#define SIM_HEAPS 16

struct sim {
    struct sim_cfg cfg;
    u64 now_us;

    u32 gpu_raw, gpu_mask, job_raw, job_mask, mmu_raw, mmu_mask;
    u32 l2_ready, l2_pwrtrans;
    u32 coherency;
    struct sim_as as[8];
    struct sim_csg csg[SIM_GROUPS];
    u32 flushes;                /* GPU_CMD cache flushes */
    u32 flush_id;               /* LATEST_FLUSH_ID */
    volatile u32 *flush_page;   /* the user MMIO page as a process would map it */
    u32 user_doorbells, stray_doorbells;
    u32 sync_irqs;
    int freed_while_as_live;
    u32 mcu_status;
    int mcu_booted, mcu_ever_ran;
    u32 resets;
    u32 doorbells, pings_acked;
    u64 seen_core_en_mask;
    u32 seen_poweroff_timer, seen_idle_timer, seen_progress_timer, seen_ack_irq_mask;
    u32 job_pending, gpu_pending;
    int boot_va0_ok;
    const char *error;          /* first protocol error the sim saw */
    char error_buf[160];

    struct sim_mem *mem;        /* sorted by pa */
    u32 nmem, mem_cap;
    u64 next_pa;
    int freed_while_running;
    u32 freed_still_mapped;     /* cfg.check_frees */

    struct sim_heap heaps[SIM_HEAPS];
    u32 nheaps;
};

void sim_init(struct sim *s, const struct sim_cfg *cfg);
void sim_plat(struct sim *s, struct g610_plat *p);
void sim_free_all(struct sim *s);
u32 sim_live_allocs(struct sim *s);

/* Memory for the KMD's BOs and kernel objects: like the plat's, but
 * freeing it is not an M1/M2 event. */
void *sim_mem_alloc(struct sim *s, usize size, u64 *pa);
void sim_mem_free(struct sim *s, void *va);
/* Streams that wait (SYNC_WAIT) get another look. */
void sim_poll(struct sim *s);
/* The MMU line, as an ISR would take it. */
u32 sim_take_mmu(struct sim *s, u32 *status, u64 *addr);

/* Walker result. */
struct sim_xlat {
    u8 *host;
    u64 pa;
    u64 pte;
    int fault;                  /* 0, or the level that faulted + 1 */
};
int sim_translate(struct sim *s, u64 va, int write, int exec, struct sim_xlat *x);
int sim_translate_as(struct sim *s, u32 as, u64 va, int write, int exec, struct sim_xlat *x);

/* Log captured from the plat callbacks. */
int log_get(const char *name, u64 *val);
void log_reset(void);
extern int log_quiet;

#endif
