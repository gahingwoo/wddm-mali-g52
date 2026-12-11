/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The Panthor uAPI (Mali CSF, the RK3588's Mali-G610) for Panfrost on
 * Windows. Included at the end of malikm_drm.c, whose transport it uses: one
 * IOCTL_MALIKM_DRM per DRM ioctl, a MALIKM_DRM_HEADER and the Linux struct,
 * arrays appended (include/malikm_ioctl.h, "Panthor").
 *
 * A device speaks Panthor when its MALIKM_VERSION names "panthor"; the
 * ioctl numbers of the two uAPIs overlap, so the shim asks once per process
 * and marshals by that answer. The G52 paths (Panfrost uAPI, maliwddm) are
 * untouched by anything here.
 *
 * MALIKM_FAKE=1 with MALIKM_FAKE_GPU=g610 emulates a G610 in this process,
 * as MALIKM_FAKE does a G52: buffers are ordinary memory, the DEV_QUERY
 * answers are an RK3588's, and every group submission "completes" the
 * moment it is made: its signal operations happen at once, nothing runs the
 * command streams. PAN_MESA_DEBUG=trace then has Panfrost's pandecode dump
 * the streams it built (CSF decoder).
 */
#include <stdbool.h>
#include "drm-uapi/panthor_drm.h"
#include "util/macros.h"

#ifndef DRM_IOCTL_SYNCOBJ_TIMELINE_WAIT
#error "drm.h without timeline syncobjs"
#endif

/* The Mesa side of the KMD-assigned VA extension (mesa-patches/0089). */
typedef char pt_kmd_va_cap[(MALIKM_CAP_PANTHOR_KMD_VA == 0x4d4b0001) ? 1 : -1];
typedef char pt_kmd_va_flag[(MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA == (1u << 27)) ? 1 : -1];
typedef char pt_nr_check[(MALIKM_NR_PANTHOR_BO_QUERY_INFO == (DRM_IOCTL_PANTHOR_BO_QUERY_INFO & 0xff)) ? 1 : -1];
typedef char pt_nr_check2[(MALIKM_NR_PANTHOR_DEV_QUERY == (DRM_IOCTL_PANTHOR_DEV_QUERY & 0xff)) ? 1 : -1];

/* ---- which uAPI ---- */

static int pt_kind = -1;

/* MALIKM_FAKE_GPU=g610: the emulated device is a G610 (Panthor). */
static int
pt_fake_g610(void)
{
   static int g = -1;
   if (g < 0) {
      const char *e = getenv("MALIKM_FAKE_GPU");
      g = e && (_stricmp(e, "g610") == 0 || _stricmp(e, "panthor") == 0);
   }
   return g;
}

/* 1 if the device behind Fd speaks Panthor. maliwddm (WDDM, G52) never
 * does yet. A malikm-style device answers MALIKM_VERSION. */
static int
pt_on(int fd)
{
   if (pt_kind >= 0)
      return pt_kind;
   int k = 0;
   if (fake_on()) {
      k = pt_fake_g610();
   } else if (!wddm_on()) {
      MALIKM_VERSION v = {0};
      DWORD got = 0;
      HANDLE h = fd_handle(fd);
      if (h != INVALID_HANDLE_VALUE &&
          DeviceIoControl(h, IOCTL_MALIKM_VERSION, &v, sizeof(v), &v, sizeof(v), &got, NULL) &&
          got >= sizeof(v))
         k = strncmp(v.Name, "panthor", sizeof(v.Name)) == 0;
      else
         return 0;   /* ask again once there is a device */
   }
   pt_kind = k;
   return k;
}

/* ---- marshalling ----
 * The message is the header, the Linux struct (the "body") and whatever
 * arrays it points to, each 8-byte aligned. A pointer field becomes the
 * array's byte offset from the start of the body; 0 stays NULL (nothing
 * is ever appended at offset 0). Everything is addressed by offset because
 * appending may move the buffer. */

struct pt_msg {
   uint8_t *p;
   size_t len, cap;
   int nomem;
};

#define PT_HDR        sizeof(MALIKM_DRM_HEADER)
#define PT_BODY(m)    ((m)->p + PT_HDR)
#define PT_AT(m, off, type) ((type *)(PT_BODY(m) + (size_t)(off)))
/* No single array of a DRM call comes near this. */
#define PT_ARRAY_MAX  (64u << 20)

static uint64_t
pt_put(struct pt_msg *m, const void *src, size_t n)
{
   size_t at = (m->len + 7) & ~(size_t)7;
   if (n > PT_ARRAY_MAX || m->nomem) {
      m->nomem = 1;
      return 0;
   }
   if (at + n > m->cap) {
      size_t cap = m->cap ? m->cap : 256;
      while (cap < at + n)
         cap *= 2;
      uint8_t *p = realloc(m->p, cap);
      if (!p) {
         m->nomem = 1;
         return 0;
      }
      memset(p + m->cap, 0, cap - m->cap);
      m->p = p;
      m->cap = cap;
   }
   if (src && n)
      memcpy(m->p + at, src, n);
   m->len = at + n;
   return at - PT_HDR;
}

/* Append the array an obj_array names; its offset, 0 if empty. */
static uint64_t
pt_put_array(struct pt_msg *m, const struct drm_panthor_obj_array *a)
{
   if (!a->count || !a->array)
      return 0;
   if (a->stride == 0 || (uint64_t)a->count * a->stride > PT_ARRAY_MAX) {
      m->nomem = 1;
      return 0;
   }
   return pt_put(m, (const void *)(uintptr_t)a->array, (size_t)a->count * a->stride);
}

/* Append every element's own syncs array (a VM_BIND op's or a queue
 * submission's) and point the element at it. */
static void
pt_put_syncs(struct pt_msg *m, const struct drm_panthor_obj_array *user, uint64_t at,
             size_t syncs_off)
{
   for (uint32_t i = 0; i < user->count && !m->nomem; i++) {
      if (user->stride < syncs_off + sizeof(struct drm_panthor_obj_array))
         break;
      const struct drm_panthor_obj_array *us = (const void *)
         ((const uint8_t *)(uintptr_t)user->array + (size_t)i * user->stride + syncs_off);
      uint64_t o = pt_put_array(m, us);
      PT_AT(m, at + (uint64_t)i * user->stride + syncs_off, struct drm_panthor_obj_array)->array = o;
   }
}

static int
pt_ioctl(int fd, unsigned long request, void *arg)
{
   const unsigned nr = request & 0xff;
   const unsigned size = (request >> 16) & 0x1fff;
   struct pt_msg m = {0};
   uint64_t a0 = 0, a1 = 0;

   pt_put(&m, NULL, 0);
   m.len = PT_HDR;
   pt_put(&m, arg, size);
   if (m.nomem) {
      free(m.p);
      errno = ENOMEM;
      return -1;
   }
   MALIKM_DRM_HEADER *hdr = (MALIKM_DRM_HEADER *)m.p;
   hdr->Nr = nr;
   hdr->Size = size;

   switch (nr) {
   case MALIKM_NR_PANTHOR_DEV_QUERY: {
      const struct drm_panthor_dev_query *u = arg;
      if (u->pointer)
         a0 = pt_put(&m, NULL, u->size);
      PT_AT(&m, 0, struct drm_panthor_dev_query)->pointer = a0;
      break;
   }
   case MALIKM_NR_PANTHOR_VM_BIND: {
      const struct drm_panthor_vm_bind *u = arg;
      a0 = pt_put_array(&m, &u->ops);
      PT_AT(&m, 0, struct drm_panthor_vm_bind)->ops.array = a0;
      if (a0)
         pt_put_syncs(&m, &u->ops, a0, offsetof(struct drm_panthor_vm_bind_op, syncs));
      break;
   }
   case MALIKM_NR_PANTHOR_GROUP_CREATE: {
      const struct drm_panthor_group_create *u = arg;
      a0 = pt_put_array(&m, &u->queues);
      PT_AT(&m, 0, struct drm_panthor_group_create)->queues.array = a0;
      break;
   }
   case MALIKM_NR_PANTHOR_GROUP_SUBMIT: {
      const struct drm_panthor_group_submit *u = arg;
      a0 = pt_put_array(&m, &u->queue_submits);
      PT_AT(&m, 0, struct drm_panthor_group_submit)->queue_submits.array = a0;
      if (a0)
         pt_put_syncs(&m, &u->queue_submits, a0, offsetof(struct drm_panthor_queue_submit, syncs));
      break;
   }
   case MALIKM_NR_PANTHOR_BO_SYNC: {
      const struct drm_panthor_bo_sync *u = arg;
      a0 = pt_put_array(&m, &u->ops);
      PT_AT(&m, 0, struct drm_panthor_bo_sync)->ops.array = a0;
      break;
   }
   case MALIKM_NR_PANTHOR_BO_SET_LABEL: {
      const struct drm_panthor_bo_set_label *u = arg;
      if (u->label) {
         const char *s = (const char *)(uintptr_t)u->label;
         a0 = pt_put(&m, s, strnlen(s, 4095) + 1);
         if (!m.nomem)
            PT_BODY(&m)[a0 + strnlen(s, 4095)] = 0;
      }
      PT_AT(&m, 0, struct drm_panthor_bo_set_label)->label = a0;
      break;
   }
   case MALIKM_NR_SYNCOBJ_WAIT: {
      const struct drm_syncobj_wait *u = arg;
      a0 = pt_put(&m, (const void *)(uintptr_t)u->handles, (size_t)u->count_handles * 4);
      PT_AT(&m, 0, struct drm_syncobj_wait)->handles = a0;
      PT_AT(&m, 0, struct drm_syncobj_wait)->timeout_nsec = relative_timeout(u->timeout_nsec);
      break;
   }
   case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT: {
      const struct drm_syncobj_timeline_wait *u = arg;
      a0 = pt_put(&m, (const void *)(uintptr_t)u->handles, (size_t)u->count_handles * 4);
      a1 = pt_put(&m, (const void *)(uintptr_t)u->points, (size_t)u->count_handles * 8);
      PT_AT(&m, 0, struct drm_syncobj_timeline_wait)->handles = a0;
      PT_AT(&m, 0, struct drm_syncobj_timeline_wait)->points = a1;
      PT_AT(&m, 0, struct drm_syncobj_timeline_wait)->timeout_nsec = relative_timeout(u->timeout_nsec);
      break;
   }
   case MALIKM_NR_SYNCOBJ_RESET:
   case MALIKM_NR_SYNCOBJ_SIGNAL: {
      const struct drm_syncobj_array *u = arg;
      a0 = pt_put(&m, (const void *)(uintptr_t)u->handles, (size_t)u->count_handles * 4);
      PT_AT(&m, 0, struct drm_syncobj_array)->handles = a0;
      break;
   }
   case MALIKM_NR_SYNCOBJ_QUERY:
   case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL: {
      const struct drm_syncobj_timeline_array *u = arg;
      a0 = pt_put(&m, (const void *)(uintptr_t)u->handles, (size_t)u->count_handles * 4);
      a1 = pt_put(&m, (const void *)(uintptr_t)u->points, (size_t)u->count_handles * 8);
      PT_AT(&m, 0, struct drm_syncobj_timeline_array)->handles = a0;
      PT_AT(&m, 0, struct drm_syncobj_timeline_array)->points = a1;
      break;
   }
   }
   if (m.nomem) {
      free(m.p);
      errno = ENOMEM;
      return -1;
   }

   int ret = call(fd, IOCTL_MALIKM_DRM, m.p, (DWORD)m.len);
   if (ret == 0) {
      switch (nr) {
      case MALIKM_NR_PANTHOR_DEV_QUERY: {
         struct drm_panthor_dev_query *u = arg;
         const struct drm_panthor_dev_query *b = PT_AT(&m, 0, struct drm_panthor_dev_query);
         if (u->pointer && a0)
            memcpy((void *)(uintptr_t)u->pointer, PT_AT(&m, a0, void), MIN2(u->size, b->size));
         u->size = b->size;
         break;
      }
      case MALIKM_NR_PANTHOR_VM_BIND: {
         /* DRM_PANTHOR_VM_BIND_OP_MAP_KMD_VA: the VAs come back. */
         const struct drm_panthor_vm_bind *u = arg;
         for (uint32_t i = 0; a0 && i < u->ops.count; i++) {
            struct drm_panthor_vm_bind_op *uo = (void *)
               ((uint8_t *)(uintptr_t)u->ops.array + (size_t)i * u->ops.stride);
            const struct drm_panthor_vm_bind_op *bo =
               PT_AT(&m, a0 + (uint64_t)i * u->ops.stride, struct drm_panthor_vm_bind_op);
            if ((uo->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK) == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP &&
                (uo->flags & MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA))
               uo->va = bo->va;
         }
         break;
      }
      case MALIKM_NR_PANTHOR_GROUP_CREATE:
         ((struct drm_panthor_group_create *)arg)->group_handle =
            PT_AT(&m, 0, struct drm_panthor_group_create)->group_handle;
         break;
      case MALIKM_NR_SYNCOBJ_WAIT:
         ((struct drm_syncobj_wait *)arg)->first_signaled =
            PT_AT(&m, 0, struct drm_syncobj_wait)->first_signaled;
         break;
      case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT:
         ((struct drm_syncobj_timeline_wait *)arg)->first_signaled =
            PT_AT(&m, 0, struct drm_syncobj_timeline_wait)->first_signaled;
         break;
      case MALIKM_NR_SYNCOBJ_QUERY: {
         const struct drm_syncobj_timeline_array *u = arg;
         if (a1)
            memcpy((void *)(uintptr_t)u->points, PT_AT(&m, a1, void), (size_t)u->count_handles * 8);
         break;
      }
      case MALIKM_NR_PANTHOR_GROUP_SUBMIT:
      case MALIKM_NR_PANTHOR_BO_SYNC:
      case MALIKM_NR_PANTHOR_BO_SET_LABEL:
      case MALIKM_NR_SYNCOBJ_RESET:
      case MALIKM_NR_SYNCOBJ_SIGNAL:
      case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL:
         break;   /* nothing comes back */
      default:
         if (request & IOC_OUT)
            memcpy(arg, PT_BODY(&m), size);
         break;
      }
   }
   free(m.p);
   return ret;
}

/* drmGetCap on a Panthor device: the driver answers (DRM_IOCTL_GET_CAP). */
static int
pt_get_cap(int fd, uint64_t capability, uint64_t *value)
{
   struct drm_get_cap c = {.capability = capability};
   if (drmIoctl(fd, DRM_IOCTL_GET_CAP, &c))
      return -1;
   *value = c.value;
   return 0;
}

/* ---- the emulated G610 ----
 * Under fake_lock, which fake_ioctl holds. */

struct ptf_bo {
   void *cpu;
   uint64_t size;
   uint32_t flags;
};
struct ptf_map {
   uint64_t va, size, bo_off;
   uint32_t vm, bo, flags;
};
struct ptf_so {
   uint8_t used;
   uint8_t fence;      /* a fence was ever attached: for a binary syncobj, signalled */
   uint64_t value;     /* timeline payload; everything submitted is complete */
};
struct ptf_vm {
   uint8_t used;
   uint64_t user_end, kva;
};
struct ptf_group {
   uint8_t used;
   uint32_t vm, queues;
};
struct ptf_heap {
   uint8_t used;
   uint32_t vm;
   void *cpu;
   uint64_t va, size;
};

#define PTF_VMS    16
#define PTF_GROUPS 64
#define PTF_HEAPS  64
/* The lowest VA this driver hands out, as Linux Panfrost reserves 32 MB. */
#define PTF_VA_LOW 0x2000000ull

static struct ptf_bo *ptf_bos;
static uint32_t ptf_bo_cap;
static struct ptf_map *ptf_maps;
static uint32_t ptf_nmaps, ptf_map_cap;
static struct ptf_so *ptf_sos;
static uint32_t ptf_so_cap;
static struct ptf_vm ptf_vms[PTF_VMS];
static struct ptf_group ptf_groups[PTF_GROUPS];
static struct ptf_heap ptf_heaps[PTF_HEAPS];
static uint64_t ptf_mmio_offset, ptf_submits;
static volatile uint32_t *ptf_flush_page;

/* MALIKM_FAKE_KMD_VA=0: leave VAs to Mesa, as Linux panthor does. */
static int
ptf_kmd_va(void)
{
   const char *e = getenv("MALIKM_FAKE_KMD_VA");
   return !(e && *e == '0');
}

static struct ptf_bo *
ptf_bo(uint32_t h)
{
   return h && h <= ptf_bo_cap && ptf_bos[h - 1].cpu ? &ptf_bos[h - 1] : NULL;
}

static struct ptf_so *
ptf_so(uint32_t h)
{
   return h && h <= ptf_so_cap && ptf_sos[h - 1].used ? &ptf_sos[h - 1] : NULL;
}

static struct ptf_vm *
ptf_vm(uint32_t id)
{
   return id && id <= PTF_VMS && ptf_vms[id - 1].used ? &ptf_vms[id - 1] : NULL;
}

static int
ptf_grow(void **arr, uint32_t *cap, size_t elem)
{
   uint32_t n = *cap ? *cap * 2 : 256;
   void *p = realloc(*arr, (size_t)n * elem);
   if (!p)
      return -MK_ENOMEM;
   memset((uint8_t *)p + (size_t)*cap * elem, 0, (size_t)(n - *cap) * elem);
   *arr = p;
   *cap = n;
   return 0;
}

static const struct ptf_map *
ptf_overlap(uint32_t vm, uint64_t va, uint64_t size)
{
   for (uint32_t i = 0; i < ptf_nmaps; i++)
      if (ptf_maps[i].vm == vm && va < ptf_maps[i].va + ptf_maps[i].size &&
          ptf_maps[i].va < va + size)
         return &ptf_maps[i];
   return NULL;
}

/* First fit, Align a power of two. 0 if the range is full. */
static uint64_t
ptf_alloc_va(uint32_t vm, uint64_t size, uint64_t align, uint64_t end)
{
   uint64_t va = (PTF_VA_LOW + align - 1) & ~(align - 1);
   for (;;) {
      if (va + size > end)
         return 0;
      const struct ptf_map *o = ptf_overlap(vm, va, size);
      if (!o)
         return va;
      va = (o->va + o->size + align - 1) & ~(align - 1);
   }
}

static int
ptf_map_add(uint32_t vm, uint64_t va, uint64_t size, uint32_t bo, uint64_t bo_off, uint32_t flags)
{
   if (ptf_nmaps == ptf_map_cap && ptf_grow((void **)&ptf_maps, &ptf_map_cap, sizeof(*ptf_maps)))
      return -MK_ENOMEM;
   ptf_maps[ptf_nmaps++] = (struct ptf_map){va, size, bo_off, vm, bo, flags};
   return 0;
}

/* Unmap [va, va + size): every mapping inside it goes; one that straddles
 * an end is cut, as drm_gpuvm would. */
static void
ptf_unmap(uint32_t vm, uint64_t va, uint64_t size)
{
   for (uint32_t i = 0; i < ptf_nmaps;) {
      struct ptf_map *p = &ptf_maps[i];
      uint64_t s = p->va, e = p->va + p->size;
      if (p->vm != vm || e <= va || s >= va + size) {
         i++;
         continue;
      }
      if (s < va && e > va + size) {
         /* A hole in the middle: keep both sides. */
         struct ptf_map tail = *p;
         tail.va = va + size;
         tail.size = e - (va + size);
         tail.bo_off += tail.va - s;
         p->size = va - s;
         ptf_map_add(vm, tail.va, tail.size, tail.bo, tail.bo_off, tail.flags);
         return;
      }
      if (s < va) {
         p->size = va - s;
         i++;
      } else if (e > va + size) {
         p->bo_off += va + size - s;
         p->va = va + size;
         p->size = e - (va + size);
         i++;
      } else {
         ptf_maps[i] = ptf_maps[--ptf_nmaps];
      }
   }
}

static int
ptf_so_new(int signalled, uint32_t *handle)
{
   uint32_t i;
   for (i = 0; i < ptf_so_cap && ptf_sos[i].used; i++)
      ;
   if (i == ptf_so_cap && ptf_grow((void **)&ptf_sos, &ptf_so_cap, sizeof(*ptf_sos)))
      return -MK_ENOMEM;
   ptf_sos[i] = (struct ptf_so){1, (uint8_t)(signalled != 0), 0};
   *handle = i + 1;
   return 0;
}

/* Is point Point of the syncobj complete? 0 is the binary payload. As
 * everything submitted is complete, "has a fence" is the whole state. */
static int
ptf_so_ready(const struct ptf_so *o, uint64_t point)
{
   return point ? o->value >= point : o->fence;
}

static void
ptf_so_signal(struct ptf_so *o, uint64_t point)
{
   o->fence = 1;
   if (point > o->value)
      o->value = point;
}

/* The sync operations of a submission or a bind: the waits must already
 * hold (the work they wait for was "done" when it was submitted), the
 * signals happen now. */
static int
ptf_syncs(const uint8_t *b, const struct drm_panthor_obj_array *a, unsigned *waits, unsigned *signals)
{
   if (!a->count)
      return 0;
   if (a->stride < sizeof(struct drm_panthor_sync_op))
      return -MK_EINVAL;
   for (uint32_t i = 0; i < a->count; i++) {
      const struct drm_panthor_sync_op *s = (const void *)(b + a->array + (size_t)i * a->stride);
      struct ptf_so *o = ptf_so(s->handle);
      uint32_t type = s->flags & DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_MASK;
      if (!o || type > DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ)
         return -MK_EINVAL;
      uint64_t point = type == DRM_PANTHOR_SYNC_OP_HANDLE_TYPE_TIMELINE_SYNCOBJ ? s->timeline_value : 0;
      if (s->flags & DRM_PANTHOR_SYNC_OP_SIGNAL) {
         ptf_so_signal(o, point);
         (*signals)++;
      } else {
         if (!ptf_so_ready(o, point))
            fprintf(stderr, "malikm-fake: g610: waits on syncobj %u point %llu, which nothing signalled\n",
                    s->handle, (unsigned long long)point);
         (*waits)++;
      }
   }
   return 0;
}

/* The G610 of an RK3588, as Linux panthor reports it. Product and revision
 * from the board's boot log ("mali-g610 id 0xa867 major 0x0 minor 0x0
 * status 0x5", shader_present 0x50005); the feature registers as
 * Mesa's drm-shim dumped them from a G610 (src/panfrost/drm-shim). */
static void
ptf_gpu_info(struct drm_panthor_gpu_info *g)
{
   memset(g, 0, sizeof(*g));
   g->gpu_id = 0xa8670005;
   g->gpu_rev = 0;
   g->csf_id = 0x40a0412;
   g->l2_features = 0x7120306;
   g->tiler_features = 0x809;
   g->mem_features = 0x301;
   g->mmu_features = 0x2830;           /* 48-bit VA, 40-bit PA */
   g->thread_features = 0x4010000;
   g->max_threads = 2048;
   g->thread_max_workgroup_size = 1024;
   g->thread_max_barrier_size = 1024;
   g->coherency_features = 0;
   g->texture_features[0] = 0xc1ffff9e;
   g->as_present = 0xff;
   g->selected_coherency = DRM_PANTHOR_GPU_COHERENCY_NONE;
   g->shader_present = 0x50005;
   g->l2_present = 1;
   g->tiler_present = 1;
   g->core_features = 0;               /* variant 0: "G610" in pan_model.c */
}

static uint64_t
ptf_ticks_24mhz(void)
{
   LARGE_INTEGER t, f;
   QueryPerformanceCounter(&t);
   QueryPerformanceFrequency(&f);
   return (uint64_t)((double)t.QuadPart * 24000000.0 / (double)f.QuadPart);
}

static int
ptf_dev_query(uint8_t *b)
{
   struct drm_panthor_dev_query *a = (void *)b;
   union {
      struct drm_panthor_gpu_info gpu;
      struct drm_panthor_csif_info csif;
      struct drm_panthor_timestamp_info ts;
      struct drm_panthor_group_priorities_info prio;
      struct drm_panthor_mmu_info mmu;
   } u;
   uint32_t n;

   memset(&u, 0, sizeof(u));
   switch (a->type) {
   case DRM_PANTHOR_DEV_QUERY_GPU_INFO:
      ptf_gpu_info(&u.gpu);
      n = sizeof(u.gpu);
      break;
   case DRM_PANTHOR_DEV_QUERY_CSIF_INFO:
      u.csif.csg_slot_count = 8;
      u.csif.cs_slot_count = 8;
      u.csif.cs_reg_count = 96;
      u.csif.scoreboard_slot_count = 8;
      u.csif.unpreserved_cs_reg_count = 4;
      n = sizeof(u.csif);
      break;
   case DRM_PANTHOR_DEV_QUERY_TIMESTAMP_INFO:
      /* The RK3588's architected timer, which the GPU's follows. */
      u.ts.timestamp_frequency = 24000000;
      u.ts.current_timestamp = ptf_ticks_24mhz();
      n = sizeof(u.ts);
      break;
   case DRM_PANTHOR_DEV_QUERY_GROUP_PRIORITIES_INFO:
      u.prio.allowed_mask = (1 << PANTHOR_GROUP_PRIORITY_LOW) | (1 << PANTHOR_GROUP_PRIORITY_MEDIUM);
      n = sizeof(u.prio);
      break;
   case DRM_PANTHOR_DEV_QUERY_MMU_INFO:
      u.mmu.page_size_bitmap = (1ull << 12) | (1ull << 21);
      n = sizeof(u.mmu);
      break;
   default:
      return -MK_EINVAL;
   }
   if (!a->pointer) {
      a->size = n;
      return 0;
   }
   /* An older caller's struct may be shorter, a newer one's longer. */
   memcpy(b + a->pointer, &u, MIN2(a->size, n));
   if (a->size > n)
      memset(b + a->pointer + n, 0, a->size - n);
   return 0;
}

static int
ptf_vm_bind(uint8_t *b)
{
   struct drm_panthor_vm_bind *a = (void *)b;
   struct ptf_vm *vm = ptf_vm(a->vm_id);
   unsigned waits = 0, signals = 0;

   if (!vm)
      return -MK_EINVAL;
   if (a->ops.count && a->ops.stride < sizeof(struct drm_panthor_vm_bind_op))
      return -MK_EINVAL;
   for (uint32_t i = 0; i < a->ops.count; i++) {
      struct drm_panthor_vm_bind_op *op = (void *)(b + a->ops.array + (size_t)i * a->ops.stride);
      uint32_t type = op->flags & DRM_PANTHOR_VM_BIND_OP_TYPE_MASK;
      int r;

      if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_MAP) {
         struct ptf_bo *bo = ptf_bo(op->bo_handle);
         if (op->flags & DRM_PANTHOR_VM_BIND_OP_MAP_SPARSE)
            return -MK_EINVAL;   /* uAPI 1.7: no sparse maps */
         if (!bo || !op->size || (op->size & 4095) || (op->bo_offset & 4095) ||
             op->bo_offset + op->size > bo->size)
            return -MK_EINVAL;
         if (op->flags & MALIKM_PANTHOR_VM_BIND_OP_MAP_KMD_VA) {
            /* In: the alignment; out: the address. */
            uint64_t align = op->va < 4096 ? 4096 : op->va;
            /* Chosen now, also for a deferred map. */
            if (!ptf_kmd_va() || (align & (align - 1)))
               return -MK_EINVAL;
            op->va = ptf_alloc_va(a->vm_id, op->size, align, vm->user_end);
            if (!op->va)
               return -MK_ENOMEM;
         } else {
            const struct ptf_map *o;
            if ((op->va & 4095) || op->va + op->size > vm->user_end)
               return -MK_EINVAL;
            if ((o = ptf_overlap(a->vm_id, op->va, op->size)) != NULL) {
               /* Mesa's own heap never reuses a range before unmapping it. */
               fprintf(stderr, "malikm-fake: g610: map 0x%llx+0x%llx over 0x%llx+0x%llx\n",
                       (unsigned long long)op->va, (unsigned long long)op->size,
                       (unsigned long long)o->va, (unsigned long long)o->size);
               return -MK_EINVAL;
            }
         }
         if ((r = ptf_map_add(a->vm_id, op->va, op->size, op->bo_handle, op->bo_offset,
                              op->flags)) != 0)
            return r;
      } else if (type == DRM_PANTHOR_VM_BIND_OP_TYPE_UNMAP) {
         if ((op->va & 4095) || (op->size & 4095))
            return -MK_EINVAL;
         ptf_unmap(a->vm_id, op->va, op->size);
      } else if (type != DRM_PANTHOR_VM_BIND_OP_TYPE_SYNC_ONLY) {
         return -MK_EINVAL;
      }
      if ((r = ptf_syncs(b, &op->syncs, &waits, &signals)) != 0)
         return r;
   }
   return 0;
}

static int
ptf_group_submit(uint8_t *b)
{
   struct drm_panthor_group_submit *a = (void *)b;
   uint32_t g = a->group_handle;

   if (!g || g > PTF_GROUPS || !ptf_groups[g - 1].used)
      return -MK_EINVAL;
   if (a->queue_submits.count && a->queue_submits.stride < sizeof(struct drm_panthor_queue_submit))
      return -MK_EINVAL;
   for (uint32_t i = 0; i < a->queue_submits.count; i++) {
      const struct drm_panthor_queue_submit *q =
         (const void *)(b + a->queue_submits.array + (size_t)i * a->queue_submits.stride);
      unsigned waits = 0, signals = 0;
      int r;

      if (q->queue_index >= ptf_groups[g - 1].queues || (q->stream_size & 7) ||
          (q->stream_size && (q->stream_addr & 63)))
         return -MK_EINVAL;
      if (q->stream_size) {
         /* The stream must lie in one mapping of the group's VM. */
         const struct ptf_map *mp = ptf_overlap(ptf_groups[g - 1].vm, q->stream_addr, 8);
         if (!mp || q->stream_addr + q->stream_size > mp->va + mp->size) {
            fprintf(stderr, "malikm-fake: g610: stream 0x%llx+%u is not mapped\n",
                    (unsigned long long)q->stream_addr, q->stream_size);
            return -MK_EINVAL;
         }
      }
      if ((r = ptf_syncs(b, &q->syncs, &waits, &signals)) != 0)
         return r;
      ptf_submits++;
      /* The stream ends in a cache flush, which moves LATEST_FLUSH_ID on. */
      if (ptf_flush_page)
         (*ptf_flush_page)++;
      if (ptf_submits <= 16 || (ptf_submits & 255) == 0)
         fprintf(stderr, "malikm-fake: submit %llu (g610) group %u queue %u stream=0x%llx size=%u "
                         "latest_flush=%u waits=%u signals=%u\n",
                 (unsigned long long)ptf_submits, g, q->queue_index,
                 (unsigned long long)q->stream_addr, q->stream_size, q->latest_flush, waits, signals);
   }
   return 0;
}

static int
ptf_heap_create(uint8_t *b)
{
   struct drm_panthor_tiler_heap_create *a = (void *)b;
   struct ptf_vm *vm = ptf_vm(a->vm_id);
   uint32_t i;

   /* panthor_heap.c's limits. */
   if (!vm || !a->initial_chunk_count || a->max_chunks < a->initial_chunk_count ||
       a->chunk_size < (128u << 10) || a->chunk_size > (8u << 20) ||
       (a->chunk_size & (a->chunk_size - 1)) || !a->target_in_flight)
      return -MK_EINVAL;
   for (i = 0; i < PTF_HEAPS && ptf_heaps[i].used; i++)
      ;
   if (i == PTF_HEAPS)
      return -MK_ENOMEM;
   /* The heap context and the first chunks are the kernel's, above the
    * user range of the VM. */
   uint64_t size = 4096 + (uint64_t)a->initial_chunk_count * a->chunk_size;
   void *cpu = VirtualAlloc(NULL, (SIZE_T)size, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
   if (!cpu)
      return -MK_ENOMEM;
   vm->kva = (vm->kva + a->chunk_size - 1) & ~((uint64_t)a->chunk_size - 1);
   ptf_heaps[i] = (struct ptf_heap){1, a->vm_id, cpu, vm->kva, size};
   a->handle = (a->vm_id << 16) | i;
   a->tiler_heap_ctx_gpu_va = vm->kva;
   a->first_heap_chunk_gpu_va = vm->kva + a->chunk_size;
   vm->kva += a->chunk_size + size;
   return 0;
}

static int
ptf_heap_destroy(uint32_t handle)
{
   uint32_t i = handle & 0xffff;
   if (i >= PTF_HEAPS || !ptf_heaps[i].used || ptf_heaps[i].vm != handle >> 16)
      return -MK_EINVAL;
   VirtualFree(ptf_heaps[i].cpu, 0, MEM_RELEASE);
   memset(&ptf_heaps[i], 0, sizeof(ptf_heaps[i]));
   return 0;
}

/* A wait with time left: poll, letting other threads in. */
static int
ptf_wait(uint8_t *b, uint32_t nr)
{
   const uint32_t *hs;
   const uint64_t *pts = NULL;
   uint32_t count, flags, *first;
   int64_t timeout;

   if (nr == MALIKM_NR_SYNCOBJ_WAIT) {
      struct drm_syncobj_wait *a = (void *)b;
      hs = (const uint32_t *)(b + a->handles);
      count = a->count_handles;
      flags = a->flags;
      timeout = a->timeout_nsec;
      first = &a->first_signaled;
   } else {
      struct drm_syncobj_timeline_wait *a = (void *)b;
      hs = (const uint32_t *)(b + a->handles);
      pts = (const uint64_t *)(b + a->points);
      count = a->count_handles;
      flags = a->flags;
      timeout = a->timeout_nsec;
      first = &a->first_signaled;
   }
   if (!count)
      return -MK_EINVAL;
   const ULONGLONG end = GetTickCount64() + (ULONGLONG)(timeout == MALIKM_TIMEOUT_INFINITE ? 0 :
                                                        (timeout + 999999) / 1000000);
   for (;;) {
      uint32_t ready = 0, f = UINT32_MAX;
      for (uint32_t i = 0; i < count; i++) {
         const struct ptf_so *o = ptf_so(hs[i]);
         if (!o)
            return -MK_EINVAL;
         /* WAIT_AVAILABLE: a fence for the point exists, which here is the
          * same as its being signalled. */
         if (ptf_so_ready(o, pts ? pts[i] : 0)) {
            ready++;
            if (f == UINT32_MAX)
               f = i;
         } else if (!(flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT) && !(pts && pts[i]) && !o->fence) {
            return -MK_EINVAL;   /* a binary syncobj nothing will signal, as on Linux */
         }
      }
      if ((flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_ALL) ? ready == count : ready > 0) {
         *first = f;
         return 0;
      }
      if (timeout == 0 || (timeout != MALIKM_TIMEOUT_INFINITE && GetTickCount64() >= end))
         return -MK_ETIME;
      ReleaseSRWLockExclusive(&fake_lock);
      Sleep(1);
      AcquireSRWLockExclusive(&fake_lock);
   }
}

static int
pt_fake_drm(uint32_t nr, uint8_t *b, uint32_t size)
{
   (void)size;
   switch (nr) {
   case MALIKM_NR_GET_CAP: {
      struct drm_get_cap *a = (void *)b;
      switch (a->capability) {
      case DRM_CAP_SYNCOBJ:
      case DRM_CAP_SYNCOBJ_TIMELINE:
         a->value = 1;
         return 0;
      case MALIKM_CAP_PANTHOR_KMD_VA:
         a->value = ptf_kmd_va();
         return 0;
      default:
         return -MK_EINVAL;
      }
   }
   case MALIKM_NR_PANTHOR_DEV_QUERY:
      return ptf_dev_query(b);
   case MALIKM_NR_PANTHOR_VM_CREATE: {
      struct drm_panthor_vm_create *a = (void *)b;
      uint32_t i;
      if (a->flags)
         return -MK_EINVAL;
      for (i = 0; i < PTF_VMS && ptf_vms[i].used; i++)
         ;
      if (i == PTF_VMS)
         return -MK_ENOMEM;
      /* 48-bit VA: user range at most the lower half, kernel objects above. */
      uint64_t end = a->user_va_range ? a->user_va_range : (1ull << 47);
      if (end > (1ull << 47))
         return -MK_EINVAL;
      ptf_vms[i] = (struct ptf_vm){1, end, (end + 0x1fffff) & ~0x1fffffull};
      a->id = i + 1;
      return 0;
   }
   case MALIKM_NR_PANTHOR_VM_DESTROY: {
      uint32_t id = ((struct drm_panthor_vm_destroy *)b)->id;
      if (!ptf_vm(id))
         return -MK_EINVAL;
      for (uint32_t i = 0; i < ptf_nmaps;)
         if (ptf_maps[i].vm == id)
            ptf_maps[i] = ptf_maps[--ptf_nmaps];
         else
            i++;
      memset(&ptf_vms[id - 1], 0, sizeof(ptf_vms[0]));
      return 0;
   }
   case MALIKM_NR_PANTHOR_VM_BIND:
      return ptf_vm_bind(b);
   case MALIKM_NR_PANTHOR_VM_GET_STATE: {
      struct drm_panthor_vm_get_state *a = (void *)b;
      if (!ptf_vm(a->vm_id))
         return -MK_EINVAL;
      a->state = DRM_PANTHOR_VM_STATE_USABLE;
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_CREATE: {
      struct drm_panthor_bo_create *a = (void *)b;
      uint64_t sz = (a->size + 4095) & ~4095ull;
      uint32_t h = 0;
      if (!sz || (a->flags & ~(uint32_t)(DRM_PANTHOR_BO_NO_MMAP | DRM_PANTHOR_BO_WB_MMAP)) ||
          (a->exclusive_vm_id && !ptf_vm(a->exclusive_vm_id)))
         return -MK_EINVAL;
      void *cpu = VirtualAlloc(NULL, (SIZE_T)sz, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
      if (!cpu)
         return -MK_ENOMEM;
      for (uint32_t i = 0; i < ptf_bo_cap && !h; i++)
         if (!ptf_bos[i].cpu)
            h = i + 1;
      if (!h) {
         uint32_t was = ptf_bo_cap;
         if (ptf_grow((void **)&ptf_bos, &ptf_bo_cap, sizeof(*ptf_bos))) {
            VirtualFree(cpu, 0, MEM_RELEASE);
            return -MK_ENOMEM;
         }
         h = was + 1;
      }
      ptf_bos[h - 1] = (struct ptf_bo){cpu, sz, a->flags};
      a->size = sz;
      a->handle = h;
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_MMAP_OFFSET: {
      struct drm_panthor_bo_mmap_offset *a = (void *)b;
      struct ptf_bo *bo = ptf_bo(a->handle);
      if (!bo || (bo->flags & DRM_PANTHOR_BO_NO_MMAP))
         return -MK_EINVAL;
      a->offset = MALIKM_MMAP_OFFSET(a->handle);
      return 0;
   }
   case MALIKM_NR_GEM_CLOSE: {
      uint32_t h = ((struct drm_gem_close *)b)->handle;
      struct ptf_bo *bo = ptf_bo(h);
      if (!bo)
         return -MK_EINVAL;
      for (uint32_t i = 0; i < ptf_nmaps; i++)
         if (ptf_maps[i].bo == h)
            fprintf(stderr, "malikm-fake: g610: BO %u closed while still mapped at 0x%llx\n", h,
                    (unsigned long long)ptf_maps[i].va);
      VirtualFree(bo->cpu, 0, MEM_RELEASE);
      bo->cpu = NULL;
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_CREATE: {
      struct drm_panthor_group_create *a = (void *)b;
      uint32_t i;
      if (!ptf_vm(a->vm_id) || !a->queues.count || a->queues.count > 8 ||
          a->queues.stride < sizeof(struct drm_panthor_queue_create) ||
          a->priority > PANTHOR_GROUP_PRIORITY_MEDIUM ||
          (a->compute_core_mask & ~0x50005ull) || (a->fragment_core_mask & ~0x50005ull) ||
          (a->tiler_core_mask & ~1ull))
         return -MK_EINVAL;
      for (uint32_t q = 0; q < a->queues.count; q++) {
         const struct drm_panthor_queue_create *qc =
            (const void *)(b + a->queues.array + (size_t)q * a->queues.stride);
         uint32_t rb = qc->ringbuf_size;
         if (rb < 4096 || rb > (64u << 20) || (rb & (rb - 1)))
            return -MK_EINVAL;
      }
      for (i = 0; i < PTF_GROUPS && ptf_groups[i].used; i++)
         ;
      if (i == PTF_GROUPS)
         return -MK_ENOMEM;
      ptf_groups[i] = (struct ptf_group){1, a->vm_id, a->queues.count};
      a->group_handle = i + 1;
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_DESTROY: {
      uint32_t g = ((struct drm_panthor_group_destroy *)b)->group_handle;
      if (!g || g > PTF_GROUPS || !ptf_groups[g - 1].used)
         return -MK_EINVAL;
      memset(&ptf_groups[g - 1], 0, sizeof(ptf_groups[0]));
      return 0;
   }
   case MALIKM_NR_PANTHOR_GROUP_SUBMIT:
      return ptf_group_submit(b);
   case MALIKM_NR_PANTHOR_GROUP_GET_STATE: {
      struct drm_panthor_group_get_state *a = (void *)b;
      if (!a->group_handle || a->group_handle > PTF_GROUPS || !ptf_groups[a->group_handle - 1].used)
         return -MK_EINVAL;
      a->state = 0;
      a->fatal_queues = 0;
      return 0;
   }
   case MALIKM_NR_PANTHOR_TILER_HEAP_CREATE:
      return ptf_heap_create(b);
   case MALIKM_NR_PANTHOR_TILER_HEAP_DESTROY:
      return ptf_heap_destroy(((struct drm_panthor_tiler_heap_destroy *)b)->handle);
   case MALIKM_NR_PANTHOR_BO_SET_LABEL: {
      struct drm_panthor_bo_set_label *a = (void *)b;
      if (!ptf_bo(a->handle))
         return -MK_EINVAL;
      if (fake_trace() && a->label)
         fprintf(stderr, "malikm-fake: g610: BO %u is \"%s\"\n", a->handle, (const char *)(b + a->label));
      return 0;
   }
   case MALIKM_NR_PANTHOR_SET_USER_MMIO_OFFSET: {
      uint64_t off = ((struct drm_panthor_set_user_mmio_offset *)b)->offset;
      if (off != DRM_PANTHOR_USER_MMIO_OFFSET_32BIT && off != DRM_PANTHOR_USER_MMIO_OFFSET_64BIT)
         return -MK_EINVAL;
      ptf_mmio_offset = off;
      return 0;
   }
   case MALIKM_NR_PANTHOR_BO_SYNC: {
      struct drm_panthor_bo_sync *a = (void *)b;
      if (a->ops.count && a->ops.stride < sizeof(struct drm_panthor_bo_sync_op))
         return -MK_EINVAL;
      for (uint32_t i = 0; i < a->ops.count; i++) {
         const struct drm_panthor_bo_sync_op *op = (const void *)(b + a->ops.array + (size_t)i * a->ops.stride);
         const struct ptf_bo *bo = ptf_bo(op->handle);
         if (!bo || op->type > DRM_PANTHOR_BO_SYNC_CPU_CACHE_FLUSH_AND_INVALIDATE ||
             op->offset + op->size > bo->size)
            return -MK_EINVAL;
      }
      return 0;   /* ordinary memory: nothing to clean */
   }
   case MALIKM_NR_PANTHOR_BO_QUERY_INFO: {
      struct drm_panthor_bo_query_info *a = (void *)b;
      const struct ptf_bo *bo = ptf_bo(a->handle);
      if (!bo)
         return -MK_EINVAL;
      a->extra_flags = 0;
      a->create_flags = bo->flags;
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_CREATE: {
      struct drm_syncobj_create *a = (void *)b;
      return ptf_so_new((a->flags & DRM_SYNCOBJ_CREATE_SIGNALED) != 0, &a->handle);
   }
   case MALIKM_NR_SYNCOBJ_DESTROY: {
      struct ptf_so *o = ptf_so(((struct drm_syncobj_destroy *)b)->handle);
      if (!o)
         return -MK_EINVAL;
      memset(o, 0, sizeof(*o));
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_RESET:
   case MALIKM_NR_SYNCOBJ_SIGNAL: {
      struct drm_syncobj_array *a = (void *)b;
      const uint32_t *hs = (const uint32_t *)(b + a->handles);
      for (uint32_t i = 0; i < a->count_handles; i++)
         if (!ptf_so(hs[i]))
            return -MK_EINVAL;
      for (uint32_t i = 0; i < a->count_handles; i++) {
         struct ptf_so *o = ptf_so(hs[i]);
         if (nr == MALIKM_NR_SYNCOBJ_SIGNAL)
            o->fence = 1;
         else
            o->fence = 0, o->value = 0;
      }
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_TIMELINE_SIGNAL:
   case MALIKM_NR_SYNCOBJ_QUERY: {
      struct drm_syncobj_timeline_array *a = (void *)b;
      const uint32_t *hs = (const uint32_t *)(b + a->handles);
      uint64_t *pts = (uint64_t *)(b + a->points);
      for (uint32_t i = 0; i < a->count_handles; i++) {
         struct ptf_so *o = ptf_so(hs[i]);
         if (!o)
            return -MK_EINVAL;
         if (nr == MALIKM_NR_SYNCOBJ_QUERY)
            pts[i] = o->value;
         else
            ptf_so_signal(o, pts[i]);
      }
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_TRANSFER: {
      struct drm_syncobj_transfer *a = (void *)b;
      struct ptf_so *src = ptf_so(a->src_handle), *dst = ptf_so(a->dst_handle);
      if (!src || !dst)
         return -MK_EINVAL;
      /* The source fence must exist; it is complete if it does. */
      if (!ptf_so_ready(src, a->src_point) && !(a->flags & DRM_SYNCOBJ_WAIT_FLAGS_WAIT_FOR_SUBMIT))
         return -MK_EINVAL;
      ptf_so_signal(dst, a->dst_point);
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_WAIT:
   case MALIKM_NR_SYNCOBJ_TIMELINE_WAIT:
      return ptf_wait(b, nr);
   case MALIKM_NR_SYNCOBJ_EXPORT_SEQ: {
      MALIKM_SYNCOBJ_SEQ *q = (void *)b;
      const struct ptf_so *o = ptf_so(q->Handle);
      if (!o || !o->fence)
         return -MK_EINVAL;   /* no fence to export, as on Linux */
      q->Seq = 0;              /* and it is complete */
      return 0;
   }
   case MALIKM_NR_SYNCOBJ_IMPORT_SEQ: {
      struct ptf_so *o = ptf_so(((MALIKM_SYNCOBJ_SEQ *)b)->Handle);
      if (!o)
         return -MK_EINVAL;
      o->fence = 1;
      return 0;
   }
   default:
      return -MK_ENOSYS;
   }
}

/* IOCTL_MALIKM_MAP on the emulated G610: a BO's memory, or the user MMIO
 * page (offset 0, see MALIKM_MMAP_USER_MMIO) whose first word is
 * LATEST_FLUSH_ID. */
static int
pt_fake_map(MALIKM_MAP *m)
{
   if (MALIKM_MMAP_HANDLE(m->Offset) == 0) {
      if (m->Offset != MALIKM_MMAP_USER_MMIO || m->Size > 4096)
         return -MK_EINVAL;
      if (!ptf_flush_page) {
         ptf_flush_page = VirtualAlloc(NULL, 4096, MEM_RESERVE | MEM_COMMIT, PAGE_READWRITE);
         if (!ptf_flush_page)
            return -MK_ENOMEM;
      }
      m->Address = (uint64_t)(uintptr_t)ptf_flush_page;
      return 0;
   }
   struct ptf_bo *bo = ptf_bo(MALIKM_MMAP_HANDLE(m->Offset));
   if (!bo || (bo->flags & DRM_PANTHOR_BO_NO_MMAP) || m->Size > bo->size)
      return -MK_EINVAL;
   m->Address = (uint64_t)(uintptr_t)bo->cpu;
   return 0;
}
