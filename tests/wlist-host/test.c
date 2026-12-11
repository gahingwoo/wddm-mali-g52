// SPDX-License-Identifier: GPL-2.0
/*
 * win32-compat/malikm_wlist.h: the allocation list of one render.
 *
 *  1. With UmdSkipCachedBos off, wlist_build gives the same list, entry for
 *     entry, as the loop wsubmit had before it (old_build below, copied
 *     from it), on random BO tables.
 *  2. With it on: every BO a chain names is listed once, cached or not;
 *     every other live BO that is not cached, released, a primary or a
 *     runtime resource is listed; no cached BO is listed unless named.
 *  3. A simulated Panfrost (BO cache with DONTNEED/WILLNEED, batches that
 *     name some BOs and touch other live ones without naming them, as the
 *     PE faults of 2026-10-17 showed Mesa does) and a VidMm that keeps an
 *     allocation only while a render in flight lists it: no job ever
 *     touches a BO that its own render does not list.
 *  4. `bench`: CPU time of one list, old loop against the new one, at
 *     DWM's numbers (2026-11-23: 220 to 240 BOs a render).
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>
#include <string.h>
#include <time.h>

/* The WDK's types, same layout (d3dukmdt.h, d3dumddi.h). */
typedef uint32_t D3DKMT_HANDLE;
typedef struct _D3DDDI_ALLOCATIONLIST {
    D3DKMT_HANDLE hAllocation;
    union {
        struct {
            unsigned WriteOperation : 1;
            unsigned DoNotRetireInstance : 1;
            unsigned OfferPriority : 3;
            unsigned Reserved : 27;
        };
        unsigned Value;
    };
} D3DDDI_ALLOCATIONLIST;

#include "../../win32-compat/malikm_wlist.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            if (fails < 40) {                                                  \
                printf("FAIL %s:%d: ", __FILE__, __LINE__);                    \
                printf(__VA_ARGS__);                                           \
                printf("\n");                                                  \
            }                                                                  \
        }                                                                      \
    } while (0)

/* ---- the loop wsubmit had before wlist_build (malikm_drm.c, e81e81d) ---- */

static int old_build(struct wbo *wbo, uint32_t wbo_cap, const struct wchain *c, unsigned chains,
                     uint64_t mark, int open_read_on, D3DDDI_ALLOCATIONLIST *walloc,
                     uint32_t walloc_size, uint32_t *named_out)
{
    uint32_t n = 0;
    for (unsigned k = 0; k < chains; k++) {
        for (uint32_t i = 0; i < c[k].n; i++) {
            struct wbo *bo = wlist_bo(wbo, wbo_cap, c[k].bos[i]);
            if (!bo)
                return WLIST_ENOENT;
            if (bo->listed == mark || bo->released)
                continue;
            if (n == walloc_size)
                return WLIST_E2BIG;
            bo->listed = mark;
            memset(&walloc[n], 0, sizeof(walloc[n]));
            walloc[n].hAllocation = bo->h;
            walloc[n].WriteOperation = !(bo->opened && open_read_on);
            n++;
        }
    }
    *named_out = n;
    for (uint32_t i = 0; i < wbo_cap && n < walloc_size; i++) {
        struct wbo *bo = &wbo[i];
        if (!bo->h || bo->released || bo->primary || bo->rt_resource || bo->listed == mark)
            continue;
        bo->listed = mark;
        memset(&walloc[n], 0, sizeof(walloc[n]));
        walloc[n].hAllocation = bo->h;
        walloc[n].WriteOperation = 1;
        n++;
    }
    return (int)n;
}

/* ---- random tables ---- */

static uint64_t rng = 0x9e3779b97f4a7c15ull;
static uint32_t rnd(uint32_t n)
{
    rng ^= rng << 13;
    rng ^= rng >> 7;
    rng ^= rng << 17;
    return n ? (uint32_t)(rng % n) : 0;
}

static int dummy_rt;

/* cap slots, about live of them in use; the allocation handle of slot i
 * is 0x1000 + i, so an entry says which slot it is. */
static void fill_table(struct wbo *t, uint32_t cap, uint32_t live, unsigned cached_pct)
{
    memset(t, 0, cap * sizeof(*t));
    for (uint32_t i = 0; i < cap; i++) {
        if (rnd(cap) >= live)
            continue;
        t[i].h = 0x1000 + i;
        t[i].size = 65536;
        t[i].va = 0x2000000ull + (uint64_t)i * 65536;
        uint32_t r = rnd(100);
        if (r < 3)
            t[i].released = 1;
        else if (r < 5)
            t[i].primary = 1, t[i].rt_resource = &dummy_rt;
        else if (r < 9)
            t[i].rt_resource = &dummy_rt, t[i].opened = rnd(2);
        t[i].cached = rnd(100) < cached_pct;
    }
}

/* n handles of live (or, now and then, released or unknown) BOs. */
static uint32_t pick_named(const struct wbo *t, uint32_t cap, uint32_t *out, uint32_t want, int allow_bad)
{
    uint32_t n = 0;
    for (uint32_t tries = 0; n < want && tries < want * 50; tries++) {
        uint32_t i = rnd(cap);
        if (!t[i].h && !(allow_bad && rnd(1000) == 0))
            continue;
        out[n++] = i + 1;       /* possibly twice: Panfrost does not, the list must cope */
    }
    return n;
}

/* ---- 1 and 2 ---- */

static void test_lists(void)
{
    enum { CAP = 512, SIZE = 256 };
    static struct wbo a[CAP], b[CAP];
    static D3DDDI_ALLOCATIONLIST la[SIZE], lb[SIZE];
    uint32_t na[64], nb[64];
    uint64_t mark = 0;
    unsigned same = 0, enoent = 0, e2big = 0, full = 0;

    for (int round = 0; round < 4000; round++) {
        uint32_t live = 20 + rnd(CAP - 20);
        unsigned cached_pct = rnd(4) * 20;
        fill_table(a, CAP, live, cached_pct);
        struct wchain c[2] = {
            {0x1000, 1, na, pick_named(a, CAP, na, rnd(64), 1), 0},
            {0x2000, 0, nb, pick_named(a, CAP, nb, rnd(64), 1), 0},
        };
        unsigned chains = 1 + rnd(2);
        uint32_t size = rnd(8) == 0 ? 1 + rnd(48) : SIZE;   /* sometimes a tiny list */
        int open_read_on = rnd(2);
        struct wlist_result r;
        uint32_t old_named = 0;

        /* 1: skip off, against the old loop on a copy of the table. */
        memcpy(b, a, sizeof(a));
        mark++;
        int o = old_build(b, CAP, c, chains, mark, open_read_on, lb, size, &old_named);
        int w = wlist_build(a, CAP, c, chains, mark, 0, open_read_on, la, size, &r);
        CHECK(o == w, "round %d: old %d entries, new %d", round, o, w);
        if (o == w && o >= 0) {
            CHECK(memcmp(la, lb, (size_t)o * sizeof(la[0])) == 0, "round %d: lists differ", round);
            CHECK(r.named == old_named, "round %d: named %u, old %u", round, r.named, old_named);
            CHECK(r.cached_left_out == 0, "round %d: skip off left out %u", round, r.cached_left_out);
            same++;
            if (r.no_room)
                full++;
        }
        if (w == WLIST_ENOENT)
            enoent++;
        if (w == WLIST_E2BIG)
            e2big++;
        if (w < 0)
            continue;

        /* 2: skip on, on a fresh copy. */
        memcpy(b, a, sizeof(a));
        for (uint32_t i = 0; i < CAP; i++)
            b[i].listed = 0;
        mark++;
        w = wlist_build(b, CAP, c, chains, mark, 1, open_read_on, la, size, &r);
        CHECK(w >= 0, "round %d: skip on failed %d", round, w);
        if (w < 0)
            continue;
        static uint32_t seen[CAP];
        memset(seen, 0, sizeof(seen));
        for (int e = 0; e < w; e++) {
            uint32_t slot = la[e].hAllocation - 0x1000;
            CHECK(slot < CAP && b[slot].h == la[e].hAllocation, "round %d: entry %d not a BO", round, e);
            if (slot >= CAP)
                continue;
            seen[slot]++;
            CHECK(!b[slot].released, "round %d: released BO listed", round);
        }
        int is_named[CAP] = {0};
        for (unsigned k = 0; k < chains; k++)
            for (uint32_t i = 0; i < c[k].n; i++)
                is_named[c[k].bos[i] - 1] = 1;
        uint32_t want_fill = 0, cached = 0;
        for (uint32_t i = 0; i < CAP; i++) {
            CHECK(seen[i] <= 1, "round %d: slot %u listed %u times", round, i, seen[i]);
            if (!b[i].h || b[i].released)
                continue;
            if (is_named[i]) {
                CHECK(seen[i] == 1, "round %d: named slot %u (cached %d) not listed", round, i, b[i].cached);
                continue;
            }
            if (b[i].primary || b[i].rt_resource) {
                CHECK(seen[i] == 0, "round %d: unnamed runtime resource %u listed", round, i);
                continue;
            }
            if (b[i].cached) {
                CHECK(seen[i] == 0, "round %d: unnamed cached slot %u listed", round, i);
                cached++;
                continue;
            }
            want_fill++;
            if (!r.no_room)
                CHECK(seen[i] == 1, "round %d: live slot %u not listed", round, i);
        }
        CHECK(r.cached_left_out == cached, "round %d: %u cached left out, %u counted", round,
              r.cached_left_out, cached);
        CHECK(r.listed == r.named + want_fill - r.no_room, "round %d: %u listed, %u named %u fill %u no room",
              round, r.listed, r.named, want_fill, r.no_room);
        /* Named first. */
        for (uint32_t e = 0; e < r.named; e++)
            CHECK(is_named[la[e].hAllocation - 0x1000], "round %d: entry %u of the named part is not named",
                  round, e);
    }
    printf("lists: %u rounds equal to the old loop (%u with no room left), %u ENOENT, %u E2BIG\n",
           same, full, enoent, e2big);
    CHECK(same > 3000 && enoent > 0 && e2big > 0 && full > 0, "coverage: %u %u %u %u", same, enoent,
          e2big, full);
}

/* ---- 3: Panfrost's BO cache against a VidMm that evicts what no render
 * in flight lists ---- */

enum { SCAP = 384, SSIZE = 256, INFLIGHT = 3 };

struct sim_bo {
    int alive;          /* created, not closed */
    int refs;           /* Panfrost's references (batches, resources) */
    int in_cache;       /* panfrost_bo_cache_put'd */
    int resource;       /* held by a long-lived resource (texture, buffer) */
};

static void test_sim(int skip)
{
    static struct wbo t[SCAP];
    static struct sim_bo s[SCAP];
    static D3DDDI_ALLOCATIONLIST list[SSIZE];
    /* What the renders in flight list: VidMm keeps those, and only those
     * (WDDM 1.3: anything else may be paged out and unmapped). */
    static uint8_t inflight[INFLIGHT][SCAP];
    uint64_t mark = 0;
    unsigned jobs = 0, touched_unnamed = 0, cached_skipped = 0, entries = 0, violations = 0;
    unsigned no_room_misses = 0;

    memset(t, 0, sizeof(t));
    memset(s, 0, sizeof(s));
    memset(inflight, 0, sizeof(inflight));

    for (int step = 0; step < 20000; step++) {
        uint32_t op = rnd(100), alive = 0;
        for (uint32_t i = 0; i < SCAP; i++)
            alive += s[i].alive;
        if (op < 30 && alive < 260) {
            /* panfrost_bo_create: from the cache (WILLNEED) or new. */
            uint32_t got = SCAP;
            for (uint32_t i = 0; i < SCAP && got == SCAP; i++) {
                uint32_t k = (i + rnd(SCAP)) % SCAP;
                if (s[k].alive && s[k].in_cache)
                    got = k;
            }
            if (got != SCAP && rnd(3)) {
                s[got].in_cache = 0;
                t[got].cached = 0;          /* MADVISE WILLNEED */
            } else {
                got = SCAP;
                for (uint32_t i = 0; i < SCAP && got == SCAP; i++)
                    if (!s[i].alive)
                        got = i;
                if (got == SCAP)
                    continue;
                memset(&t[got], 0, sizeof(t[got]));
                t[got].h = 0x1000 + got;
                s[got] = (struct sim_bo){1, 0, 0, 0};
            }
            s[got].refs = 1;
            s[got].resource = rnd(3) == 0;
        } else if (op < 30) {
            continue;
        } else if (op < 55) {
            /* A reference dropped: into the cache (DONTNEED) at zero. */
            uint32_t k = rnd(SCAP);
            if (s[k].alive && !s[k].in_cache && s[k].refs > 0 && !s[k].resource) {
                if (--s[k].refs == 0) {
                    s[k].in_cache = 1;
                    t[k].cached = 1;        /* MADVISE DONTNEED */
                }
            }
        } else if (op < 65) {
            /* A stale cached BO freed (GEM_CLOSE): the shim defers the
             * destroy until idle; here it simply leaves the table once no
             * render in flight lists it. */
            uint32_t k = rnd(SCAP);
            int busy = 0;
            for (int f = 0; f < INFLIGHT; f++)
                busy |= inflight[f][k];
            if (s[k].alive && s[k].in_cache && !busy) {
                s[k].alive = 0;
                memset(&t[k], 0, sizeof(t[k]));
            }
        } else {
            /* A batch: names some BOs it holds, and touches up to two
             * other live BOs it does not name (Mesa relies on Linux
             * mapping every BO). Neither can be in the cache: a batch
             * holds a reference on what it names, and nothing reaches a
             * cached BO before it is taken out again. */
            uint32_t named[24], nn = 0, touch[2], nt = 0;
            for (uint32_t tries = 0; tries < 200 && nn < 1 + rnd(24); tries++) {
                uint32_t k = rnd(SCAP);
                if (s[k].alive && !s[k].in_cache)
                    named[nn++] = k + 1;
            }
            for (uint32_t tries = 0; tries < 200 && nt < rnd(3); tries++) {
                uint32_t k = rnd(SCAP);
                if (s[k].alive && !s[k].in_cache)
                    touch[nt++] = k;
            }
            struct wchain c = {0x1000, 1, named, nn, 0};
            struct wlist_result r;
            int n = wlist_build(t, SCAP, &c, 1, ++mark, skip, 1, list, SSIZE, &r);
            CHECK(n >= 0, "sim: build failed %d", n);
            if (n < 0)
                continue;
            jobs++;
            entries += (unsigned)n;
            cached_skipped += r.cached_left_out;
            /* The oldest render completes; this one takes its place. */
            uint8_t *mine = inflight[jobs % INFLIGHT];
            memset(mine, 0, SCAP);
            for (int e = 0; e < n; e++)
                mine[list[e].hAllocation - 0x1000] = 1;
            /* Every BO the job touches is in its own list. */
            for (uint32_t i = 0; i < nn; i++)
                if (!mine[named[i] - 1])
                    violations++;
            for (uint32_t i = 0; i < nt; i++) {
                touched_unnamed++;
                if (!mine[touch[i]]) {
                    if (r.no_room)
                        no_room_misses++;       /* the list was full: counted, not hidden */
                    else
                        violations++;
                }
            }
        }
    }
    CHECK(violations == 0, "sim (skip %d): %u touches of an unlisted BO", skip, violations);
    CHECK(jobs > 5000 && touched_unnamed > 1000, "sim (skip %d): %u jobs, %u unnamed touches", skip, jobs,
          touched_unnamed);
    if (skip)
        CHECK(cached_skipped > 0, "sim: nothing was ever in the cache");
    printf("sim (UmdSkipCachedBos %d): %u jobs, %.1f entries each, %.1f cached left out each,"
           " %u unnamed touches, %u of an unlisted BO, %u missed because the list was full\n",
           skip, jobs, (double)entries / jobs, (double)cached_skipped / jobs, touched_unnamed, violations,
           no_room_misses);
}

/* ---- 4: bench ---- */

static double now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec * 1e9 + ts.tv_nsec;
}

static void bench(void)
{
    enum { CAP = 512, SIZE = 256, ITERS = 4000 };
    static struct wbo t[CAP];
    static D3DDDI_ALLOCATIONLIST list[SIZE];
    uint32_t na[40], nb[40];
    uint64_t mark = 0;
    volatile int sink = 0;

    printf("bench: %u slots, 240 live BOs (8%% runtime resources), two chains naming 30 each,"
           " ns per list and entries\n", CAP);
    for (unsigned pct = 0; pct <= 60; pct += 20) {
        /* exactly 240 live */
        memset(t, 0, sizeof(t));
        for (uint32_t i = 0, live = 0; i < CAP && live < 240; i++) {
            if (rnd(2))
                continue;
            t[i].h = 0x1000 + i;
            t[i].rt_resource = rnd(100) < 8 ? &dummy_rt : NULL;
            t[i].cached = !t[i].rt_resource && rnd(100) < pct;
            live++;
        }
        uint32_t n1 = 0, n2 = 0;
        for (uint32_t tries = 0; n1 < 30 && tries < 10000; tries++) {
            uint32_t k = rnd(CAP);
            if (t[k].h && !t[k].cached)
                na[n1++] = k + 1;
        }
        for (uint32_t tries = 0; n2 < 30 && tries < 10000; tries++) {
            uint32_t k = rnd(CAP);
            if (t[k].h && !t[k].cached)
                nb[n2++] = k + 1;
        }
        struct wchain c[2] = {{1, 1, na, n1, 0}, {2, 0, nb, n2, 0}};
        struct wlist_result r;
        uint32_t named;
        int n_old = 0, n_off = 0, n_on = 0;

        /* The least of 25 runs of 4000 lists each: the host is shared. */
        double best[3] = {1e30, 1e30, 1e30};
        for (int rep = 0; rep < 25; rep++) {
            double t0 = now_ns();
            for (int i = 0; i < ITERS; i++)
                sink += n_old = old_build(t, CAP, c, 2, ++mark, 1, list, SIZE, &named);
            double t1 = now_ns();
            for (int i = 0; i < ITERS; i++)
                sink += n_off = wlist_build(t, CAP, c, 2, ++mark, 0, 1, list, SIZE, &r);
            double t2 = now_ns();
            for (int i = 0; i < ITERS; i++)
                sink += n_on = wlist_build(t, CAP, c, 2, ++mark, 1, 1, list, SIZE, &r);
            double t3 = now_ns();
            best[0] = t1 - t0 < best[0] ? t1 - t0 : best[0];
            best[1] = t2 - t1 < best[1] ? t2 - t1 : best[1];
            best[2] = t3 - t2 < best[2] ? t3 - t2 : best[2];
        }
        printf("  %2u%% of the plain BOs cached: old loop %6.0f ns %3d entries | skip off %6.0f ns %3d |"
               " skip on %6.0f ns %3d entries\n",
               pct, best[0] / ITERS, n_old, best[1] / ITERS, n_off, best[2] / ITERS, n_on);
    }
    (void)sink;
}

int main(int argc, char **argv)
{
    if (argc > 1 && !strcmp(argv[1], "bench")) {
        bench();
        return 0;
    }
    test_lists();
    test_sim(0);
    test_sim(1);
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
