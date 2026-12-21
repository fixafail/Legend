//! Time made-lock acquisition on the submitting thread. Differences of
//! cumulative thread-local counts exclude workers, prior sends and other
//! phases. The window counters remain useful for overall contention.
use std::cell::Cell;
use std::time::Instant;

thread_local! {
    static WAIT: Cell<(u64, u64)> = const { Cell::new((0, 0)) };
}

pub(crate) fn waited(us: u64) {
    let (n, t) = WAIT.get();
    WAIT.set((n.wrapping_add(1), t.wrapping_add(us)));
}

#[derive(Clone, Copy)]
pub(super) struct Point {
    time: Instant,
    waits: (u64, u64),
}

impl Point {
    pub(super) fn now() -> Self {
        Self {
            time: Instant::now(),
            waits: WAIT.get(),
        }
    }

    fn since(self, before: Self) -> (u64, u64, u64) {
        (
            (self.time - before.time).as_micros() as u64,
            self.waits.0.wrapping_sub(before.waits.0),
            self.waits.1.wrapping_sub(before.waits.1),
        )
    }
}

#[derive(Default)]
pub(super) struct Work {
    pub mip_ops: usize,
    pub mip_bytes: u64,
    pub slots: usize,
    pub uploads: usize,
    pub mirrors: usize,
    pub unbind: usize,
    pub flips: usize,
    pub lingers: usize,
}

impl Work {
    pub(super) fn finish(self, submission: u64, points: [Point; 6], cycles: u64) {
        let total = points[5].since(points[0]).0;
        let phases: [_; 5] = std::array::from_fn(|i| points[i + 1].since(points[i]));
        let elapsed = phases.map(|p| p.0);
        let [mips, take, copies, flips, lingers] = elapsed;
        super::note_tex_split([total, mips, take, copies, flips, lingers], cycles);
        // Keep individual outliers even if a slower call wins the window.
        // Lock time is wall time inside lock(), including any preemption.
        if total >= 10_000 {
            tracing::info!(
                "tex-send detail: submission={submission} total_us={total} cycles={cycles} \
                 phases_us={elapsed:?} made_n={:?} made_us={:?} \
                 mip_ops={} est_bytes={} slots={} uploads={} mirrors={} unbind={} flips={} lingers={}",
                phases.map(|p| p.1),
                phases.map(|p| p.2),
                self.mip_ops,
                self.mip_bytes,
                self.slots,
                self.uploads,
                self.mirrors,
                self.unbind,
                self.flips,
                self.lingers,
            );
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn only_made_waits_in_the_same_phase_and_thread_contribute() {
        waited(700);
        let a = Point::now();
        waited(11);
        std::thread::spawn(|| waited(800)).join().unwrap();
        waited(12);
        let b = Point::now();
        waited(31);
        let c = Point::now();
        let delta = |x: Point, y| {
            let (_, n, us) = x.since(y);
            (n, us)
        };
        assert_eq!(delta(b, a), (2, 23));
        assert_eq!(delta(c, b), (1, 31));
        assert_eq!(delta(c, a), (3, 54));
        assert_eq!(delta(Point::now(), c), (0, 0));
    }
}
