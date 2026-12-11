/* SPDX-License-Identifier: GPL-2.0 */
/*
 * JobOverlap: when a vertex/tiler chain may start on job slot 1 while a
 * fragment chain runs on slot 0. The decision only; command.c (Kick,
 * MaybeAhead) starts the chain, and tests/overlap-host checks the rules.
 *
 * The Mali-G52's job manager runs a chain on each slot at once. Linux
 * panfrost gives each slot its own scheduler queue, but within one process
 * Mesa's jobs still run one after another there: every submission lists
 * the device's one tiler heap and its sample-positions buffer, and the
 * kernel treats every listed buffer as written (panfrost_job.c,
 * panfrost_acquire_object_fences), so each job waits for the one before.
 * Arm's own driver overlaps the vertex/tiler work of one frame with the
 * fragment work of the frame before.
 *
 * Here the queue is one ring of submissions in fence order, and only the
 * head's chains run (one at a time) unless all of this holds:
 *   - the setting JobOverlap is on and TimeSlice is 0 (a soft-stopped
 *     chain and a second one running are not handled together);
 *   - the head's chain on the GPU is on slot 0 and is the head's last, so
 *     the head is done when it ends;
 *   - nothing waits for the GPU to drain: no preemption request, no
 *     clock change;
 *   - nothing is on slot 1 already;
 *   - the next submission with chains (submissions without chains, a
 *     present or a paging buffer, are looked past; at most MW_OVL_SCAN)
 *     has not started, begins with a slot-1 chain the UMD marked
 *     (MW_CMD_FLAG_OVERLAP: a tiler heap other than the running fragment
 *     chain's, and no buffer the fragment chain writes that the vertex
 *     chain touches or the other way round), and comes from the same
 *     context as the head. The mark is the UMD's knowledge of its own
 *     submissions; it says nothing about another context's.
 * At most two chains run, the second is always the first chain of the
 * submission after the head, and submissions still complete in fence
 * order (command.c notifies only the head).
 */
#ifndef MW_OVERLAP_CALC_H
#define MW_OVERLAP_CALC_H

#define MW_OVL_SCAN     4       /* submissions after the head looked at */

/* Why not (the first four are counted, MW_ESCAPE_STATS_DATA.OverlapWhy). */
#define MW_OVL_NO_FLAG      0   /* the UMD did not mark the chain */
#define MW_OVL_OTHER_CTX    1   /* the next submission is another context's */
#define MW_OVL_NOT_VERTEX   2   /* it does not begin with a fresh slot-1 chain */
#define MW_OVL_WAIT         3   /* a preemption or a clock change waits for the GPU */
#define MW_OVL_REASONS      4
#define MW_OVL_OFF          8   /* the setting, or TimeSlice */
#define MW_OVL_IDLE         9   /* nothing on slot 0, or slot 1 busy */
#define MW_OVL_HEAD         10  /* the head has more chains, or runs on slot 1 */
#define MW_OVL_NO_NEXT      11  /* no submission with chains behind the head yet */
#define MW_OVL_START        12  /* start it: *Index says which */

typedef struct {
    unsigned Count, Next;       /* chains, and the next to start */
    unsigned FirstSlot;         /* Commands[0].Slot */
    unsigned FirstMarked;       /* Commands[0].Type has MW_CMD_FLAG_OVERLAP */
    unsigned Resume;            /* a resume point is set (TimeSlice) */
    const void *Ctx;            /* NULL for paging buffers */
} MW_OVL_SUB;

typedef struct {
    unsigned On;                /* JobOverlap */
    unsigned Slice;             /* TimeSlice */
    unsigned GpuUp;
    unsigned PreemptPending, ClkPending;
    unsigned Running, RunningSlot;      /* the head's chain */
    unsigned AheadOn;           /* a chain already started ahead */
} MW_OVL_STATE;

/* Q[0] is the head, Q[1] to Q[N - 1] the submissions after it in order.
 * MW_OVL_START with *Index (1 to N - 1) the submission whose first chain
 * may start on slot 1 now; any other value says why not. */
static inline unsigned MwOverlapPick(const MW_OVL_STATE *S, const MW_OVL_SUB *Q, unsigned N, unsigned *Index)
{
    unsigned i;

    *Index = 0;
    if (!S->On || S->Slice != 0)
        return MW_OVL_OFF;
    if (!S->GpuUp || !S->Running || S->AheadOn || N == 0)
        return MW_OVL_IDLE;
    if (S->RunningSlot != 0 || Q[0].Next < Q[0].Count)
        return MW_OVL_HEAD;
    for (i = 1; i < N && i <= MW_OVL_SCAN; i++)
        if (Q[i].Count != 0)
            break;
    if (i >= N || i > MW_OVL_SCAN)
        return MW_OVL_NO_NEXT;
    if (S->PreemptPending || S->ClkPending)
        return MW_OVL_WAIT;
    if (Q[i].Next != 0 || Q[i].Resume || Q[i].FirstSlot != 1)
        return MW_OVL_NOT_VERTEX;
    if (!Q[i].FirstMarked)
        return MW_OVL_NO_FLAG;
    if (Q[0].Ctx == 0 || Q[i].Ctx != Q[0].Ctx)
        return MW_OVL_OTHER_CTX;
    *Index = i;
    return MW_OVL_START;
}

#endif
