// SPDX-License-Identifier: GPL-2.0
/*
 * drivers/maliwddm/overlap_calc.h: when a vertex/tiler chain may start on
 * slot 1 beside the head's fragment chain, and every reason it may not.
 * tests/malikm-host runs the same decision on the simulated job slots.
 */
#include <stdio.h>
#include <string.h>
#include "../../drivers/maliwddm/overlap_calc.h"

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

static const int ctx_a = 1, ctx_b = 2;

/* The usual picture: the head [vertex, fragment] has started its fragment
 * chain, the next submission [vertex, fragment] is marked and waiting. */
static void base(MW_OVL_STATE *s, MW_OVL_SUB *q)
{
    memset(s, 0, sizeof(*s));
    s->On = 1;
    s->GpuUp = 1;
    s->Running = 1;
    s->RunningSlot = 0;
    memset(q, 0, sizeof(*q) * (MW_OVL_SCAN + 2));
    q[0] = (MW_OVL_SUB){2, 2, 1, 1, 0, &ctx_a};
    q[1] = (MW_OVL_SUB){2, 0, 1, 1, 0, &ctx_a};
}

int main(void)
{
    MW_OVL_STATE s;
    MW_OVL_SUB q[MW_OVL_SCAN + 2];
    unsigned i, r;

    base(&s, q);
    r = MwOverlapPick(&s, q, 2, &i);
    CHECK(r == MW_OVL_START && i == 1, "the usual case starts the next one: %u %u", r, i);

    base(&s, q);
    s.On = 0;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_OFF && i == 0, "setting off");
    base(&s, q);
    s.Slice = 5;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_OFF, "TimeSlice set");

    base(&s, q);
    s.Running = 0;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_IDLE, "nothing running");
    base(&s, q);
    s.AheadOn = 1;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_IDLE, "slot 1 already has one");
    base(&s, q);
    s.GpuUp = 0;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_IDLE, "GPU down");

    base(&s, q);
    s.RunningSlot = 1;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_HEAD, "the head's chain is on slot 1");
    base(&s, q);
    q[0].Next = 1;
    q[0].Count = 3;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_HEAD, "the head has chains after this one");

    base(&s, q);
    CHECK(MwOverlapPick(&s, q, 1, &i) == MW_OVL_NO_NEXT, "nothing behind the head");

    /* Submissions without chains (presents, paging) are looked past. */
    base(&s, q);
    q[1] = (MW_OVL_SUB){0, 0, 0, 0, 0, &ctx_a};
    q[2] = (MW_OVL_SUB){0, 0, 0, 0, 0, 0};
    q[3] = (MW_OVL_SUB){2, 0, 1, 1, 0, &ctx_a};
    r = MwOverlapPick(&s, q, 4, &i);
    CHECK(r == MW_OVL_START && i == 3, "past two empty submissions: %u %u", r, i);
    /* ... but only MW_OVL_SCAN of them. */
    base(&s, q);
    for (unsigned k = 1; k <= MW_OVL_SCAN; k++)
        q[k] = (MW_OVL_SUB){0, 0, 0, 0, 0, &ctx_a};
    q[MW_OVL_SCAN + 1] = (MW_OVL_SUB){2, 0, 1, 1, 0, &ctx_a};
    CHECK(MwOverlapPick(&s, q, MW_OVL_SCAN + 2, &i) == MW_OVL_NO_NEXT, "too far behind");

    base(&s, q);
    s.PreemptPending = 1;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_WAIT, "a preemption drains first");
    base(&s, q);
    s.ClkPending = 1;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_WAIT, "a clock change drains first");

    base(&s, q);
    q[1].FirstSlot = 0;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_NOT_VERTEX, "a fragment chain first");
    base(&s, q);
    q[1].Next = 1;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_NOT_VERTEX, "already started (ahead once already)");
    base(&s, q);
    q[1].Resume = 1;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_NOT_VERTEX, "a resume point");
    /* A started one stops the search: nothing two behind may overtake it. */
    base(&s, q);
    q[1].Next = 1;
    q[2] = (MW_OVL_SUB){2, 0, 1, 1, 0, &ctx_a};
    CHECK(MwOverlapPick(&s, q, 3, &i) == MW_OVL_NOT_VERTEX && i == 0, "the one behind a started one");

    base(&s, q);
    q[1].FirstMarked = 0;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_NO_FLAG, "not marked by the UMD");

    base(&s, q);
    q[1].Ctx = &ctx_b;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_OTHER_CTX, "another context");
    base(&s, q);
    q[0].Ctx = 0;
    q[1].Ctx = 0;
    CHECK(MwOverlapPick(&s, q, 2, &i) == MW_OVL_OTHER_CTX, "paging buffers have no context");
    /* An empty submission of another context between them is no work. */
    base(&s, q);
    q[1] = (MW_OVL_SUB){0, 0, 0, 0, 0, &ctx_b};
    q[2] = (MW_OVL_SUB){2, 0, 1, 1, 0, &ctx_a};
    r = MwOverlapPick(&s, q, 3, &i);
    CHECK(r == MW_OVL_START && i == 2, "past another context's empty submission: %u", r);
    /* Another context's chains between them are work: it would be overtaken. */
    base(&s, q);
    q[1] = (MW_OVL_SUB){1, 0, 1, 0, 0, &ctx_b};
    q[2] = (MW_OVL_SUB){2, 0, 1, 1, 0, &ctx_a};
    CHECK(MwOverlapPick(&s, q, 3, &i) == MW_OVL_NO_FLAG && i == 0, "never past another context's chains");

    /* The counted reasons fit OverlapWhy[4] of MW_ESCAPE_STATS_DATA. */
    CHECK(MW_OVL_REASONS == 4 && MW_OVL_NO_FLAG < 4 && MW_OVL_OTHER_CTX < 4 && MW_OVL_NOT_VERTEX < 4 &&
              MW_OVL_WAIT < 4 && MW_OVL_OFF >= 4 && MW_OVL_IDLE >= 4 && MW_OVL_HEAD >= 4 &&
              MW_OVL_NO_NEXT >= 4 && MW_OVL_START >= 4,
          "reason numbering");

    printf("%d checks, %d failed -> %s\n", checks, fails, fails ? "FAIL" : "PASS");
    return fails != 0;
}
