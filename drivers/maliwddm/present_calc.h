/* SPDX-License-Identifier: GPL-2.0 */
/*
 * A window's blt present copied in place: the decisions only (command.c
 * does the work, tests/present-host checks these).
 *
 * A blt model swap chain's present, with redirection, goes like this
 * (Mesa patch 0088, docs/EDGE-PRESENT.md): the UMD copies the back buffer
 * on the GPU into a linear surface of its own on cached pages (the "GPU
 * copy surface", MW_ALLOC_CACHED), waits for the GPU and presents that
 * surface; dxgkrnl has maliwddm blt it into a staging surface
 * (MW_ALLOC_CACHED | MW_ALLOC_CPU) at SubmitCommand, on the CPU, and then
 * copies the staging surface into the window's redirection bitmap itself,
 * on the CPU, in the presenting thread. The driver never sees that bitmap.
 *
 * In place: once a GPU copy surface has been presented into the same
 * staging surface twice in a row, maliwddm points the GPU copy surface's
 * GPU addresses at the staging surface's pages. The UMD's next copy then
 * writes the frame straight into the staging surface, and its present only
 * invalidates the CPU caches over the rows dxgkrnl will read; the CPU blt
 * (a full frame read and written at DISPATCH_LEVEL, 14.7 MB at 2560x1440)
 * is gone. Setting PresentInPlace (Device Parameters, default 1); 0 is the
 * blt of before.
 *
 * A staging surface two GPU copy surfaces present into is never used in
 * place (MwPresentNoteDst): with two writers the GPU could write one
 * window's frame while dxgkrnl reads the other's.
 */
#ifndef MW_PRESENT_CALC_H
#define MW_PRESENT_CALC_H

typedef unsigned long long mwp_u64;

/* MW_ALLOC_* in maliwddm_abi.h, repeated so the host test needs no WDK. */
#define MWP_ALLOC_PRIMARY       0x2u
#define MWP_ALLOC_CACHED        0x4u
#define MWP_ALLOC_CPU           0x8u

#define MWP_PAGE                4096ull

/* Why a present is not, or not yet, done in place (T_PresentInPlaceWhy).
 * 0 is "it can be". */
#define MWP_WHY_OK              0
#define MWP_WHY_OFF             1   /* PresentInPlace 0 */
#define MWP_WHY_KIND            2   /* a fill, or a rotated present */
#define MWP_WHY_SRC             3   /* the source is not a GPU copy surface */
#define MWP_WHY_DST             4   /* the destination is not a staging surface */
#define MWP_WHY_SIZE            5   /* sizes or pitches differ */
#define MWP_WHY_OFFSET          6   /* the source rectangle is not where the destination one is */
#define MWP_WHY_PAGES           7   /* the frame does not fit the pages either has */
#define MWP_WHY_SHARED          8   /* another source has presented into this destination */
#define MWP_WHY_FIRST           9   /* not yet twice in a row into this destination */
#define MWP_WHY_NOPAGES         10  /* one of them is not resident now */
#define MWP_WHY_COUNT           11

typedef struct _MWP_SURF {
    unsigned Flags;             /* MW_ALLOC_* */
    unsigned Width, Height, Pitch;
    unsigned Pages;             /* the allocation's pages */
} MWP_SURF;

/* The row pitch of the UMD's GPU copy surface for a Width-pixel frame
 * (Mesa patch 0088: 4 bytes a pixel, padded to 64 bytes), which maliwddm
 * gives dxgkrnl's staging surfaces too so that the two can be paired. */
static inline unsigned MwPresentPitch(unsigned Width)
{
    return (Width * 4u + 63u) & ~63u;
}

/* The pages a frame of Pitch x Height bytes covers from the first page. */
static inline unsigned MwPresentFramePages(unsigned Pitch, unsigned Height)
{
    mwp_u64 b = (mwp_u64)Pitch * Height;
    return (unsigned)((b + MWP_PAGE - 1) / MWP_PAGE);
}

/* Whether a blt from Src to Dst could be done in place, from what the two
 * surfaces are: the UMD's GPU copy surface (cached, not CPU-only, not a
 * primary) into a staging surface (cached and CPU-only, not a primary) of
 * the same width, height and pitch, both rectangles at the same place, no
 * rotation, and the frame inside both allocations. DstMappedPages is how
 * many pages of Dst are resident (0: none). */
static inline int MwPresentFits(int On, int Blt, unsigned Rotate,
                                const MWP_SURF *Src, const MWP_SURF *Dst, unsigned DstMappedPages,
                                long SrcLeft, long SrcTop, long DstLeft, long DstTop)
{
    unsigned need;

    if (!On)
        return MWP_WHY_OFF;
    if (!Blt || Rotate != 0)
        return MWP_WHY_KIND;
    if (Src == 0 || (Src->Flags & (MWP_ALLOC_CACHED | MWP_ALLOC_CPU | MWP_ALLOC_PRIMARY)) != MWP_ALLOC_CACHED)
        return MWP_WHY_SRC;
    if (Dst == 0 || (Dst->Flags & (MWP_ALLOC_CACHED | MWP_ALLOC_CPU | MWP_ALLOC_PRIMARY)) !=
                    (MWP_ALLOC_CACHED | MWP_ALLOC_CPU))
        return MWP_WHY_DST;
    if (Src->Width == 0 || Src->Height == 0 || Src->Pitch < Src->Width * 4u ||
        Src->Width != Dst->Width || Src->Height != Dst->Height || Src->Pitch != Dst->Pitch)
        return MWP_WHY_SIZE;
    if (SrcLeft != DstLeft || SrcTop != DstTop)
        return MWP_WHY_OFFSET;
    need = MwPresentFramePages(Src->Pitch, Src->Height);
    if (need == 0 || need > Src->Pages || need > Dst->Pages)
        return MWP_WHY_PAGES;
    if (DstMappedPages == 0)
        return MWP_WHY_NOPAGES;
    if (need > DstMappedPages)
        return MWP_WHY_PAGES;
    return MWP_WHY_OK;
}

/* A destination's record of who presents into it: the serial of the last
 * source, and whether two sources ever have. */
typedef struct _MWP_DST_NOTE {
    mwp_u64 LastSrc;
    int Shared;
} MWP_DST_NOTE;

/* A source's record: the serial of the destination it last presented
 * into, and how many presents in a row went there. */
typedef struct _MWP_SRC_NOTE {
    mwp_u64 LastDst;
    unsigned Run;
} MWP_SRC_NOTE;

/* Note a blt present from SrcSerial into DstSerial (both nonzero). */
static inline void MwPresentNote(MWP_SRC_NOTE *S, MWP_DST_NOTE *D, mwp_u64 SrcSerial, mwp_u64 DstSerial)
{
    if (D->LastSrc != 0 && D->LastSrc != SrcSerial)
        D->Shared = 1;
    D->LastSrc = SrcSerial;
    if (S->LastDst == DstSerial) {
        if (S->Run < 0xFFFFFFFFu)
            S->Run++;
    } else {
        S->LastDst = DstSerial;
        S->Run = 1;
    }
}

/* After MwPresentNote: whether to point the source at the destination now.
 * Twice in a row into a destination nobody else presents into. A staging
 * surface made anew for each present is then never set up for nothing. */
static inline int MwPresentStart(const MWP_SRC_NOTE *S, const MWP_DST_NOTE *D)
{
    if (D->Shared)
        return MWP_WHY_SHARED;
    return S->Run >= 2 ? MWP_WHY_OK : MWP_WHY_FIRST;
}

/* What DxgkDdiPresent does about the pairing, from: whether the source is
 * paired with this destination now (PairedHere) or with another one
 * (PairedElsewhere), whether another source holds this destination
 * (DstHeld), and Why (MwPresentFits, then MwPresentStart). Bits:
 *   MWP_ACT_INPLACE   the GPU copy of this frame went into the destination;
 *   MWP_ACT_UNPAIR    undo the source's pairing, copying the frame the GPU
 *                     put in the staging surface back into the source's
 *                     own pages (this frame is copied from there);
 *   MWP_ACT_EVICT     undo the other source's pairing with the destination;
 *   MWP_ACT_PAIR      pair the source with the destination: this frame is
 *                     copied as before, the next one lands in place. */
#define MWP_ACT_INPLACE 0x1
#define MWP_ACT_UNPAIR  0x2
#define MWP_ACT_EVICT   0x4
#define MWP_ACT_PAIR    0x8

static inline int MwPresentPlanAction(int PairedHere, int PairedElsewhere, int DstHeld, int Why)
{
    int act = 0;

    if (Why == MWP_WHY_OK && PairedHere)
        return MWP_ACT_INPLACE;
    if (PairedHere || PairedElsewhere)
        act |= MWP_ACT_UNPAIR;
    if (DstHeld)
        act |= MWP_ACT_EVICT;
    if (Why == MWP_WHY_OK)
        act |= MWP_ACT_PAIR;
    return act;
}

/* What a present does at submission, from what DxgkDdiPresent found and
 * what is true at submission:
 *   MWP_DO_COPY    the blt of before (the frame is in the source's pages);
 *   MWP_DO_INPLACE the frame is already in the destination: invalidate the
 *                  CPU caches over the rows dxgkrnl reads, copy nothing;
 *   MWP_DO_STALE   it was in place at DxgkDdiPresent, and the pairing has
 *                  been undone since (the destination unmapped, another
 *                  source): the frame is where the GPU put it, which is no
 *                  longer known, so it is copied from the source (at worst
 *                  one stale frame, never another window's).
 * Gen is the source's pairing generation at DxgkDdiPresent and now. */
#define MWP_DO_COPY     0
#define MWP_DO_INPLACE  1
#define MWP_DO_STALE    2

static inline int MwPresentAtSubmit(int InPlaceAtPresent, unsigned GenAtPresent,
                                    int PairedNow, unsigned GenNow)
{
    if (!InPlaceAtPresent)
        return MWP_DO_COPY;
    return PairedNow && GenAtPresent == GenNow ? MWP_DO_INPLACE : MWP_DO_STALE;
}

/* The rows of a Height-row surface a present's rectangle covers, clipped:
 * [*Top, *Bottom); 0 when there are none. */
static inline int MwPresentRows(long Top, long Bottom, unsigned Height, unsigned *OutTop, unsigned *OutBottom)
{
    if (Top < 0)
        Top = 0;
    if (Bottom > (long)Height)
        Bottom = (long)Height;
    if (Bottom <= Top)
        return 0;
    *OutTop = (unsigned)Top;
    *OutBottom = (unsigned)Bottom;
    return 1;
}

#endif
