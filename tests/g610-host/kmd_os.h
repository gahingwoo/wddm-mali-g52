/* SPDX-License-Identifier: GPL-2.0 */
/*
 * drivers/malicsf on the simulated G610: struct csf_os over sim.c, for the
 * Linux test (malicsf-host) and the Windows user-mode DLL the shim loads
 * with MALIKM_LOOP (loop.c). The GPU is synchronous here: a doorbell runs
 * the stream at once, and the driver's waits advance the sim's clock.
 */
#pragma once
#include "../../drivers/malicsf/csf.h"
#include "sim.h"

struct kmd_host {
    struct sim sim;             /* first: the plat's ctx is the host and the sim */
    struct csf_os os;
    struct csf_dev dev;
    u32 syncs;                  /* mem_sync calls */
    u64 synced_bytes;
    u32 user_maps, mmio_maps;
    u32 wakes;
};

/* Sets up the sim and the OS layer; csf_init is the caller's. */
void kmd_host_init(struct kmd_host *h, const struct sim_cfg *cfg);
