// SPDX-License-Identifier: GPL-2.0
/*
 * g610_core: the M1 steps for the Mali-G610 (arch 10.8), written from
 * mainline panthor (panthor_fw.c, panthor_gpu.c, panthor_mmu.c and their
 * register headers) and io-pgtable-arm.c. No WDK calls: everything the
 * hardware or the OS provides comes through struct g610_plat.
 */
#include "g610_core.h"

/* ---------------------------------------------------------------- */
/* Firmware binary                                                   */
/* ---------------------------------------------------------------- */

struct iter {
    const u8 *data;
    usize size;
    usize offset;
};

static u32 get32(const u8 *p)
{
    return (u32)p[0] | ((u32)p[1] << 8) | ((u32)p[2] << 16) | ((u32)p[3] << 24);
}

/* panthor_fw_binary_iter_read(). */
static int iter_read(struct iter *it, void *out, usize size)
{
    usize n = it->offset + size;

    if (n > it->size || n < it->offset)
        return G610_FW_TOO_SMALL;
    memcpy(out, it->data + it->offset, size);
    it->offset = n;
    return 0;
}

/* panthor_fw_binary_sub_iter_init(). */
static int sub_iter(struct iter *it, struct iter *sub, usize size)
{
    usize n = it->offset + size;

    if (n > it->size || n < it->offset)
        return G610_FW_ENTRY_TOO_LONG;
    sub->offset = 0;
    sub->data = it->data + it->offset;
    sub->size = size;
    it->offset = n;
    return 0;
}

/* panthor_fw_load_section_entry(), without the allocation. */
static int load_section(const u8 *fw, usize fw_size, struct iter *it, struct g610_fw_info *info)
{
    u8 raw[20];
    struct g610_fw_section s;
    u32 section_size, data_size;
    int ret;

    ret = iter_read(it, raw, sizeof(raw));
    if (ret)
        return ret;
    s.flags = get32(raw + 0);
    s.va_start = get32(raw + 4);
    s.va_end = get32(raw + 8);
    s.data_start = get32(raw + 12);
    s.data_end = get32(raw + 16);
    (void)fw;

    if (s.data_end < s.data_start)
        return G610_FW_DATA_RANGE;
    if (s.va_end < s.va_start)
        return G610_FW_VA_RANGE;
    if (s.data_end > fw_size)
        return G610_FW_DATA_PAST_END;
    if ((s.va_start & 0xfff) || (s.va_end & 0xfff))
        return G610_FW_VA_ALIGN;
    if (s.flags & ~CSF_FW_IFACE_SUPPORTED)
        return G610_FW_BAD_FLAGS;
    if (s.flags & CSF_FW_IFACE_PROT) {
        /* "Firmware protected mode entry is not supported, ignoring" */
        info->skipped_prot++;
        return 0;
    }
    if (s.va_start == CSF_MCU_SHARED_REGION_START && !(s.flags & CSF_FW_IFACE_SHARED))
        return G610_FW_SHARED_NOT_SHARED;

    section_size = s.va_end - s.va_start;
    data_size = s.data_end - s.data_start;
    if (data_size > section_size)
        return G610_FW_DATA_TOO_BIG;
    if (!section_size)
        return 0;

    /* What is left of the entry is the section's name; it is not needed here. */
    if (info->nsections >= G610_MAX_SECTIONS)
        return G610_FW_TOO_MANY_SECTIONS;
    if (s.va_start == CSF_MCU_SHARED_REGION_START)
        info->shared = (int)info->nsections;
    info->sections[info->nsections++] = s;
    return 0;
}

/* panthor_fw_read_build_info(): only the structure is fatal. */
static int read_build_info(const u8 *fw, usize fw_size, struct iter *it, struct g610_fw_info *info)
{
    static const char hdr_text[] = "git_sha: ";
    const u32 hdr_len = sizeof(hdr_text) - 1;
    u8 raw[8];
    u32 start, size;
    int ret;

    ret = iter_read(it, raw, sizeof(raw));
    if (ret)
        return ret;
    start = get32(raw);
    size = get32(raw + 4);
    if (start > fw_size || size > fw_size - start || size <= hdr_len)
        return 0;
    if (memcmp(hdr_text, fw + start, hdr_len))
        return 0;
    if (fw[start + size - 1] != '\0')
        return 0;
    info->git_sha_off = start + hdr_len;
    return 0;
}

/* panthor_fw_load_entry(). */
static int load_entry(const u8 *fw, usize fw_size, struct iter *it, struct g610_fw_info *info)
{
    struct iter e;
    u8 raw[4];
    u32 ehdr;
    int ret;

    ret = iter_read(it, raw, sizeof(raw));
    if (ret)
        return ret;
    ehdr = get32(raw);

    if ((it->offset % 4) || (CSF_FW_ENTRY_SIZE(ehdr) % 4))
        return G610_FW_ENTRY_ALIGN;

    /* A size below 4 wraps, as the size_t subtraction does in panthor, and is too long. */
    if (sub_iter(it, &e, (usize)CSF_FW_ENTRY_SIZE(ehdr) - 4))
        return G610_FW_ENTRY_TOO_LONG;

    switch (CSF_FW_ENTRY_TYPE(ehdr)) {
    case CSF_FW_ENTRY_TYPE_IFACE:
        return load_section(fw, fw_size, &e, info);
    case CSF_FW_ENTRY_TYPE_BUILD_INFO:
        return read_build_info(fw, fw_size, &e, info);
    case CSF_FW_ENTRY_TYPE_CONFIG:
    case CSF_FW_ENTRY_TYPE_FUTF_TEST:
    case CSF_FW_ENTRY_TYPE_TRACE_BUFFER:
    case CSF_FW_ENTRY_TYPE_TIMELINE_METADATA:
        info->skipped_entries++;
        return 0;
    default:
        break;
    }

    if (ehdr & CSF_FW_ENTRY_OPTIONAL) {
        info->skipped_entries++;
        return 0;
    }
    return G610_FW_UNKNOWN_ENTRY;
}

/* panthor_fw_load(), parsing only. */
int g610_fw_parse(const u8 *data, usize size, struct g610_fw_info *info)
{
    struct iter it;
    u8 raw[CSF_FW_HEADER_SIZE];
    u32 magic, hsize;
    int ret;

    memset(info, 0, sizeof(*info));
    info->shared = -1;
    it.data = data;
    it.size = size;
    it.offset = 0;

    ret = iter_read(&it, raw, sizeof(raw));
    if (ret)
        return ret;
    magic = get32(raw);
    info->minor = raw[4];
    info->major = raw[5];
    info->version_hash = get32(raw + 8);
    hsize = get32(raw + 16);
    info->hdr_size = hsize;

    if (magic != CSF_FW_MAGIC)
        return G610_FW_BAD_MAGIC;
    if (info->major != CSF_FW_HEADER_MAJOR_MAX)
        return G610_FW_BAD_MAJOR;
    if (hsize > it.size)
        return G610_FW_TRUNCATED;
    it.size = hsize;

    while (it.offset < hsize) {
        ret = load_entry(data, size, &it, info);
        if (ret)
            return ret;
    }

    if (info->shared < 0)
        return G610_FW_NO_SHARED;
    return 0;
}

const char *g610_fw_strerror(int err)
{
    switch (err) {
    case G610_FW_OK: return "ok";
    case G610_FW_TOO_SMALL: return "firmware too small";
    case G610_FW_BAD_MAGIC: return "invalid firmware magic";
    case G610_FW_BAD_MAJOR: return "unsupported firmware binary header version";
    case G610_FW_TRUNCATED: return "firmware image is truncated";
    case G610_FW_ENTRY_ALIGN: return "firmware entry is not 32-bit aligned";
    case G610_FW_ENTRY_TOO_LONG: return "firmware entry too long";
    case G610_FW_DATA_RANGE: return "section data.end < data.start";
    case G610_FW_VA_RANGE: return "section va.end < va.start";
    case G610_FW_DATA_PAST_END: return "section data past the end of the file";
    case G610_FW_VA_ALIGN: return "section virtual addresses not page aligned";
    case G610_FW_BAD_FLAGS: return "section with unsupported flags";
    case G610_FW_SHARED_NOT_SHARED: return "section at 0x4000000 is not shared";
    case G610_FW_DATA_TOO_BIG: return "section data exceeds section size";
    case G610_FW_UNKNOWN_ENTRY: return "unsupported non-optional entry type";
    case G610_FW_NO_SHARED: return "shared interface region not found";
    case G610_FW_TOO_MANY_SECTIONS: return "too many sections";
    default: return "unknown error";
    }
}

/* ---------------------------------------------------------------- */
/* Page tables and memory attributes                                 */
/* ---------------------------------------------------------------- */

/* panthor_mmu.c mair_to_memattr(), AS_MEMATTR_AARCH64_* encodings. */
u64 g610_mair_to_memattr(u64 mair, int coherent)
{
    u64 memattr = 0;
    u32 i;

    for (i = 0; i < 8; i++) {
        u8 in_attr = (u8)(mair >> (8 * i)), out_attr;
        u8 outer = (u8)(in_attr >> 4), inner = (u8)(in_attr & 0xf);

        if (!(outer & 3) || !(outer & 4) || !(inner & 4)) {
            /* INNER_OUTER_NC | SH_MIDGARD_INNER | INNER_ALLOC_EXPL(0, 0) */
            out_attr = (u8)((1u << 6) | (0u << 4) | (3u << 2));
        } else {
            /* INNER_OUTER_WB | INNER_ALLOC_EXPL(w, r) */
            out_attr = (u8)((2u << 6) | (3u << 2) | ((inner & 1) ? 1u : 0u) | ((inner & 2) ? 2u : 0u));
            out_attr = (u8)(out_attr | (coherent ? (1u << 4) /* SH_CPU_INNER */ : (0u << 4) /* SH_MIDGARD_INNER */));
        }
        memattr |= (u64)out_attr << (8 * i);
    }
    return memattr;
}

/* io-pgtable-arm.c arm_lpae_prot_to_pte() for ARM_64_LPAE_S1, no quirks. */
u64 g610_prot_to_pte(u32 prot)
{
    u64 pte = PTE_nG;

    if (!(prot & G610_PROT_WRITE) && (prot & G610_PROT_READ))
        pte |= PTE_AP_RDONLY;
    pte |= PTE_AP_UNPRIV;               /* never IOMMU_PRIV */
    if (prot & G610_PROT_CACHE)
        pte |= PTE_ATTRINDX(MAIR_IDX_CACHE);
    /* else ATTRINDX 0, MAIR_IDX_NC */
    pte |= (prot & G610_PROT_CACHE) ? PTE_SH_IS : PTE_SH_OS;
    if (prot & G610_PROT_NOEXEC)
        pte |= PTE_XN;
    pte |= PTE_AF;
    return pte;
}

/* panthor_fw_load_section_entry() vm_map_flags, through flags_to_prot(). */
u32 g610_section_prot(u32 flags)
{
    u32 prot = G610_PROT_READ;

    if (flags & CSF_FW_IFACE_WR)
        prot |= G610_PROT_WRITE;
    if (!(flags & CSF_FW_IFACE_EX))
        prot |= G610_PROT_NOEXEC;
    if ((flags & CSF_FW_IFACE_CACHE_MODE_MASK) == CSF_FW_IFACE_CACHE_MODE_CACHED)
        prot |= G610_PROT_CACHE;
    return prot;
}

/* panthor_vm_active(). */
u64 g610_transcfg(u32 va_bits, int coherent)
{
    u64 t = AS_TRANSCFG_PTW_MEMATTR_WB | AS_TRANSCFG_PTW_RA |
            AS_TRANSCFG_ADRMODE_AARCH64_4K | AS_TRANSCFG_INA_BITS(55 - va_bits);

    if (coherent)
        t |= 2ull << 28;                /* PTW_SH_OS */
    return t;
}

/* panthor_fw_conv_timeout(), with the arch timer as the source. */
u32 g610_conv_timeout(u32 timer_hz, u32 timeout_us)
{
    u64 mod;

    if (!timer_hz)
        return GLB_TIMER_VAL(~0u) | GLB_TIMER_SOURCE_GPU_COUNTER;
    mod = ((u64)timeout_us * timer_hz + ((1000000ull << 10) - 1)) / (1000000ull << 10);
    if (mod > GLB_TIMER_VAL(~0u))
        mod = GLB_TIMER_VAL(~0u);
    return GLB_TIMER_VAL((u32)mod);
}

static u32 level_shift(int lvl)
{
    return 12 + 9 * (u32)(3 - lvl);
}

int g610_vm_alloc(const struct g610_plat *p, struct g610_vm *vm, usize size, struct g610_alloc *out)
{
    u64 limit = (vm->pa_bits >= 64) ? ~0ull : ((1ull << vm->pa_bits) - 1);

    if (vm->nallocs >= G610_MAX_ALLOCS)
        return -1;
    out->va = p->alloc(p->ctx, size, limit, &out->pa);
    if (!out->va)
        return -1;
    if (out->pa & 0xfff) {
        p->free(p->ctx, out->va, size);
        out->va = NULL;
        return -1;
    }
    out->size = size;
    vm->allocs[vm->nallocs++] = *out;
    return 0;
}

static volatile u64 *table_va(struct g610_vm *vm, u64 pa)
{
    u32 i;

    for (i = 0; i < vm->nallocs; i++)
        if (pa >= vm->allocs[i].pa && pa < vm->allocs[i].pa + vm->allocs[i].size)
            return (volatile u64 *)((u8 *)vm->allocs[i].va + (pa - vm->allocs[i].pa));
    return NULL;
}

int g610_vm_init(const struct g610_plat *p, struct g610_vm *vm, u32 va_bits, u32 pa_bits)
{
    u32 levels;

    memset(vm, 0, sizeof(*vm));
    if (va_bits < 32 || va_bits > 48 || pa_bits < 32 || pa_bits > 48)
        return -1;
    vm->va_bits = va_bits;
    vm->pa_bits = pa_bits;
    /* io-pgtable-arm: levels = DIV_ROUND_UP(ias - pg_shift, bits_per_level). */
    levels = (va_bits - 12 + 8) / 9;
    vm->start_level = 4 - (int)levels;
    /* The pgd has at most 512 entries for 4K pages and va_bits <= 48: one page. */
    return g610_vm_alloc(p, vm, 4096, &vm->pgd);
}

static int vm_map_page(const struct g610_plat *p, struct g610_vm *vm, u64 va, u64 pa, u64 attrs)
{
    volatile u64 *table = (volatile u64 *)vm->pgd.va;
    int lvl;

    for (lvl = vm->start_level; lvl < 3; lvl++) {
        u32 idx = (u32)((va >> level_shift(lvl)) & 0x1ff);
        u64 e = table[idx];

        if (!e) {
            struct g610_alloc t;

            if (g610_vm_alloc(p, vm, 4096, &t))
                return -1;
            e = (t.pa & PTE_ADDR_MASK) | PTE_TYPE_TABLE;
            table[idx] = e;
        } else if ((e & 3) != PTE_TYPE_TABLE) {
            return -1;
        }
        table = table_va(vm, e & PTE_ADDR_MASK);
        if (!table)
            return -1;
    }

    {
        u32 idx = (u32)((va >> 12) & 0x1ff);

        if (table[idx])
            return -1;          /* already mapped: an overlap in the firmware's sections */
        table[idx] = (pa & PTE_ADDR_MASK) | attrs | PTE_TYPE_PAGE;
    }
    return 0;
}

int g610_vm_map(const struct g610_plat *p, struct g610_vm *vm, u64 va, u64 pa, usize size, u32 prot)
{
    u64 attrs = g610_prot_to_pte(prot);
    usize off;

    if ((va | pa | size) & 0xfff)
        return -1;
    if (va + size > (1ull << vm->va_bits) || va + size < va)
        return -1;
    for (off = 0; off < size; off += 4096)
        if (vm_map_page(p, vm, va + off, pa + off, attrs))
            return -1;
    return 0;
}

int g610_vm_unmap(struct g610_vm *vm, u64 va, usize size)
{
    usize off;
    int ret = 0;

    if ((va | size) & 0xfff)
        return -1;
    for (off = 0; off < size; off += 4096) {
        volatile u64 *table = (volatile u64 *)vm->pgd.va;
        u64 a = va + off;
        int lvl;

        for (lvl = vm->start_level; lvl < 3 && table; lvl++) {
            u64 e = table[(a >> level_shift(lvl)) & 0x1ff];

            table = (e & 3) == PTE_TYPE_TABLE ? table_va(vm, e & PTE_ADDR_MASK) : NULL;
        }
        if (!table || !table[(a >> 12) & 0x1ff]) {
            ret = -1;
            continue;
        }
        table[(a >> 12) & 0x1ff] = 0;
    }
    return ret;
}

void g610_vm_free(const struct g610_plat *p, struct g610_vm *vm)
{
    u32 i;

    for (i = 0; i < vm->nallocs; i++)
        if (vm->allocs[i].va)
            p->free(p->ctx, vm->allocs[i].va, vm->allocs[i].size);
    memset(vm, 0, sizeof(*vm));
}

/* ---------------------------------------------------------------- */
/* The probe                                                         */
/* ---------------------------------------------------------------- */

#define RD(d, o)        ((d)->p->rd((d)->p->ctx, (o)))
#define WR(d, o, v)     ((d)->p->wr((d)->p->ctx, (o), (v)))
#define LOG(d, n, v)    ((d)->p->log((d)->p->ctx, (n), (u64)(v)))
#define MSG(d, t)       ((d)->p->msg((d)->p->ctx, (t)))

static u64 rd64(struct g610_dev *d, u32 off)
{
    u32 lo = RD(d, off), hi = RD(d, off + 4);

    return lo | ((u64)hi << 32);
}

static void wr64(struct g610_dev *d, u32 off, u64 v)
{
    WR(d, off, (u32)v);
    WR(d, off + 4, (u32)(v >> 32));
}

/* Poll (reg & mask) == want for up to timeout_us; 10 us steps. */
int g610_poll(struct g610_dev *d, u32 off, u32 mask, u32 want, u32 timeout_us)
{
    u64 end = d->p->now_us(d->p->ctx) + timeout_us;

    for (;;) {
        if ((RD(d, off) & mask) == want)
            return 0;
        if (d->p->now_us(d->p->ctx) >= end)
            return (RD(d, off) & mask) == want ? 0 : -1;
        d->p->udelay(d->p->ctx, 10);
    }
}

static void fail(struct g610_dev *d, const char *why)
{
    d->result = G610_RESULT_FAILED;
    LOG(d, "FailStep", d->step);
    MSG(d, why);
}

static void step(struct g610_dev *d, int s, const char *what)
{
    d->step = s;
    LOG(d, "Step", s);
    MSG(d, what);
}

/* "Sec" + n + suffix, n < 100. */
static const char *sec_name(char *buf, u32 n, const char *suffix)
{
    u32 i = 0;

    buf[i++] = 'S'; buf[i++] = 'e'; buf[i++] = 'c';
    if (n >= 10)
        buf[i++] = (char)('0' + n / 10);
    buf[i++] = (char)('0' + n % 10);
    while (*suffix && i < 31)
        buf[i++] = *suffix++;
    buf[i] = 0;
    return buf;
}

void g610_log_faults(struct g610_dev *d)
{
    LOG(d, "McuStatus", RD(d, MCU_STATUS));
    LOG(d, "GpuStatus", RD(d, GPU_STATUS));
    LOG(d, "GpuIntRawstat", RD(d, GPU_INT_RAWSTAT));
    LOG(d, "GpuFaultStatus", RD(d, GPU_FAULT_STATUS));
    LOG(d, "GpuFaultAddr", rd64(d, GPU_FAULT_ADDR));
    LOG(d, "JobIntRawstat", RD(d, JOB_INT_RAWSTAT));
    LOG(d, "MmuIntRawstat", RD(d, MMU_INT_RAWSTAT));
    LOG(d, "As0FaultStatus", RD(d, AS_BASE(0) + AS_FAULTSTATUS));
    LOG(d, "As0FaultAddress", rd64(d, AS_BASE(0) + AS_FAULTADDRESS));
    LOG(d, "As0Status", RD(d, AS_BASE(0) + AS_STATUS));
}

/* iface_fw_to_cpu_addr(). */
static volatile u32 *mcu_to_cpu(struct g610_dev *d, u32 mcu_va, u32 size)
{
    u64 start = CSF_MCU_SHARED_REGION_START, off;

    if (mcu_va < start)
        return NULL;
    off = mcu_va - start;
    if (off > d->shared_size || size > d->shared_size - off)
        return NULL;
    return (volatile u32 *)(d->shared + off);
}

static int as_wait_ready(struct g610_dev *d)
{
    return g610_poll(d, AS_BASE(0) + AS_STATUS, AS_STATUS_ACTIVE, 0, 100000);
}

/*
 * Wait for (ack ^ req) & mask == 0 on the global interface, up to ms.
 * *irq is set when the job line delivered GLB_IF meanwhile.
 */
static int glb_wait_acks(struct g610_dev *d, u32 mask, u32 ms, int *irq, u64 *us)
{
    u64 start = d->p->now_us(d->p->ctx), end = start + (u64)ms * 1000;

    for (;;) {
        u32 req = d->glb_in[GLB_IN_REQ], ack = d->glb_out[GLB_OUT_ACK];
        u64 now;

        if (!((req ^ ack) & mask)) {
            /* The IRQ may trail the ack in memory a little. */
            if (!*irq && (d->p->wait_job_irq(d->p->ctx, JOB_INT_GLOBAL_IF, 5) & JOB_INT_GLOBAL_IF))
                *irq = 1;
            *us = d->p->now_us(d->p->ctx) - start;
            return 0;
        }
        now = d->p->now_us(d->p->ctx);
        if (now >= end) {
            *us = now - start;
            return -1;
        }
        if (d->p->wait_job_irq(d->p->ctx, JOB_INT_GLOBAL_IF, 1) & JOB_INT_GLOBAL_IF)
            *irq = 1;
    }
}

static void ring_glb_doorbell(struct g610_dev *d)
{
    d->p->barrier(d->p->ctx);
    WR(d, CSF_DOORBELL(0), 1);
}

static int do_ident(struct g610_dev *d)
{
    u32 va_bits, pa_bits;

    step(d, G610_STEP_IDENT, "ident: reading GPU_ID and the feature registers");
    d->gpu_id = RD(d, GPU_ID);
    LOG(d, "GpuId", d->gpu_id);
    if (d->gpu_id == 0 || d->gpu_id == 0xffffffffu) {
        fail(d, "GPU_ID reads 0 or all ones: the GPU has no power or no clock");
        return -1;
    }
    LOG(d, "ArchMajor", GPU_ARCH_MAJOR(d->gpu_id));
    LOG(d, "ArchMinor", GPU_ARCH_MINOR(d->gpu_id));
    LOG(d, "ArchRev", GPU_ARCH_REV(d->gpu_id));
    LOG(d, "ProdMajor", GPU_PROD_MAJOR(d->gpu_id));
    LOG(d, "L2Features", RD(d, GPU_L2_FEATURES));
    LOG(d, "CoreFeatures", RD(d, GPU_CORE_FEATURES));
    LOG(d, "TilerFeatures", RD(d, GPU_TILER_FEATURES));
    LOG(d, "MemFeatures", RD(d, GPU_MEM_FEATURES));
    d->mmu_features = RD(d, GPU_MMU_FEATURES);
    LOG(d, "MmuFeatures", d->mmu_features);
    LOG(d, "AsPresent", RD(d, GPU_AS_PRESENT));
    LOG(d, "CsfId", RD(d, GPU_CSF_ID));
    LOG(d, "GpuFeatures", rd64(d, GPU_FEATURES));
    d->shader_present = rd64(d, GPU_SHADER_PRESENT);
    d->tiler_present = rd64(d, GPU_TILER_PRESENT);
    d->l2_present = rd64(d, GPU_L2_PRESENT);
    LOG(d, "ShaderPresent", d->shader_present);
    LOG(d, "TilerPresent", d->tiler_present);
    LOG(d, "L2Present", d->l2_present);
    LOG(d, "CoherencyFeatures", RD(d, GPU_COHERENCY_FEATURES));
    LOG(d, "GpuRevId", RD(d, GPU_REVID));
    LOG(d, "GpuStatusAtStart", RD(d, GPU_STATUS));
    LOG(d, "McuStatusAtStart", RD(d, MCU_STATUS));

    if (GPU_ARCH_MAJOR(d->gpu_id) != 10 || GPU_ARCH_MINOR(d->gpu_id) != 8) {
        fail(d, "not an arch 10.8 GPU: this probe only carries the arch10.8 firmware sequence");
        return -1;
    }
    va_bits = d->mmu_features & 0xff;
    pa_bits = (d->mmu_features >> 8) & 0xff;
    if (va_bits < 32 || va_bits > 48 || pa_bits < 32 || pa_bits > 48) {
        fail(d, "MMU_FEATURES gives VA or PA bits outside 32..48");
        return -1;
    }
    if (!(d->l2_present & 1) || !d->shader_present) {
        fail(d, "no L2 or no shader cores present");
        return -1;
    }

    /* Quiet every interrupt until it is wanted. */
    WR(d, GPU_INT_MASK, 0);
    WR(d, JOB_INT_MASK, 0);
    WR(d, MMU_INT_MASK, 0);
    WR(d, GPU_INT_CLEAR, 0xffffffffu);
    WR(d, JOB_INT_CLEAR, 0xffffffffu);
    WR(d, MMU_INT_CLEAR, 0xffffffffu);
    return 0;
}

static int do_reset_and_l2(struct g610_dev *d)
{
    step(d, G610_STEP_RESET, "reset: GPU_CMD soft reset, waiting for RESET_COMPLETED");
    WR(d, GPU_INT_CLEAR, GPU_IRQ_RESET_COMPLETED);
    WR(d, GPU_CMD, GPU_CMD_SOFT_RESET);
    if (g610_poll(d, GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 100000)) {
        g610_log_faults(d);
        fail(d, "soft reset: no RESET_COMPLETED in 100 ms");
        return -1;
    }
    WR(d, GPU_INT_MASK, 0);
    WR(d, JOB_INT_MASK, 0);
    WR(d, MMU_INT_MASK, 0);
    WR(d, GPU_INT_CLEAR, 0xffffffffu);
    WR(d, JOB_INT_CLEAR, 0xffffffffu);
    WR(d, MMU_INT_CLEAR, 0xffffffffu);
    LOG(d, "McuStatusAfterReset", RD(d, MCU_STATUS));

    step(d, G610_STEP_L2, "l2: coherency none, powering up L2");
    WR(d, GPU_COHERENCY_PROTOCOL, GPU_COHERENCY_NONE);
    if (g610_poll(d, GPU_L2_PWRTRANS, 1, 0, 20000)) {
        fail(d, "L2 still in a power transition after 20 ms");
        return -1;
    }
    wr64(d, GPU_L2_PWRON, 1);
    if (g610_poll(d, GPU_L2_READY, 1, 1, 20000)) {
        LOG(d, "L2Ready", rd64(d, GPU_L2_READY));
        LOG(d, "L2PwrTrans", rd64(d, GPU_L2_PWRTRANS));
        fail(d, "L2 not ready 20 ms after L2_PWRON");
        return -1;
    }
    LOG(d, "L2Ready", rd64(d, GPU_L2_READY));
    return 0;
}

static int do_load_fw(struct g610_dev *d, const u8 *fw, usize fw_size)
{
    const struct g610_plat *p = d->p;
    u64 mapped = 0;
    u32 i;
    int ret;

    step(d, G610_STEP_VM, "vm: MCU address space, AArch64 4K stage 1");
    if (g610_vm_init(p, &d->vm, d->mmu_features & 0xff, (d->mmu_features >> 8) & 0xff)) {
        fail(d, "could not allocate the page table root");
        return -1;
    }
    LOG(d, "VaBits", d->vm.va_bits);
    LOG(d, "PaBits", d->vm.pa_bits);
    LOG(d, "PtStartLevel", (u32)d->vm.start_level);

    step(d, G610_STEP_FW_LOAD, "fw: parsing mali_csffw.bin and mapping its sections");
    LOG(d, "FwSize", fw_size);
    ret = g610_fw_parse(fw, fw_size, &d->fw);
    LOG(d, "FwError", (u32)ret);
    if (ret) {
        fail(d, g610_fw_strerror(ret));
        return -1;
    }
    LOG(d, "FwHeaderMajor", d->fw.major);
    LOG(d, "FwHeaderMinor", d->fw.minor);
    LOG(d, "FwVersionHash", d->fw.version_hash);
    LOG(d, "FwSections", d->fw.nsections);
    LOG(d, "FwSkippedProt", d->fw.skipped_prot);
    LOG(d, "FwSkippedEntries", d->fw.skipped_entries);

    for (i = 0; i < d->fw.nsections; i++) {
        const struct g610_fw_section *s = &d->fw.sections[i];
        u32 size = s->va_end - s->va_start, dsize = s->data_end - s->data_start;
        struct g610_alloc a;
        char name[32];

        LOG(d, sec_name(name, i, "Va"), s->va_start);
        LOG(d, sec_name(name, i, "Size"), size);
        LOG(d, sec_name(name, i, "Flags"), s->flags);
        if (g610_vm_alloc(p, &d->vm, size, &a)) {
            fail(d, "out of contiguous memory for a firmware section");
            return -1;
        }
        d->section_va[i] = a.va;
        d->section_pa[i] = a.pa;
        /* panthor_fw_init_section_mem() */
        if (dsize)
            memcpy(a.va, fw + s->data_start, dsize);
        if (s->flags & CSF_FW_IFACE_ZERO)
            memset((u8 *)a.va + dsize, 0, size - dsize);
        if (g610_vm_map(p, &d->vm, s->va_start, a.pa, size, g610_section_prot(s->flags))) {
            fail(d, "could not map a firmware section (overlap or no memory for a table)");
            return -1;
        }
        mapped += size;
    }
    LOG(d, "FwMappedBytes", mapped);
    LOG(d, "PtAllocs", d->vm.nallocs);
    d->shared = (volatile u8 *)d->section_va[d->fw.shared];
    d->shared_size = d->fw.sections[d->fw.shared].va_end - d->fw.sections[d->fw.shared].va_start;
    p->barrier(p->ctx);
    return 0;
}

static int do_flush(struct g610_dev *d, int *gpu_irq)
{
    u32 got;

    step(d, G610_STEP_FLUSH, "flush: clean+invalidate GPU caches, checking the gpu interrupt line");
    WR(d, GPU_INT_CLEAR, GPU_IRQ_CLEAN_CACHES_COMPLETED);
    WR(d, GPU_INT_MASK, GPU_IRQ_FAULT | GPU_IRQ_PROTM_FAULT | GPU_IRQ_CLEAN_CACHES_COMPLETED);
    (void)d->p->wait_gpu_irq(d->p->ctx, 0, 0);
    d->p->barrier(d->p->ctx);
    WR(d, GPU_CMD, GPU_CMD_FLUSH_CACHES(GPU_CACHE_CLEAN | GPU_CACHE_INV,
                                         GPU_CACHE_CLEAN | GPU_CACHE_INV, GPU_CACHE_INV));
    got = d->p->wait_gpu_irq(d->p->ctx, GPU_IRQ_CLEAN_CACHES_COMPLETED, 100);
    LOG(d, "GpuIrqBits", got);
    if (got & GPU_IRQ_CLEAN_CACHES_COMPLETED) {
        *gpu_irq = 1;
    } else if (RD(d, GPU_INT_RAWSTAT) & GPU_IRQ_CLEAN_CACHES_COMPLETED) {
        *gpu_irq = 0;
        MSG(d, "flush: completed, but the gpu interrupt never arrived");
        WR(d, GPU_INT_CLEAR, GPU_IRQ_CLEAN_CACHES_COMPLETED);
    } else {
        g610_log_faults(d);
        fail(d, "cache flush: no CLEAN_CACHES_COMPLETED in 100 ms");
        return -1;
    }
    LOG(d, "GpuIrq", (u32)*gpu_irq);
    return 0;
}

static int do_as(struct g610_dev *d)
{
    u64 memattr = g610_mair_to_memattr(G610_S1_MAIR, 0);
    u64 transcfg = g610_transcfg(d->vm.va_bits, 0);

    step(d, G610_STEP_AS, "as0: TRANSTAB, MEMATTR, TRANSCFG, UPDATE");
    LOG(d, "As0Transtab", d->vm.pgd.pa);
    LOG(d, "As0Memattr", memattr);
    LOG(d, "As0Transcfg", transcfg);
    WR(d, MMU_INT_CLEAR, 0xffffffffu);
    WR(d, MMU_INT_MASK, 1u | (1u << 16));       /* AS0 page fault and bus fault */
    if (as_wait_ready(d)) {
        fail(d, "AS0 busy before UPDATE");
        return -1;
    }
    wr64(d, AS_BASE(0) + AS_TRANSTAB, d->vm.pgd.pa);
    wr64(d, AS_BASE(0) + AS_MEMATTR, memattr);
    wr64(d, AS_BASE(0) + AS_TRANSCFG, transcfg);
    WR(d, AS_BASE(0) + AS_COMMAND, AS_COMMAND_UPDATE);
    d->as_enabled = 1;
    if (as_wait_ready(d)) {
        fail(d, "AS0 UPDATE did not finish in 100 ms");
        return -1;
    }
    return 0;
}

static int do_mcu_boot(struct g610_dev *d, int *boot_irq)
{
    u32 got;

    step(d, G610_STEP_MCU_BOOT, "mcu: MCU_CONTROL auto, waiting for the global interface interrupt");
    WR(d, JOB_INT_CLEAR, 0xffffffffu);
    WR(d, JOB_INT_MASK, 0xffffffffu);
    (void)d->p->wait_job_irq(d->p->ctx, 0, 0);
    d->p->barrier(d->p->ctx);
    WR(d, MCU_CONTROL, MCU_CONTROL_AUTO);
    d->mcu_started = 1;
    got = d->p->wait_job_irq(d->p->ctx, JOB_INT_GLOBAL_IF, 1000);
    LOG(d, "McuBootIrqBits", got);
    LOG(d, "McuStatus", RD(d, MCU_STATUS));
    if (got & JOB_INT_GLOBAL_IF) {
        *boot_irq = 1;
    } else if (RD(d, JOB_INT_RAWSTAT) & JOB_INT_GLOBAL_IF) {
        *boot_irq = 0;
        MSG(d, "mcu: booted (JOB_INT_RAWSTAT has GLB), but the job interrupt never arrived");
        WR(d, JOB_INT_CLEAR, JOB_INT_GLOBAL_IF);
    } else {
        g610_log_faults(d);
        fail(d, "mcu: no global interface interrupt within 1 s of MCU_CONTROL auto");
        return -1;
    }
    LOG(d, "McuBootIrq", (u32)*boot_irq);
    return 0;
}

static int do_iface(struct g610_dev *d)
{
    volatile const u32 *c = (volatile const u32 *)d->shared;
    struct g610_glb *g = &d->glb;
    u32 i, j;

    step(d, G610_STEP_IFACE, "iface: global, group and stream control blocks");
    if (d->shared_size < GLB_CTRL_SIZE) {
        fail(d, "shared section smaller than the global control block");
        return -1;
    }
    g->version = c[GLB_CTRL_VERSION];
    g->features = c[GLB_CTRL_FEATURES];
    g->input_va = c[GLB_CTRL_INPUT_VA];
    g->output_va = c[GLB_CTRL_OUTPUT_VA];
    g->group_num = c[GLB_CTRL_GROUP_NUM];
    g->group_stride = c[GLB_CTRL_GROUP_STRIDE];
    g->perfcnt_size = c[GLB_CTRL_PERFCNT_SIZE];
    g->instr_features = g->version >= CSF_IFACE_VERSION(1, 1, 0) ? c[GLB_CTRL_INSTR_FEATURES] : 0;
    LOG(d, "GlbVersion", g->version);
    LOG(d, "GlbVersionMajor", g->version >> 24);
    LOG(d, "GlbVersionMinor", (g->version >> 16) & 0xff);
    LOG(d, "GlbVersionPatch", g->version & 0xffff);
    LOG(d, "GlbFeatures", g->features);
    LOG(d, "GlbInputVa", g->input_va);
    LOG(d, "GlbOutputVa", g->output_va);
    LOG(d, "GroupNum", g->group_num);
    LOG(d, "GroupStride", g->group_stride);
    LOG(d, "PerfcntSize", g->perfcnt_size);
    LOG(d, "InstrFeatures", g->instr_features);
    if (!g->version) {
        fail(d, "firmware version is 0: the firmware may have failed to boot");
        return -1;
    }
    d->glb_in = mcu_to_cpu(d, g->input_va, GLB_IN_SIZE);
    d->glb_out = mcu_to_cpu(d, g->output_va, GLB_OUT_SIZE);
    if (!d->glb_in || !d->glb_out) {
        fail(d, "global input/output VA outside the shared section");
        return -1;
    }
    if (g->group_num > MAX_CSGS || g->group_num < MIN_CSGS) {
        fail(d, "invalid number of command stream groups");
        return -1;
    }

    for (i = 0; i < g->group_num; i++) {
        u64 off = CSF_GROUP_CONTROL_OFFSET + (u64)i * g->group_stride;
        volatile const u32 *cc;
        u32 features, in_va, out_va, suspend, protm, sn, ss;

        if (off > d->shared_size || CSG_CTRL_SIZE > d->shared_size - off) {
            fail(d, "group control block outside the shared section");
            return -1;
        }
        cc = (volatile const u32 *)(d->shared + off);
        features = cc[0]; in_va = cc[1]; out_va = cc[2];
        suspend = cc[3]; protm = cc[4]; sn = cc[5]; ss = cc[6];
        if (sn < MIN_CS_PER_CSG || sn > MAX_CS_PER_CSG) {
            LOG(d, "BadGroup", i);
            fail(d, "group stream count outside 8..32");
            return -1;
        }
        if (!mcu_to_cpu(d, in_va, CSG_IN_SIZE) || !mcu_to_cpu(d, out_va, CSG_OUT_SIZE)) {
            LOG(d, "BadGroup", i);
            fail(d, "group input/output VA outside the shared section");
            return -1;
        }
        if (i == 0) {
            g->csg_features = features;
            g->csg_suspend_size = suspend;
            g->csg_stream_num = sn;
            g->csg_stream_stride = ss;
            LOG(d, "CsgFeatures", features);
            LOG(d, "CsgSuspendSize", suspend);
            LOG(d, "CsgProtmSuspendSize", protm);
            LOG(d, "CsgStreamNum", sn);
            LOG(d, "CsgStreamStride", ss);
        } else {
            volatile const u32 *c0 = (volatile const u32 *)(d->shared + CSF_GROUP_CONTROL_OFFSET);

            if (features != c0[0] || suspend != c0[3] || protm != c0[4] || sn != c0[5]) {
                LOG(d, "BadGroup", i);
                fail(d, "command stream group slots are not identical");
                return -1;
            }
        }

        for (j = 0; j < sn; j++) {
            u64 coff = off + CSF_STREAM_CONTROL_OFFSET + (u64)j * ss;
            volatile const u32 *sc;

            if (coff > d->shared_size || CS_CTRL_SIZE > d->shared_size - coff) {
                fail(d, "stream control block outside the shared section");
                return -1;
            }
            sc = (volatile const u32 *)(d->shared + coff);
            if (!mcu_to_cpu(d, sc[1], CS_IN_SIZE) || !mcu_to_cpu(d, sc[2], CS_OUT_SIZE)) {
                fail(d, "stream input/output VA outside the shared section");
                return -1;
            }
            if (i == 0 && j == 0) {
                g->cs_features = sc[0];
                LOG(d, "CsFeatures", sc[0]);
                LOG(d, "CsWorkRegs", (sc[0] & 0xff) + 1);
                LOG(d, "CsScoreboards", (sc[0] >> 8) & 0xff);
            } else if (sc[0] != g->cs_features) {
                fail(d, "command stream slots are not identical");
                return -1;
            }
        }
    }
    return 0;
}

static void glb_update_reqs(struct g610_dev *d, u32 val, u32 mask)
{
    u32 cur = d->glb_in[GLB_IN_REQ];

    d->glb_in[GLB_IN_REQ] = (cur & ~mask) | (val & mask);
}

static void glb_toggle_reqs(struct g610_dev *d, u32 mask)
{
    u32 cur = d->glb_in[GLB_IN_REQ], ack = d->glb_out[GLB_OUT_ACK];

    d->glb_in[GLB_IN_REQ] = ((ack ^ mask) & mask) | (cur & ~mask);
}

static void do_glb_cfg(struct g610_dev *d)
{
    u32 mask = GLB_CFG_ALLOC_EN | GLB_CFG_POWEROFF_TIMER | GLB_CFG_PROGRESS_TIMER;
    u32 irq_mask = GLB_CFG_ALLOC_EN | GLB_PING | GLB_CFG_PROGRESS_TIMER |
                   GLB_CFG_POWEROFF_TIMER | GLB_IDLE_EN | GLB_IDLE;
    int irq = 0;
    u64 us = 0;

    step(d, G610_STEP_GLB_CFG, "glb: cores, timers, interrupt mask (panthor_fw_init_global_iface)");
    if (d->glb.version >= CSF_IFACE_VERSION(4, 1, 0))
        irq_mask |= GLB_STATE_MASK;

    d->glb_in[GLB_IN_CORE_EN_MASK_LO] = (u32)d->shader_present;
    d->glb_in[GLB_IN_CORE_EN_MASK_HI] = (u32)(d->shader_present >> 32);
    d->glb_in[GLB_IN_POWEROFF_TIMER] = g610_conv_timeout(d->p->timer_hz, PWROFF_HYSTERESIS_US);
    d->glb_in[GLB_IN_PROGRESS_TIMER] = (u32)(PROGRESS_TIMEOUT_CYCLES >> PROGRESS_TIMEOUT_SCALE_SHIFT);
    d->glb_in[GLB_IN_IDLE_TIMER] = g610_conv_timeout(d->p->timer_hz, IDLE_HYSTERESIS_US);
    d->glb_in[GLB_IN_ACK_IRQ_MASK] = irq_mask;
    LOG(d, "TimerHz", d->p->timer_hz);
    LOG(d, "GlbPoweroffTimer", d->glb_in[GLB_IN_POWEROFF_TIMER]);
    LOG(d, "GlbIdleTimer", d->glb_in[GLB_IN_IDLE_TIMER]);

    glb_update_reqs(d, GLB_IDLE_EN | GLB_COUNTER_EN, GLB_IDLE_EN | GLB_COUNTER_EN);
    glb_toggle_reqs(d, mask);
    (void)d->p->wait_job_irq(d->p->ctx, 0, 0);
    ring_glb_doorbell(d);

    /* panthor does not wait here; this probe does, to report it. Not fatal: PING decides. */
    if (glb_wait_acks(d, mask, 100, &irq, &us)) {
        LOG(d, "GlbCfgAcked", 0);
        LOG(d, "GlbReq", d->glb_in[GLB_IN_REQ]);
        LOG(d, "GlbAck", d->glb_out[GLB_OUT_ACK]);
        MSG(d, "glb: configuration not acknowledged in 100 ms; trying PING anyway");
    } else {
        LOG(d, "GlbCfgAcked", 1);
    }
    LOG(d, "GlbCfgIrq", (u32)irq);
    LOG(d, "GlbCfgUs", us);
}

static int do_ping(struct g610_dev *d, int *ping_irq)
{
    u64 us = 0;
    int irq = 0;

    step(d, G610_STEP_PING, "ping: GLB_PING, waiting for the ack and the job interrupt");
    (void)d->p->wait_job_irq(d->p->ctx, 0, 0);
    glb_toggle_reqs(d, GLB_PING);
    ring_glb_doorbell(d);
    if (glb_wait_acks(d, GLB_PING, 500, &irq, &us)) {
        LOG(d, "PingAcked", 0);
        LOG(d, "PingIrq", (u32)irq);
        LOG(d, "GlbReq", d->glb_in[GLB_IN_REQ]);
        LOG(d, "GlbAck", d->glb_out[GLB_OUT_ACK]);
        LOG(d, "GlbHaltStatus", d->glb_out[GLB_OUT_HALT_STATUS]);
        g610_log_faults(d);
        fail(d, "ping: no GLB_PING ack within 500 ms");
        return -1;
    }
    *ping_irq = irq;
    LOG(d, "PingAcked", 1);
    LOG(d, "PingIrq", (u32)irq);
    LOG(d, "PingUs", us);
    LOG(d, "GlbAck", d->glb_out[GLB_OUT_ACK]);
    return 0;
}

int g610_probe_run(struct g610_dev *d, const struct g610_plat *p, const u8 *fw, usize fw_size)
{
    int gpu_irq = 0, boot_irq = 0, ping_irq = 0;

    memset(d, 0, sizeof(*d));
    d->p = p;
    d->fw.shared = -1;
    LOG(d, "Result", G610_RESULT_NONE);

    if (do_ident(d) || do_reset_and_l2(d) || do_load_fw(d, fw, fw_size) ||
        do_flush(d, &gpu_irq) || do_as(d) || do_mcu_boot(d, &boot_irq) || do_iface(d))
        goto out;
    do_glb_cfg(d);
    if (do_ping(d, &ping_irq))
        goto out;

    step(d, G610_STEP_DONE, "done: the MCU answered GLB_PING");
    d->result = (boot_irq && ping_irq) ? G610_RESULT_OK : G610_RESULT_NO_IRQ;
    if (d->result == G610_RESULT_NO_IRQ)
        MSG(d, "done, but the job interrupt did not arrive: check the GSIV of the job line");
    LOG(d, "MmuIntRawstat", RD(d, MMU_INT_RAWSTAT));
out:
    LOG(d, "Result", d->result);
    return d->result;
}

void g610_probe_stop(struct g610_dev *d)
{
    int quiet = 1;

    /* Once only: a second call must not free what the first one leaked on purpose. */
    if (!d->p || d->stopped)
        return;
    d->stopped = 1;

    if (d->mcu_started) {
        WR(d, MCU_CONTROL, MCU_CONTROL_DISABLE);
        if (g610_poll(d, MCU_STATUS, 0xffffffffu, MCU_STATUS_DISABLED, 100000)) {
            MSG(d, "stop: MCU did not reach DISABLED in 100 ms; soft reset");
            WR(d, GPU_INT_CLEAR, GPU_IRQ_RESET_COMPLETED);
            WR(d, GPU_CMD, GPU_CMD_SOFT_RESET);
            if (g610_poll(d, GPU_INT_RAWSTAT, GPU_IRQ_RESET_COMPLETED, GPU_IRQ_RESET_COMPLETED, 100000)) {
                quiet = 0;
            } else {
                d->as_enabled = 0;      /* a reset leaves every AS unmapped */
                d->stop_reset = 1;
            }
        }
        LOG(d, "McuStopped", (u32)quiet);
        d->mcu_started = 0;
    }

    if (quiet && d->as_enabled) {
        if (!as_wait_ready(d)) {
            wr64(d, AS_BASE(0) + AS_TRANSTAB, 0);
            wr64(d, AS_BASE(0) + AS_MEMATTR, 0);
            wr64(d, AS_BASE(0) + AS_TRANSCFG, AS_TRANSCFG_ADRMODE_UNMAPPED);
            WR(d, AS_BASE(0) + AS_COMMAND, AS_COMMAND_UPDATE);
            (void)as_wait_ready(d);
        }
        d->as_enabled = 0;
    }

    if (quiet && (RD(d, GPU_L2_READY) & 1)) {
        wr64(d, GPU_L2_PWROFF, d->l2_present);
        (void)g610_poll(d, GPU_L2_PWRTRANS, 1, 0, 20000);
    }

    WR(d, GPU_INT_MASK, 0);
    WR(d, JOB_INT_MASK, 0);
    WR(d, MMU_INT_MASK, 0);
    d->gpu_quiet = quiet;

    if (quiet) {
        g610_vm_free(d->p, &d->vm);
        memset(d->section_va, 0, sizeof(d->section_va));
        d->shared = NULL;
        d->glb_in = NULL;
        d->glb_out = NULL;
    } else {
        /* The GPU may still use it: never hand it back to Windows. */
        LOG(d, "LeakedMemory", 1);
    }
}
