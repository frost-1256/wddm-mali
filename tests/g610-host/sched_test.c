// SPDX-License-Identifier: GPL-2.0
/*
 * csf-sched-host: maliwddm's CSF backend with more than one group (the
 * setting G610Csg, docs/G610-M4.md), on Linux against the real arch10.8
 * mali_csffw.bin and the simulated G610. Lanes: the high-priority contexts
 * (dwm) on a group of their own at a higher CSG priority, fences still in
 * dxgkrnl's order; TDRs and recoveries with both lanes.
 *
 * Its own binary beside csf-wddm-host (wddm_test.c), which stays the test
 * of the one-group backend every board runs today.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "kmd_os.h"
#include "../../drivers/malicsf/csf_wddm.h"

static int failures, checks;

#define CHECK(c) do { checks++; if (!(c)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); } } while (0)
#define CHECK_EQ(a, b) do { unsigned long long _a = (unsigned long long)(a), _b = (unsigned long long)(b); \
    checks++; if (_a != _b) { failures++; \
    fprintf(stderr, "FAIL %s:%d: %s == 0x%llx, want 0x%llx\n", __FILE__, __LINE__, #a, _a, _b); } } while (0)

static u8 *fw;
static usize fw_size;

static struct sim_cfg good_cfg(void)
{
    struct sim_cfg c;

    memset(&c, 0, sizeof(c));
    c.gpu_id = 0xa8670005;
    c.mmu_features = 0x2830;
    c.shader_present = 0x50005;
    c.glb_version = 0x01050000;
    c.group_num = 8;
    c.check_frees = 1;
    c.clock_step_us = 1;
    c.mmu_fault_stalls = 1;
    return c;
}

struct wctx {
    struct kmd_host h;
    struct csf_wddm w;
};

struct alloc {
    struct csf_mem mem;
    u64 va;
};

#define VA_STREAM       0x2000000ull
#define VA_DATA         0x2100000ull

static int alloc_map(struct wctx *t, struct alloc *a, u64 va, u64 size)
{
    memset(a, 0, sizeof(*a));
    if (t->h.os.mem_alloc(&t->h, size, 0, &a->mem))
        return -1;
    a->va = va;
    return csf_wddm_map(&t->w, va, a->mem.pa, size / 4096, 0);
}

static void alloc_free(struct wctx *t, struct alloc *a)
{
    csf_wddm_unmap(&t->w, a->va);
    t->h.os.mem_free(&t->h, &a->mem);
}

/* At byte off of cs: store v at data. Returns the stream's size. */
static u32 stream_store(struct alloc *cs, u32 off, u64 data, u32 v)
{
    u64 *s = (u64 *)((u8 *)cs->mem.kva + off);
    u32 n = 0;

    s[n++] = g610_cs_move48(80, data);
    s[n++] = g610_cs_move32(10, v);
    s[n++] = g610_cs_store_multiple(10, 80, 1, 0);
    s[n++] = g610_cs_wait(1);
    return n * 8;
}

/* At byte off of cs: wait until the word at gate is above 1, then store v
 * at data. A job that runs as long as the test wants. */
static u32 stream_gated_store(struct alloc *cs, u32 off, u64 gate, u64 data, u32 v)
{
    u64 *s = (u64 *)((u8 *)cs->mem.kva + off);
    u32 n = 0;

    s[n++] = g610_cs_move48(80, gate);
    s[n++] = g610_cs_move48(82, 1);
    s[n++] = ((u64)53 << 56) | ((u64)80 << 40) | ((u64)82 << 32) | ((u64)1 << 28);    /* SYNC_WAIT64, greater */
    s[n++] = g610_cs_move48(80, data);
    s[n++] = g610_cs_move32(10, v);
    s[n++] = g610_cs_store_multiple(10, 80, 1, 0);
    s[n++] = g610_cs_wait(1);
    return n * 8;
}

static u32 poll_for(struct wctx *t, u32 rounds, u32 us)
{
    u32 fence = 0, got = 0;

    for (u32 i = 0; i < rounds; i++) {
        if (csf_wddm_poll(&t->w, &fence))
            got = fence;
        t->h.os.wait(&t->h, us);
    }
    return got;
}

static int start(struct wctx *t, struct sim_cfg c)
{
    memset(t, 0, sizeof(*t));
    kmd_host_init(&t->h, &c);
    log_reset();
    log_quiet = 1;
    return csf_wddm_init(&t->w, &t->h.dev, &t->h.os, fw, fw_size);
}

static void stop(struct wctx *t)
{
    csf_wddm_fini(&t->w);
    CHECK(t->h.sim.error == NULL);
    if (t->h.sim.error)
        fprintf(stderr, "  sim error: %s\n", t->h.sim.error);
    CHECK_EQ(sim_live_allocs(&t->h.sim), 0);
    sim_free_all(&t->h.sim);
}

static struct csf_group *grp(struct wctx *t, u32 h)
{
    return h ? t->w.f.groups[h - 1] : NULL;
}

static int slot_of(struct wctx *t, u32 h)
{
    struct csf_group *g = grp(t, h);

    return g ? g->slot : -1;
}

/* CSG_EP_REQ priority, bits 31:28, as the slot was started with. */
static u32 ep_prio(struct wctx *t, u32 h)
{
    int s = slot_of(t, h);

    return s >= 0 ? t->h.sim.csg[s].ep_req >> 28 : 0xff;
}

static struct csf_wddm_cmd cmd(u64 va, u32 size)
{
    struct csf_wddm_cmd c;

    memset(&c, 0, sizeof(c));
    c.stream_addr = va;
    c.stream_size = size;
    return c;
}

static void test_lanes(void)
{
    struct wctx t;
    struct alloc cs, data;
    struct csf_wddm_cmd a, b;
    u32 *word;

    puts("== csf_sched: one lane by default; a high-priority context's work goes on it too");
    CHECK_EQ(start(&t, good_cfg()), 0);
    CHECK_EQ(t.w.lanes, 1);
    CHECK_EQ(t.w.high_group, 0);
    CHECK_EQ(alloc_map(&t, &cs, VA_STREAM, 0x10000), 0);
    CHECK_EQ(alloc_map(&t, &data, VA_DATA, 0x1000), 0);
    word = data.mem.kva;
    a = cmd(VA_STREAM, stream_store(&cs, 0, VA_DATA + 0x10, 5));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 1, 1, &a, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 1);
    CHECK_EQ(word[4], 5);
    CHECK_EQ(t.w.lane_jobs[CSF_WDDM_LANE_NORMAL], 1);
    CHECK_EQ(t.w.lane_jobs[CSF_WDDM_LANE_HIGH], 0);

    puts("== csf_sched: two lanes: a second group at a higher CSG priority, in its own slot");
    CHECK_EQ(csf_wddm_set_lanes(&t.w, 2), 0);
    CHECK_EQ(t.w.lanes, 2);
    CHECK(t.w.high_group != 0);
    CHECK(slot_of(&t, t.w.group) >= 0);
    CHECK(slot_of(&t, t.w.high_group) >= 0);
    CHECK(slot_of(&t, t.w.group) != slot_of(&t, t.w.high_group));
    CHECK_EQ(ep_prio(&t, t.w.group), 7);                /* MEDIUM: 1 * 4 + 3 */
    CHECK_EQ(ep_prio(&t, t.w.high_group), 11);          /* HIGH */
    CHECK_EQ(grp(&t, t.w.high_group)->vm == grp(&t, t.w.group)->vm, 1);    /* the one VM */

    puts("== csf_sched: the high lane runs while the normal lane's job waits; fences stay in order");
    word[8] = 0;
    word[1] = word[2] = 0;
    a = cmd(VA_STREAM + 0x100, stream_gated_store(&cs, 0x100, VA_DATA + 0x20, VA_DATA + 4, 1));
    b = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 2));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 2, 0, &a, 1), 0);
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 3, 1, &b, 1), 0);
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 4, 1, NULL, 0), 0);
    CHECK_EQ(poll_for(&t, 10, 1000), 0);
    CHECK_EQ(word[2], 2);                               /* the high lane's job ran */
    CHECK_EQ(word[1], 0);                               /* the normal one still waits */
    CHECK_EQ(csf_wddm_busy(&t.w), 3);                   /* and fence 3 waits for fence 2 */
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 10, 1000), 4);
    CHECK_EQ(word[1], 1);
    CHECK_EQ(csf_wddm_busy(&t.w), 0);
    CHECK_EQ(t.w.lane_jobs[CSF_WDDM_LANE_HIGH], 1);

    puts("== csf_sched: the TDR test job holds the high lane's fences too; a reset makes both groups again");
    CHECK_EQ(csf_wddm_hang(&t.w), 0);
    word[2] = 0;
    b = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 3));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 5, 1, &b, 1), 0);
    CHECK_EQ(poll_for(&t, 10, 1000), 0);
    CHECK_EQ(word[2], 3);
    CHECK_EQ(csf_wddm_busy(&t.w), 1);
    {
        int s0 = slot_of(&t, t.w.group), s1 = slot_of(&t, t.w.high_group);

        CHECK_EQ(csf_wddm_reset(&t.w), 0);
        CHECK_EQ(t.w.resets_group, 1);
        CHECK_EQ(t.w.resets_full, 0);
        CHECK(s0 >= 0 && s1 >= 0);
        if (s0 >= 0 && s1 >= 0) {
            CHECK_EQ(t.h.sim.csg[s0].terminates, 1);
            CHECK_EQ(t.h.sim.csg[s1].terminates, 1);
        }
    }
    CHECK_EQ(t.w.lanes, 2);
    CHECK(t.w.high_group != 0);
    CHECK_EQ(ep_prio(&t, t.w.high_group), 11);
    b = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 4));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 6, 1, &b, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 6);
    CHECK_EQ(word[2], 4);

    puts("== csf_sched: TERMINATE never acknowledged with two lanes: the MCU is rebooted, both groups back");
    word[8] = 0;
    a = cmd(VA_STREAM + 0x100, stream_gated_store(&cs, 0x100, VA_DATA + 0x20, VA_DATA + 4, 1));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 7, 0, &a, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 0);
    t.h.sim.cfg.csg_no_terminate_ack = 1;
    CHECK_EQ(csf_wddm_reset(&t.w), 0);
    t.h.sim.cfg.csg_no_terminate_ack = 0;
    CHECK_EQ(t.w.resets_full, 1);
    CHECK_EQ(t.w.state, CSF_WDDM_UP);
    CHECK_EQ(t.w.lanes, 2);
    CHECK(t.w.high_group != 0);
    b = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 5));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 8, 1, &b, 1), 0);
    a = cmd(VA_STREAM, stream_store(&cs, 0, VA_DATA + 0x10, 6));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 9, 0, &a, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 9);
    CHECK_EQ(word[2], 5);
    CHECK_EQ(word[4], 6);

    puts("== csf_sched: back to one lane: the high group goes");
    CHECK_EQ(csf_wddm_set_lanes(&t.w, 1), 0);
    CHECK_EQ(t.w.high_group, 0);
    b = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 7));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 10, 1, &b, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 10);
    CHECK_EQ(word[2], 7);
    alloc_free(&t, &cs);
    alloc_free(&t, &data);
    stop(&t);
}

/* A group the GPU ended on the high lane: both lanes are reset at once
 * (CsfRecover), every queued fence completes. */
static void test_lane_recover(void)
{
    struct wctx t;
    struct alloc cs, data;
    struct csf_wddm_cmd a, b;
    u32 fence = 0, *word;

    puts("== csf_sched: an MMU fault on the high lane: both lanes replaced, the queued fences complete");
    CHECK_EQ(start(&t, good_cfg()), 0);
    CHECK_EQ(csf_wddm_set_lanes(&t.w, 2), 0);
    CHECK_EQ(alloc_map(&t, &cs, VA_STREAM, 0x10000), 0);
    CHECK_EQ(alloc_map(&t, &data, VA_DATA, 0x1000), 0);
    word = data.mem.kva;
    a = cmd(VA_STREAM + 0x100, stream_gated_store(&cs, 0x100, VA_DATA + 0x20, VA_DATA + 4, 1));
    b = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, 0x7000000000ull, 2));     /* nothing there */
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 1, 0, &a, 1), 0);
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 2, 1, &b, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(t.w.state, CSF_WDDM_UP | CSF_WDDM_HUNG);
    CHECK_EQ(csf_wddm_recover(&t.w, &fence), 1);
    CHECK_EQ(fence, 2);
    CHECK_EQ(csf_wddm_busy(&t.w), 0);
    CHECK_EQ(t.w.state, CSF_WDDM_UP);
    CHECK_EQ(t.w.reset_gen, 1);
    CHECK_EQ(t.w.lanes, 2);
    CHECK(t.w.high_group != 0);
    word[8] = 2;                                        /* the old job must not run now */
    b = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 3));
    CHECK_EQ(csf_wddm_submit_prio(&t.w, 3, 1, &b, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 3);
    CHECK_EQ(word[2], 3);
    CHECK_EQ(word[1], 0);
    alloc_free(&t, &cs);
    alloc_free(&t, &data);
    stop(&t);
}

/* The core's suspend and resume (panthor's CSG_STATE_SUSPEND/RESUME): the
 * group leaves its slot with a job half done, another group takes the
 * slot, and the first one goes on from where it was on another slot. */
static void test_core_suspend(void)
{
    struct wctx t;
    struct alloc cs, data;
    struct csf_wddm_cmd a, b;
    struct csf_group *g;
    u32 *word;
    int s0;

    puts("== csf_sched: a group suspended mid-job leaves its slot; resumed on another, it goes on");
    CHECK_EQ(start(&t, good_cfg()), 0);
    CHECK_EQ(alloc_map(&t, &cs, VA_STREAM, 0x10000), 0);
    CHECK_EQ(alloc_map(&t, &data, VA_DATA, 0x1000), 0);
    word = data.mem.kva;
    g = grp(&t, t.w.group);
    s0 = g->slot;
    CHECK(s0 >= 0);
    a = cmd(VA_STREAM + 0x100, stream_gated_store(&cs, 0x100, VA_DATA + 0x20, VA_DATA + 4, 1));
    CHECK_EQ(csf_wddm_submit(&t.w, 1, &a, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(csf_group_busy(g), 1);
    CHECK_EQ(csf_group_suspend(&t.h.dev, g), 0);
    CHECK_EQ(g->suspended, 1);
    CHECK_EQ(g->slot, -1);
    CHECK(t.h.dev.slots[s0].g == NULL);
    CHECK_EQ(t.h.sim.csg[s0].suspends, 1);
    CHECK_EQ(csf_group_suspend(&t.h.dev, g), 0);      /* already off: nothing */
    CHECK_EQ(t.h.sim.csg[s0].suspends, 1);
    /* Off the slot, the gate opening does not let it run. */
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(word[1], 0);
    /* Its next job waits with it; the core's job timeout does not run off a slot. */
    b = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 2));
    CHECK_EQ(csf_wddm_submit(&t.w, 2, &b, 1), 0);
    CHECK_EQ(poll_for(&t, 70, 100000), 0);
    CHECK_EQ(t.h.dev.jobs_timed_out, 0);
    CHECK_EQ(word[2], 0);
    /* Another group takes the free slot: the high lane's. */
    CHECK_EQ(csf_wddm_set_lanes(&t.w, 2), 0);
    CHECK_EQ(slot_of(&t, t.w.high_group), s0);
    CHECK_EQ(csf_group_resume(&t.h.dev, g), 0);
    CHECK(g->slot >= 0 && g->slot != s0);
    CHECK_EQ(g->suspended, 0);
    CHECK_EQ(t.h.sim.csg[g->slot].resumes, 1);
    CHECK_EQ(ep_prio(&t, t.w.group), 7);
    CHECK_EQ(poll_for(&t, 10, 1000), 2);
    CHECK_EQ(word[1], 1);
    CHECK_EQ(word[2], 2);
    CHECK_EQ(t.h.dev.jobs_done, 2);
    CHECK_EQ(csf_group_resume(&t.h.dev, g), 0);       /* not suspended: nothing */

    puts("== csf_sched: SUSPEND never acknowledged: -ETIMEDOUT, the group stays on its slot");
    word[8] = 0;
    word[1] = 0;
    CHECK_EQ(csf_wddm_submit(&t.w, 3, &a, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 0);
    t.h.sim.cfg.csg_no_suspend_ack = 1;
    CHECK_EQ(csf_group_suspend(&t.h.dev, g), -MK_ETIMEDOUT);
    t.h.sim.cfg.csg_no_suspend_ack = 0;
    CHECK(g->slot >= 0);
    CHECK_EQ(g->suspended, 0);
    CHECK_EQ(csf_wddm_reset(&t.w), 0);
    CHECK_EQ(t.w.state, CSF_WDDM_UP);

    puts("== csf_sched: a suspended group that is ended gives its address space back");
    g = grp(&t, t.w.group);
    word[8] = 0;
    CHECK_EQ(csf_wddm_submit(&t.w, 4, &a, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 0);
    CHECK_EQ(csf_group_suspend(&t.h.dev, g), 0);
    {
        struct csf_vm *vm = csf_wddm_vm(&t.w);
        u32 before = vm->active_groups;

        csf_group_kill(&t.h.dev, g, 0, -MK_ECANCELED);
        CHECK_EQ(vm->active_groups, before - 1);
        CHECK_EQ(g->suspended, 0);
    }
    CHECK_EQ(csf_wddm_reset(&t.w), 0);
    CHECK_EQ(t.w.state, CSF_WDDM_UP);
    word[8] = 0;
    word[2] = 0;
    CHECK_EQ(csf_wddm_submit(&t.w, 5, &b, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 5);
    CHECK_EQ(word[2], 2);
    alloc_free(&t, &cs);
    alloc_free(&t, &data);
    stop(&t);
}

/*
 * Preemption (G610Csg 2): dxgkrnl's request hands back every DMA buffer not
 * done, each busy lane suspended first; the resubmissions take the jobs
 * still in the rings, and the lane goes back on a slot when the last of
 * its buffers has come again.
 */
static void test_preempt(void)
{
    static int ctx_app, ctx_dwm;
    struct wctx t;
    struct alloc cs, data;
    struct csf_wddm_cmd gated, st, hi;
    struct csf_group *g0, *g1;
    u32 *word, jobs;

    puts("== csf_sched: a preemption suspends the busy lane and hands back what is not done");
    CHECK_EQ(start(&t, good_cfg()), 0);
    CHECK_EQ(csf_wddm_set_lanes(&t.w, 2), 0);
    t.w.preempt = 1;
    CHECK_EQ(alloc_map(&t, &cs, VA_STREAM, 0x10000), 0);
    CHECK_EQ(alloc_map(&t, &data, VA_DATA, 0x1000), 0);
    word = data.mem.kva;
    g0 = grp(&t, t.w.group);
    g1 = grp(&t, t.w.high_group);
    gated = cmd(VA_STREAM + 0x100, stream_gated_store(&cs, 0x100, VA_DATA + 0x20, VA_DATA + 4, 1));
    st = cmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 2));
    hi = cmd(VA_STREAM + 0x300, stream_store(&cs, 0x300, VA_DATA + 12, 3));
    CHECK_EQ(csf_wddm_preempt(&t.w), 0);                   /* nothing queued */
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 1, 0, &ctx_app, &gated, 1), 0);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 2, 0, &ctx_app, &st, 1), 0);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 3, 0, NULL, NULL, 0), 0);    /* a paging buffer */
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    jobs = t.w.jobs;
    CHECK_EQ(csf_wddm_preempt(&t.w), 3);
    CHECK_EQ(csf_wddm_busy(&t.w), 0);
    CHECK_EQ(t.w.npre, 2);                                 /* the paging buffer has no jobs to park */
    CHECK_EQ(t.w.preempt_jobless, 1);
    CHECK_EQ(g0->suspended, 1);
    CHECK_EQ(g1->suspended, 0);                            /* nothing of it was queued */
    CHECK_EQ(t.w.preempt_suspends, 1);
    /* Off the slot: nothing of it runs, even with the gate open. */
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(word[1], 0);
    CHECK_EQ(word[2], 0);

    puts("== csf_sched: dwm's work runs while the preempted lane waits for its buffers to come again");
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 4, 1, &ctx_dwm, &hi, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 4);
    CHECK_EQ(word[3], 3);
    CHECK_EQ(word[1], 0);

    puts("== csf_sched: the resubmissions take the jobs still in the ring; the lane resumes after the last");
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 5, 0, &ctx_app, &gated, 1), 0);
    CHECK_EQ(g0->suspended, 1);                            /* fence 2's buffer has not come again */
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 6, 0, &ctx_app, &st, 1), 0);
    CHECK_EQ(g0->suspended, 0);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 7, 0, NULL, NULL, 0), 0);    /* the paging buffer, new */
    CHECK_EQ(t.w.preempt_resubmits, 2);
    CHECK_EQ(t.w.jobs, jobs + 1);                          /* fence 4's only: nothing ran twice */
    CHECK_EQ(poll_for(&t, 10, 1000), 7);
    CHECK_EQ(word[1], 1);
    CHECK_EQ(word[2], 2);
    CHECK_EQ(t.h.dev.jobs_done, 3);
    CHECK(g0->slot >= 0);
    CHECK_EQ(t.h.sim.csg[g0->slot].resumes, 1);
    CHECK_EQ(t.w.preempt_orphans, 0);

    puts("== csf_sched: both lanes busy: both suspended, both resumed");
    word[8] = 0;
    word[1] = word[3] = 0;
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 8, 0, &ctx_app, &gated, 1), 0);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 9, 1, &ctx_dwm, &gated, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 0);
    CHECK_EQ(csf_wddm_preempt(&t.w), 2);
    CHECK_EQ(g0->suspended + g1->suspended, 2);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 10, 1, &ctx_dwm, &gated, 1), 0);
    CHECK_EQ(g1->suspended, 0);
    CHECK_EQ(g0->suspended, 1);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 11, 0, &ctx_app, &gated, 1), 0);
    CHECK_EQ(g0->suspended, 0);
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 10, 1000), 11);
    CHECK_EQ(word[1], 1);

    /*
     * The board's failure (2026-12-22): a buffer given up ran when its lane
     * resumed, outside dxgkrnl's control, and again when dxgkrnl did
     * submit it. Now its lane's group is ended instead: the given-up job
     * never runs, and the resubmission runs it once on a new group.
     */
    puts("== csf_sched: a buffer not submitted again in 1 s: its lane is ended, the job never runs there");
    {
        u32 fence = 0, gen;

        word[8] = 0;
        word[1] = 0;
        CHECK_EQ(csf_wddm_submit_ctx(&t.w, 12, 0, &ctx_app, &gated, 1), 0);
        CHECK_EQ(poll_for(&t, 2, 1000), 0);
        CHECK_EQ(csf_wddm_preempt(&t.w), 1);
        CHECK_EQ(poll_for(&t, 5, 100000), 0);
        CHECK_EQ(g0->suspended, 1);                        /* 0.5 s: still waiting */
        CHECK_EQ(t.w.preempt_orphans, 0);
        word[8] = 2;                                       /* had it run, it would store now */
        CHECK_EQ(poll_for(&t, 6, 100000), 0);
        CHECK_EQ(t.w.preempt_giveup[CSF_WDDM_GIVEUP_TIMEOUT], 1);
        CHECK_EQ(t.w.preempt_lane_ends, 1);
        CHECK_EQ(t.w.npre, 0);
        CHECK_EQ(word[1], 0);                              /* it did not */
        CHECK_EQ(t.w.state, CSF_WDDM_UP | CSF_WDDM_HUNG);
        gen = t.w.reset_gen;
        CHECK_EQ(csf_wddm_recover(&t.w, &fence), 0);       /* nothing was queued */
        CHECK_EQ(t.w.state, CSF_WDDM_UP);
        CHECK_EQ(t.w.reset_gen, gen + 1);
        g0 = grp(&t, t.w.group);
        g1 = grp(&t, t.w.high_group);
        /* dxgkrnl submits it at last (its context made again): it runs once. */
        gated.gen = t.w.reset_gen + 1;
        CHECK_EQ(csf_wddm_submit_ctx(&t.w, 13, 0, &ctx_app, &gated, 1), 0);
        CHECK_EQ(poll_for(&t, 4, 1000), 13);
        CHECK_EQ(word[1], 1);
        gated.gen = 0;
    }

    puts("== csf_sched: a context that goes, or sends something else first: its lane is ended");
    {
        u32 fence = 0;

        word[8] = 0;
        word[1] = 0;
        CHECK_EQ(csf_wddm_submit_ctx(&t.w, 14, 0, &ctx_app, &gated, 1), 0);
        CHECK_EQ(poll_for(&t, 2, 1000), 0);
        CHECK_EQ(csf_wddm_preempt(&t.w), 1);
        csf_wddm_context_gone(&t.w, &ctx_app);
        CHECK_EQ(t.w.preempt_giveup[CSF_WDDM_GIVEUP_GONE], 1);
        word[8] = 2;
        CHECK_EQ(poll_for(&t, 4, 1000), 0);
        CHECK_EQ(word[1], 0);                              /* never ran */
        CHECK_EQ(csf_wddm_recover(&t.w, &fence), 0);
        g0 = grp(&t, t.w.group);
        g1 = grp(&t, t.w.high_group);
        word[8] = 0;
        word[2] = 0;
        CHECK_EQ(csf_wddm_submit_ctx(&t.w, 15, 0, &ctx_app, &gated, 1), 0);
        CHECK_EQ(poll_for(&t, 2, 1000), 0);
        CHECK_EQ(csf_wddm_preempt(&t.w), 1);
        CHECK_EQ(csf_wddm_submit_ctx(&t.w, 16, 0, &ctx_app, &st, 1), 0);   /* not fence 15's buffer */
        CHECK_EQ(t.w.preempt_giveup[CSF_WDDM_GIVEUP_MISMATCH], 1);
        CHECK_EQ(poll_for(&t, 2, 1000), 0);
        CHECK_EQ(t.w.state, CSF_WDDM_UP | CSF_WDDM_HUNG);
        CHECK_EQ(csf_wddm_recover(&t.w, &fence), 1);       /* fence 16 was refused: done */
        CHECK_EQ(fence, 16);
        g0 = grp(&t, t.w.group);
        g1 = grp(&t, t.w.high_group);
        word[8] = 2;
        CHECK_EQ(poll_for(&t, 2, 1000), 0);
        CHECK_EQ(word[1], 0);
    }

    puts("== csf_sched: a handed-back buffer that had finished does not hold its lane, and never runs twice");
    word[2] = 0;
    word[8] = 0;
    word[1] = 0;
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 17, 1, &ctx_dwm, &st, 1), 0);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 18, 0, &ctx_app, &gated, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 17);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 19, 1, &ctx_dwm, &st, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 0);                    /* 19 ran, behind 18 in fence order */
    CHECK_EQ(word[2], 2);
    CHECK_EQ(csf_wddm_preempt(&t.w), 2);
    CHECK_EQ(g1->suspended, 0);                            /* nothing left to run on it */
    word[2] = 0;
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 20, 0, &ctx_app, &gated, 1), 0);
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 21, 1, &ctx_dwm, &st, 1), 0);   /* 19 again: done already */
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 10, 1000), 21);
    CHECK_EQ(word[1], 1);
    CHECK_EQ(word[2], 0);                                  /* 19 did not run again */
    CHECK_EQ(t.w.preempt_resubmits, 6);

    puts("== csf_sched: SUSPEND never acknowledged: that group is ended, nothing handed back, recovery");
    {
        u32 fence = 0;

        word[8] = 0;
        CHECK_EQ(csf_wddm_submit_ctx(&t.w, 30, 0, &ctx_app, &gated, 1), 0);
        CHECK_EQ(csf_wddm_submit_ctx(&t.w, 31, 1, &ctx_dwm, &hi, 1), 0);
        CHECK_EQ(poll_for(&t, 2, 1000), 0);
        t.h.sim.cfg.csg_no_suspend_ack = 1;
        CHECK_EQ(csf_wddm_preempt(&t.w), -MK_ETIMEDOUT);
        t.h.sim.cfg.csg_no_suspend_ack = 0;
        CHECK_EQ(t.w.preempt_suspend_fails, 1);
        CHECK_EQ(csf_wddm_busy(&t.w), 2);
        CHECK_EQ(t.w.npre, 0);
        CHECK_EQ(poll_for(&t, 2, 1000), 0);
        CHECK_EQ(t.w.state, CSF_WDDM_UP | CSF_WDDM_HUNG);
        CHECK_EQ(csf_wddm_recover(&t.w, &fence), 1);
        CHECK_EQ(fence, 31);
        CHECK_EQ(t.w.state, CSF_WDDM_UP);
        CHECK_EQ(t.w.lanes, 2);
    }

    puts("== csf_sched: a reset forgets what was handed back");
    word[8] = 0;
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 32, 0, &ctx_app, &gated, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 0);
    CHECK_EQ(csf_wddm_preempt(&t.w), 1);
    CHECK_EQ(csf_wddm_reset(&t.w), 0);
    CHECK_EQ(t.w.npre, 0);
    word[2] = 0;
    CHECK_EQ(csf_wddm_submit_ctx(&t.w, 33, 0, &ctx_app, &st, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 33);
    CHECK_EQ(word[2], 2);
    alloc_free(&t, &cs);
    alloc_free(&t, &data);
    stop(&t);
}

/* A stream that ends its group: an opcode v10 does not have (CS_FATAL with
 * cfg.bad_opcode 13 + 1); only the group that runs it is ended. */
static u32 stream_fatal(struct alloc *cs, u32 off)
{
    u64 *s = (u64 *)((u8 *)cs->mem.kva + off);

    s[0] = (u64)13 << 56;
    return 8;
}

static struct csf_wddm_cmd gcmd(u64 va, u32 size, u32 gen)
{
    struct csf_wddm_cmd c = cmd(va, size);

    c.gen = gen;
    return c;
}

/*
 * G610Csg with CsfIsolate: a fault or a hang ends one lane's group; only
 * the device whose job was running there starts its contexts again, the
 * other lane goes on untouched, and the ended lane's later work runs again
 * on its new group.
 */
static void test_isolate_lanes(void)
{
    static int dev_a, dev_b, dev_d;     /* two programs and dwm */
    static int ctx_a, ctx_d;
    struct wctx t;
    struct alloc cs, data;
    struct csf_wddm_cmd gated, fatal, sa, sb, sd;
    struct sim_cfg cfg;
    u32 fence = 0, aborted = 0, *word, hstarts;
    int s0;

    cfg = good_cfg();
    cfg.bad_opcode = 13 + 1;
    puts("== csf_sched isolate: dwm's job faults on the high lane: only it starts again, the normal lane goes on");
    CHECK_EQ(start(&t, cfg), 0);
    t.w.isolate = 1;
    CHECK_EQ(csf_wddm_set_lanes(&t.w, 2), 0);
    CHECK_EQ(alloc_map(&t, &cs, VA_STREAM, 0x10000), 0);
    CHECK_EQ(alloc_map(&t, &data, VA_DATA, 0x1000), 0);
    word = data.mem.kva;
    gated = gcmd(VA_STREAM + 0x100, stream_gated_store(&cs, 0x100, VA_DATA + 0x20, VA_DATA + 4, 1), 1);
    fatal = gcmd(VA_STREAM + 0x400, stream_fatal(&cs, 0x400), 1);
    sa = gcmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 2), 1);
    sd = gcmd(VA_STREAM + 0x300, stream_store(&cs, 0x300, VA_DATA + 12, 3), 1);
    sb = gcmd(VA_STREAM + 0x500, stream_store(&cs, 0x500, VA_DATA + 16, 4), 1);
    s0 = slot_of(&t, t.w.group);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 1, 0, &dev_a, NULL, &gated, 1), 0);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 2, 1, &dev_d, NULL, &fatal, 1), 0);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 3, 1, &dev_d, NULL, &sd, 1), 0);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 4, 0, &dev_b, NULL, &sb, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(t.w.state, CSF_WDDM_UP | CSF_WDDM_HUNG);
    CHECK_EQ(grp(&t, t.w.group)->state, 0);             /* the normal lane did nothing wrong */
    CHECK_EQ(csf_wddm_recover(&t.w, &fence), 0);        /* fence 1 still runs */
    CHECK_EQ(t.w.state, CSF_WDDM_UP);
    CHECK_EQ(t.w.reset_gen, 0);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_d), 1);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_a), 0);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_b), 0);
    CHECK_EQ(t.w.replayed, 1);                          /* dwm's fence 3, stale now: nothing */
    CHECK_EQ(slot_of(&t, t.w.group), s0);               /* the normal group was left alone */
    CHECK_EQ(t.h.sim.csg[s0].terminates, 0);
    CHECK(t.w.high_group != 0);
    CHECK_EQ(ep_prio(&t, t.w.high_group), 11);
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 10, 1000), 4);
    CHECK_EQ(word[1], 1);
    CHECK_EQ(word[3], 0);                               /* dwm's stale buffer ran nothing */
    CHECK_EQ(word[4], 4);
    CHECK_EQ(t.w.stale, 1);
    /* dwm made its contexts again: its work runs on the new high group. */
    sd.gen = 1 + 1;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 5, 1, &dev_d, NULL, &sd, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 5);
    CHECK_EQ(word[3], 3);

    puts("== csf_sched isolate: a program's job faults on the normal lane: dwm's lane goes on");
    word[8] = 0;
    word[1] = word[2] = word[4] = 0;
    hstarts = t.h.sim.csg[slot_of(&t, t.w.high_group)].starts;
    gated.gen = 1;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 6, 0, &dev_a, NULL, &fatal, 1), 0);
    gated.gen = 2;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 7, 1, &dev_d, NULL, &gated, 1), 0);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 8, 0, &dev_b, NULL, &sb, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(t.w.state, CSF_WDDM_UP | CSF_WDDM_HUNG);
    CHECK_EQ(csf_wddm_recover(&t.w, &fence), 1);
    CHECK_EQ(fence, 6);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_a), 1);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_d), 1);            /* as before */
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_b), 0);
    CHECK_EQ(t.w.replayed, 2);                          /* b's fence 8, on the new normal group */
    CHECK_EQ(t.h.sim.csg[slot_of(&t, t.w.high_group)].starts, hstarts);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);                 /* 7 waits at its gate */
    CHECK_EQ(word[4], 4);                               /* b's ran */
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 10, 1000), 8);
    CHECK_EQ(word[1], 1);

    puts("== csf_sched isolate: an engine reset with both lanes busy names the oldest packet, blames its device");
    word[8] = 0;
    word[2] = 0;
    sa.gen = 1 + 1;                                     /* a's contexts were made again */
    gated.gen = 1;                                      /* b's */
    CHECK_EQ(csf_wddm_submit_full(&t.w, 9, 1, &dev_d, NULL, &sa, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 100), 9);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 10, 0, &dev_b, NULL, &gated, 1), 0);
    sd.gen = 2;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 11, 1, &dev_d, NULL, &sd, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(csf_wddm_reset_engine(&t.w, &aborted), 0);
    CHECK_EQ(aborted, 10);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_b), 1);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_d), 1);
    CHECK_EQ(csf_wddm_busy(&t.w), 0);
    CHECK_EQ(t.w.lanes, 2);
    CHECK(t.w.high_group != 0);
    /* The same with the hung job on the high lane: dwm is to blame. */
    word[8] = 0;
    gated.gen = 2;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 12, 1, &dev_d, NULL, &gated, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(csf_wddm_reset_engine(&t.w, &aborted), 0);
    CHECK_EQ(aborted, 12);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_d), 2);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_b), 1);
    CHECK_EQ(t.w.reset_gen, 0);
    /* b's job hangs, dwm's is running: b's packet is named, both start again. */
    gated.gen = 1 + 1;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 13, 0, &dev_b, NULL, &gated, 1), 0);
    gated.gen = 2 + 1;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 14, 1, &dev_d, NULL, &gated, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(csf_wddm_reset_engine(&t.w, &aborted), 0);
    CHECK_EQ(aborted, 13);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_b), 2);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_d), 3);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_a), 1);
    CHECK_EQ(t.w.reset_gen, 0);
    /* dwm's packet as dxgkrnl submits it again: stale, it runs nothing. */
    word[1] = 0;
    word[8] = 2;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 15, 1, &dev_d, NULL, &gated, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 15);
    CHECK_EQ(word[1], 0);
    alloc_free(&t, &cs);
    alloc_free(&t, &data);
    stop(&t);

    puts("== csf_sched isolate: a fault on the high lane while the normal lane's buffers are parked");
    CHECK_EQ(start(&t, cfg), 0);
    t.w.isolate = 1;
    CHECK_EQ(csf_wddm_set_lanes(&t.w, 2), 0);
    t.w.preempt = 1;
    CHECK_EQ(alloc_map(&t, &cs, VA_STREAM, 0x10000), 0);
    CHECK_EQ(alloc_map(&t, &data, VA_DATA, 0x1000), 0);
    word = data.mem.kva;
    gated = gcmd(VA_STREAM + 0x100, stream_gated_store(&cs, 0x100, VA_DATA + 0x20, VA_DATA + 4, 1), 1);
    fatal = gcmd(VA_STREAM + 0x400, stream_fatal(&cs, 0x400), 1);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 1, 0, &dev_a, &ctx_a, &gated, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 0);
    CHECK_EQ(csf_wddm_preempt(&t.w), 1);
    CHECK_EQ(grp(&t, t.w.group)->suspended, 1);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 2, 1, &dev_d, &ctx_d, &fatal, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(t.w.state, CSF_WDDM_UP | CSF_WDDM_HUNG);
    CHECK_EQ(csf_wddm_recover(&t.w, &fence), 1);
    CHECK_EQ(fence, 2);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_d), 1);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_a), 0);
    CHECK_EQ(t.w.npre, 1);                              /* the parked buffer is still a's */
    CHECK_EQ(grp(&t, t.w.group)->suspended, 1);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 3, 0, &dev_a, &ctx_a, &gated, 1), 0);
    CHECK_EQ(grp(&t, t.w.group)->suspended, 0);
    CHECK_EQ(t.w.preempt_resubmits, 1);
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 10, 1000), 3);
    CHECK_EQ(word[1], 1);

    puts("== csf_sched isolate: an MMU fault on the high lane ends the parked group too: its buffers run anew");
    word[8] = 0;
    word[1] = 0;
    CHECK_EQ(csf_wddm_submit_full(&t.w, 4, 0, &dev_a, &ctx_a, &gated, 1), 0);
    CHECK_EQ(poll_for(&t, 2, 1000), 0);
    CHECK_EQ(csf_wddm_preempt(&t.w), 1);
    sd = gcmd(VA_STREAM + 0x300, stream_store(&cs, 0x300, 0x7000000000ull, 3), 2);     /* nothing there */
    CHECK_EQ(csf_wddm_submit_full(&t.w, 5, 1, &dev_d, &ctx_d, &sd, 1), 0);
    CHECK_EQ(poll_for(&t, 4, 1000), 0);
    CHECK_EQ(t.w.state, CSF_WDDM_UP | CSF_WDDM_HUNG);
    CHECK_EQ(csf_wddm_recover(&t.w, &fence), 1);
    CHECK_EQ(fence, 5);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_d), 2);
    CHECK_EQ(csf_wddm_gen(&t.w, &dev_a), 0);            /* its job was off the GPU */
    CHECK_EQ(t.w.npre, 0);
    CHECK_EQ(csf_wddm_vm(&t.w)->unusable, 0);
    CHECK_EQ(csf_wddm_submit_full(&t.w, 6, 0, &dev_a, &ctx_a, &gated, 1), 0);  /* runs again from the start */
    word[8] = 2;
    CHECK_EQ(poll_for(&t, 10, 1000), 6);
    CHECK_EQ(word[1], 1);
    alloc_free(&t, &cs);
    alloc_free(&t, &data);
    stop(&t);
}

/* The worker's round (csfgpu.c Work): poll, and the recovery of an ended
 * group (CsfRecover 1). The newest fence done. */
static u32 work_for(struct wctx *t, u32 rounds, u32 us)
{
    u32 fence = 0, got = 0;

    for (u32 i = 0; i < rounds; i++) {
        if (csf_wddm_poll(&t->w, &fence))
            got = fence;
        if ((t->w.state & CSF_WDDM_HUNG) && csf_wddm_recover(&t->w, &fence))
            got = fence;
        t->h.os.wait(&t->h, us);
    }
    return got;
}

/*
 * The board (2026-12-22, G610Csg 2): after a preemption-related group kill,
 * fences stayed behind and shutdown never finished (dxgkrnl waits for the
 * node to go idle). Whatever is parked, given up or ended, every fence
 * submitted completes by itself within a bound, and a reset or a stop
 * leaves nothing behind.
 */
static void test_preempt_exits(void)
{
    static int dev_a, dev_b, dev_d, ctx_a, ctx_b, ctx_d;
    struct wctx t;
    struct alloc cs, data;
    struct csf_wddm_cmd gated, sb, sd;
    u32 *word;
    int iso;

    for (iso = 0; iso <= 1; iso++) {
        printf("== csf_sched exits (CsfIsolate %d): a parked buffer never submitted again holds nothing for ever\n", iso);
        CHECK_EQ(start(&t, good_cfg()), 0);
        t.w.isolate = (u32)iso;
        CHECK_EQ(csf_wddm_set_lanes(&t.w, 2), 0);
        t.w.preempt = 1;
        CHECK_EQ(alloc_map(&t, &cs, VA_STREAM, 0x10000), 0);
        CHECK_EQ(alloc_map(&t, &data, VA_DATA, 0x1000), 0);
        word = data.mem.kva;
        gated = gcmd(VA_STREAM + 0x100, stream_gated_store(&cs, 0x100, VA_DATA + 0x20, VA_DATA + 4, 1), 1);
        sb = gcmd(VA_STREAM + 0x200, stream_store(&cs, 0x200, VA_DATA + 8, 2), 1);
        sd = gcmd(VA_STREAM + 0x300, stream_store(&cs, 0x300, VA_DATA + 12, 3), 1);
        CHECK_EQ(csf_wddm_submit_full(&t.w, 1, 0, &dev_a, &ctx_a, &gated, 1), 0);
        CHECK_EQ(work_for(&t, 2, 1000), 0);
        CHECK_EQ(csf_wddm_preempt(&t.w), 1);
        /* Work of others behind it: b's on the parked lane, dwm's beside. */
        CHECK_EQ(csf_wddm_submit_full(&t.w, 2, 0, &dev_b, &ctx_b, &sb, 1), 0);
        CHECK_EQ(csf_wddm_submit_full(&t.w, 3, 1, &dev_d, &ctx_d, &sd, 1), 0);
        CHECK_EQ(work_for(&t, 4, 1000), 0);
        CHECK_EQ(word[3], 3);                           /* dwm's ran, its fence waits for b's */
        word[8] = 2;                                    /* a's job could run now: it must not */
        CHECK_EQ(work_for(&t, 15, 100000), 3);          /* 1.5 s: everything is done */
        CHECK_EQ(csf_wddm_busy(&t.w), 0);
        CHECK_EQ(t.w.npre, 0);
        CHECK_EQ(t.w.state, CSF_WDDM_UP);
        CHECK_EQ(word[1], 0);                           /* the given-up job never ran */
        if (iso) {
            CHECK_EQ(word[2], 2);                       /* b's buffer ran on the new group */
            CHECK_EQ(t.w.reset_gen, 0);
        }
        /* The GPU is usable: the same buffer of a, submitted anew, runs once. */
        gated.gen = csf_wddm_gen(&t.w, &dev_a) + 1;
        CHECK_EQ(csf_wddm_submit_full(&t.w, 4, 0, &dev_a, &ctx_a, &gated, 1), 0);
        CHECK_EQ(work_for(&t, 4, 1000), 4);
        CHECK_EQ(word[1], 1);

        printf("== csf_sched exits (CsfIsolate %d): a TDR with buffers parked and a lane ended\n", iso);
        word[8] = 0;
        word[1] = 0;
        gated.gen = csf_wddm_gen(&t.w, &dev_a) + 1;
        CHECK_EQ(csf_wddm_submit_full(&t.w, 5, 0, &dev_a, &ctx_a, &gated, 1), 0);
        CHECK_EQ(csf_wddm_submit_full(&t.w, 6, 1, &dev_d, &ctx_d, &gated, 1), 0);
        CHECK_EQ(work_for(&t, 2, 1000), 0);
        CHECK_EQ(csf_wddm_preempt(&t.w), 2);
        csf_wddm_context_gone(&t.w, &ctx_d);            /* the high lane is ended */
        CHECK_EQ(csf_wddm_submit_full(&t.w, 7, 0, &dev_b, &ctx_b, &sb, 1), 0);
        CHECK_EQ(csf_wddm_reset(&t.w), 0);              /* dxgkrnl's reset drops everything */
        CHECK_EQ(csf_wddm_busy(&t.w), 0);
        CHECK_EQ(t.w.npre, 0);
        CHECK_EQ(t.w.state, CSF_WDDM_UP);
        CHECK_EQ(grp(&t, t.w.group)->suspended, 0);
        CHECK_EQ(grp(&t, t.w.high_group)->suspended, 0);
        word[2] = 0;
        sb.gen = csf_wddm_gen(&t.w, &dev_b) + 1;
        CHECK_EQ(csf_wddm_submit_full(&t.w, 8, 0, &dev_b, &ctx_b, &sb, 1), 0);
        CHECK_EQ(work_for(&t, 4, 1000), 8);
        CHECK_EQ(word[2], 2);
        CHECK_EQ(word[1], 0);                           /* the parked job never ran */

        printf("== csf_sched exits (CsfIsolate %d): stopping with buffers parked and a lane ended\n", iso);
        word[8] = 0;
        gated.gen = csf_wddm_gen(&t.w, &dev_a) + 1;
        CHECK_EQ(csf_wddm_submit_full(&t.w, 9, 0, &dev_a, &ctx_a, &gated, 1), 0);
        CHECK_EQ(csf_wddm_submit_full(&t.w, 10, 1, &dev_d, &ctx_d, &gated, 1), 0);
        CHECK_EQ(work_for(&t, 2, 1000), 0);
        CHECK_EQ(csf_wddm_preempt(&t.w), 2);
        csf_wddm_context_gone(&t.w, &ctx_d);
        CHECK_EQ(csf_wddm_submit_full(&t.w, 11, 0, &dev_b, &ctx_b, &sb, 1), 0);
        alloc_free(&t, &cs);
        alloc_free(&t, &data);
        stop(&t);                                       /* no sim error, nothing leaked */
        gated.gen = sb.gen = 1;
    }
}

static u8 *slurp(const char *path, usize *size)
{
    FILE *f = fopen(path, "rb");
    u8 *b;
    long n;

    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    b = malloc((usize)n);
    if (b && fread(b, 1, (usize)n, f) != (usize)n) {
        free(b);
        b = NULL;
    }
    fclose(f);
    *size = (usize)n;
    return b;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : getenv("G610_FW");

    if (!path || !(fw = slurp(path, &fw_size))) {
        fprintf(stderr, "usage: %s path/to/arch10.8/mali_csffw.bin\n", argv[0]);
        return 2;
    }
    test_core_suspend();
    test_lanes();
    test_lane_recover();
    test_preempt();
    test_isolate_lanes();
    test_preempt_exits();
    free(fw);
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
