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

    /// The next box (offset, size) of about `want` groups, never fewer than
    /// one row along the shortest axis. None when the grid is done.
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
            size[a] = (want / slab).min(self.grid[a] - self.pos_a);
            self.pos_a += size[a];
        } else {
            size[a] = 1;
            offset[b] = self.pos_b;
            size[b] = (want / self.grid[c]).clamp(1, self.grid[b] - self.pos_b);
            self.pos_b += size[b];
            if self.pos_b == self.grid[b] {
                self.pos_b = 0;
                self.pos_a += 1;
            }
        }

        Some((offset, size))
    }
}

/// Sizes the pieces of one NDRange.
pub struct SliceTimer {
    target_ns: u64,
    total: usize,
    /// Groups and nanoseconds of the last piece waited for.
    last: Option<(usize, u64)>,
}

impl SliceTimer {
    /// The first piece: 1/64 of the NDRange, at most this many groups.
    const PROBE: usize = 64;
    /// A piece is at most this many times the one before it.
    const GROW: usize = 64;

    pub fn new(target_ns: u64, total: usize) -> Self {
        Self {
            target_ns: target_ns,
            total: total,
            last: None,
        }
    }

    /// Groups the next piece should have.
    pub fn want(&self) -> usize {
        match self.last {
            None => (self.total / 64).clamp(1, Self::PROBE),
            Some((groups, ns)) => {
                let fit = groups as u128 * u128::from(self.target_ns) / u128::from(ns.max(1));
                let most = groups.saturating_mul(Self::GROW);
                usize::try_from(fit).unwrap_or(usize::MAX).clamp(1, most)
            }
        }
    }

    pub fn done(&mut self, groups: usize, ns: u64) {
        self.last = Some((groups, ns));
    }

    /// What the whole NDRange takes at the last piece's speed.
    pub fn estimate_ns(&self) -> Option<u64> {
        self.last.map(|(groups, ns)| {
            let ns = u128::from(ns) * self.total as u128 / groups.max(1) as u128;
            u64::try_from(ns).unwrap_or(u64::MAX)
        })
    }
}

/// The last timed NDRange of a kernel: its size and how long it takes.
#[derive(Default)]
pub struct KernelCost(Mutex<Option<([u32; 3], [usize; 3], u64)>>);

impl KernelCost {
    pub fn set(&self, block: [u32; 3], grid: [usize; 3], ns: u64) {
        if let Ok(mut cost) = self.0.lock() {
            *cost = Some((block, grid, ns));
        }
    }

    /// Whether an NDRange of this size ran in under a fifth of the target:
    /// it then goes out whole, with no probe. Its arguments may have changed
    /// since, which is why the bar is that far below the timeout.
    pub fn is_short(&self, block: [u32; 3], grid: [usize; 3], target_ns: u64) -> bool {
        match self.0.lock() {
            Ok(cost) => matches!(*cost, Some((b, g, ns))
                if b == block && g == grid && ns < target_ns / 5),
            Err(_) => false,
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

    /// Runs an NDRange whose groups cost `cost(i)` ns; the longest piece.
    fn run(grid: [usize; 3], target: u64, cost: impl Fn(usize) -> u64) -> (usize, u64) {
        let total = grid[0] * grid[1] * grid[2];
        let mut timer = SliceTimer::new(target, total);
        let mut slicer = GridSlicer::new(grid);
        let (mut at, mut n, mut longest) = (0, 0, 0);
        while let Some((_, s)) = slicer.next(timer.want()) {
            let groups = s[0] * s[1] * s[2];
            // 300 us for the submission and the wait.
            let ns = 300_000 + (at..at + groups).map(&cost).sum::<u64>();
            timer.done(groups, ns);
            at += groups;
            n += 1;
            longest = longest.max(ns);
        }
        assert_eq!(at, total);
        (n, longest)
    }

    #[test]
    fn long_ndranges_stay_near_the_target() {
        const T: u64 = 50_000_000;
        // 4096 groups of 2 ms: 8 s in all. The probe is 64 groups.
        let (n, longest) = run([64, 64, 1], T, |_| 2_000_000);
        assert!(longest < 200_000_000 && n < 400, "{n} {longest}");
        // Cost rising 100 times across the grid.
        let (_, longest) = run([4096, 1, 1], T, |i| 20_000 + 500 * i as u64);
        assert!(longest < 500_000_000, "{longest}");
        // 16 groups of 100 ms: one at a time.
        let (n, longest) = run([4, 4, 1], T, |_| 100_000_000);
        assert!(n == 16 && longest < 110_000_000, "{n} {longest}");
    }

    #[test]
    fn short_ndranges_take_few_dispatches() {
        let (n, _) = run([64, 64, 1], 50_000_000, |_| 1_000);
        assert!(n <= 2, "{n}");
        let (n, _) = run([65535, 1, 1], 50_000_000, |_| 100);
        assert!(n <= 4, "{n}");
    }

    #[test]
    fn a_short_kernel_is_remembered_by_size() {
        let cost = KernelCost::default();
        assert!(!cost.is_short([8, 8, 1], [64, 64, 1], 50_000_000));
        cost.set([8, 8, 1], [64, 64, 1], 9_000_000);
        assert!(cost.is_short([8, 8, 1], [64, 64, 1], 50_000_000));
        assert!(!cost.is_short([8, 8, 1], [64, 128, 1], 50_000_000));
        cost.set([8, 8, 1], [64, 64, 1], 11_000_000);
        assert!(!cost.is_short([8, 8, 1], [64, 64, 1], 50_000_000));
    }

    #[test]
    fn the_estimate_is_for_the_whole_grid() {
        let mut t = SliceTimer::new(50_000_000, 1000);
        assert_eq!(t.estimate_ns(), None);
        assert_eq!(t.want(), 15);
        t.done(10, 1_000);
        assert_eq!(t.estimate_ns(), Some(100_000));
        assert_eq!(t.want(), 640);
        t.done(1, u64::MAX);
        assert_eq!(t.want(), 1);
    }
}
