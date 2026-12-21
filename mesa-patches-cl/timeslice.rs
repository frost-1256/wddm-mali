// Copyright 2026 wddm-mali-g52 contributors
// SPDX-License-Identifier: MIT

//! Long kernels in pieces, for Windows' GPU timeout (wddm-mali-g52).
//!
//! Windows resets a GPU whose work item runs longer than TdrDelay (2 s by
//! default), and nothing preempts a compute job on the Mali before that.
//! An NDRange is a set of work-groups that may run in any order, so a long
//! one can go out as several dispatches, each of them short. How long a
//! work-group takes is only known by running some: the first piece is small,
//! it is waited for and timed, and the next piece is sized from that.
//!
//! The time of a piece is not in proportion to its size. A shader core runs
//! many threads at once, so a piece that leaves threads empty takes about as
//! long as one that fills them, and cutting it further only makes more of
//! them. The unit is therefore what fills the GPU, the floor below.
//!
//! Only arithmetic here, so that opencl.yml can run the tests below with
//! plain rustc on Linux.

use std::sync::Mutex;

/// Cuts a grid of work-groups into boxes, in order, each group in exactly one.
pub struct GridSlicer {
    grid: [usize; 3],
    /// Axis cut first (the longest), then the next longest, then the last.
    a: usize,
    b: usize,
    c: usize,
    pos_a: usize,
    /// How much of the slab at pos_a (one group thick) is done along b.
    pos_b: usize,
}

impl GridSlicer {
    pub fn new(grid: [usize; 3]) -> Self {
        let mut axes = [0, 1, 2];
        // A stable sort: axes of the same length keep their order.
        axes.sort_by(|&l, &r| grid[r].cmp(&grid[l]));
        Self {
            grid: grid,
            a: axes[0],
            b: axes[1],
            c: axes[2],
            pos_a: 0,
            pos_b: 0,
        }
    }

    /// `want` of the `left` rows, or all of them when few would remain: a
    /// small rest costs as long as a full piece.
    fn take(want: usize, left: usize) -> usize {
        let n = want.clamp(1, left);
        if left - n < n.div_ceil(2) {
            left
        } else {
            n
        }
    }

    /// The next box (offset, size) of about `want` groups, up to three times
    /// that by rounding to whole rows and leaving no small rest, never fewer
    /// than one row along the shortest axis. None when the grid is done.
    pub fn next(&mut self, want: usize) -> Option<([usize; 3], [usize; 3])> {
        let (a, b, c) = (self.a, self.b, self.c);

        if self.grid.contains(&0) || self.pos_a == self.grid[a] {
            return None;
        }

        let mut offset = [0; 3];
        let mut size = self.grid;
        let slab = self.grid[b] * self.grid[c];

        offset[a] = self.pos_a;
        if self.pos_b == 0 && want >= slab {
            size[a] = Self::take(want.div_ceil(slab), self.grid[a] - self.pos_a);
            self.pos_a += size[a];
        } else {
            size[a] = 1;
            offset[b] = self.pos_b;
            size[b] = Self::take(want.div_ceil(self.grid[c]), self.grid[b] - self.pos_b);
            self.pos_b += size[b];
            if self.pos_b == self.grid[b] {
                self.pos_b = 0;
                self.pos_a += 1;
            }
        }

        Some((offset, size))
    }
}

/// Groups and nanoseconds of a piece.
pub type Piece = (usize, u64);

/// Sizes the pieces of one NDRange.
pub struct SliceTimer {
    target_ns: u64,
    total: usize,
    /// Groups that fill every thread of the GPU.
    floor: usize,
    /// The last piece waited for.
    last: Option<Piece>,
    /// A piece that a smaller one was hardly faster than: not cut below it.
    keep: Option<Piece>,
}

impl SliceTimer {
    /// The first piece: 1/64 of the NDRange, at most this many groups.
    const PROBE: usize = 64;
    /// A piece is at most this many times the one before it.
    const GROW: usize = 64;
    /// A larger piece than the last is not predicted to take longer, with
    /// time in proportion to size, which is the worst case for growing.
    const GROW_NS: u64 = 500_000_000;
    /// A piece that took longer comes too close to the 2 s of the timeout:
    /// the next one is smaller, below the floor if it has to be.
    const LIMIT_NS: u64 = 1_000_000_000;
    /// Unless that did not help, and the larger one took no longer than this.
    const KEEP_NS: u64 = 1_500_000_000;

    /// `prior` is a piece of the same NDRange run before with the same
    /// arguments, which saves the probe.
    pub fn new(target_ns: u64, total: usize, floor: usize, prior: Option<Piece>) -> Self {
        Self {
            target_ns: target_ns,
            total: total,
            floor: floor.max(1),
            last: prior,
            keep: None,
        }
    }

    /// Groups the next piece should have.
    pub fn want(&self) -> usize {
        let Some((groups, ns)) = self.last else {
            return (self.total / 64).clamp(1, Self::PROBE);
        };
        // Groups that take `t`, with time in proportion to size.
        let fit = |t: u64| {
            let n = groups as u128 * u128::from(t) / u128::from(ns.max(1));
            usize::try_from(n).unwrap_or(usize::MAX)
        };

        let mut most = fit(Self::GROW_NS);
        if ns <= Self::LIMIT_NS {
            most = most.max(groups);
        }
        let want = fit(self.target_ns)
            .max(self.floor)
            .min(most)
            .min(groups.saturating_mul(Self::GROW))
            .max(1);
        want.max(self.keep.map_or(0, |(kept, _)| kept))
    }

    pub fn done(&mut self, groups: usize, ns: u64) {
        // The kernel got slower since: measure again.
        if self.keep.is_some_and(|(_, kept)| ns > kept.saturating_mul(2)) {
            self.keep = None;
        } else if let Some((more, more_ns)) = self.last {
            // Hardly faster: nearer to the time of the larger piece than to
            // its share of it. (Much slower is another kernel, not latency.)
            let nearer = 2 * u128::from(ns) * more as u128
                > u128::from(more_ns) * (more as u128 + groups as u128);
            // A rest of a row, cut short, says nothing against a larger one.
            let larger = self.keep.map_or(true, |(kept, _)| kept < more);
            if groups < more
                && nearer
                && ns <= more_ns.saturating_mul(2)
                && more_ns <= Self::KEEP_NS
                && larger
            {
                self.keep = Some((more, more_ns));
            }
        }
        self.last = Some((groups, ns));
    }

    pub fn last(&self) -> Option<Piece> {
        self.last
    }
}

/// The last timed NDRange of a kernel: its size, a hash of its arguments,
/// its last timed piece and what the whole takes at that speed.
#[derive(Default)]
pub struct KernelCost(Mutex<Option<Cost>>);

struct Cost {
    block: [u32; 3],
    grid: [usize; 3],
    args: u64,
    piece: Piece,
}

impl Cost {
    fn total_ns(&self) -> u64 {
        let (groups, ns) = self.piece;
        let total = self.grid.iter().product::<usize>() as u128;
        u64::try_from(u128::from(ns) * total / groups.max(1) as u128).unwrap_or(u64::MAX)
    }
}

impl KernelCost {
    pub fn set(&self, block: [u32; 3], grid: [usize; 3], args: u64, piece: Piece) {
        if let Ok(mut cost) = self.0.lock() {
            *cost = Some(Cost {
                block,
                grid,
                args,
                piece,
            });
        }
    }

    /// Whether an NDRange of this size ran in under a fifth of the target:
    /// it then goes out whole, with no probe. With other argument values it
    /// may take any time, so the bar is ten times lower then.
    pub fn is_short(&self, block: [u32; 3], grid: [usize; 3], args: u64, target_ns: u64) -> bool {
        match self.0.lock().as_deref() {
            Ok(Some(c)) if c.block == block && c.grid == grid => {
                let part = if c.args == args { 5 } else { 50 };
                c.total_ns() < target_ns / part
            }
            _ => false,
        }
    }

    /// The last piece, if the size and the argument values are the same.
    pub fn piece(&self, block: [u32; 3], grid: [usize; 3], args: u64) -> Option<Piece> {
        match self.0.lock().as_deref() {
            Ok(Some(c)) if c.block == block && c.grid == grid && c.args == args => Some(c.piece),
            _ => None,
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    /// Every group once, whatever is asked for at each step.
    fn cover(grid: [usize; 3], mut want: impl FnMut(usize) -> usize) -> usize {
        let mut seen = vec![0u8; grid[0] * grid[1] * grid[2]];
        let mut slicer = GridSlicer::new(grid);
        let mut n = 0;
        while let Some((o, s)) = slicer.next(want(n)) {
            for z in o[2]..o[2] + s[2] {
                for y in o[1]..o[1] + s[1] {
                    for x in o[0]..o[0] + s[0] {
                        seen[(z * grid[1] + y) * grid[0] + x] += 1;
                    }
                }
            }
            n += 1;
        }
        assert!(seen.iter().all(|&c| c == 1), "{grid:?}");
        n
    }

    #[test]
    fn covers_every_group_once() {
        let mut seed = 1u32;
        for grid in [
            [1, 1, 1],
            [7, 1, 1],
            [1, 9, 1],
            [1, 1, 5],
            [64, 64, 1],
            [3, 17, 5],
            [16, 16, 16],
            [1, 100, 3],
        ] {
            for fixed in [1, 2, 3, 7, 64, 1000, usize::MAX] {
                cover(grid, |_| fixed);
            }
            cover(grid, |_| {
                seed = seed.wrapping_mul(1664525).wrapping_add(1013904223);
                (seed >> 20) as usize
            });
            cover(grid, |_| 0);
        }
    }

    #[test]
    fn no_limit_is_one_dispatch() {
        assert_eq!(cover([5, 6, 7], |_| usize::MAX), 1);
        let mut s = GridSlicer::new([65535, 3, 2]);
        assert_eq!(s.next(usize::MAX), Some(([0; 3], [65535, 3, 2])));
        assert_eq!(s.next(usize::MAX), None);
    }

    #[test]
    fn an_empty_grid_has_no_dispatch() {
        assert_eq!(GridSlicer::new([4, 0, 1]).next(1), None);
    }

    const T: u64 = 50_000_000;
    const MS: u64 = 1_000_000;
    /// 4 cores of 2048 threads, work-groups of 64.
    const FLOOR: usize = 128;

    struct Run {
        pieces: usize,
        longest: u64,
        total: u64,
    }

    /// Runs an NDRange whose pieces take `cost(first group, groups)` ns.
    fn run(grid: [usize; 3], floor: usize, cost: impl Fn(usize, usize) -> u64) -> Run {
        let total = grid[0] * grid[1] * grid[2];
        let mut timer = SliceTimer::new(T, total, floor, None);
        let mut slicer = GridSlicer::new(grid);
        let mut at = 0;
        let mut r = Run {
            pieces: 0,
            longest: 0,
            total: 0,
        };
        while let Some((_, s)) = slicer.next(timer.want()) {
            let groups = s[0] * s[1] * s[2];
            let ns = cost(at, groups);
            timer.done(groups, ns);
            at += groups;
            r.pieces += 1;
            r.longest = r.longest.max(ns);
            // And 300 us for the submission and the wait.
            r.total += ns + 300_000;
        }
        assert_eq!(at, total);
        r
    }

    /// The GPU takes `full` groups at a time, and that long for one group
    /// or for all of them.
    fn batches(full: usize, ns: u64) -> impl Fn(usize, usize) -> u64 {
        move |_, n| n.div_ceil(full) as u64 * ns
    }

    #[test]
    fn linear_cost_stays_near_the_target() {
        // 4096 groups of 0.1 ms.
        let r = run([64, 64, 1], FLOOR, |_, n| n as u64 * MS / 10);
        assert!(r.longest <= 3 * T && r.pieces <= 12, "{} {}", r.pieces, r.longest);
        // Cost rising 100 times across the grid.
        let r = run([4096, 1, 1], 1, |at, n| {
            (at..at + n).map(|i| 20_000 + 500 * i as u64).sum()
        });
        assert!(r.longest < 1_000 * MS, "{}", r.longest);
    }

    #[test]
    fn a_latency_above_the_target_does_not_shrink_the_pieces() {
        // What `cltest long 5000` did on the TaishanPi 4M: one group 45 ms,
        // a full GPU 150 ms. Pieces of one group took 186 s in all.
        let board = |_: usize, n: usize| {
            45 * MS + 105 * MS * n.min(128) as u64 / 128 + n.saturating_sub(128) as u64 * 150 * MS / 128
        };
        for (grid, ms) in [([128, 32, 1], 4_800), ([3 * 4096, 1, 1], 14_400)] {
            let r = run(grid, FLOOR, board);
            assert!(r.total < ms * MS * 5 / 4, "{} {}", r.pieces, r.total);
            assert!(r.longest <= 450 * MS, "{}", r.longest);
        }
        // Flat up to a full GPU.
        let r = run([128, 32, 1], FLOOR, batches(128, 150 * MS));
        assert!(r.total < 6_000 * MS && r.longest <= 450 * MS, "{} {}", r.pieces, r.total);
    }

    #[test]
    fn a_latency_with_an_unknown_floor_is_found() {
        // The floor says 1 group; the GPU takes 128.
        // It keeps the probe's 64: half full, twice the time, not 32 times.
        let r = run([128, 32, 1], 1, batches(128, 150 * MS));
        assert!(r.total < 10_500 * MS, "{} {}", r.pieces, r.total);
    }

    #[test]
    fn a_floor_far_below_the_target_is_not_seen() {
        // 1 ms for a full GPU: 32 to 50 full loads a piece.
        let r = run([4096, 16, 1], FLOOR, batches(128, MS));
        assert!(r.longest <= 3 * T, "{}", r.longest);
        assert!(r.total < 700 * MS && r.pieces <= 14, "{} {}", r.pieces, r.total);
    }

    #[test]
    fn a_floor_near_the_timeout_is_cut() {
        // 15 ms a group, no gain from running them together: a full GPU
        // would take 1.9 s.
        let r = run([64, 64, 1], FLOOR, |_, n| {
            n as u64 * 15 * MS
        });
        assert!(r.longest < 1_000 * MS, "{}", r.longest);
        // One group takes 1.2 s and so does a full GPU: small pieces do not
        // help, and the timeout is not reached.
        let r = run([64, 64, 1], FLOOR, batches(128, 1_200 * MS));
        assert!(r.longest < 2_000 * MS && r.pieces <= 70, "{} {}", r.pieces, r.longest);
        // 16 groups of 100 ms.
        let r = run([4, 4, 1], FLOOR, |_, n| n as u64 * 100 * MS);
        assert!(r.longest < 1_000 * MS, "{}", r.longest);
    }

    #[test]
    fn mixed_cost_follows_the_kernel() {
        // Cheap, then slow with a latency, then cheap.
        let r = run([128, 128, 1], FLOOR, |at, n| {
            if (4096..8192).contains(&at) {
                n.div_ceil(128) as u64 * 150 * MS
            } else {
                n.div_ceil(128) as u64 * 2 * MS
            }
        });
        // 32 slow loads and 96 fast ones: 5 s.
        assert!(r.total < 6_500 * MS, "{} {}", r.pieces, r.total);
        assert!(r.pieces < 64, "{}", r.pieces);
    }

    #[test]
    fn short_ndranges_take_few_dispatches() {
        let r = run([64, 64, 1], FLOOR, |_, n| 300_000 + n as u64 * 1_000);
        assert!(r.pieces <= 2, "{}", r.pieces);
        let r = run([65535, 1, 1], FLOOR, |_, n| 300_000 + n as u64 * 100);
        assert!(r.pieces <= 4, "{}", r.pieces);
    }

    #[test]
    fn a_short_kernel_is_remembered_by_size() {
        let cost = KernelCost::default();
        let (b, g) = ([8, 8, 1], [64, 64, 1]);
        assert!(!cost.is_short(b, g, 7, T) && cost.piece(b, g, 7).is_none());
        // 9 ms in all.
        cost.set(b, g, 7, (1024, 9 * MS / 4));
        assert!(cost.is_short(b, g, 7, T));
        assert!(!cost.is_short(b, g, 8, T));
        assert!(!cost.is_short(b, [64, 128, 1], 7, T));
        // 0.8 ms: whatever the arguments.
        cost.set(b, g, 7, (4096, 8 * MS / 10));
        assert!(cost.is_short(b, g, 8, T));
        // 11 ms.
        cost.set(b, g, 7, (4096, 11 * MS));
        assert!(!cost.is_short(b, g, 7, T));
        assert_eq!(cost.piece(b, g, 7), Some((4096, 11 * MS)));
        assert_eq!(cost.piece(b, g, 8), None);
    }

    #[test]
    fn a_known_kernel_needs_no_probe() {
        let t = SliceTimer::new(T, 4096, FLOOR, Some((900, 45 * MS)));
        assert_eq!(t.want(), 1000);
        let mut t = SliceTimer::new(T, 1000, 1, None);
        assert_eq!(t.want(), 15);
        t.done(10, 1_000);
        assert_eq!(t.want(), 640);
        t.done(1, u64::MAX);
        assert_eq!(t.want(), 1);
    }
}
