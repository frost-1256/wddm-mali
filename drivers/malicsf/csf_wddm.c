// SPDX-License-Identifier: GPL-2.0
/*
 * maliwddm's CSF backend without the WDK: see csf_wddm.h and
 * docs/G610-M4.md. The core's own entry points do the work; this file only
 * decides what the WDDM driver's one VM, its groups (one, or one per lane
 * with G610Csg) and their queues are, and keeps dxgkrnl's fences in order
 * against the queues' seqnos.
 */
#include "csf_wddm.h"

#define CTX(d)          ((d)->os->p.ctx)

static void hang_free(struct csf_wddm *w, struct csf_vm *vm);
static void probe_free(struct csf_wddm *w, struct csf_vm *vm);

static u32 popcount64(u64 x)
{
    u32 n = 0;

    for (; x; x &= x - 1)
        n++;
    return n;
}

struct csf_vm *csf_wddm_vm(struct csf_wddm *w)
{
    return w->file_open && w->vm_id ? csf_vm_get(&w->f, w->vm_id) : NULL;
}

static u32 *lane_handle(struct csf_wddm *w, u32 lane)
{
    return lane == CSF_WDDM_LANE_HIGH ? &w->high_group : &w->group;
}

static struct csf_group *lgroup(struct csf_wddm *w, u32 lane)
{
    u32 h = *lane_handle(w, lane);

    return w->file_open && h ? w->f.groups[h - 1] : NULL;
}

static struct csf_queue *lqueue(struct csf_wddm *w, u32 lane)
{
    struct csf_group *g = lgroup(w, lane);

    return g ? g->queues[0] : NULL;
}

/* The normal lane's queue: the only one with G610Csg 0, and where the hang
 * test and the probe run. */
static struct csf_queue *wqueue(struct csf_wddm *w)
{
    return lqueue(w, CSF_WDDM_LANE_NORMAL);
}

/* One group, one queue with the largest ring, every core, MEDIUM priority:
 * what Mesa's gallium driver asks for itself (pan_csf.c), made once. The
 * high lane's is the same at HIGH: panthor gives CSG slots their
 * CSG_EP_REQ priority from the group's (tick_ctx_apply()), and the
 * firmware hands the cores to the higher one first. */
static int group_make(struct csf_wddm *w, u32 lane)
{
    struct csf_dev *d = w->d;
    struct {
        struct csf_group_create_args a;
        struct csf_queue_create q;
    } m;
    u32 shaders = popcount64(d->info.shader_present), tilers = popcount64(d->info.tiler_present);
    s32 r;

    memset(&m, 0, sizeof(m));
    m.q.priority = 1;
    m.q.ringbuf_size = CSF_WDDM_RING;
    m.a.queues.stride = sizeof(m.q);
    m.a.queues.count = 1;
    m.a.queues.array = (u64)((u8 *)&m.q - (u8 *)&m);
    m.a.max_compute_cores = (u8)CSF_MIN(shaders, 64u);
    m.a.max_fragment_cores = (u8)CSF_MIN(shaders, 64u);
    m.a.max_tiler_cores = (u8)CSF_MAX(CSF_MIN(tilers, 64u), 1u);
    m.a.priority = (u8)(lane == CSF_WDDM_LANE_HIGH ? CSF_GROUP_PRIORITY_HIGH : 1u);
    m.a.compute_core_mask = d->info.shader_present;
    m.a.fragment_core_mask = d->info.shader_present;
    m.a.tiler_core_mask = d->info.tiler_present;
    m.a.vm_id = w->vm_id;
    r = csf_group_create(d, &w->f, (u8 *)&m, sizeof(m));
    if (r) {
        csf_log(d, lane == CSF_WDDM_LANE_HIGH ? "CsfWddmHighGroupCreate" : "CsfWddmGroupCreate", (u32)r);
        return r;
    }
    *lane_handle(w, lane) = m.a.group_handle;
    return 0;
}

/* Every lane's group. Without the high lane's, everything goes on the
 * normal lane, as with G610Csg 0. */
static int groups_make(struct csf_wddm *w)
{
    int r = group_make(w, CSF_WDDM_LANE_NORMAL);

    if (!r && w->lanes > 1 && group_make(w, CSF_WDDM_LANE_HIGH)) {
        w->lanes = 1;
        csf_log(w->d, "CsfWddmLanes", 1);
    }
    return r;
}

/* The kernel file, the VM (the default split: the user range is the lower
 * half, so [32 MB, 4 GB) of the allocations is in it) and the group. */
static int start(struct csf_wddm *w)
{
    struct csf_vm_create_args a;
    s32 r;

    csf_file_open(w->d, &w->f);
    w->f.kernel = 1;
    w->file_open = 1;
    memset(&a, 0, sizeof(a));
    r = csf_vm_create(w->d, &w->f, (u8 *)&a, sizeof(a));
    if (r)
        return r;
    w->vm_id = a.id;
    return groups_make(w);
}

int csf_wddm_init(struct csf_wddm *w, struct csf_dev *d, const struct csf_os *os, const u8 *fw,
                  usize fw_size)
{
    int r;

    memset(w, 0, sizeof(*w));
    w->d = d;
    w->os = os;
    w->lanes = 1;
    w->fw = fw;
    w->fw_size = fw_size;
    r = csf_init(d, os, fw, fw_size);
    if (r)
        return r;
    r = start(w);
    if (r)
        return r;
    w->state = CSF_WDDM_UP;
    csf_log(d, "CsfWddmUp", 1);
    return 0;
}

void csf_wddm_fini(struct csf_wddm *w)
{
    u32 i;

    if (!w->d)
        return;
    if (w->file_open) {
        csf_file_close(w->d, &w->f);
        w->file_open = 0;
    }
    hang_free(w, NULL);
    probe_free(w, NULL);
    csf_fini(w->d);
    for (i = 0; i < w->nmaps; i++)
        csf_free(w->d, w->maps[i].pa);
    csf_free(w->d, w->maps);
    w->maps = NULL;
    w->nmaps = w->cap = 0;
    w->group = w->high_group = w->vm_id = 0;
    w->state = 0;
}

int csf_wddm_set_lanes(struct csf_wddm *w, u32 n)
{
    int r;

    if (n < 1 || n > CSF_WDDM_LANES)
        return -MK_EINVAL;
    if (n == w->lanes)
        return 0;
    if (n == 1) {
        if (w->count)
            return -MK_EBUSY;
        struct csf_group *g = lgroup(w, CSF_WDDM_LANE_HIGH);

        if (g) {
            csf_group_kill(w->d, g, 0, -MK_ECANCELED);
            if (g->slot >= 0)
                return -MK_EIO;
            (void)csf_group_destroy(w->d, &w->f, w->high_group);
        }
        w->high_group = 0;
        w->lanes = 1;
        return 0;
    }
    if (!(w->state & CSF_WDDM_UP))
        return -MK_ENODEV;
    r = group_make(w, CSF_WDDM_LANE_HIGH);
    if (r)
        return r;
    w->lanes = n;
    csf_log(w->d, "CsfWddmLanes", n);
    return 0;
}

/* ---------------------------------------------------------------- */
/* Allocations                                                       */
/* ---------------------------------------------------------------- */

static u32 map_find(const struct csf_wddm *w, u64 va)
{
    u32 lo = 0, hi = w->nmaps;

    while (lo < hi) {
        u32 mid = (lo + hi) / 2;

        if (w->maps[mid].va < va)
            lo = mid + 1;
        else
            hi = mid;
    }
    return lo;
}

static void map_drop(struct csf_wddm *w, u32 i)
{
    struct csf_vm *vm = csf_wddm_vm(w);

    if (vm)
        csf_vm_unmap_pages(w->d, vm, w->maps[i].va, w->maps[i].pages);
    csf_free(w->d, w->maps[i].pa);
    memmove(&w->maps[i], &w->maps[i + 1], (usize)(w->nmaps - i - 1) * sizeof(w->maps[0]));
    w->nmaps--;
}

int csf_wddm_map(struct csf_wddm *w, u64 va, const u64 *pa, u64 pages, u32 flags)
{
    struct csf_vm *vm = csf_wddm_vm(w);
    struct csf_wddm_map e;
    u64 end;
    u32 i;
    int r;

    if (!pages || (va & 4095) || pages > (1ull << 36) / 4096 || va + pages * 4096 < va)
        return -MK_EINVAL;
    end = va + pages * 4096;
    if (vm && (va < vm->user_start || end > vm->user_end))
        return -MK_EINVAL;
    i = map_find(w, va);
    if (i < w->nmaps && w->maps[i].va == va)
        map_drop(w, i);         /* mapped again: the new pages win */
    i = map_find(w, va);
    if ((i < w->nmaps && w->maps[i].va < end) ||
        (i > 0 && w->maps[i - 1].va + w->maps[i - 1].pages * 4096 > va))
        return -MK_EINVAL;      /* overlaps another allocation */
    if (w->nmaps == w->cap) {
        u32 cap = w->cap ? w->cap * 2 : 256;
        struct csf_wddm_map *n = csf_zalloc(w->d, (usize)cap * sizeof(*n));

        if (!n)
            return -MK_ENOMEM;
        if (w->nmaps)
            memcpy(n, w->maps, (usize)w->nmaps * sizeof(*n));
        csf_free(w->d, w->maps);
        w->maps = n;
        w->cap = cap;
    }
    e.va = va;
    e.pages = pages;
    e.flags = flags;
    e.pa = csf_zalloc(w->d, (usize)pages * sizeof(u64));
    if (!e.pa)
        return -MK_ENOMEM;
    memcpy(e.pa, pa, (usize)pages * sizeof(u64));
    /* With the GPU dead (a failed reset) the mapping is only remembered,
     * for the next reset to put in. */
    if (vm) {
        r = csf_vm_map_pages(w->d, vm, va, e.pa, pages, flags);
        if (r) {
            csf_free(w->d, e.pa);
            return r;
        }
    }
    memmove(&w->maps[i + 1], &w->maps[i], (usize)(w->nmaps - i) * sizeof(w->maps[0]));
    w->maps[i] = e;
    w->nmaps++;
    return 0;
}

void csf_wddm_unmap(struct csf_wddm *w, u64 va)
{
    u32 i = map_find(w, va);

    if (i < w->nmaps && w->maps[i].va == va)
        map_drop(w, i);
}

static int remap_all(struct csf_wddm *w)
{
    struct csf_vm *vm = csf_wddm_vm(w);
    u32 i;
    int r;

    if (!vm)
        return -MK_ENODEV;
    for (i = 0; i < w->nmaps; i++) {
        r = csf_vm_map_pages(w->d, vm, w->maps[i].va, w->maps[i].pa, w->maps[i].pages, w->maps[i].flags);
        if (r)
            return r;
    }
    return 0;
}

/* ---------------------------------------------------------------- */
/* Submissions                                                       */
/* ---------------------------------------------------------------- */

/* The register now, after every CPU write the jobs may read: a flush the
 * GPU starts after this point is one the jobs may skip. Values the core
 * refuses (bits 24 to 30) become 0, which always flushes. */
static u32 flush_id(struct csf_wddm *w)
{
    u32 v;

    if (w->flush_mode & CSF_WDDM_FLUSH_NO_SKIP)
        return 0;
    v = csf_rd(w->d, CSF_GPU_LATEST_FLUSH_ID);
    return (v & 0x7f000000u) ? 0 : v;
}

int csf_wddm_submit(struct csf_wddm *w, u32 fence, const struct csf_wddm_cmd *cmds, u32 n)
{
    return csf_wddm_submit_full(w, fence, 0, NULL, NULL, cmds, n);
}

int csf_wddm_submit_owned(struct csf_wddm *w, u32 fence, const void *owner, const struct csf_wddm_cmd *cmds,
                          u32 n)
{
    return csf_wddm_submit_full(w, fence, 0, owner, NULL, cmds, n);
}

int csf_wddm_submit_prio(struct csf_wddm *w, u32 fence, u32 prio, const struct csf_wddm_cmd *cmds, u32 n)
{
    return csf_wddm_submit_full(w, fence, prio, NULL, NULL, cmds, n);
}

int csf_wddm_submit_ctx(struct csf_wddm *w, u32 fence, u32 prio, const void *ctx,
                        const struct csf_wddm_cmd *cmds, u32 n)
{
    return csf_wddm_submit_full(w, fence, prio, NULL, ctx, cmds, n);
}

/* ---------------------------------------------------------------- */
/* Reset generations, per device with isolate                        */
/* ---------------------------------------------------------------- */

static struct csf_wddm_lost *lost_entry(struct csf_wddm *w, const void *owner, int make)
{
    u32 i, free = CSF_WDDM_OWNERS;

    if (!owner)
        return NULL;
    for (i = 0; i < CSF_WDDM_OWNERS; i++) {
        if (w->lost[i].owner == owner)
            return &w->lost[i];
        if (!w->lost[i].owner && free == CSF_WDDM_OWNERS)
            free = i;
    }
    if (!make || free == CSF_WDDM_OWNERS)
        return NULL;
    w->lost[free].owner = owner;
    w->lost[free].lost = 0;
    return &w->lost[free];
}

u32 csf_wddm_gen(const struct csf_wddm *w, const void *owner)
{
    u32 i;

    if (owner)
        for (i = 0; i < CSF_WDDM_OWNERS; i++)
            if (w->lost[i].owner == owner)
                return w->reset_gen + w->lost[i].lost;
    return w->reset_gen;
}

/* The device whose job was running when the group ended: its contexts
 * start again, nobody else's. No room to say so, or the TDR test's job
 * asked for from no device (m5test escapes on the adapter): everyone's
 * (reset_gen), as without isolate. */
static void blame(struct csf_wddm *w, const void *owner, int hang)
{
    struct csf_wddm_lost *l;

    if (!owner) {
        if (hang) {
            w->reset_gen++;
            csf_log(w->d, "CsfWddmIsolateFull", w->reset_gen);
        }
        return;
    }
    l = lost_entry(w, owner, 1);
    if (l) {
        l->lost++;
        w->isolated++;
        csf_log(w->d, "CsfWddmIsolated", w->isolated);
    } else {
        w->reset_gen++;
        csf_log(w->d, "CsfWddmIsolateFull", w->reset_gen);
    }
}

/*
 * Where a lane's stream stood when its group ended, from the queue's sync
 * object (the seqno its jobs add, panthor's syncobj_64b: what completed,
 * also when the core ended the group before it looked). A lane's jobs run
 * one after the other (each waits for every scoreboard before its
 * SYNC_ADD64), so the job after the last one done is the one that was
 * running. *done: that seqno. *first: the oldest submission of the lane
 * not done (in the whole queue's order), *running: the one holding the
 * running job, -1 none (nothing was running, or the job was csf_wddm_hang's
 * or the probe's). *owner: the device of the running job. 1 if that job is
 * csf_wddm_hang's (the normal lane only).
 */
static int find_running(struct csf_wddm *w, u32 lane, u64 *done, int *first, int *running,
                        const void **owner)
{
    struct csf_group *g = lgroup(w, lane);
    struct csf_queue *q = lqueue(w, lane);
    u64 cur;
    u32 i;

    *first = *running = -1;
    *owner = NULL;
    *done = 0;
    if (!g || !q)
        return 0;
    *done = ((volatile const u64 *)g->syncobjs.kva)[(usize)q->index * 2];
    if (*done < q->completed)
        *done = q->completed;
    cur = *done + 1;
    if (lane == CSF_WDDM_LANE_NORMAL && w->hang.size && w->hang_seqno == cur) {
        *owner = w->hang_owner;
        for (i = 0; i < w->count; i++) {
            const struct csf_wddm_sub *e = &w->q[(w->head + i) % CSF_WDDM_DEPTH];

            if ((e->lane == lane && e->seqno > *done) || e->pin > *done) {
                *first = (int)i;
                break;
            }
        }
        return 1;
    }
    for (i = 0; i < w->count; i++) {
        const struct csf_wddm_sub *e = &w->q[(w->head + i) % CSF_WDDM_DEPTH];

        if (*first < 0 && ((e->lane == lane && e->seqno > *done) ||
                           (lane == CSF_WDDM_LANE_NORMAL && e->pin > *done)))
            *first = (int)i;
        if (e->lane != lane)
            continue;
        if (e->first && e->first <= cur && cur <= e->seqno && e->seqno != ~0ull) {
            *running = (int)i;
            *owner = e->owner;
            break;
        }
    }
    return 0;
}

/* The jobs of e go on its lane's queue: its seqno (last job), first, and
 * the pin (the hang test's or the probe's job) it waits for too. With no
 * jobs it is done when the one before it is (fences complete in order). */
static void sub_run(struct csf_wddm *w, struct csf_wddm_sub *e)
{
    u32 i, h, n = e->ncmds, gen = csf_wddm_gen(w, e->owner), lane = e->lane;
    u64 seq = 0;

    e->first = 0;
    /* Built before the last reset: dxgkrnl held it, or the worker had not
     * taken it yet. Its context's group was refused since (the shim), and
     * the context starts again with a new tiler heap; its streams name the
     * old one, and on a fresh group they would run with no HEAP_SET at all
     * (CS_INSTR_INVALID on the first HEAP_OPERATION, the board's 0x3149).
     * Nothing of it runs; the fence completes with the one before it. */
    for (i = 0; i < n; i++)
        if (e->cmds[i].gen && e->cmds[i].gen - 1 != gen) {
            if (w->stale++ == 0)
                csf_log(w->d, "CsfWddmFirstStaleGen", e->cmds[i].gen - 1);
            if (w->stale <= 16 || !(w->stale & (w->stale - 1)))
                csf_log(w->d, "CsfWddmStale", w->stale);
            n = 0;
            break;
        }
    h = *lane_handle(w, lane);
    for (i = 0; i < n; i++) {
        struct {
            struct csf_group_submit_args a;
            struct csf_queue_submit qs;
        } m;
        struct csf_queue *q = lqueue(w, lane);
        s32 r = -MK_ENODEV;

        memset(&m, 0, sizeof(m));
        m.a.group_handle = h;
        m.a.queue_submits.stride = sizeof(m.qs);
        m.a.queue_submits.count = 1;
        m.a.queue_submits.array = (u64)((u8 *)&m.qs - (u8 *)&m);
        m.qs.queue_index = 0;
        m.qs.stream_addr = e->cmds[i].stream_addr;
        m.qs.stream_size = e->cmds[i].stream_size;
        if (q && (w->state & CSF_WDDM_UP)) {
            m.qs.latest_flush = flush_id(w);
            r = csf_group_submit(w->d, &w->f, (u8 *)&m, sizeof(m));
        }
        if (r == 0) {
            if (seq != ~0ull)
                seq = q->submitted;
            if (!e->first)
                e->first = q->submitted;
            w->jobs++;
            w->lane_jobs[lane]++;
        } else {
            /* The group has ended (or there is none): this never completes,
             * and neither does anything after it until the reset. */
            if (w->refused++ == 0)
                csf_log(w->d, "CsfWddmFirstRefusal", (u32)r);
            seq = ~0ull;
        }
    }
    e->seqno = seq;
    e->pin = w->pin;
}

/* ---------------------------------------------------------------- */
/* Preemption (G610Csg 2)                                            */
/* ---------------------------------------------------------------- */

/* What a DMA buffer runs: FNV-1a over its streams. */
static u32 cmds_sig(const struct csf_wddm_cmd *cmds, u32 n)
{
    u32 h = 2166136261u ^ n, i, k;

    for (i = 0; i < n; i++) {
        u64 v[2];

        v[0] = cmds[i].stream_addr;
        v[1] = cmds[i].stream_size;
        for (k = 0; k < 16; k++)
            h = (h ^ (u8)(v[k / 8] >> ((k % 8) * 8))) * 16777619u;
    }
    return h;
}

static void pre_drop(struct csf_wddm *w, u32 k)
{
    memmove(&w->pre[k], &w->pre[k + 1], (usize)(w->npre - k - 1) * sizeof(w->pre[0]));
    w->npre--;
}

/* Its jobs have all completed (or it has none): nothing of it is left in
 * a ring, and parking it holds nothing up. */
static int pre_done(struct csf_wddm *w, const struct csf_wddm_pre *p)
{
    struct csf_queue *q = lqueue(w, p->lane);

    return p->seqno == 0 || (p->seqno != ~0ull && q && p->seqno <= q->completed);
}

/*
 * A handed-back buffer that will not come again as it was (CSF_WDDM_GIVEUP_*).
 * Done: forgotten. Not done: its jobs are still in the suspended ring, and
 * dxgkrnl counts it off the GPU. Letting the lane run them was the board's
 * failure with G610Csg 2 (2026-12-22, 444 given up): a buffer run outside
 * dxgkrnl's control runs on memory VidMm may have paged out (an MMU
 * translation fault on a write into the allocation range) and, once
 * dxgkrnl does submit it again, runs a second time (a tiler pass again on
 * its context's heap: OOM growth, then a CS fatal). So the lane's group is
 * ended instead (lanes_end): its jobs never run, the recovery makes the
 * group again, and every buffer of it comes again and runs from the start.
 */
static void pre_give_up(struct csf_wddm *w, u32 k, u32 why)
{
    if (pre_done(w, &w->pre[k])) {
        w->preempt_expired_done++;
    } else {
        w->lane_end |= 1u << w->pre[k].lane;
        w->preempt_giveup[why]++;
        if (w->preempt_orphans++ < 16 || !(w->preempt_orphans & (w->preempt_orphans - 1)))
            csf_log(w->d, "CsfPreemptOrphans", w->preempt_orphans);
    }
    pre_drop(w, k);
}

/* The lanes a give-up marked: their groups end (the worker's recovery or
 * the TDR take it from there). What they still park: done ones stay to be
 * matched (with nothing to wait for), the others go and run from the
 * start when they come again. */
static void lanes_end(struct csf_wddm *w)
{
    u32 l, k;

    for (l = 0; l < w->lanes; l++) {
        struct csf_group *g;

        if (!(w->lane_end & (1u << l)))
            continue;
        g = lgroup(w, l);
        for (k = 0; k < w->npre;) {
            struct csf_wddm_pre *p = &w->pre[k];

            if (p->lane != l) {
                k++;
            } else if (pre_done(w, p)) {
                p->seqno = p->first = p->pin = 0;
                k++;
            } else {
                pre_drop(w, k);
                w->preempt_dropped++;
            }
        }
        if (g && !g->state) {
            csf_group_kill(w->d, g, CSF_GROUP_STATE_TIMEDOUT, -MK_ECANCELED);
            w->preempt_lane_ends++;
            csf_log(w->d, "CsfPreemptLaneEnds", w->preempt_lane_ends);
        }
    }
    w->lane_end = 0;
}

static u32 pre_find(const struct csf_wddm *w, const void *ctx)
{
    u32 k;

    for (k = 0; k < w->npre && w->pre[k].ctx != ctx; k++)
        ;
    return k;
}

/* A suspended lane goes back on a slot once nothing it holds waits to be
 * submitted again: until then dxgkrnl counts those buffers as off the GPU
 * and may page their allocations out. */
static void lanes_resume(struct csf_wddm *w)
{
    u64 now;
    u32 k, l;
    int r;

    if (!w->preempt || !(w->state & CSF_WDDM_UP))
        return;
    now = csf_now_us(w->d);
    for (k = 0; k < w->npre;) {
        u64 age = now - w->pre[k].at_us;

        if (pre_done(w, &w->pre[k]) ? age > CSF_WDDM_PRE_DONE_MAX_US : age > CSF_WDDM_PRE_MAX_US)
            pre_give_up(w, k, CSF_WDDM_GIVEUP_TIMEOUT);
        else
            k++;
    }
    lanes_end(w);
    for (l = 0; l < w->lanes; l++) {
        struct csf_group *g = lgroup(w, l);

        if (!g || !g->suspended)
            continue;
        for (k = 0; k < w->npre && (w->pre[k].lane != l || pre_done(w, &w->pre[k])); k++)
            ;
        if (k < w->npre)
            continue;
        r = csf_group_resume(w->d, g);
        if (r == 0) {
            w->preempt_resumes++;
            w->resume_busy_since[l] = 0;
        } else if (r == -MK_EBUSY) {
            /* No free slot: not for ever. Its queued work must finish or
             * be recovered, or nothing after it completes. */
            if (!w->resume_busy_since[l])
                w->resume_busy_since[l] = now;
            else if (now - w->resume_busy_since[l] > CSF_WDDM_PRE_MAX_US) {
                w->resume_busy_since[l] = 0;
                w->lane_end |= 1u << l;
                lanes_end(w);
            }
        } else {
            /* Ended (CsgResumeFailed): the next poll finds it HUNG. */
            w->preempt_resume_fails++;
            csf_log(w->d, "CsfPreemptResumeFails", w->preempt_resume_fails);
        }
    }
}

int csf_wddm_preempt(struct csf_wddm *w)
{
    struct csf_dev *d = w->d;
    u64 t0;
    u32 l, i, n;

    if (!d || !(w->state & CSF_WDDM_UP))
        return 0;
    w->preempts++;
    if (!w->count)
        return 0;
    t0 = csf_now_us(d);
    for (l = 0; l < w->lanes; l++) {
        struct csf_group *g = lgroup(w, l);
        int r;

        if (!g || g->suspended || !csf_group_busy(g))
            continue;
        r = csf_group_suspend(d, g);
        if (r == 0) {
            w->preempt_suspends++;
            continue;
        }
        if (r == -MK_EBUSY) {
            /* Not now (the core's rule): nothing is handed back; the
             * caller asks again after the next csf_service. */
            w->preempt_not_now++;
            lanes_resume(w);
            return -MK_EBUSY;
        }
        /* Not acknowledged in time: the group is ended, and the fences
         * stay queued for the recovery (CsfRecover) or the TDR. */
        w->preempt_suspend_fails++;
        csf_log(d, "CsfPreemptSuspendFails", w->preempt_suspend_fails);
        csf_group_kill(d, g, CSF_GROUP_STATE_TIMEDOUT, -MK_ETIMEDOUT);
        lanes_resume(w);
        return -MK_ETIMEDOUT;
    }
    /* Room for what is handed back now: the oldest of an earlier
     * preemption still not submitted again go first. */
    while (w->npre && w->npre + w->count > CSF_WDDM_DEPTH)
        pre_give_up(w, 0, CSF_WDDM_GIVEUP_OVERFLOW);
    n = w->count;
    for (i = 0; i < n; i++) {
        const struct csf_wddm_sub *e = &w->q[(w->head + i) % CSF_WDDM_DEPTH];
        struct csf_wddm_pre *p;

        /* No jobs (a present, a paging buffer): nothing to keep. When it
         * comes again it is a new one with no jobs, which is the same. */
        if (e->seqno == 0) {
            w->preempt_jobless++;
            continue;
        }
        p = &w->pre[w->npre++];

        p->ctx = e->ctx;
        p->sig = e->sig;
        p->lane = e->lane;
        p->seqno = e->seqno;
        p->first = e->first;
        p->pin = e->pin;
        p->at_us = t0;
    }
    w->count = 0;
    w->head = 0;
    w->preempt_handed_back += n;
    t0 = csf_now_us(d) - t0;
    if (t0 > w->preempt_max_us) {
        w->preempt_max_us = (u32)CSF_MIN(t0, 0xffffffffull);
        csf_log(d, "CsfPreemptMaxUs", w->preempt_max_us);
    }
    /* A lane with nothing handed back (it had finished) never stopped. */
    lanes_resume(w);
    return (int)n;
}

void csf_wddm_context_gone(struct csf_wddm *w, const void *ctx)
{
    u32 k;

    if (!ctx)
        return;
    while ((k = pre_find(w, ctx)) < w->npre)
        pre_give_up(w, k, CSF_WDDM_GIVEUP_GONE);
    lanes_resume(w);
}

int csf_wddm_submit_full(struct csf_wddm *w, u32 fence, u32 prio, const void *owner, const void *ctx,
                         const struct csf_wddm_cmd *cmds, u32 n)
{
    struct csf_wddm_sub *e;
    u32 i, sig;

    if (w->count == CSF_WDDM_DEPTH)
        return -MK_EBUSY;
    if (n > CSF_WDDM_MAX_CMDS)
        return -MK_EINVAL;
    for (i = 0; i < n; i++)
        if (cmds[i].queue != 0 || !cmds[i].stream_addr || (cmds[i].stream_addr & 63) ||
            !cmds[i].stream_size || (cmds[i].stream_size & 7))
            return -MK_EINVAL;
    sig = cmds_sig(cmds, n);
    e = &w->q[(w->head + w->count) % CSF_WDDM_DEPTH];
    e->fence = fence;
    e->owner = owner;
    e->ctx = ctx;
    e->sig = sig;
    e->ncmds = n;
    if (n)
        memcpy(e->cmds, cmds, (usize)n * sizeof(*cmds));
    /* Submitted again after a preemption: its jobs are in the lane's ring
     * already (dxgkrnl resubmits a context's preempted buffers first, in
     * their order). Anything else of the context first: the buffers it had
     * handed back will not come again as they were. */
    if (w->npre && (i = pre_find(w, ctx)) < w->npre) {
        if (w->pre[i].sig == sig) {
            u64 us = csf_now_us(w->d) - w->pre[i].at_us;

            if (us > w->preempt_resubmit_max_us) {
                w->preempt_resubmit_max_us = (u32)CSF_MIN(us, 0xffffffffull);
                csf_log(w->d, "CsfPreemptResubmitMaxUs", w->preempt_resubmit_max_us);
            }
            e->lane = w->pre[i].lane;
            e->seqno = w->pre[i].seqno;
            e->first = w->pre[i].first;
            e->pin = w->pre[i].pin;
            pre_drop(w, i);
            w->count++;
            w->last_submitted = fence;
            w->submits++;
            w->preempt_resubmits++;
            lanes_resume(w);
            return 0;
        }
        while ((i = pre_find(w, ctx)) < w->npre)
            pre_give_up(w, i, CSF_WDDM_GIVEUP_MISMATCH);
        lanes_end(w);
    }
    e->lane = (u8)(prio && w->lanes > 1 ? CSF_WDDM_LANE_HIGH : CSF_WDDM_LANE_NORMAL);
    sub_run(w, e);
    w->count++;
    w->last_submitted = fence;
    w->submits++;
    lanes_resume(w);
    return 0;
}

/* Every job of e has completed. */
static int sub_done(struct csf_wddm *w, const struct csf_wddm_sub *e)
{
    struct csf_queue *q = lqueue(w, e->lane), *q0 = wqueue(w);

    if (e->seqno && (!q || e->seqno > q->completed))
        return 0;
    if (e->pin && (!q0 || e->pin > q0->completed))
        return 0;
    return 1;
}

int csf_wddm_poll(struct csf_wddm *w, u32 *fence)
{
    struct csf_group *g;
    int any = 0;
    u32 l;

    if (!(w->state & CSF_WDDM_UP))
        return 0;
    csf_service(w->d);
    /* First: a give-up may end a lane, and this round should see it. */
    lanes_resume(w);
    for (l = 0; l < w->lanes; l++) {
        g = lgroup(w, l);
        if (g && g->state && !(w->state & CSF_WDDM_HUNG)) {
            w->state |= CSF_WDDM_HUNG;
            w->hung_seen++;
            csf_log(w->d, l ? "CsfWddmHighHung" : "CsfWddmHung", g->state);
        }
    }
    w->cs_faults_seen = w->d->cs_faults;
    w->mmu_faults_seen = w->d->mmu_faults;
    while (w->count) {
        const struct csf_wddm_sub *e = &w->q[w->head];

        if (!sub_done(w, e))
            break;
        w->last_completed = e->fence;
        w->any_completed = 1;
        w->completions++;
        any = 1;
        w->head = (w->head + 1) % CSF_WDDM_DEPTH;
        w->count--;
    }
    if (any)
        *fence = w->last_completed;
    return any;
}

u32 csf_wddm_busy(const struct csf_wddm *w)
{
    return w->count;
}

/* ---------------------------------------------------------------- */
/* TDR                                                               */
/* ---------------------------------------------------------------- */

/* csf_wddm_hang's buffer, once its job is gone (the group ended). With
 * vm NULL the VM went with the kernel file. */
static void hang_free(struct csf_wddm *w, struct csf_vm *vm)
{
    if (!w->hang.size)
        return;
    if (vm && w->hang_va)
        csf_vm_kunmap(w->d, vm, w->hang_va, w->hang.size);
    w->os->mem_free(CTX(w->d), &w->hang);
    memset(&w->hang, 0, sizeof(w->hang));
    w->hang_va = 0;
    w->hang_seqno = 0;
    w->hang_owner = NULL;
}

int csf_wddm_hang(struct csf_wddm *w)
{
    struct csf_vm *vm = csf_wddm_vm(w);
    struct {
        struct csf_group_submit_args a;
        struct csf_queue_submit qs;
    } m;
    u64 *s;
    s32 r;

    if (!vm || !w->group || !(w->state & CSF_WDDM_UP))
        return -MK_ENODEV;
    if (w->hang.size)
        return -MK_EBUSY;
    if (w->os->mem_alloc(CTX(w->d), 4096, 0, &w->hang))
        return -MK_ENOMEM;
    r = csf_vm_kmap(w->d, vm, &w->hang, CSF_BIND_MAP_NOEXEC | CSF_BIND_MAP_UNCACHED, &w->hang_va);
    if (r) {
        w->os->mem_free(CTX(w->d), &w->hang);
        memset(&w->hang, 0, sizeof(w->hang));
        w->hang_va = 0;
        return r;
    }
    /* Until [va + 0x800] > 1: that word stays 0. */
    s = w->hang.kva;
    s[0] = g610_cs_move48(80, w->hang_va + 0x800);
    s[1] = g610_cs_move48(82, 1);
    s[2] = ((u64)53 << 56) | ((u64)80 << 40) | ((u64)82 << 32) | ((u64)1 << 28);    /* SYNC_WAIT64, greater */
    w->os->p.barrier(CTX(w->d));
    memset(&m, 0, sizeof(m));
    m.a.group_handle = w->group;
    m.a.queue_submits.stride = sizeof(m.qs);
    m.a.queue_submits.count = 1;
    m.a.queue_submits.array = (u64)((u8 *)&m.qs - (u8 *)&m);
    m.qs.stream_addr = w->hang_va;
    m.qs.stream_size = 3 * 8;
    m.qs.latest_flush = flush_id(w);
    r = csf_group_submit(w->d, &w->f, (u8 *)&m, sizeof(m));
    if (r) {
        hang_free(w, vm);
        return r;
    }
    /* Every submission from now on comes after it. */
    w->pin = wqueue(w)->submitted;
    w->hang_seqno = w->pin;
    w->hangs++;
    csf_log(w->d, "CsfWddmHangTest", w->hangs);
    return 0;
}

/* ---------------------------------------------------------------- */
/* The write probe                                                   */
/* ---------------------------------------------------------------- */

static void probe_free(struct csf_wddm *w, struct csf_vm *vm)
{
    if (!w->probe.size)
        return;
    if (vm && w->probe_va)
        csf_vm_kunmap(w->d, vm, w->probe_va, w->probe.size);
    w->os->mem_free(CTX(w->d), &w->probe);
    memset(&w->probe, 0, sizeof(w->probe));
    w->probe_va = 0;
    w->probe_seqno = 0;
}

int csf_wddm_probe(struct csf_wddm *w, u64 va, u32 value, struct csf_wddm_probe *out)
{
    struct csf_vm *vm = csf_wddm_vm(w);
    struct {
        struct csf_group_submit_args a;
        struct csf_queue_submit qs;
    } m;
    u64 *s;
    u32 i, n = 0;
    s32 r;

    memset(out, 0, sizeof(*out));
    if (!vm || !w->group || !(w->state & CSF_WDDM_UP) || (va & 3))
        return -MK_ENODEV;
    out->pte = csf_vm_lookup(w->d, vm, va);
    i = map_find(w, va + 1);
    if (i > 0 && va < w->maps[i - 1].va + w->maps[i - 1].pages * 4096)
        out->rec_pa = w->maps[i - 1].pa[(va - w->maps[i - 1].va) >> 12] + (va & 4095);
    /* Not mapped: the job would fault and end the group. */
    if (!out->pte)
        return -MK_EFAULT;
    /* The previous probe's buffer, if its job ran. */
    if (w->probe.size) {
        struct csf_queue *q = wqueue(w);

        if (!q || q->completed < w->probe_seqno)
            return -MK_EBUSY;
        probe_free(w, vm);
    }
    if (w->os->mem_alloc(CTX(w->d), 4096, 0, &w->probe))
        return -MK_ENOMEM;
    r = csf_vm_kmap(w->d, vm, &w->probe, CSF_BIND_MAP_NOEXEC | CSF_BIND_MAP_UNCACHED, &w->probe_va);
    if (r) {
        w->os->mem_free(CTX(w->d), &w->probe);
        memset(&w->probe, 0, sizeof(w->probe));
        w->probe_va = 0;
        return r;
    }
    s = w->probe.kva;
    s[n++] = g610_cs_move48(80, va);
    s[n++] = g610_cs_move32(10, value);
    s[n++] = g610_cs_store_multiple(10, 80, 1, 0);
    s[n++] = g610_cs_wait(1);   /* before r10 and r80 change */
    s[n++] = g610_cs_move48(80, w->probe_va + 0x800);
    s[n++] = g610_cs_move32(10, ~value);
    s[n++] = g610_cs_store_multiple(10, 80, 1, 0);
    s[n++] = g610_cs_wait(1);
    w->os->p.barrier(CTX(w->d));
    memset(&m, 0, sizeof(m));
    m.a.group_handle = w->group;
    m.a.queue_submits.stride = sizeof(m.qs);
    m.a.queue_submits.count = 1;
    m.a.queue_submits.array = (u64)((u8 *)&m.qs - (u8 *)&m);
    m.qs.stream_addr = w->probe_va;
    m.qs.stream_size = n * 8;
    m.qs.latest_flush = flush_id(w);
    r = csf_group_submit(w->d, &w->f, (u8 *)&m, sizeof(m));
    if (r) {
        probe_free(w, vm);
        return r;
    }
    w->probe_seqno = wqueue(w)->submitted;
    w->probe_value = value;
    /* A DMA buffer after this completes after it. */
    w->pin = w->probe_seqno;
    w->probes++;
    return 0;
}

int csf_wddm_probe_done(struct csf_wddm *w, struct csf_wddm_probe *out)
{
    struct csf_queue *q = wqueue(w);

    out->done = w->probe.size && q && q->completed >= w->probe_seqno;
    out->control = w->probe.size ? ((volatile u32 *)w->probe.kva)[0x800 / 4] : 0;
    return out->done;
}

/* The MCU again: it is stopped first, so that the kernel file's objects
 * (a group whose TERMINATE was never acknowledged among them) can go with
 * nothing running; then the firmware is booted from scratch and the VM
 * rebuilt from the mappings. The UMDs' heaps were in the old VM. */
static int full_reset(struct csf_wddm *w)
{
    struct csf_dev *d = w->d;
    int r;

    w->resets_full++;
    memset(w->heaps, 0, sizeof(w->heaps));
    csf_fini(d);
    if (w->file_open) {
        csf_file_close(d, &w->f);
        w->file_open = 0;
    }
    hang_free(w, NULL);
    probe_free(w, NULL);
    w->group = w->high_group = w->vm_id = 0;
    r = csf_init(d, w->os, w->fw, w->fw_size);
    if (!r)
        r = start(w);
    if (!r)
        r = remap_all(w);
    if (r) {
        w->state = CSF_WDDM_DEAD;
        w->reset_failures++;
        csf_log(d, "CsfWddmResetFailed", (u32)r);
        return r;
    }
    w->state = CSF_WDDM_UP;
    csf_log(d, "CsfWddmResetsFull", w->resets_full);
    return 0;
}

int csf_wddm_reset(struct csf_wddm *w)
{
    struct csf_dev *d = w->d;
    struct csf_vm *vm;
    int full = 0;
    u32 l;

    w->count = 0;
    w->head = 0;
    w->pin = 0;
    w->npre = 0;                /* their jobs go with the groups */
    w->reset_gen++;
    if (!d || (w->state & CSF_WDDM_DEAD) || !(w->state & CSF_WDDM_UP))
        return d ? full_reset(w) : -MK_ENODEV;
    /* Every lane's jobs fail and its CSG is terminated (if the core has not
     * done that already, at its own timeout or a fatal error). */
    for (l = 0; l < w->lanes; l++) {
        struct csf_group *g = lgroup(w, l);

        if (!g)
            continue;
        csf_group_kill(d, g, 0, -MK_ECANCELED);
        /* TERMINATE not acknowledged: the firmware may still be running
         * the group, and the slot stays out of use. */
        if (g->slot >= 0)
            full = 1;
    }
    if (!full) {
        for (l = 0; l < w->lanes; l++)
            if (*lane_handle(w, l)) {
                (void)csf_group_destroy(d, &w->f, *lane_handle(w, l));
                *lane_handle(w, l) = 0;
            }
        hang_free(w, csf_wddm_vm(w));
        probe_free(w, csf_wddm_vm(w));
        /* An MMU fault made the VM unusable for its groups (malicsf's rule
         * for a process's VM); here it is everyone's, and the group that
         * faulted is gone. */
        vm = csf_wddm_vm(w);
        if (vm)
            vm->unusable = 0;
        full = !vm || groups_make(w) != 0;
    }
    if (full)
        return full_reset(w);
    w->resets_group++;
    w->state = CSF_WDDM_UP;
    csf_log(d, "CsfWddmResetsGroup", w->resets_group);
    return 0;
}

/* A lane's group ended and made again in the same VM, the firmware kept:
 * 0, or -1 when the TERMINATE was not acknowledged (the group stays, its
 * slot out of use) or the new group did not start. Either way
 * csf_wddm_reset then reboots the MCU. What a preemption handed back on it
 * went with it: those buffers run anew when they come again. */
static int group_renew(struct csf_wddm *w, u32 lane)
{
    struct csf_dev *d = w->d;
    struct csf_group *g = lgroup(w, lane);
    struct csf_vm *vm;
    u32 k;

    /* Before the group goes: which of its parked buffers had finished. */
    for (k = 0; k < w->npre;)
        if (w->pre[k].lane != lane) {
            k++;
        } else if (g && w->pre[k].seqno != ~0ull && w->pre[k].seqno <= g->queues[0]->completed) {
            /* Done before the group ended: still to be matched, nothing to wait for. */
            w->pre[k].seqno = w->pre[k].first = w->pre[k].pin = 0;
            k++;
        } else {
            pre_drop(w, k);
        }
    if (g) {
        csf_group_kill(d, g, 0, -MK_ECANCELED);
        if (g->slot >= 0)
            return -1;
        (void)csf_group_destroy(d, &w->f, *lane_handle(w, lane));
        *lane_handle(w, lane) = 0;
        if (lane == CSF_WDDM_LANE_NORMAL) {
            hang_free(w, csf_wddm_vm(w));
            probe_free(w, csf_wddm_vm(w));
        }
    }
    if (lane == CSF_WDDM_LANE_NORMAL) {
        /* The pins name the old queue's seqnos. */
        w->pin = 0;
        for (k = 0; k < w->count; k++)
            w->q[(w->head + k) % CSF_WDDM_DEPTH].pin = 0;
        for (k = 0; k < w->npre; k++)
            w->pre[k].pin = 0;
    }
    vm = csf_wddm_vm(w);
    if (!vm)
        return -1;
    vm->unusable = 0;
    return group_make(w, lane) ? -1 : 0;
}

/* Where each lane stood (find_running) and whose job to blame. */
struct lane_pos {
    u64 done;
    int first, running, hang;
    const void *owner;
};

int csf_wddm_reset_engine(struct csf_wddm *w, u32 *aborted)
{
    struct lane_pos p[CSF_WDDM_LANES];
    int first = -1;
    u32 l, guilty = 0;

    memset(p, 0, sizeof(p));
    *aborted = 0;
    if (!w->d || (w->state & CSF_WDDM_DEAD) || !(w->state & CSF_WDDM_UP))
        return -MK_EIO;
    /* The packet in execution is the oldest not done, on whichever lane:
     * its lane's running job is the one to blame. */
    for (l = 0; l < w->lanes; l++) {
        p[l].hang = find_running(w, l, &p[l].done, &p[l].first, &p[l].running, &p[l].owner);
        if (p[l].first >= 0 && (first < 0 || p[l].first < first)) {
            first = p[l].first;
            guilty = l;
        }
    }
    /* The TDR test's job is no packet of dxgkrnl's: none named (the one
     * behind it is not to blame). */
    if (first >= 0 && !p[guilty].hang)
        *aborted = w->q[(w->head + (u32)first) % CSF_WDDM_DEPTH].fence;
    for (l = 0; l < w->lanes; l++)
        if (group_renew(w, l)) {
            csf_log(w->d, "CsfWddmEngineResetFailed", w->resets_engine);
            return -MK_EIO;
        }
    w->count = 0;
    w->head = 0;
    w->pin = 0;
    w->npre = 0;
    /* Nothing queued: the normal lane's (the TDR test's job, or nobody). */
    blame(w, p[guilty].owner, p[guilty].hang);
    /* The other lane's running job was cut short too. dxgkrnl submits it
     * again, and on the same tiler heap a second pass finds the chunks of
     * the first still taken (G610Csg 2 on the board: heap growth, then a CS
     * fatal). Its device starts again as well, as in recover_isolated. */
    for (l = 0; l < w->lanes; l++)
        if (l != guilty && p[l].owner && p[l].owner != p[guilty].owner)
            blame(w, p[l].owner, p[l].hang);
    w->state = CSF_WDDM_UP;
    w->resets_group++;
    w->resets_engine++;
    csf_log(w->d, "CsfWddmResetsEngine", w->resets_engine);
    return 0;
}

/* csf_wddm_recover with isolate: 1 and *fence if any completed, 0 if not,
 * -1 if the firmware has to go (nothing done yet). Only the lanes whose
 * group ended are made again; the other one goes on as it was. */
static int recover_isolated(struct csf_wddm *w, u32 *fence)
{
    struct lane_pos p[CSF_WDDM_LANES];
    u32 l, i, cut[CSF_WDDM_LANES], keep = 0;
    int ended[CSF_WDDM_LANES] = {0}, any = 0;

    memset(p, 0, sizeof(p));
    memset(cut, 0, sizeof(cut));

    for (l = 0; l < w->lanes; l++) {
        struct csf_group *g = lgroup(w, l);

        ended[l] = !g || g->state != 0;
        if (!ended[l])
            continue;
        p[l].hang = find_running(w, l, &p[l].done, &p[l].first, &p[l].running, &p[l].owner);
        /* Done: everything of the lane before its running one, and the
         * running one (the GPU ran part of it and will not run the rest).
         * With no running one known, the ones before the oldest not done. */
        cut[l] = p[l].running >= 0 ? (u32)p[l].running + 1 : p[l].first >= 0 ? (u32)p[l].first : w->count;
    }
    for (l = 0; l < w->lanes; l++)
        if (ended[l] && group_renew(w, l))
            return -1;
    for (l = 0; l < w->lanes; l++)
        if (ended[l])
            blame(w, p[l].owner, p[l].hang);
    /* The rest never started (each job of a lane waits for the one before):
     * on the new group, in order, the guilty device's as stale. */
    for (i = 0; i < w->count; i++) {
        struct csf_wddm_sub *e = &w->q[(w->head + i) % CSF_WDDM_DEPTH];

        if (!ended[e->lane])
            continue;
        if (i < cut[e->lane]) {
            e->seqno = 0;
            e->pin = 0;
        } else {
            sub_run(w, e);
            keep++;
        }
    }
    w->state = CSF_WDDM_UP;
    w->resets_group++;
    csf_log(w->d, "CsfWddmResetsGroup", w->resets_group);
    w->replayed += keep;
    if (keep)
        csf_log(w->d, "CsfWddmReplayed", w->replayed);
    while (w->count && sub_done(w, &w->q[w->head])) {
        w->last_completed = w->q[w->head].fence;
        w->any_completed = 1;
        w->completions++;
        w->head = (w->head + 1) % CSF_WDDM_DEPTH;
        w->count--;
        any = 1;
    }
    if (any)
        *fence = w->last_completed;
    return any;
}

int csf_wddm_recover(struct csf_wddm *w, u32 *fence)
{
    u32 last = w->last_submitted, queued = w->count;

    if (!(w->state & CSF_WDDM_HUNG) || !w->d)
        return 0;
    w->recoveries++;
    if (w->recoveries <= 16 || !(w->recoveries & (w->recoveries - 1)))
        csf_log(w->d, "CsfWddmRecoveries", w->recoveries);
    if (w->isolate && (w->state & CSF_WDDM_UP) && !(w->state & CSF_WDDM_DEAD)) {
        int r = recover_isolated(w, fence);

        if (r >= 0)
            return r;
        /* The firmware has to go: everyone's contexts start again. */
    }
    /* The group is terminated (or the MCU stopped) before anything is
     * called done: the memory those fences cover is no longer in use. */
    (void)csf_wddm_reset(w);
    if (!queued)
        return 0;
    w->last_completed = last;
    w->any_completed = 1;
    w->completions += queued;
    *fence = last;
    return 1;
}

/* ---------------------------------------------------------------- */
/* MW_CSF_OP_DRM                                                     */
/* ---------------------------------------------------------------- */

s32 csf_wddm_drm(struct csf_wddm *w, const void *owner, u32 nr, u8 *b, usize len)
{
    struct csf_dev *d = w->d;
    u32 k;
    s32 r;

    if (!d || !(w->state & CSF_WDDM_UP) || !d->up)
        return -MK_ENODEV;
    switch (nr) {
    case MALIKM_NR_PANTHOR_DEV_QUERY:
        return csf_dev_query(d, b, len);
    case MALIKM_NR_PANTHOR_VM_GET_STATE: {
        struct csf_vm_get_state_args *a = (struct csf_vm_get_state_args *)b;
        struct csf_vm *vm = csf_wddm_vm(w);

        if (len < sizeof(*a))
            return -MK_EINVAL;
        a->state = !vm || vm->unusable;
        return 0;
    }
    case MALIKM_NR_PANTHOR_TILER_HEAP_CREATE: {
        struct csf_heap_create_args *a = (struct csf_heap_create_args *)b;

        if (len < sizeof(*a) || !owner)
            return -MK_EINVAL;
        for (k = 0; k < CSF_HEAP_MAX && w->heaps[k].owner; k++)
            ;
        if (k == CSF_HEAP_MAX)
            return -MK_ENOMEM;
        a->vm_id = w->vm_id;
        r = csf_heap_create(d, &w->f, b);
        if (r)
            return r;
        w->heaps[k].handle = a->handle;
        w->heaps[k].owner = owner;
        return 0;
    }
    case MALIKM_NR_PANTHOR_TILER_HEAP_DESTROY: {
        struct csf_heap_destroy_args *a = (struct csf_heap_destroy_args *)b;

        if (len < sizeof(*a) || !owner)
            return -MK_EINVAL;
        for (k = 0; k < CSF_HEAP_MAX; k++)
            if (w->heaps[k].owner == owner && w->heaps[k].handle == a->handle)
                break;
        if (k == CSF_HEAP_MAX)
            return -MK_EINVAL;
        w->heaps[k].owner = NULL;
        w->heaps[k].handle = 0;
        return csf_heap_destroy(d, &w->f, a->handle);
    }
    default:
        return -MK_ENOSYS;
    }
}

void csf_wddm_owner_gone(struct csf_wddm *w, const void *owner)
{
    struct csf_wddm_lost *l = lost_entry(w, owner, 0);
    u32 k;

    if (!owner)
        return;
    if (l) {
        l->owner = NULL;
        l->lost = 0;
    }
    if (w->hang_owner == owner)
        w->hang_owner = NULL;
    for (k = 0; k < CSF_HEAP_MAX; k++)
        if (w->heaps[k].owner == owner) {
            if (w->file_open)
                (void)csf_heap_destroy(w->d, &w->f, w->heaps[k].handle);
            w->heaps[k].owner = NULL;
            w->heaps[k].handle = 0;
        }
}
