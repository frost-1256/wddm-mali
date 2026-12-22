/* SPDX-License-Identifier: GPL-2.0 */
/*
 * maliwddm's CSF backend, the part without the WDK (milestone M4,
 * docs/G610-M4.md). The WDDM driver for the Mali-G610 drives the malicsf
 * core (csf_*.c) as a client of its own: one kernel file, one VM for every
 * process (WDDM 2.0 physical mode, as on the G52), one group with one queue
 * in one CSG slot (or two, one per lane: csf_wddm_set_lanes). dxgkrnl
 * orders the submissions; this keeps them in that order and says which
 * fence is done.
 *
 *  - Allocations: maliwddm reserves each allocation's VA when it is created
 *    and maps its pages there when VidMm makes it resident
 *    (csf_wddm_map/unmap). Every mapping is remembered here, pages and all,
 *    so that a full reset can put them back.
 *  - Submissions: each DMA buffer becomes zero or more jobs on the group's
 *    queue (csf_group_submit, the panthor ring sequence) and is done when
 *    the queue's seqno passes its last job. One without jobs (a present, a
 *    paging buffer) is done when the one before it is.
 *  - TDR: csf_wddm_reset ends the group and makes a new one in the same VM;
 *    if the firmware does not acknowledge the TERMINATE, or the new group
 *    does not start, the MCU is rebooted (csf_fini, csf_init) and the VM
 *    rebuilt from the list of mappings. Heaps do not survive that.
 *
 * Every entry point but csf_wddm_init runs under the os lock, as the core's.
 * Tested by tests/g610-host (wddm_test.c) against the simulated G610.
 */
#ifndef MALICSF_CSF_WDDM_H
#define MALICSF_CSF_WDDM_H

#include "csf.h"

#define CSF_WDDM_DEPTH          64      /* submissions in flight */
#define CSF_WDDM_RING           65536   /* the queue's ring: 512 jobs */
#define CSF_WDDM_MAX_CMDS       16      /* MW_MAX_CSF_COMMANDS */

/* csf_wddm.state */
#define CSF_WDDM_UP             0x1u
#define CSF_WDDM_HUNG           0x2u    /* the group was ended; jobs stay unfinished until a reset */
#define CSF_WDDM_DEAD           0x4u    /* a full reset failed: nothing runs */

struct csf_wddm_cmd {
    u64 stream_addr;
    u32 stream_size;
    u32 queue;
    u32 gen;                    /* reset_gen + 1 when the UMD context was made; 0: any */
};

/* Lanes (the setting G610Csg, docs/G610-M4.md): with one, every context
 * shares one group, as in M4. With two, the high-priority contexts (dwm)
 * have a group of their own, at a higher CSG priority, beside everyone
 * else's; the firmware gives the higher one the cores first. dxgkrnl's
 * fences stay in order across both. */
#define CSF_WDDM_LANES          2
#define CSF_WDDM_LANE_NORMAL    0
#define CSF_WDDM_LANE_HIGH      1

struct csf_wddm_sub {
    u32 fence;
    u8 lane;
    u64 seqno;                  /* the lane queue's seqno of its last job; 0: needs nothing */
    u64 first;                  /* the seqno of its first job; 0: it has none */
    u64 pin;                    /* the normal lane's seqno it also waits for (hang test, probe); 0: none */
    const void *owner;          /* the WDDM device it came from; NULL: none (paging) */
    const void *ctx;            /* the WDDM context (NULL: paging), for a resubmission */
    u32 sig;                    /* its commands, hashed */
    u32 ncmds;                  /* its commands, kept for csf_wddm_recover's isolation */
    struct csf_wddm_cmd cmds[CSF_WDDM_MAX_CMDS];
};

/* A DMA buffer handed back by a preemption (csf_wddm_preempt) whose jobs
 * stay in its lane's suspended ring: dxgkrnl submits it again with a new
 * fence, and that submission takes these seqnos instead of running it
 * again. */
struct csf_wddm_pre {
    const void *ctx;
    u32 sig;
    u8 lane;
    u64 seqno, first, pin;
    u64 at_us;                  /* when it was handed back */
};

/* A handed-back buffer with jobs still in the ring not submitted again by
 * then is given up: its lane's group is ended, never run on (csf_wddm.c,
 * pre_give_up). One whose jobs had finished is forgotten after the second
 * bound. */
#define CSF_WDDM_PRE_MAX_US     1000000ull
#define CSF_WDDM_PRE_DONE_MAX_US 2000000ull

/* Why a handed-back buffer was given up (csf_wddm.preempt_giveup). */
#define CSF_WDDM_GIVEUP_TIMEOUT  0  /* not submitted again in CSF_WDDM_PRE_MAX_US */
#define CSF_WDDM_GIVEUP_MISMATCH 1  /* its context submitted something else first */
#define CSF_WDDM_GIVEUP_GONE     2  /* its context was destroyed */
#define CSF_WDDM_GIVEUP_OVERFLOW 3  /* no room for a newer preemption's */
#define CSF_WDDM_GIVEUPS         4

/* A device that had work running when the group ended (isolation): its
 * reset generation is reset_gen + lost. */
#define CSF_WDDM_OWNERS         64
struct csf_wddm_lost {
    const void *owner;
    u32 lost;
};

struct csf_wddm_map {
    u64 va, pages;
    u32 flags;
    u64 *pa;
};

struct csf_wddm_heap {
    u32 handle;
    const void *owner;
};

struct csf_wddm {
    struct csf_dev *d;
    const struct csf_os *os;
    const u8 *fw;               /* kept by the caller for the life of this */
    usize fw_size;
    struct csf_file f;
    int file_open;
    u32 vm_id, group;           /* group: the normal lane's */
    u32 high_group;             /* the high lane's, 0 with one lane */
    u32 lanes;                  /* 1 or 2: csf_wddm_set_lanes */
    u32 state;

    struct csf_wddm_sub q[CSF_WDDM_DEPTH];
    u32 head, count;
    u64 pin;                    /* the normal lane's seqno every later fence waits for, 0 since the last reset */
    u32 last_submitted, last_completed;
    int any_completed;

    struct csf_wddm_map *maps;  /* sorted by va */
    u32 nmaps, cap;
    struct csf_wddm_heap heaps[CSF_HEAP_MAX];
    struct csf_mem hang;        /* csf_wddm_hang's stream, until the reset */
    u64 hang_va, hang_seqno;
    const void *hang_owner;     /* set by the caller after csf_wddm_hang: the device that asked */
    struct csf_mem probe;       /* csf_wddm_probe's stream and control word */
    u64 probe_va, probe_seqno;
    u32 probe_value;

    /* Counters. */
    u32 reset_gen, resets_group, resets_full, reset_failures;
    u32 submits, jobs, completions, refused, hung_seen;
    u32 cs_faults_seen, mmu_faults_seen, hangs, probes;
    u32 stale;                  /* DMA buffers not run: built before the last reset */
    u32 recoveries;             /* groups replaced by csf_wddm_recover, without a TDR */
    /* CSF_WDDM_FLUSH_*: set by the caller after csf_wddm_init. */
    u32 flush_mode;
    /* Fault isolation (the setting CsfIsolate, docs/SETTINGS.md): set by
     * the caller after csf_wddm_init. 0: a reset moves reset_gen, and every
     * device's contexts start again. 1: a group reset moves only the
     * generation of the device whose job was running (lost[]), the others'
     * contexts and queued work go on. A full reset always moves reset_gen. */
    u32 isolate;
    struct csf_wddm_lost lost[CSF_WDDM_OWNERS];
    u32 resets_engine;          /* csf_wddm_reset_engine that kept the firmware */
    u32 isolated;               /* resets that moved one device's generation only */
    u32 replayed;               /* DMA buffers csf_wddm_recover put on the new group again */
    u32 lane_jobs[CSF_WDDM_LANES];

    /* Preemption by CSG SUSPEND (G610Csg 2): set by the caller. */
    u32 preempt;
    struct csf_wddm_pre pre[CSF_WDDM_DEPTH];
    u32 npre;
    u32 preempts, preempt_handed_back, preempt_resubmits, preempt_orphans;
    u32 preempt_suspends, preempt_suspend_fails, preempt_resumes, preempt_resume_fails;
    u32 preempt_not_now;        /* csf_group_suspend said -MK_EBUSY */
    u32 preempt_max_us;         /* the longest csf_wddm_preempt */
    u32 preempt_giveup[CSF_WDDM_GIVEUPS];   /* not done when given up, by why */
    u32 preempt_expired_done;   /* done when given up: nothing lost */
    u32 preempt_dropped;        /* not done, on a lane that was ended: run anew when they come */
    u32 preempt_lane_ends;      /* groups ended by a give-up */
    u32 preempt_jobless;        /* handed back with no jobs: not parked */
    u32 preempt_resubmit_max_us;    /* the longest from hand-back to its resubmission */
    u32 lane_end;               /* lanes a give-up marked, for lanes_end */
    u64 resume_busy_since[CSF_WDDM_LANES];  /* a resume found no free slot since then */
};

/* Every job's start flush is made: LATEST_FLUSH_ID is not passed, so the
 * GPU never skips it. */
#define CSF_WDDM_FLUSH_NO_SKIP  0x1u

/* csf_wddm_probe's answer. */
struct csf_wddm_probe {
    u64 pte;                    /* the level 3 entry for va (0: not mapped) */
    u64 rec_pa;                 /* the page maliwddm gave for va, with va's offset (0: none) */
    u32 control;                /* the job's store into its own buffer: ~value once it ran */
    int done;                   /* the job has completed */
};

/* csf_init with the firmware, then the file, the VM and the group. 0 or a
 * negative errno. Not under the lock (csf_init's rule). */
int csf_wddm_init(struct csf_wddm *w, struct csf_dev *d, const struct csf_os *os, const u8 *fw,
                  usize fw_size);
void csf_wddm_fini(struct csf_wddm *w);

/* Two lanes (n 2) or one (n 1). With two, the high lane's group is made
 * now (and again at every reset). 0, or the errno of the group: the
 * backend stays at one lane. */
int csf_wddm_set_lanes(struct csf_wddm *w, u32 n);

/* The VM the allocations go into, for its user range. */
struct csf_vm *csf_wddm_vm(struct csf_wddm *w);

/* An allocation's pages at va (in the user range). A mapping already at va
 * is replaced. flags are CSF_BIND_MAP_*. */
int csf_wddm_map(struct csf_wddm *w, u64 va, const u64 *pa, u64 pages, u32 flags);
void csf_wddm_unmap(struct csf_wddm *w, u64 va);

/* One DMA buffer: its jobs go on the queue now. -MK_EBUSY when
 * CSF_WDDM_DEPTH are in flight, -MK_EINVAL for a bad command. A job the
 * core refuses because the group has ended is accepted here and completes
 * at csf_wddm_recover (or the TDR's reset). A buffer with a command whose
 * gen is from before the last reset runs nothing (stale): its UMD context
 * is being made again, and its tiler heap may be gone. */
int csf_wddm_submit(struct csf_wddm *w, u32 fence, const struct csf_wddm_cmd *cmds, u32 n);
/* The same, from a WDDM device (owner): its gen is checked against that
 * device's generation (csf_wddm_gen). */
int csf_wddm_submit_owned(struct csf_wddm *w, u32 fence, const void *owner, const struct csf_wddm_cmd *cmds,
                          u32 n);
/* The one submission every other is: from the WDDM device owner and its
 * context ctx (both NULL for paging buffers), at priority prio (0 normal,
 * 1 high: the high lane when there are two). The commands are copied
 * (csf_wddm_recover replays them with isolate). With preempt set, a buffer
 * of ctx that a preemption handed back and that comes again with the same
 * commands is not run again: its jobs are still in the suspended ring, and
 * the new fence completes with them. */
int csf_wddm_submit_full(struct csf_wddm *w, u32 fence, u32 prio, const void *owner, const void *ctx,
                         const struct csf_wddm_cmd *cmds, u32 n);
/* Shorter forms of it, for the tests. */
int csf_wddm_submit_prio(struct csf_wddm *w, u32 fence, u32 prio, const struct csf_wddm_cmd *cmds, u32 n);
int csf_wddm_submit_ctx(struct csf_wddm *w, u32 fence, u32 prio, const void *ctx,
                        const struct csf_wddm_cmd *cmds, u32 n);

/* dxgkrnl's preemption request (DxgkDdiPreemptCommand), at the cut: every
 * submission not done yet is handed back. Each lane with work left is
 * suspended first (CSG SUSPEND), so nothing of what is handed back runs
 * until it is submitted again; the caller then reports DMA_PREEMPTED with
 * the last completed fence. Call csf_wddm_poll first, for the fences that
 * are done. Returns the number handed back (0 if nothing was queued).
 * Negative: nothing is handed back and the submissions stay queued, so
 * DMA_PREEMPTED must wait until they are done (the M4 answer, at idle):
 * -MK_EBUSY when a group may not be suspended now (csf_group_suspend; ask
 * again after a csf_service), -MK_ETIMEDOUT when a lane's SUSPEND was not
 * acknowledged: that group is ended, for the worker's recovery or
 * dxgkrnl's TDR. */
int csf_wddm_preempt(struct csf_wddm *w);

/* The WDDM context is gone: what a preemption handed back of it will not
 * come again. */
void csf_wddm_context_gone(struct csf_wddm *w, const void *ctx);

/* The reset generation the escape reports to owner (MW_ESCAPE_CSF_DATA
 * ResetGen): reset_gen, plus the device's own losses with isolate. */
u32 csf_wddm_gen(const struct csf_wddm *w, const void *owner);

/* Interrupts and timeouts: csf_service, then the submissions that are done.
 * 1 and *fence (the newest done) if any completed since the last call. */
int csf_wddm_poll(struct csf_wddm *w, u32 *fence);

/* Submissions not done yet. */
u32 csf_wddm_busy(const struct csf_wddm *w);

/* A TDR: every submission is dropped, the group ended and made again (or
 * the MCU rebooted). 0, or a negative errno if the GPU could not be brought
 * back (CSF_WDDM_DEAD). */
int csf_wddm_reset(struct csf_wddm *w);

/* DxgkDdiResetEngine with isolate (Microsoft Learn: DxgkDdiResetEngine,
 * "TDR changes in Windows 8"): the group is ended and made again, the
 * firmware kept. Every submission is dropped (dxgkrnl resubmits what came
 * after the aborted one). *aborted is the fence of the oldest submission
 * not done (the one the stream was running: jobs run one after the other),
 * 0 if none; its device's generation moves on, nobody else's. 0, or
 * -MK_EIO when the TERMINATE was not acknowledged or the new group did not
 * start: then nothing more is done here, and the caller fails the DDI so
 * that dxgkrnl resets the adapter (csf_wddm_reset, the MCU again). */
/* With two lanes both groups are made again; *aborted is the oldest
 * submission not done on either, and the running job of its lane is the
 * one blamed. A job the other lane was running is cut short by this: its
 * device's generation moves on too. */
int csf_wddm_reset_engine(struct csf_wddm *w, u32 *aborted);

/* MW_CSF_OP_DRM: DEV_QUERY, TILER_HEAP_CREATE, TILER_HEAP_DESTROY,
 * VM_GET_STATE. owner is the WDDM device the request came from. */
s32 csf_wddm_drm(struct csf_wddm *w, const void *owner, u32 nr, u8 *b, usize len);

/* A test of the TDR path (docs/G610-M4.md): a job that never finishes, a
 * SYNC_WAIT64 on a word nothing writes, goes on the queue now, so every
 * fence after it waits until dxgkrnl's TDR resets the group. 0 or a
 * negative errno. */
int csf_wddm_hang(struct csf_wddm *w);

/* Where does the GPU write va? (docs/G610-M4.md, m5test csf probe) The
 * page table entry and maliwddm's page for va now, and a job on the queue
 * that stores value at va and ~value in a buffer of its own (the control).
 * csf_wddm_probe_done says when it has run (then flush the GPU's caches and
 * read va's page from the CPU). 0 or a negative errno; -MK_EFAULT (and no
 * job) when va has no page table entry. */
int csf_wddm_probe(struct csf_wddm *w, u64 va, u32 value, struct csf_wddm_probe *out);
int csf_wddm_probe_done(struct csf_wddm *w, struct csf_wddm_probe *out);

/* The group ended by itself (a CS fatal error, an MMU fault, the core's job
 * timeout): it is reset now (csf_wddm_reset) instead of when dxgkrnl's TDR
 * comes. Every submission still queued is done: the GPU no longer runs any
 * of it. 1 and *fence (the newest submitted) if any was queued, else 0;
 * nothing happens unless the group has ended (CSF_WDDM_HUNG). reset_gen
 * moves on, so the UMD starts its contexts again, as after a TDR.
 * With isolate, after a group reset that kept the firmware: the
 * submissions up to the one that was running are done (*fence is its
 * fence), only its device's generation moves on, and the ones after it
 * run again on the new group (the guilty device's are stale and run
 * nothing). */
/* With two lanes and isolate, only the lanes whose group ended are reset;
 * each replays its own later submissions, and the other lane goes on. */
int csf_wddm_recover(struct csf_wddm *w, u32 *fence);

/* The device is gone: its heaps go too. */
void csf_wddm_owner_gone(struct csf_wddm *w, const void *owner);

#endif
