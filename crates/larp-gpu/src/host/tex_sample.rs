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
        end(submission, total);
        if total >= 2_500 {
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
// R3 timing diagnostic, scoped to one texture send. Wall and cycles
// distinguish consumption from time outside the CPU. They do not prove
// whether a non-running thread was Ready or Waiting.
use std::cell::RefCell;
#[derive(Default)]
struct Sampler {
    phase: usize,
    locks: [[(u64, u64, u64); 9]; 5], // per phase, per site: calls, ns sum, max ns
    mark: Option<(usize, Instant, u64)>,
    regions: Vec<(usize, u64, u64)>,
}
thread_local! {
    static DATA: RefCell<Option<Sampler>> = const { RefCell::new(None) };
}
pub(crate) fn span<R>(site: usize, f: impl FnOnce() -> R) -> R {
    if !DATA.with_borrow(Option::is_some) {
        return f();
    }
    let t = Instant::now();
    let result = f();
    let ns = t.elapsed().as_nanos() as u64;
    DATA.with_borrow_mut(|s| {
        if let Some(s) = s {
            let v = &mut s.locks[s.phase][site];
            v.0 += 1;
            v.1 += ns;
            v.2 = v.2.max(ns);
        }
    });
    result
}
pub(super) fn begin() {
    DATA.with_borrow_mut(|s| *s = Some(Sampler::default()));
    step(0, 0);
}
pub(super) fn step(phase: usize, id: usize) {
    DATA.with_borrow_mut(|d| {
        if let Some(s) = d {
            let now = Instant::now();
            let cycles = super::thread_cycles();
            s.phase = phase;
            if let Some((tag, start, at)) = s.mark.replace((id, now, cycles)) {
                s.regions.push((
                    tag,
                    (now - start).as_micros() as u64,
                    cycles.saturating_sub(at),
                ));
            }
        }
    });
}
fn end(submission: u64, us: u64) {
    step(4, 99);
    let Some(s) = DATA.take() else { return };
    if us >= 2500 {
        let locks: Vec<_> = s
            .locks
            .iter()
            .enumerate()
            .flat_map(|(p, row)| {
                row.iter()
                    .enumerate()
                    .filter(|(_, v)| v.0 != 0)
                    .map(move |(j, &(n, t, m))| (p, j, n, t, m))
            })
            .collect();
        // SAFETY: integer ID of the calling thread only.
        let tid = unsafe { windows_sys::Win32::System::Threading::GetCurrentThreadId() };
        tracing::info!(
            "R3T submission={submission} tid={tid} us={us} regions={:?} locks={locks:?}",
            s.regions
        );
    }
}
#[test]
fn nested_spans_and_other_threads_account_only_in_the_current_sample() {
    begin();
    span(2, || span(3, || {}));
    std::thread::spawn(|| span(2, || {})).join().unwrap();
    step(1, 10);
    span(2, || {});
    DATA.with_borrow(|d| {
        let s = d.as_ref().unwrap();
        assert_eq!(s.locks[0][2].0, 1);
        assert_eq!(s.locks[0][3].0, 1);
        assert_eq!(s.locks[1][2].0, 1);
        assert_eq!(s.locks[1][3].0, 0);
    });
    end(1, 0);
    assert!(DATA.take().is_none());
}
