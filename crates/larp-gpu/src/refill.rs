// Memory management adapted from fixafail/Razor 20084a9 (GPL-3.0-or-later). See CREDITS.md.
//! Single-flight bounded heap growth coordinator (adapted from otormund's
//! `skuza-oss/vodka#677`). Prevents concurrent thread misses from racing
//! multiple redundant 64/128 MiB `CreateHeap` calls into the driver.

use std::sync::{Condvar, Mutex};
use std::thread::{self, ThreadId};
use std::time::Duration;

pub(super) struct Refill {
    owner: Mutex<Option<ThreadId>>,
    done: Condvar,
}

impl Refill {
    pub(super) const fn new() -> Self {
        Self {
            owner: Mutex::new(None),
            done: Condvar::new(),
        }
    }

    /// Only an outer `None` means a miss. Drop the pool lock before returning
    /// from `take`, and publish the new heap and first reservation in `grow`.
    pub(super) fn get_or_grow<T>(
        &self,
        limit: Duration,
        mut take: impl FnMut() -> Option<Option<T>>,
        grow: impl FnOnce() -> Option<T>,
    ) -> Option<T> {
        if let Some(result) = take() {
            return result;
        }
        let permit = self.begin(limit);
        // Recheck even after a timeout: a piece may have been returned.
        if let Some(result) = take() {
            return result;
        }
        // A timeout or re-entrant callback falls back to the caller's
        // committed-buffer path without racing another full heap.
        let _owner = permit?;
        grow()
    }

    pub(super) fn begin(&self, limit: Duration) -> Option<Permit<'_>> {
        let me = thread::current().id();
        let owner = self.owner.lock().unwrap_or_else(|e| e.into_inner());
        if *owner == Some(me) {
            return None;
        }
        let (mut owner, _) = self
            .done
            .wait_timeout_while(owner, limit, |o| o.is_some())
            .unwrap_or_else(|e| e.into_inner());
        if owner.is_some() {
            return None;
        }
        *owner = Some(me);
        Some(Permit(self))
    }
}

pub(super) struct Permit<'a>(&'a Refill);

impl Drop for Permit<'_> {
    fn drop(&mut self) {
        *self.0.owner.lock().unwrap_or_else(|e| e.into_inner()) = None;
        self.0.done.notify_one();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Barrier;
    use std::sync::atomic::{AtomicUsize, Ordering::Relaxed};

    const LIMIT: Duration = Duration::from_secs(2);

    #[test]
    fn simultaneous_misses_reuse_the_first_heap() {
        const N: usize = 8;
        let missed = Barrier::new(N);
        let refill = Refill::new();
        let pieces = Mutex::new(Vec::new());
        let allocations = AtomicUsize::new(0);
        let mut offsets = thread::scope(|scope| {
            let workers: Vec<_> = (0..N)
                .map(|_| {
                    scope.spawn(|| {
                        let mut first = true;
                        refill
                            .get_or_grow(
                                LIMIT,
                                || {
                                    let piece = pieces.lock().unwrap().pop();
                                    if first {
                                        first = false;
                                        missed.wait();
                                    }
                                    piece.map(Some)
                                },
                                || {
                                    allocations.fetch_add(1, Relaxed);
                                    pieces.lock().unwrap().extend(1..N);
                                    Some(0)
                                },
                            )
                            .unwrap()
                    })
                })
                .collect();
            workers
                .into_iter()
                .map(|w| w.join().unwrap())
                .collect::<Vec<_>>()
        });
        assert_eq!(allocations.load(Relaxed), 1);
        offsets.sort_unstable();
        assert_eq!(offsets, (0..N).collect::<Vec<_>>());
    }

    #[test]
    fn reentrant_caller_falls_back_without_deadlocking() {
        let refill = Refill::new();
        let outer = refill.get_or_grow(
            LIMIT,
            || None,
            || {
                // Re-entering on the same thread must return None immediately.
                assert_eq!(refill.get_or_grow(LIMIT, || None, || Some(99)), None);
                Some(7)
            },
        );
        assert_eq!(outer, Some(7));
    }
}
