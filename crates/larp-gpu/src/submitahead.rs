// Ordered submission adapted from fixafail/Razor 25234ff (GPL-3.0-or-later). See CREDITS.md.
//! Serial handoff of detached submissions. One worker owns a batch until
//! its commands have entered the host flight line. Fence signals stay on
//! the caller after a drain, so even a short-lived high value gets the
//! original queue scan before the title can rewind it.
//!
//! The worker must never take RELEASING or a queue's held lock. Callers
//! may own these locks while waiting for capacity or draining a batch.

use std::cell::Cell;
use std::collections::VecDeque;
use std::sync::atomic::{AtomicUsize, Ordering};
use std::sync::{Condvar, Mutex, OnceLock};

use windows_sys::Win32::System::Threading::{
    GetCurrentThread, SetThreadPriority, THREAD_PRIORITY_ABOVE_NORMAL, THREAD_PRIORITY_HIGHEST,
};

/// Below the requested priority of XMA audio (+2).
const SUBMIT_AHEAD_PRIORITY: i32 = THREAD_PRIORITY_ABOVE_NORMAL;
const _: () = assert!(SUBMIT_AHEAD_PRIORITY == 1);
const _: () = assert!(SUBMIT_AHEAD_PRIORITY < THREAD_PRIORITY_HIGHEST);

/// Maximum number of queued batches waiting for the worker before applying
/// backpressure to the submitting thread. Bounds latency and list retention.
const MAX_QUEUED: usize = 8;

thread_local! {
    /// True only on the `larp-submit-ahead` worker thread so re-entrant calls
    /// to `drain()` or `enqueue_*` never deadlock against themselves.
    static IN_WORKER: Cell<bool> = const { Cell::new(false) };
}

#[inline]
fn is_worker_thread() -> bool {
    IN_WORKER.with(Cell::get)
}

struct Work {
    host: &'static crate::host::Host,
    lists: Vec<crate::list::Detached>,
    order: Vec<usize>,
    queue: usize,
    after: [u64; 2],
    split_after: Vec<usize>,
    #[cfg(feature = "diagnostics")]
    released_part: bool,
}

// SAFETY: `Detached` holds closed `HostList`s and free-threaded D3D12 COM
// objects (matching `queue::Held` and `host::Line`), transferred exclusively
// from the submitting thread to `larp-submit-ahead`.
unsafe impl Send for Work {}

struct FifoState<T> {
    queue: VecDeque<T>,
    running: bool,
    closed: bool,
}

struct Fifo<T> {
    state: Mutex<FifoState<T>>,
    has_work: Condvar,
    has_space: Condvar,
    drained: Condvar,
    /// Count queued and running batches for the idle drain fast path.
    pending: AtomicUsize,
}

impl<T> Fifo<T> {
    const fn new() -> Self {
        Self {
            state: Mutex::new(FifoState {
                queue: VecDeque::new(),
                running: false,
                closed: false,
            }),
            has_work: Condvar::new(),
            has_space: Condvar::new(),
            drained: Condvar::new(),
            pending: AtomicUsize::new(0),
        }
    }

    #[inline]
    fn has_pending(&self) -> bool {
        self.pending.load(Ordering::Acquire) != 0
    }

    /// Pushes `item` in FIFO order, waiting if `max_queued` items are already
    /// queued (not counting the active item).
    fn push_bounded(&self, item: T, max_queued: usize) {
        let mut s = self.state.lock().unwrap_or_else(|e| e.into_inner());
        while s.queue.len() >= max_queued && !s.closed {
            s = self.has_space.wait(s).unwrap_or_else(|e| e.into_inner());
        }
        assert!(!s.closed);
        s.queue.push_back(item);
        self.pending.fetch_add(1, Ordering::Release);
        drop(s);
        self.has_work.notify_one();
    }

    /// Pops the next item for the worker thread, marking `running = true`.
    /// Returns `None` only when `closed` and `queue` is empty.
    fn pop_next(&self) -> Option<T> {
        let mut s = self.state.lock().unwrap_or_else(|e| e.into_inner());
        while s.queue.is_empty() {
            if s.closed {
                return None;
            }
            let _noted = crate::stall::doing(crate::stall::Doing::Idle, 0);
            s = self.has_work.wait(s).unwrap_or_else(|e| e.into_inner());
        }
        let item = s.queue.pop_front();
        s.running = true;
        drop(s);
        self.has_space.notify_one();
        item
    }

    /// Marks the active item finished and wakes any `drain()` waiters once
    /// both the queue and active slot are empty.
    fn finish_one(&self) {
        let mut s = self.state.lock().unwrap_or_else(|e| e.into_inner());
        s.running = false;
        let left = self.pending.fetch_sub(1, Ordering::AcqRel) - 1;
        let empty = s.queue.is_empty() && left == 0;
        drop(s);
        if empty {
            self.drained.notify_all();
        }
    }

    /// Blocks until every previously queued and active item has finished.
    fn drain(&self) {
        if !self.has_pending() {
            return;
        }
        let mut s = self.state.lock().unwrap_or_else(|e| e.into_inner());
        while !s.queue.is_empty() || s.running {
            let _noted = crate::stall::doing(crate::stall::Doing::Idle, 0);
            s = self.drained.wait(s).unwrap_or_else(|e| e.into_inner());
        }
    }

    #[cfg(test)]
    fn close(&self) {
        let mut s = self.state.lock().unwrap_or_else(|e| e.into_inner());
        s.closed = true;
        drop(s);
        self.has_work.notify_all();
        self.has_space.notify_all();
    }
}

static FIFO: Fifo<Work> = Fifo::new();
static WORKER_STARTED: OnceLock<bool> = OnceLock::new();

fn ensure_worker() -> bool {
    *WORKER_STARTED.get_or_init(|| {
        let start = std::thread::Builder::new()
            .name("larp-submit-ahead".into())
            .spawn(|| {
                // A dead consumer must not leave the title waiting on a
                // permanently full FIFO or falsely report that a fence ran.
                if std::panic::catch_unwind(worker_main).is_err() {
                    crate::host::fail(format_args!(
                        "submission worker panicked with outstanding work"
                    ));
                }
            });
        if let Err(e) = start {
            tracing::warn!(error = %e, "submit-ahead worker unavailable, submitting inline");
            return false;
        }
        true
    })
}

fn worker_main() {
    IN_WORKER.with(|f| f.set(true));
    // SAFETY: the pseudo handle refers only to the current thread. No affinity override.
    if unsafe { SetThreadPriority(GetCurrentThread(), SUBMIT_AHEAD_PRIORITY) } == 0 {
        tracing::warn!(error = %std::io::Error::last_os_error(), "submit-ahead retained default priority");
    }
    while let Some(item) = FIFO.pop_next() {
        run_work(item);
        FIFO.finish_one();
    }
}

fn run_work(item: Work) {
    #[cfg(feature = "diagnostics")]
    let _released = item.released_part.then(crate::heapfeed::Released::part);
    if item.split_after.is_empty() {
        item.host
            .execute_late(item.lists, item.order, item.queue, item.after);
    } else {
        item.host.execute_late_split(
            item.lists,
            item.order,
            item.queue,
            item.after,
            &item.split_after,
        );
    }
}

pub(crate) fn enqueue_run(
    host: &'static crate::host::Host,
    lists: Vec<crate::list::Detached>,
    order: Vec<usize>,
    queue: usize,
    after: [u64; 2],
    split_after: Vec<usize>,
    _released_part: bool,
) {
    let item = Work {
        host,
        lists,
        order,
        queue,
        after,
        split_after,
        #[cfg(feature = "diagnostics")]
        released_part: _released_part,
    };
    // Midframe FG takes the presentation lock from graphics_submitted.
    // Avoid a cycle with a presenter waiting for a drain under that lock.
    if is_worker_thread()
        || crate::pix::capturing()
        || crate::dlssfg::midframe_on()
        || !ensure_worker()
    {
        drain();
        run_work(item);
        return;
    }
    FIFO.push_bounded(item, MAX_QUEUED);
}

/// Blocks until every previously enqueued and currently executing submission
/// on `larp-submit-ahead` has completed. Fast-paths to a single Acquire load
/// when idle, and is a no-op if called re-entrantly from the worker itself.
pub(crate) fn drain() {
    if is_worker_thread() {
        return;
    }
    FIFO.drain();
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::Arc;

    #[test]
    fn worker_priority_is_strictly_above_normal_below_xma_audio() {
        use windows_sys::Win32::System::Threading::GetThreadPriority;
        let actual = std::thread::spawn(|| {
            // SAFETY: this test changes only its own short-lived thread.
            unsafe {
                let current = GetCurrentThread();
                assert_ne!(SetThreadPriority(current, SUBMIT_AHEAD_PRIORITY), 0);
                GetThreadPriority(current)
            }
        })
        .join()
        .unwrap();
        assert_eq!(actual, 1);
        assert!(actual < THREAD_PRIORITY_HIGHEST);
    }

    #[test]
    fn signals_wait_for_the_active_batch_even_when_the_queued_tail_is_empty() {
        use std::sync::mpsc::{TryRecvError, channel};
        let fifo = Arc::new(Fifo::<u32>::new());
        for n in 0..MAX_QUEUED {
            fifo.push_bounded(n as u32, MAX_QUEUED);
        }
        let (tx, rx) = channel();
        let other = fifo.clone();
        let signal = std::thread::spawn(move || {
            other.drain();
            tx.send(other.has_pending()).unwrap();
        });
        for n in 0..MAX_QUEUED {
            assert_eq!(fifo.pop_next(), Some(n as u32));
            assert!(fifo.has_pending());
            assert_eq!(rx.try_recv(), Err(TryRecvError::Empty));
            fifo.finish_one();
        }
        assert!(!rx.recv().unwrap());
        signal.join().unwrap();
    }

    #[test]
    fn fifo_preserves_order_backpressure_and_drain_barrier() {
        let fifo = Arc::new(Fifo::<u32>::new());
        let log = Arc::new(Mutex::new(Vec::<u32>::new()));

        let worker_fifo = Arc::clone(&fifo);
        let worker_log = Arc::clone(&log);
        let handle = std::thread::spawn(move || {
            IN_WORKER.with(|f| f.set(true));
            while let Some(v) = worker_fifo.pop_next() {
                if v % 7 == 0 {
                    // Re-entrant drain check from the worker thread must never block.
                    assert!(is_worker_thread());
                    drain();
                    std::thread::yield_now();
                }
                worker_log.lock().unwrap().push(v);
                worker_fifo.finish_one();
            }
        });

        // Push more items than `MAX_QUEUED` to exercise backpressure.
        for i in 0..40u32 {
            fifo.push_bounded(i, 4);
        }
        fifo.drain();
        assert!(!fifo.has_pending());
        assert_eq!(*log.lock().unwrap(), (0..40u32).collect::<Vec<_>>());

        fifo.close();
        handle.join().unwrap();
    }
}
