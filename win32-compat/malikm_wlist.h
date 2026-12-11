/* SPDX-License-Identifier: GPL-2.0 */
/*
 * The allocation list of one render (win32-compat/malikm_drm.c, wsubmit),
 * kept free of Windows calls so that tests/wlist-host can build it, check
 * it and time it on the host.
 *
 * The includer provides D3DKMT_HANDLE and D3DDDI_ALLOCATIONLIST (the WDK's
 * d3dukmdt.h and d3dumddi.h in the shim, stand-ins of the same layout in
 * the host test).
 */
#ifndef MALIKM_WLIST_H
#define MALIKM_WLIST_H

#include <stdint.h>
#include <string.h>

struct wbo {
   D3DKMT_HANDLE h;
   uint64_t size, va;
   void *cpu;
   uint64_t listed;     /* submit that last put it in the allocation list */
   uint64_t used;       /* wseq of the last submission that named it; 0 none */
   /* The allocation of a runtime resource (a shared resource, created here
    * or opened from another process): the runtime resource and the runtime
    * device it belongs to. Such an allocation is given back through the
    * resource (malikm_shared_destroy), never by handle at GEM_CLOSE. */
   void *rt_resource;
   void *rt_device;
   /* Given back already, while Panfrost still holds the BO: kept out of
    * every allocation list until its GEM_CLOSE. */
   int released;
   /* A primary Panfrost renders into (malikm_primary_begin_create). Listed
    * only in the submissions that name it: a job that does not draw to a
    * primary has no business holding a reference on one the display is
    * flipping to or from. */
   int primary;
   /* The BO of a decoder output texture (malikm_vdec_mark): exportable, so
    * that Panfrost keeps this BO for the texture and does not cache it. */
   int vdec;
   /* Opened from another process (a surface the compositor reads). */
   int opened;
   /* The surface a window's blt present is copied into and maliwddm blts
    * from (malikm_present_begin_create): exportable, like vdec, so that
    * Panfrost marks it shared and neither caches nor replaces its BO. */
   int present;
   /* In Panfrost's BO cache: the last MADVISE said DONTNEED and no
    * WILLNEED has come since (panfrost_bo_cache_put, _fetch). No job
    * submitted from now on touches it until it is taken out again. */
   int cached;
};

/* The chains of one render. */
struct wchain {
   uint64_t jc;
   unsigned slot;               /* 0 fragment, 1 vertex/tiler/compute */
   const uint32_t *bos;
   uint32_t n;
   unsigned overlap;            /* Panfrost marked it (MALIKM_JD_REQ_OVERLAP): JobOverlap */
};

#define WLIST_SHARED 4

struct wlist_result {
   uint32_t named;              /* entries for the BOs the chains name */
   uint32_t listed;             /* all entries */
   uint32_t shared_named;       /* named runtime resources */
   D3DKMT_HANDLE shared[WLIST_SHARED];  /* the first of them */
   uint32_t cached_left_out;    /* live BOs left out because they are in Panfrost's cache */
   uint32_t no_room;            /* live BOs left out because the list was full */
};

#define WLIST_ENOENT (-1)       /* a chain names a BO that does not exist */
#define WLIST_E2BIG  (-2)       /* the named BOs alone do not fit */

static inline struct wbo *
wlist_bo(struct wbo *bos, uint32_t cap, uint32_t h)
{
   return h && h <= cap && bos[h - 1].h ? &bos[h - 1] : NULL;
}

/*
 * The allocation list of one render with these chains: first every BO the
 * chains name, once each; then every other live BO, for residency (see
 * wsubmit for why), except:
 *   - BOs given back already (released),
 *   - primaries and runtime resources (pipe resources, named by every job
 *     that uses them),
 *   - with skip_cached, BOs in Panfrost's BO cache. A cached BO is free:
 *     Panfrost puts a BO there only when nothing holds it, and takes it
 *     out (MADVISE WILLNEED) before it is used again, so no job submitted
 *     while it is there touches it. On Linux the kernel may even purge it
 *     and unmap it from the GPU. A job submitted before it went in listed
 *     it then and keeps it referenced until that job is done.
 * A named BO is always listed, cached or not.
 *
 * mark must differ from every earlier call's (the caller counts). Returns
 * the number of entries, WLIST_ENOENT or WLIST_E2BIG.
 */
static inline int
wlist_build(struct wbo *bos, uint32_t cap, const struct wchain *c, unsigned chains,
            uint64_t mark, int skip_cached, int open_read,
            D3DDDI_ALLOCATIONLIST *out, uint32_t out_size, struct wlist_result *r)
{
   uint32_t n = 0;

   memset(r, 0, sizeof(*r));
   for (unsigned k = 0; k < chains; k++) {
      for (uint32_t i = 0; i < c[k].n; i++) {
         struct wbo *bo = wlist_bo(bos, cap, c[k].bos[i]);
         if (!bo)
            return WLIST_ENOENT;
         if (bo->listed == mark || bo->released)
            continue;
         if (n == out_size)
            return WLIST_E2BIG;
         bo->listed = mark;
         if (bo->rt_resource) {
            if (r->shared_named < WLIST_SHARED)
               r->shared[r->shared_named] = bo->h;
            r->shared_named++;
         }
         memset(&out[n], 0, sizeof(out[n]));
         out[n].hAllocation = bo->h;
         /* Written, except a surface opened from another process. */
         out[n].WriteOperation = !(bo->opened && open_read);
         n++;
      }
   }
   r->named = n;
   /* Counted in locals: r may alias the list's words for the compiler. */
   uint32_t cached_left_out = 0, no_room = 0;
   for (uint32_t i = 0; i < cap; i++) {
      struct wbo *bo = &bos[i];
      if (!bo->h || bo->released || bo->primary || bo->rt_resource || bo->listed == mark)
         continue;
      if (skip_cached && bo->cached) {
         cached_left_out++;
         continue;
      }
      if (n == out_size) {
         no_room++;
         continue;
      }
      bo->listed = mark;
      memset(&out[n], 0, sizeof(out[n]));
      out[n].hAllocation = bo->h;
      out[n].WriteOperation = 1;
      n++;
   }
   r->cached_left_out = cached_left_out;
   r->no_room = no_room;
   r->listed = n;
   return (int)n;
}

#endif
