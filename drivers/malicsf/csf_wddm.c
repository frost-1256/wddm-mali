// SPDX-License-Identifier: GPL-2.0
/*
 * maliwddm's CSF backend without the WDK: see csf_wddm.h and
 * docs/G610-M4.md. The core's own entry points do the work; this file only
 * decides what the WDDM driver's one VM, one group and one queue are, and
 * keeps dxgkrnl's fences in order against the queue's seqno.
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

static struct csf_group *wgroup(struct csf_wddm *w)
{
    return w->file_open && w->group ? w->f.groups[w->group - 1] : NULL;
}

static struct csf_queue *wqueue(struct csf_wddm *w)
{
    struct csf_group *g = wgroup(w);

    return g ? g->queues[0] : NULL;
}

/* One group, one queue with the largest ring, every core, MEDIUM priority:
 * what Mesa's gallium driver asks for itself (pan_csf.c), made once. */
static int group_make(struct csf_wddm *w)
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
    m.a.priority = 1;
    m.a.compute_core_mask = d->info.shader_present;
    m.a.fragment_core_mask = d->info.shader_present;
    m.a.tiler_core_mask = d->info.tiler_present;
    m.a.vm_id = w->vm_id;
    r = csf_group_create(d, &w->f, (u8 *)&m, sizeof(m));
    if (r) {
        csf_log(d, "CsfWddmGroupCreate", (u32)r);
        return r;
    }
    w->group = m.a.group_handle;
    return 0;
}

/* The kernel file, the VM (the default split: the user range is the lower
 * half, so [32 MB, 4 GB) of the allocations is in it) and the group. */
static int start(struct csf_wddm *w)
{
    struct csf_vm_create_args a;
    s32 r;

    csf_file_open(w->d, &w->f);
    w->file_open = 1;
    memset(&a, 0, sizeof(a));
    r = csf_vm_create(w->d, &w->f, (u8 *)&a, sizeof(a));
    if (r)
        return r;
    w->vm_id = a.id;
    return group_make(w);
}

int csf_wddm_init(struct csf_wddm *w, struct csf_dev *d, const struct csf_os *os, const u8 *fw,
                  usize fw_size)
{
    int r;

    memset(w, 0, sizeof(*w));
    w->d = d;
    w->os = os;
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
    w->group = w->vm_id = 0;
    w->state = 0;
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
 * Where the stream stood when the group ended, from the queue's sync
 * object (the seqno its jobs add, panthor's syncobj_64b: what completed,
 * also when the core ended the group before it looked). Jobs run one after
 * the other (each waits for every scoreboard before its SYNC_ADD64), so
 * the job after the last one done is the one that was running.
 * *first: the oldest submission not done (dxgkrnl's packet in execution),
 * *running: the one holding the running job, -1 none (nothing was
 * running, or the job was csf_wddm_hang's or the probe's). *owner: the
 * device of the running job. 1 if that job is csf_wddm_hang's.
 */
static int find_running(struct csf_wddm *w, int *first, int *running, const void **owner)
{
    struct csf_group *g = wgroup(w);
    struct csf_queue *q = wqueue(w);
    u64 done, cur;
    u32 i;

    *first = *running = -1;
    *owner = NULL;
    if (!g || !q)
        return 0;
    done = ((volatile const u64 *)g->syncobjs.kva)[(usize)q->index * 2];
    if (done < q->completed)
        done = q->completed;
    cur = done + 1;
    if (w->hang.size && w->hang_seqno == cur) {
        *owner = w->hang_owner;
        for (i = 0; i < w->count; i++)
            if (w->q[(w->head + i) % CSF_WDDM_DEPTH].seqno > done) {
                *first = (int)i;
                break;
            }
        return 1;
    }
    for (i = 0; i < w->count; i++) {
        const struct csf_wddm_sub *e = &w->q[(w->head + i) % CSF_WDDM_DEPTH];

        if (*first < 0 && e->seqno > done)
            *first = (int)i;
        if (e->first && e->first <= cur && cur <= e->seqno && e->seqno != ~0ull) {
            *running = (int)i;
            *owner = e->owner;
            break;
        }
    }
    return 0;
}

/* The jobs of e go on the queue: its seqno (last job) and first. */
static void sub_run(struct csf_wddm *w, struct csf_wddm_sub *e)
{
    u64 seq = w->last_seqno;
    u32 i, n = e->ncmds, gen = csf_wddm_gen(w, e->owner);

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
    for (i = 0; i < n; i++) {
        struct {
            struct csf_group_submit_args a;
            struct csf_queue_submit qs;
        } m;
        struct csf_queue *q = wqueue(w);
        s32 r = -MK_ENODEV;

        memset(&m, 0, sizeof(m));
        m.a.group_handle = w->group;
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
            seq = q->submitted;
            if (!e->first)
                e->first = seq;
            w->jobs++;
        } else {
            /* The group has ended (or there is none): this never completes,
             * and neither does anything after it until the reset. */
            if (w->refused++ == 0)
                csf_log(w->d, "CsfWddmFirstRefusal", (u32)r);
            seq = ~0ull;
        }
    }
    w->last_seqno = seq;
    e->seqno = seq;
}

int csf_wddm_submit_owned(struct csf_wddm *w, u32 fence, const void *owner, const struct csf_wddm_cmd *cmds,
                          u32 n)
{
    struct csf_wddm_sub *e;
    u32 i;

    if (w->count == CSF_WDDM_DEPTH)
        return -MK_EBUSY;
    if (n > CSF_WDDM_MAX_CMDS)
        return -MK_EINVAL;
    for (i = 0; i < n; i++)
        if (cmds[i].queue != 0 || !cmds[i].stream_addr || (cmds[i].stream_addr & 63) ||
            !cmds[i].stream_size || (cmds[i].stream_size & 7))
            return -MK_EINVAL;
    e = &w->q[(w->head + w->count) % CSF_WDDM_DEPTH];
    e->fence = fence;
    e->owner = owner;
    e->ncmds = n;
    if (n)
        memcpy(e->cmds, cmds, (usize)n * sizeof(*cmds));
    sub_run(w, e);
    w->count++;
    w->last_submitted = fence;
    w->submits++;
    return 0;
}

int csf_wddm_submit(struct csf_wddm *w, u32 fence, const struct csf_wddm_cmd *cmds, u32 n)
{
    return csf_wddm_submit_owned(w, fence, NULL, cmds, n);
}

int csf_wddm_poll(struct csf_wddm *w, u32 *fence)
{
    struct csf_queue *q;
    struct csf_group *g;
    int any = 0;

    if (!(w->state & CSF_WDDM_UP))
        return 0;
    csf_service(w->d);
    q = wqueue(w);
    g = wgroup(w);
    if (g && g->state && !(w->state & CSF_WDDM_HUNG)) {
        w->state |= CSF_WDDM_HUNG;
        w->hung_seen++;
        csf_log(w->d, "CsfWddmHung", g->state);
    }
    w->cs_faults_seen = w->d->cs_faults;
    w->mmu_faults_seen = w->d->mmu_faults;
    while (w->count) {
        const struct csf_wddm_sub *e = &w->q[w->head];

        if (e->seqno && (!q || e->seqno > q->completed))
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
    w->last_seqno = wqueue(w)->submitted;
    w->hang_seqno = w->last_seqno;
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
    /* A DMA buffer with no jobs after this completes after it. */
    w->last_seqno = w->probe_seqno;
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
    w->group = w->vm_id = 0;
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
    struct csf_group *g;
    struct csf_vm *vm;
    int full = 0;

    w->count = 0;
    w->head = 0;
    w->last_seqno = 0;
    w->reset_gen++;
    if (!d || (w->state & CSF_WDDM_DEAD) || !(w->state & CSF_WDDM_UP))
        return d ? full_reset(w) : -MK_ENODEV;
    g = wgroup(w);
    if (g) {
        /* Its jobs fail and the CSG is terminated (if the core has not done
         * that already, at its own timeout or a fatal error). */
        csf_group_kill(d, g, 0, -MK_ECANCELED);
        if (g->slot >= 0) {
            /* TERMINATE not acknowledged: the firmware may still be running
             * the group, and the slot stays out of use. */
            full = 1;
        } else {
            (void)csf_group_destroy(d, &w->f, w->group);
            w->group = 0;
            hang_free(w, csf_wddm_vm(w));
            probe_free(w, csf_wddm_vm(w));
        }
    }
    if (!full) {
        /* An MMU fault made the VM unusable for its groups (malicsf's rule
         * for a process's VM); here it is everyone's, and the group that
         * faulted is gone. */
        vm = csf_wddm_vm(w);
        if (vm)
            vm->unusable = 0;
        full = !vm || group_make(w) != 0;
    }
    if (full)
        return full_reset(w);
    w->resets_group++;
    w->state = CSF_WDDM_UP;
    csf_log(d, "CsfWddmResetsGroup", w->resets_group);
    return 0;
}

/* The group ended and made again in the same VM, the firmware kept: 0, or
 * -1 when the TERMINATE was not acknowledged (the group stays, its slot out
 * of use) or the new group did not start (w->group 0). Either way
 * csf_wddm_reset then reboots the MCU. */
static int group_renew(struct csf_wddm *w)
{
    struct csf_dev *d = w->d;
    struct csf_group *g = wgroup(w);
    struct csf_vm *vm;

    if (g) {
        csf_group_kill(d, g, 0, -MK_ECANCELED);
        if (g->slot >= 0)
            return -1;
        (void)csf_group_destroy(d, &w->f, w->group);
        w->group = 0;
        hang_free(w, csf_wddm_vm(w));
        probe_free(w, csf_wddm_vm(w));
    }
    vm = csf_wddm_vm(w);
    if (!vm)
        return -1;
    vm->unusable = 0;
    return group_make(w) ? -1 : 0;
}

int csf_wddm_reset_engine(struct csf_wddm *w, u32 *aborted)
{
    const void *owner;
    int first, running, hang;

    *aborted = 0;
    if (!w->d || (w->state & CSF_WDDM_DEAD) || !(w->state & CSF_WDDM_UP))
        return -MK_EIO;
    hang = find_running(w, &first, &running, &owner);
    /* The TDR test's job is no packet of dxgkrnl's: none named (the one
     * behind it is not to blame). */
    if (first >= 0 && !hang)
        *aborted = w->q[(w->head + (u32)first) % CSF_WDDM_DEPTH].fence;
    if (group_renew(w)) {
        csf_log(w->d, "CsfWddmEngineResetFailed", w->resets_engine);
        return -MK_EIO;
    }
    w->count = 0;
    w->head = 0;
    w->last_seqno = 0;
    blame(w, owner, hang);
    w->state = CSF_WDDM_UP;
    w->resets_group++;
    w->resets_engine++;
    csf_log(w->d, "CsfWddmResetsEngine", w->resets_engine);
    return 0;
}

/* csf_wddm_recover with isolate: 1 and *fence if any completed, 0 if not,
 * -1 if the firmware has to go (nothing done yet). */
static int recover_isolated(struct csf_wddm *w, u32 *fence)
{
    const void *owner;
    int first, running, hang;
    u32 k, i, keep;

    hang = find_running(w, &first, &running, &owner);
    if (group_renew(w))
        return -1;
    blame(w, owner, hang);
    /* Done: everything before the running one, and the running one (the
     * GPU ran part of it and will not run the rest). With no running one
     * known, the ones before the oldest not done. */
    k = running >= 0 ? (u32)running + 1 : first >= 0 ? (u32)first : w->count;
    keep = w->count - k;
    if (k) {
        w->last_completed = w->q[(w->head + k - 1) % CSF_WDDM_DEPTH].fence;
        w->any_completed = 1;
        w->completions += k;
        *fence = w->last_completed;
    }
    w->head = (w->head + k) % CSF_WDDM_DEPTH;
    w->count = keep;
    w->last_seqno = 0;
    w->state = CSF_WDDM_UP;
    w->resets_group++;
    csf_log(w->d, "CsfWddmResetsGroup", w->resets_group);
    /* The rest never started (each job waits for the one before): on the
     * new group, in order, the guilty device's as stale. */
    for (i = 0; i < keep; i++)
        sub_run(w, &w->q[(w->head + i) % CSF_WDDM_DEPTH]);
    w->replayed += keep;
    if (keep)
        csf_log(w->d, "CsfWddmReplayed", w->replayed);
    return k ? 1 : 0;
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
