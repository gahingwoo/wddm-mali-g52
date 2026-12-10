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
    u64 as_transtab, as_memattr, as_transcfg;      /* written */
    u64 act_transtab, act_memattr, act_transcfg;   /* latched by UPDATE */
    u32 as_updates;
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

/* Log captured from the plat callbacks. */
int log_get(const char *name, u64 *val);
void log_reset(void);
extern int log_quiet;

#endif
