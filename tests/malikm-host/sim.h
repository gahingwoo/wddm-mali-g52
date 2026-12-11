/* SPDX-License-Identifier: GPL-2.0 */
#pragma once

struct sim_stats {
    unsigned jobs[3], writes, faults, resets, as_updates, flushes;
    unsigned tiles, soft_stops, hard_stops, stops_ignored;
    /* Each of these should stay 0. */
    unsigned bad_config, flush_without_lock, started_while_locked, started_unpowered;
    unsigned started_while_active;
    /* Two slots at once (maliwddm's JobOverlap): the most chains active
     * together, fragment tiles that found another chain's token in their
     * tiler heap (stays 0), start flushes done and skipped (flush
     * reduction), and chains that skipped the start flush with CPU writes
     * not yet flushed out of the GPU's view (stays 0). */
    unsigned max_active, heap_corrupt;
    unsigned start_flushes, start_flushes_skipped, end_flushes, stale_starts;
};

extern ULONG sim_regs[0x20000 / 4];
extern unsigned sim_delay_us;
/* Tiles a fragment job may run per start (0: all); sim_run gives more. */
extern ULONG sim_tile_budget;
void sim_run(unsigned slot, ULONG tiles);
extern struct sim_stats sim;
void sim_reset(void);
/* The GPU of a SoC (MK_SOC_RK3576, MK_SOC_RK3566): sim_reset with its
 * feature registers. */
void sim_reset_soc(ULONG soc);
void *sim_translate(ULONG64 va, int write, ULONG64 *leaf);
/* The test wrote memory a later chain reads: stale in the GPU's caches
 * until the next flush (the start flush of a chain, or the end flush). */
void sim_cpu_wrote(void);
