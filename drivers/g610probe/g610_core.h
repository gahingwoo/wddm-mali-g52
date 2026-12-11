/* SPDX-License-Identifier: GPL-2.0 */
/*
 * g610_core: the Mali-G610 (Valhall CSF, arch 10.8) bring-up steps of the
 * M1 probe, in plain C with no WDK dependency, so tests/g610-host can run
 * them against a simulated GPU and the real mali_csffw.bin.
 *
 * Register offsets, the firmware binary format, the page table format and
 * the global interface layout follow mainline Linux panthor
 * (drivers/gpu/drm/panthor) and io-pgtable-arm (ARM_64_LPAE_S1).
 */
#ifndef G610_CORE_H
#define G610_CORE_H

#ifdef _KERNEL_MODE
#include <ntddk.h>
typedef UCHAR u8;
typedef USHORT u16;
typedef ULONG u32;
typedef ULONGLONG u64;
typedef SIZE_T usize;
#else
#include <stddef.h>
#include <stdint.h>
#include <string.h>
typedef uint8_t u8;
typedef uint16_t u16;
typedef uint32_t u32;
typedef uint64_t u64;
typedef size_t usize;
#endif

#define G610_BIT(n) (1u << (n))

/* GPU control (panthor_gpu_regs.h). */
#define GPU_ID                  0x000
#define GPU_L2_FEATURES         0x004
#define GPU_CORE_FEATURES       0x008
#define GPU_TILER_FEATURES      0x00c
#define GPU_MEM_FEATURES        0x010
#define GPU_MMU_FEATURES        0x014
#define GPU_AS_PRESENT          0x018
#define GPU_CSF_ID              0x01c
#define GPU_INT_RAWSTAT         0x020
#define GPU_INT_CLEAR           0x024
#define GPU_INT_MASK            0x028
#define GPU_INT_STAT            0x02c
#define   GPU_IRQ_FAULT                 G610_BIT(0)
#define   GPU_IRQ_PROTM_FAULT           G610_BIT(1)
#define   GPU_IRQ_RESET_COMPLETED       G610_BIT(8)
#define   GPU_IRQ_CLEAN_CACHES_COMPLETED G610_BIT(17)
#define GPU_CMD                 0x030
#define   GPU_CMD_SOFT_RESET            (1u | (1u << 8))
#define   GPU_CMD_FLUSH_CACHES(l2, lsc, oth) (4u | (((l2) | ((lsc) << 4) | ((oth) << 8)) << 8))
#define   GPU_CACHE_CLEAN               1u
#define   GPU_CACHE_INV                 2u
#define GPU_STATUS              0x034
#define GPU_FAULT_STATUS        0x03c
#define GPU_FAULT_ADDR          0x040
#define GPU_FEATURES            0x060
#define GPU_SHADER_PRESENT      0x100
#define GPU_TILER_PRESENT       0x110
#define GPU_L2_PRESENT          0x120
#define GPU_L2_READY            0x160
#define GPU_L2_PWRON            0x1a0
#define GPU_L2_PWROFF           0x1e0
#define GPU_L2_PWRTRANS         0x220
#define GPU_REVID               0x280
#define GPU_COHERENCY_FEATURES  0x300
#define GPU_COHERENCY_PROTOCOL  0x304
#define   GPU_COHERENCY_NONE            31u

/* MCU (panthor_fw_regs.h: MCU_CONTROL_BASE 0x700). */
#define MCU_CONTROL             0x700
#define   MCU_CONTROL_DISABLE           0u
#define   MCU_CONTROL_ENABLE            1u
#define   MCU_CONTROL_AUTO              2u
#define MCU_STATUS              0x704
#define   MCU_STATUS_DISABLED           0u
#define   MCU_STATUS_ENABLED            1u
#define   MCU_STATUS_HALT               2u
#define   MCU_STATUS_FATAL              3u

/* Job interrupt block: CSF global and CSG events. */
#define JOB_INT_RAWSTAT         0x1000
#define JOB_INT_CLEAR           0x1004
#define JOB_INT_MASK            0x1008
#define JOB_INT_STAT            0x100c
#define   JOB_INT_GLOBAL_IF             0x80000000u

/* MMU (panthor_mmu_regs.h). */
#define MMU_INT_RAWSTAT         0x2000
#define MMU_INT_CLEAR           0x2004
#define MMU_INT_MASK            0x2008
#define MMU_INT_STAT            0x200c
#define AS_BASE(as)             (0x2400 + ((as) << 6))
#define AS_TRANSTAB             0x00
#define AS_MEMATTR              0x08
#define AS_COMMAND              0x18
#define   AS_COMMAND_UPDATE             1u
#define AS_FAULTSTATUS          0x1c
#define AS_FAULTADDRESS         0x20
#define AS_STATUS               0x28
#define   AS_STATUS_ACTIVE              1u
#define AS_TRANSCFG             0x30
#define   AS_TRANSCFG_ADRMODE_UNMAPPED  1ull
#define   AS_TRANSCFG_ADRMODE_AARCH64_4K 6ull
#define   AS_TRANSCFG_INA_BITS(x)       ((u64)(x) << 6)
#define   AS_TRANSCFG_PTW_MEMATTR_WB    (2ull << 24)
#define   AS_TRANSCFG_PTW_RA            (1ull << 30)

/* Doorbells. Doorbell 0 is the global interface's. */
#define CSF_DOORBELL(i)         (0x80000 + (i) * 0x10000)

/* GPU_ID fields. */
#define GPU_ARCH_MAJOR(id)      ((id) >> 28)
#define GPU_ARCH_MINOR(id)      (((id) >> 24) & 0xf)
#define GPU_ARCH_REV(id)        (((id) >> 20) & 0xf)
#define GPU_PROD_MAJOR(id)      (((id) >> 16) & 0xf)

/* ---- Firmware binary (panthor_fw.c) ---- */

#define CSF_FW_MAGIC                    0xc3f13a6eu
#define CSF_FW_HEADER_MAJOR_MAX         0
#define CSF_FW_HEADER_SIZE              20

#define CSF_FW_ENTRY_TYPE(e)            ((e) & 0xffu)
#define CSF_FW_ENTRY_SIZE(e)            (((e) >> 8) & 0xffu)
#define CSF_FW_ENTRY_OPTIONAL           0x80000000u
#define CSF_FW_ENTRY_TYPE_IFACE         0
#define CSF_FW_ENTRY_TYPE_CONFIG        1
#define CSF_FW_ENTRY_TYPE_FUTF_TEST     2
#define CSF_FW_ENTRY_TYPE_TRACE_BUFFER  3
#define CSF_FW_ENTRY_TYPE_TIMELINE_METADATA 4
#define CSF_FW_ENTRY_TYPE_BUILD_INFO    6

#define CSF_FW_IFACE_RD                 G610_BIT(0)
#define CSF_FW_IFACE_WR                 G610_BIT(1)
#define CSF_FW_IFACE_EX                 G610_BIT(2)
#define CSF_FW_IFACE_CACHE_MODE_MASK    (3u << 3)
#define CSF_FW_IFACE_CACHE_MODE_CACHED  (1u << 3)
#define CSF_FW_IFACE_PROT               G610_BIT(5)
#define CSF_FW_IFACE_SHARED             G610_BIT(30)
#define CSF_FW_IFACE_ZERO               0x80000000u
#define CSF_FW_IFACE_SUPPORTED          (CSF_FW_IFACE_RD | CSF_FW_IFACE_WR | CSF_FW_IFACE_EX | \
                                         CSF_FW_IFACE_CACHE_MODE_MASK | CSF_FW_IFACE_PROT | \
                                         CSF_FW_IFACE_SHARED | CSF_FW_IFACE_ZERO)

#define CSF_MCU_SHARED_REGION_START     0x04000000u
#define G610_MAX_SECTIONS               32

struct g610_fw_section {
    u32 flags;
    u32 va_start, va_end;       /* MCU VA, page aligned */
    u32 data_start, data_end;   /* offsets in the file */
};

struct g610_fw_info {
    u8 major, minor;
    u32 version_hash;
    u32 hdr_size;               /* bytes of header + entries */
    u32 nsections;
    struct g610_fw_section sections[G610_MAX_SECTIONS];
    int shared;                 /* index of the section at CSF_MCU_SHARED_REGION_START, or -1 */
    u32 skipped_prot;           /* protected-mode sections, ignored as panthor does */
    u32 skipped_entries;        /* entries of other types, skipped */
    u32 git_sha_off;            /* offset of the build-info git sha text, 0 if none */
};

/* Error codes of the parser, also logged as FwError. */
enum {
    G610_FW_OK = 0,
    G610_FW_TOO_SMALL,
    G610_FW_BAD_MAGIC,
    G610_FW_BAD_MAJOR,
    G610_FW_TRUNCATED,
    G610_FW_ENTRY_ALIGN,
    G610_FW_ENTRY_TOO_LONG,
    G610_FW_DATA_RANGE,
    G610_FW_VA_RANGE,
    G610_FW_DATA_PAST_END,
    G610_FW_VA_ALIGN,
    G610_FW_BAD_FLAGS,
    G610_FW_SHARED_NOT_SHARED,
    G610_FW_DATA_TOO_BIG,
    G610_FW_UNKNOWN_ENTRY,
    G610_FW_NO_SHARED,
    G610_FW_TOO_MANY_SECTIONS,
};

int g610_fw_parse(const u8 *data, usize size, struct g610_fw_info *info);
const char *g610_fw_strerror(int err);

/* ---- AArch64 4K stage-1 page tables (io-pgtable-arm ARM_64_LPAE_S1) ---- */

#define PTE_TYPE_TABLE          3ull
#define PTE_TYPE_PAGE           3ull
#define PTE_ATTRINDX(i)         ((u64)(i) << 2)
#define PTE_AP_UNPRIV           (1ull << 6)
#define PTE_AP_RDONLY           (1ull << 7)
#define PTE_SH_OS               (2ull << 8)
#define PTE_SH_IS               (3ull << 8)
#define PTE_AF                  (1ull << 10)
#define PTE_nG                  (1ull << 11)
#define PTE_XN                  (3ull << 53)
#define PTE_ADDR_MASK           0x0000fffffffff000ull

/* MAIR index use, as io-pgtable-arm sets up the s1 MAIR. */
#define MAIR_IDX_NC             0
#define MAIR_IDX_CACHE          1
#define MAIR_IDX_DEV            2
#define MAIR_IDX_INC_OCACHE     3
#define G610_S1_MAIR            ((0x44ull << (8 * MAIR_IDX_NC)) | (0xffull << (8 * MAIR_IDX_CACHE)) | \
                                 (0x04ull << (8 * MAIR_IDX_DEV)) | (0xf4ull << (8 * MAIR_IDX_INC_OCACHE)))

/* Mapping protection, the IOMMU_* subset panthor uses. */
#define G610_PROT_READ          1u
#define G610_PROT_WRITE         2u
#define G610_PROT_CACHE         4u
#define G610_PROT_NOEXEC        8u

u64 g610_mair_to_memattr(u64 mair, int coherent);
u64 g610_prot_to_pte(u32 prot);
u32 g610_section_prot(u32 section_flags);
u64 g610_transcfg(u32 va_bits, int coherent);

/* ---- Platform: what the driver or the host test provides ---- */

struct g610_plat {
    void *ctx;
    u32 (*rd)(void *ctx, u32 off);
    void (*wr)(void *ctx, u32 off, u32 val);
    void (*udelay)(void *ctx, u32 us);
    /* Physically contiguous, zeroed, CPU-uncached, below 1 << pa_bits. */
    void *(*alloc)(void *ctx, usize size, u64 pa_limit, u64 *pa);
    void (*free)(void *ctx, void *va, usize size);
    /* Order CPU writes to memory before the next register write. */
    void (*barrier)(void *ctx);
    /*
     * Wait up to ms for any of mask on the job interrupt line, as seen by
     * the ISR. Returns the bits the ISR saw since the last call (and
     * forgets them); 0 on timeout.
     */
    u32 (*wait_job_irq)(void *ctx, u32 mask, u32 ms);
    /* Same for the gpu line (GPU_INT_STAT bits). */
    u32 (*wait_gpu_irq)(void *ctx, u32 mask, u32 ms);
    /* Monotonic microseconds, for timeouts that do not trust the IRQ waits. */
    u64 (*now_us)(void *ctx);
    /* Architected timer frequency (CNTFRQ_EL0), 0 if unknown. */
    u32 timer_hz;
    void (*log)(void *ctx, const char *name, u64 val);
    void (*msg)(void *ctx, const char *text);
};

/* ---- MCU VM: page tables plus the firmware's sections ---- */

#define G610_MAX_ALLOCS         64

struct g610_alloc {
    void *va;
    u64 pa;
    usize size;
};

struct g610_vm {
    u32 va_bits, pa_bits;
    int start_level;
    struct g610_alloc pgd;
    struct g610_alloc allocs[G610_MAX_ALLOCS];
    u32 nallocs;
};

int g610_vm_init(const struct g610_plat *p, struct g610_vm *vm, u32 va_bits, u32 pa_bits);
int g610_vm_map(const struct g610_plat *p, struct g610_vm *vm, u64 va, u64 pa, usize size, u32 prot);
void g610_vm_free(const struct g610_plat *p, struct g610_vm *vm);

/* ---- The whole probe ---- */

/* Step reached; logged as Step, and as FailStep when it fails. */
enum {
    G610_STEP_IDENT = 1,
    G610_STEP_RESET,
    G610_STEP_L2,
    G610_STEP_VM,
    G610_STEP_FW_LOAD,
    G610_STEP_FLUSH,
    G610_STEP_AS,
    G610_STEP_MCU_BOOT,
    G610_STEP_IFACE,
    G610_STEP_GLB_CFG,
    G610_STEP_PING,
    G610_STEP_DONE,
};

/* Result: 1 = everything, including the interrupts, worked. */
enum {
    G610_RESULT_NONE = 0,
    G610_RESULT_OK = 1,
    G610_RESULT_FAILED = 2,
    G610_RESULT_NO_IRQ = 3,     /* the firmware answered but the job IRQ never came */
};

struct g610_glb {
    u32 version, features, input_va, output_va, group_num, group_stride;
    u32 perfcnt_size, instr_features;
    u32 csg_stream_num, csg_stream_stride, csg_features, csg_suspend_size;
    u32 cs_features;
};

struct g610_dev {
    const struct g610_plat *p;
    u32 gpu_id;
    u64 shader_present, tiler_present, l2_present;
    u32 mmu_features;
    struct g610_vm vm;
    struct g610_fw_info fw;
    void *section_va[G610_MAX_SECTIONS];
    u64 section_pa[G610_MAX_SECTIONS];
    volatile u8 *shared;        /* CPU view of the shared section */
    u32 shared_size;
    struct g610_glb glb;
    volatile u32 *glb_in;       /* global input interface */
    volatile const u32 *glb_out;/* global output interface */
    int as_enabled;
    int mcu_started;
    int gpu_quiet;              /* MCU stopped and AS0 off: memory may be freed */
    int step;
    int result;
};

/* Runs every step; returns G610_RESULT_*. Never waits longer than its timeouts. */
int g610_probe_run(struct g610_dev *d, const struct g610_plat *p, const u8 *fw, usize fw_size);
/* Stops the MCU, turns AS0 off, powers L2 down; frees memory only if that worked. */
void g610_probe_stop(struct g610_dev *d);

/* Global interface words (panthor_fw.h), as u32 indices. */
#define GLB_CTRL_VERSION        0
#define GLB_CTRL_FEATURES       1
#define GLB_CTRL_INPUT_VA       2
#define GLB_CTRL_OUTPUT_VA      3
#define GLB_CTRL_GROUP_NUM      4
#define GLB_CTRL_GROUP_STRIDE   5
#define GLB_CTRL_PERFCNT_SIZE   6
#define GLB_CTRL_INSTR_FEATURES 7
#define GLB_CTRL_SIZE           32

#define GLB_IN_REQ              (0x00 / 4)
#define GLB_IN_ACK_IRQ_MASK     (0x04 / 4)
#define GLB_IN_DOORBELL_REQ     (0x08 / 4)
#define GLB_IN_PROGRESS_TIMER   (0x10 / 4)
#define GLB_IN_POWEROFF_TIMER   (0x14 / 4)
#define GLB_IN_CORE_EN_MASK_LO  (0x18 / 4)
#define GLB_IN_CORE_EN_MASK_HI  (0x1c / 4)
#define GLB_IN_IDLE_TIMER       (0x80 / 4)
#define GLB_IN_SIZE             0x88    /* sizeof, with the u64 alignment */

#define GLB_OUT_ACK             (0x00 / 4)
#define GLB_OUT_HALT_STATUS     (0x10 / 4)
#define GLB_OUT_SIZE            0x1c

#define GLB_HALT                G610_BIT(0)
#define GLB_CFG_PROGRESS_TIMER  G610_BIT(1)
#define GLB_CFG_ALLOC_EN        G610_BIT(2)
#define GLB_CFG_POWEROFF_TIMER  G610_BIT(3)
#define GLB_COUNTER_EN          G610_BIT(7)
#define GLB_PING                G610_BIT(8)
#define GLB_IDLE_EN             G610_BIT(10)
#define GLB_STATE_MASK          (7u << 12)
#define GLB_IDLE                G610_BIT(26)
#define GLB_REQ_MASK            0x7ffu
#define GLB_TIMER_VAL(x)        ((x) & 0x7fffffffu)
#define GLB_TIMER_SOURCE_GPU_COUNTER 0x80000000u

#define CSF_IFACE_VERSION(ma, mi, pa) (((u32)(ma) << 24) | ((u32)(mi) << 16) | (u32)(pa))
#define CSF_GROUP_CONTROL_OFFSET 0x1000
#define CSF_STREAM_CONTROL_OFFSET 0x40
#define CSG_CTRL_SIZE           28
#define CS_CTRL_SIZE            12
#define CSG_IN_SIZE             0x58
#define CSG_OUT_SIZE            0x20
#define CS_IN_SIZE              0x58
#define CS_OUT_SIZE             0xd8
#define MIN_CSGS                3
#define MAX_CSGS                31
#define MIN_CS_PER_CSG          8
#define MAX_CS_PER_CSG          32

#define PROGRESS_TIMEOUT_CYCLES (5ull * 500 * 1024 * 1024)
#define PROGRESS_TIMEOUT_SCALE_SHIFT 10
#define IDLE_HYSTERESIS_US      800
#define PWROFF_HYSTERESIS_US    10000

u32 g610_conv_timeout(u32 timer_hz, u32 timeout_us);

#endif
