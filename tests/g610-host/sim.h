/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A simulated Mali-G610 for g610_core: registers, a page table walker of
 * its own (written from the Arm VMSAv8-64 descriptor format, not from
 * g610_core.c), a fake MCU that publishes the global interface and acks
 * GLB requests, and interrupt lines the test can unplug.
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
    u32 fault_status;
    u64 fault_addr;
};

#define SIM_GROUPS 8
#define SIM_STREAMS 8
#define SIM_REGS 96

struct sim_cs {
    u32 state;
    u32 regs[SIM_REGS];
    u32 pending_store;          /* a STORE_MULTIPLE not yet waited for */
    int dead;                   /* stopped by a fault or fatal error */
    u32 doorbell;
    u64 ring_base, ring_in, ring_out;
    u32 ring_size, as;
    u32 executed, stores, flushes, sync_adds, nops, barriers;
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

#define SIM_MAX_MEM 128

struct sim {
    struct sim_cfg cfg;
    u64 now_us;

    u32 gpu_raw, gpu_mask, job_raw, job_mask, mmu_raw, mmu_mask;
    u32 l2_ready, l2_pwrtrans;
    u32 coherency;
    struct sim_as as[8];
    struct sim_csg csg[SIM_GROUPS];
    u32 flushes;                /* GPU_CMD cache flushes */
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

    struct sim_mem mem[SIM_MAX_MEM];
    u32 nmem;
    u64 next_pa;
    int freed_while_running;
};

void sim_init(struct sim *s, const struct sim_cfg *cfg);
void sim_plat(struct sim *s, struct g610_plat *p);
void sim_free_all(struct sim *s);
u32 sim_live_allocs(struct sim *s);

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
