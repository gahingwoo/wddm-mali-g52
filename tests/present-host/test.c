// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/present_calc.h: when a window's blt present is done in
 * place, and a model of the protocol command.c builds on it (PresentPlan at
 * DxgkDdiPresent, DoPresentPinned at SubmitCommand, MwPresentForgetLocked
 * when pages go): GPU copy surfaces and staging surfaces hold frame numbers,
 * the GPU copy writes through the pairing, and after every present the
 * staging surface must hold the frame presented, never another window's.
 */
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/present_calc.h"

static int fails, checks;

#define CHECK(cond, ...)                                                       \
    do {                                                                       \
        checks++;                                                              \
        if (!(cond)) {                                                         \
            fails++;                                                           \
            printf("FAIL %s:%d: ", __FILE__, __LINE__);                        \
            printf(__VA_ARGS__);                                               \
            printf("\n");                                                      \
        }                                                                      \
    } while (0)

/* ---- the decisions ---- */

static MWP_SURF gpucopy(unsigned w, unsigned h, unsigned pitch)
{
    MWP_SURF s = { MWP_ALLOC_CACHED, w, h, pitch, MwPresentFramePages(pitch, h) + 1 };
    return s;
}

static MWP_SURF staging(unsigned w, unsigned h)
{
    MWP_SURF s = { MWP_ALLOC_CACHED | MWP_ALLOC_CPU, w, h, w * 4, MwPresentFramePages(w * 4, h) };
    return s;
}

static void decisions(void)
{
    MWP_SURF s = gpucopy(2560, 1440, 10240), d = staging(2560, 1440);
    unsigned dp = d.Pages;
    MWP_SURF x;

    CHECK(MwPresentFramePages(10240, 1440) == 3600, "1440p is 3600 pages, got %u",
          MwPresentFramePages(10240, 1440));
    CHECK(MwPresentFramePages(4 * 100, 3) == 1, "a small frame is one page");
    CHECK(MwPresentFramePages(4096, 1) == 1 && MwPresentFramePages(4097, 1) == 2, "page rounding");

    CHECK(MwPresentFits(1, 1, 0, &s, &d, dp, 0, 0, 0, 0) == MWP_WHY_OK, "1440p fits");
    CHECK(MwPresentFits(0, 1, 0, &s, &d, dp, 0, 0, 0, 0) == MWP_WHY_OFF, "setting off");
    CHECK(MwPresentFits(1, 0, 0, &s, &d, dp, 0, 0, 0, 0) == MWP_WHY_KIND, "a fill");
    CHECK(MwPresentFits(1, 1, 90, &s, &d, dp, 0, 0, 0, 0) == MWP_WHY_KIND, "turned");
    CHECK(MwPresentFits(1, 1, 0, NULL, &d, dp, 0, 0, 0, 0) == MWP_WHY_SRC, "no source");
    CHECK(MwPresentFits(1, 1, 0, &s, NULL, dp, 0, 0, 0, 0) == MWP_WHY_DST, "no destination");
    /* Only the UMD's GPU copy surface into dxgkrnl's staging surface. */
    x = d;
    CHECK(MwPresentFits(1, 1, 0, &x, &d, dp, 0, 0, 0, 0) == MWP_WHY_SRC, "a staging surface as source");
    x = s;
    x.Flags = 0;
    CHECK(MwPresentFits(1, 1, 0, &x, &d, dp, 0, 0, 0, 0) == MWP_WHY_SRC, "write-combined source (read-back path)");
    x = s;
    x.Flags |= MWP_ALLOC_PRIMARY;
    CHECK(MwPresentFits(1, 1, 0, &x, &d, dp, 0, 0, 0, 0) == MWP_WHY_SRC, "a primary source");
    x = d;
    x.Flags = MWP_ALLOC_PRIMARY;
    CHECK(MwPresentFits(1, 1, 0, &s, &x, dp, 0, 0, 0, 0) == MWP_WHY_DST, "into a primary");
    x = d;
    x.Flags = MWP_ALLOC_CACHED;
    CHECK(MwPresentFits(1, 1, 0, &s, &x, dp, 0, 0, 0, 0) == MWP_WHY_DST, "into another GPU copy surface");
    x = d;
    x.Flags |= MWP_ALLOC_PRIMARY;
    CHECK(MwPresentFits(1, 1, 0, &s, &x, dp, 0, 0, 0, 0) == MWP_WHY_DST, "into a CPU primary");
    /* Geometry. */
    x = staging(2576, 1440);
    CHECK(MwPresentFits(1, 1, 0, &s, &x, x.Pages, 0, 0, 0, 0) == MWP_WHY_SIZE, "a wider staging surface");
    x = staging(2560, 1600);
    CHECK(MwPresentFits(1, 1, 0, &s, &x, x.Pages, 0, 0, 0, 0) == MWP_WHY_SIZE, "a taller staging surface");
    {
        /* 1366 wide: the UMD pads the pitch to 64 bytes (5504), dxgkrnl's
         * is 4 * 1366 = 5464. */
        MWP_SURF a = gpucopy(1366, 768, 5504), b = staging(1366, 768);
        CHECK(MwPresentFits(1, 1, 0, &a, &b, b.Pages, 0, 0, 0, 0) == MWP_WHY_SIZE, "pitches differ");
        /* maliwddm gives the staging surface the same padded pitch. */
        CHECK(MwPresentPitch(1366) == 5504 && MwPresentPitch(1360) == 5440 && MwPresentPitch(2560) == 10240 &&
              MwPresentPitch(1) == 64 && MwPresentPitch(0) == 0, "padded pitches");
        b.Pitch = MwPresentPitch(1366);
        b.Pages = MwPresentFramePages(b.Pitch, 768);
        CHECK(MwPresentFits(1, 1, 0, &a, &b, b.Pages, 0, 0, 0, 0) == MWP_WHY_OK, "1366 wide fits, padded");
        a = gpucopy(1360, 768, 5440);
        b = staging(1360, 768);
        CHECK(MwPresentFits(1, 1, 0, &a, &b, b.Pages, 0, 0, 0, 0) == MWP_WHY_OK, "1360 wide fits");
    }
    x = s;
    x.Pitch = 100;
    CHECK(MwPresentFits(1, 1, 0, &x, &x, 99, 0, 0, 0, 0) != MWP_WHY_OK, "pitch below the width");
    CHECK(MwPresentFits(1, 1, 0, &s, &d, dp, 10, 0, 0, 0) == MWP_WHY_OFFSET, "rectangles moved");
    CHECK(MwPresentFits(1, 1, 0, &s, &d, dp, 0, 5, 0, 0) == MWP_WHY_OFFSET, "rectangles moved down");
    CHECK(MwPresentFits(1, 1, 0, &s, &d, dp, 7, 9, 7, 9) == MWP_WHY_OK, "same offset fits");
    x = s;
    x.Pages = 10;
    CHECK(MwPresentFits(1, 1, 0, &x, &d, dp, 0, 0, 0, 0) == MWP_WHY_PAGES, "source too small");
    x = d;
    x.Pages = 10;
    CHECK(MwPresentFits(1, 1, 0, &s, &x, dp, 0, 0, 0, 0) == MWP_WHY_PAGES, "destination too small");
    CHECK(MwPresentFits(1, 1, 0, &s, &d, 0, 0, 0, 0, 0) == MWP_WHY_NOPAGES, "destination not resident");
    CHECK(MwPresentFits(1, 1, 0, &s, &d, dp - 1, 0, 0, 0, 0) == MWP_WHY_PAGES, "destination partly mapped");
    x = s;
    x.Width = 0;
    CHECK(MwPresentFits(1, 1, 0, &x, &d, dp, 0, 0, 0, 0) == MWP_WHY_SIZE, "no width");

    /* Twice in a row, nobody else. */
    {
        MWP_SRC_NOTE a = {0, 0}, b = {0, 0};
        MWP_DST_NOTE s1 = {0, 0}, s2 = {0, 0};
        MwPresentNote(&a, &s1, 10, 20);
        CHECK(MwPresentStart(&a, &s1) == MWP_WHY_FIRST, "first into it");
        MwPresentNote(&a, &s1, 10, 20);
        CHECK(MwPresentStart(&a, &s1) == MWP_WHY_OK, "second into it");
        MwPresentNote(&a, &s2, 10, 21);
        CHECK(MwPresentStart(&a, &s2) == MWP_WHY_FIRST, "another one: first again");
        MwPresentNote(&a, &s1, 10, 20);
        CHECK(MwPresentStart(&a, &s1) == MWP_WHY_FIRST, "back: first again");
        MwPresentNote(&b, &s1, 11, 20);
        CHECK(MwPresentStart(&b, &s1) == MWP_WHY_SHARED, "a second source: shared");
        MwPresentNote(&a, &s1, 10, 20);
        MwPresentNote(&a, &s1, 10, 20);
        CHECK(MwPresentStart(&a, &s1) == MWP_WHY_SHARED, "shared for good");
    }

    /* The plan. */
    CHECK(MwPresentPlanAction(1, 0, 0, MWP_WHY_OK) == MWP_ACT_INPLACE, "paired here: in place");
    CHECK(MwPresentPlanAction(0, 0, 0, MWP_WHY_OK) == MWP_ACT_PAIR, "fits: pair");
    CHECK(MwPresentPlanAction(0, 0, 0, MWP_WHY_FIRST) == 0, "first: nothing");
    CHECK(MwPresentPlanAction(1, 0, 0, MWP_WHY_OFF) == MWP_ACT_UNPAIR, "turned off: unpair");
    CHECK(MwPresentPlanAction(1, 0, 0, MWP_WHY_SHARED) == MWP_ACT_UNPAIR, "shared: unpair");
    CHECK(MwPresentPlanAction(0, 1, 0, MWP_WHY_FIRST) == MWP_ACT_UNPAIR, "elsewhere: unpair");
    CHECK(MwPresentPlanAction(0, 1, 1, MWP_WHY_OK) == (MWP_ACT_UNPAIR | MWP_ACT_EVICT | MWP_ACT_PAIR),
          "elsewhere, held, fits");
    CHECK(MwPresentPlanAction(0, 0, 1, MWP_WHY_SHARED) == MWP_ACT_EVICT, "held by another: evict");

    CHECK(MwPresentAtSubmit(0, 0, 0, 0) == MWP_DO_COPY, "not in place: copy");
    CHECK(MwPresentAtSubmit(0, 5, 1, 5) == MWP_DO_COPY, "not in place, paired: copy");
    CHECK(MwPresentAtSubmit(1, 5, 1, 5) == MWP_DO_INPLACE, "in place");
    CHECK(MwPresentAtSubmit(1, 5, 1, 6) == MWP_DO_STALE, "paired again since");
    CHECK(MwPresentAtSubmit(1, 5, 0, 6) == MWP_DO_STALE, "undone since");

    {
        unsigned t = 99, b = 99;
        CHECK(MwPresentRows(0, 1440, 1440, &t, &b) && t == 0 && b == 1440, "all rows");
        CHECK(MwPresentRows(-5, 2000, 1440, &t, &b) && t == 0 && b == 1440, "clipped");
        CHECK(MwPresentRows(100, 200, 1440, &t, &b) && t == 100 && b == 200, "a band");
        CHECK(!MwPresentRows(200, 100, 1440, &t, &b), "empty");
        CHECK(!MwPresentRows(1500, 1600, 1440, &t, &b), "below");
    }
}

/* ---- the protocol ---- */

#define NSRC 4
#define NDST 8

/* What the pages hold: a frame tag, window * 1000 + frame. */
static struct {
    unsigned long long serial;
    int own;                    /* the GPU copy surface's own pages */
    int pair;                   /* paired staging surface index, -1 none */
    unsigned gen;
    MWP_SRC_NOTE note;
} src[NSRC];

static struct {
    unsigned long long serial;
    int pages;                  /* what dxgkrnl reads */
    int held;                   /* source index, -1 none */
    int mapped;
    MWP_DST_NOTE note;
} dst[NDST];

static unsigned long long serials;
static int inplace, copies, stale, fixups;

static void reset(void)
{
    memset(src, 0, sizeof(src));
    memset(dst, 0, sizeof(dst));
    for (int i = 0; i < NSRC; i++) {
        src[i].serial = ++serials;
        src[i].pair = -1;
    }
    for (int i = 0; i < NDST; i++) {
        dst[i].serial = ++serials;
        dst[i].held = -1;
        dst[i].mapped = 1;
    }
    inplace = copies = stale = fixups = 0;
}

/* UnpairLocked. */
static void unpair(int s, int fixup)
{
    int d = src[s].pair;
    if (d < 0)
        return;
    if (fixup) {
        src[s].own = dst[d].pages;
        fixups++;
    }
    src[s].pair = -1;
    src[s].gen++;
    dst[d].held = -1;
}

/* A staging surface is unmapped or destroyed (MwPresentForgetLocked). */
static void dst_gone(int d)
{
    if (dst[d].held >= 0)
        unpair(dst[d].held, 0);
    dst[d].serial = ++serials;     /* a new surface in its place */
    dst[d].note.LastSrc = 0;
    dst[d].note.Shared = 0;
}

/* The UMD's GPU copy of a frame: through the page tables. */
static void gpu_copy(int s, int tag)
{
    if (src[s].pair >= 0)
        dst[src[s].pair].pages = tag;
    else
        src[s].own = tag;
}

typedef struct {
    int inplace, gen, s, d;
} OP;

/* PresentPlan, at DxgkDdiPresent. */
static OP plan(int s, int d, int on)
{
    MWP_SURF a = gpucopy(1920, 1080, 7680), b = staging(1920, 1080);
    OP op = {0, 0, s, d};
    int why, act;

    MwPresentNote(&src[s].note, &dst[d].note, src[s].serial, dst[d].serial);
    why = MwPresentFits(on, 1, 0, &a, &b, dst[d].mapped ? b.Pages : 0, 0, 0, 0, 0);
    if (why == MWP_WHY_OK)
        why = MwPresentStart(&src[s].note, &dst[d].note);
    act = MwPresentPlanAction(src[s].pair == d, src[s].pair >= 0 && src[s].pair != d,
                              dst[d].held >= 0 && dst[d].held != s, why);
    if (act & MWP_ACT_INPLACE) {
        op.inplace = 1;
        op.gen = (int)src[s].gen;
        return op;
    }
    if (act & MWP_ACT_UNPAIR)
        unpair(s, 1);
    if (act & MWP_ACT_EVICT)
        unpair(dst[d].held, 0);
    if (act & MWP_ACT_PAIR) {
        src[s].pair = d;
        src[s].gen++;
        dst[d].held = s;
    }
    return op;
}

/* DoPresentPinned, at SubmitCommand. Returns what dxgkrnl reads. */
static int submit(const OP *op)
{
    switch (MwPresentAtSubmit(op->inplace, (unsigned)op->gen, src[op->s].pair == op->d, src[op->s].gen)) {
    case MWP_DO_INPLACE:
        inplace++;
        return dst[op->d].pages;
    case MWP_DO_STALE:
        stale++;
        /* fall through */
    default:
        copies++;
        dst[op->d].pages = src[op->s].own;
        return dst[op->d].pages;
    }
}

/* One frame of window s presented into staging surface d. */
static int frame(int s, int d, int f, int on)
{
    int tag = (s + 1) * 1000 + f;
    gpu_copy(s, tag);
    OP op = plan(s, d, on);
    return submit(&op) == tag;
}

static void protocol(void)
{
    int ok;

    /* One window, one staging surface: copied twice, then in place. */
    reset();
    ok = 1;
    for (int f = 1; f <= 100; f++)
        ok &= frame(0, 0, f, 1);
    CHECK(ok, "steady: every frame right");
    CHECK(inplace == 98 && copies == 2, "steady: 98 in place, 2 copied (got %d, %d)", inplace, copies);

    /* PresentInPlace 0: always the copy. */
    reset();
    ok = 1;
    for (int f = 1; f <= 20; f++)
        ok &= frame(0, 0, f, 0);
    CHECK(ok && inplace == 0 && copies == 20, "off: copies only");

    /* A staging surface made anew for every present: never paired. */
    reset();
    ok = 1;
    for (int f = 1; f <= 30; f++) {
        ok &= frame(0, 0, f, 1);
        dst_gone(0);
    }
    CHECK(ok && inplace == 0, "a new staging surface each time: copies only (%d in place)", inplace);

    /* Two staging surfaces in turn: never paired. */
    reset();
    ok = 1;
    for (int f = 1; f <= 30; f++)
        ok &= frame(0, f & 1, f, 1);
    CHECK(ok && inplace == 0, "two in turn: copies only (%d in place)", inplace);

    /* One staging surface, then another for good: the frame of the switch
     * is copied back out of the first (a fix-up), none is stale. */
    reset();
    ok = 1;
    for (int f = 1; f <= 20; f++)
        ok &= frame(0, 0, f, 1);
    for (int f = 21; f <= 40; f++)
        ok &= frame(0, 1, f, 1);
    CHECK(ok, "switch: every frame right");
    CHECK(fixups == 1 && stale == 0, "switch: one fix-up (%d), none stale (%d)", fixups, stale);
    CHECK(inplace == 36, "switch: 36 in place, got %d", inplace);

    /* Turned off and on again while paired (a restart reads the setting). */
    reset();
    ok = 1;
    for (int f = 1; f <= 10; f++)
        ok &= frame(0, 0, f, 1);
    for (int f = 11; f <= 15; f++)
        ok &= frame(0, 0, f, 0);
    for (int f = 16; f <= 25; f++)
        ok &= frame(0, 0, f, 1);
    CHECK(ok, "off and on: every frame right");

    /* Two windows into one staging surface: shared, never in place after
     * the second window's first present, never the other window's frame. */
    reset();
    ok = 1;
    for (int f = 1; f <= 10; f++)
        ok &= frame(0, 0, f, 1);
    for (int f = 11; f <= 40; f++)
        ok &= frame(f & 1, 0, f, 1);
    CHECK(ok, "shared: every frame right");
    {
        int before = inplace;
        for (int f = 41; f <= 60; f++)
            ok &= frame(0, 0, f, 1);
        CHECK(ok && inplace == before, "shared for good: no more in place (%d new)", inplace - before);
    }

    /* Two windows, each its own staging surface, interleaved: both in place. */
    reset();
    ok = 1;
    for (int f = 1; f <= 50; f++) {
        ok &= frame(0, 0, f, 1);
        ok &= frame(1, 1, f, 1);
    }
    CHECK(ok && inplace == 96, "two windows: every frame right, 96 in place (got %d)", inplace);

    /* The staging surface goes between frames (eviction, a resize): the
     * next present is copied and right. */
    reset();
    ok = 1;
    for (int f = 1; f <= 10; f++)
        ok &= frame(0, 0, f, 1);
    dst_gone(0);
    for (int f = 11; f <= 20; f++)
        ok &= frame(0, 0, f, 1);
    CHECK(ok, "gone between frames: every frame right");

    /* It goes between the GPU copy and DxgkDdiPresent: that frame's copy
     * went into the old pages, so one frame is stale (an older frame of
     * the same window, never another's); the next is right. */
    reset();
    for (int f = 1; f <= 10; f++)
        frame(0, 0, f, 1);
    gpu_copy(0, 1011);
    dst_gone(0);
    {
        OP op = plan(0, 0, 1);
        int got = submit(&op);
        CHECK(got / 1000 == 1 && got != 1011, "gone before the present: an older frame of the same window (%d)", got);
    }
    CHECK(frame(0, 0, 12, 1), "and the next frame right");

    /* It goes between DxgkDdiPresent and SubmitCommand: the generation has
     * changed, so the frame is copied, not taken from the new surface. */
    reset();
    for (int f = 1; f <= 10; f++)
        frame(0, 0, f, 1);
    gpu_copy(0, 1011);
    {
        OP op = plan(0, 0, 1);
        CHECK(op.inplace, "in place at the present");
        dst_gone(0);
        dst[0].pages = 7777;           /* whatever the new surface held */
        int got = submit(&op);
        CHECK(stale == 1 && got != 7777 && got / 1000 == 1, "undone before submission: stale, copied (%d)", got);
    }
    CHECK(frame(0, 0, 12, 1), "and the next frame right");
}

int main(void)
{
    decisions();
    protocol();
    printf("%d checks, %d failed\n", checks, fails);
    return fails != 0;
}
