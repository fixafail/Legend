// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Legend[FAC] (FiXaFAiL)
// Provenance: LEGEND-FAC-ORIG-2026
// Repository: https://github.com/fixafail/Legend
// Community:  https://fluxer.fixafail.dev/
// Original Legend[FAC] source file. Reuse under GPL-3.0-or-later;
// please preserve attribution to Legend[FAC] (FiXaFAiL) in derived works.
//! One writer at a time per slot: for work that threads find done or do
//! themselves, where each slot's work is its own.
//!
//! The title's threads that record lists bind shared tables. The first bind
//! of a table in a frame rewrites it; the threads that come while it is
//! being rewritten must wait for it ([`crate::hooks`] `global_tables`). One
//! lock for all the tables also held up threads that came for *different*
//! ones: with five recording threads on eight processors they stood in it
//! for about an eighth of their time.
//!
//! Rewriting one table may bind another on the same thread, so a thread may
//! ask for a slot while it writes one. Two threads can then each ask for the
//! slot the other writes. [`OneWriter::claim`] sees that circle before it
//! waits and answers [`Claim::Circle`] in place of waiting.

use std::sync::{Condvar, Mutex, MutexGuard};

/// What [`OneWriter::claim`] found.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub(crate) enum Claim {
    /// The slot's work is the caller's, until [`OneWriter::done`].
    Mine,
    /// The slot's work was done while the caller waited, or before.
    Done,
    /// The caller writes this slot already.
    Inside,
    /// Waiting would never end: the slot's writer waits, itself or through
    /// others, for a slot the caller writes.
    Circle,
}

struct State<const N: usize> {
    /// The thread that writes each slot (0: none).
    writer: [u32; N],
    /// The threads that wait, each with its slot.
    waiting: Vec<(u32, usize)>,
}

/// See the module's text. `N` slots; a thread is named by a number that is
/// not zero ([`this_thread`]).
pub(crate) struct OneWriter<const N: usize> {
    state: Mutex<State<N>>,
    free: [Condvar; N],
}

impl<const N: usize> OneWriter<N> {
    pub(crate) const fn new() -> Self {
        OneWriter {
            state: Mutex::new(State { writer: [0; N], waiting: Vec::new() }),
            free: [const { Condvar::new() }; N],
        }
    }

    fn state(&self) -> MutexGuard<'_, State<N>> {
        self.state.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Takes `slot` for thread `me`, or waits for the thread that has it.
    /// `done` says whether the slot's work is done; `on_wait` is called once,
    /// before the first wait.
    pub(crate) fn claim(&self, slot: usize, me: u32, done: impl Fn() -> bool, on_wait: impl FnOnce()) -> Claim {
        let mut on_wait = Some(on_wait);
        let mut state = self.state();
        loop {
            match state.writer[slot] {
                at if at == me => return Claim::Inside,
                _ if done() => return Claim::Done,
                0 => {
                    state.writer[slot] = me;
                    return Claim::Mine;
                }
                _ => {}
            }
            if state.waits_for(slot, me) {
                return Claim::Circle;
            }
            if let Some(say) = on_wait.take() {
                say();
            }
            state.waiting.push((me, slot));
            state = self.free[slot].wait(state).unwrap_or_else(|e| e.into_inner());
            state.waiting.retain(|waiter| waiter.0 != me);
        }
    }

    /// The work of `slot`, which [`OneWriter::claim`] gave the caller
    /// ([`Claim::Mine`]), is done.
    pub(crate) fn done(&self, slot: usize) {
        let mut state = self.state();
        state.writer[slot] = 0;
        let waited = state.waiting.iter().any(|waiter| waiter.1 == slot);
        drop(state);
        if waited {
            self.free[slot].notify_all();
        }
    }
}

impl<const N: usize> State<N> {
    /// Whether the writer of `slot` waits, itself or through others, for a
    /// slot `me` writes. No circle is ever entered, so the walk ends; it is
    /// bounded all the same.
    fn waits_for(&self, slot: usize, me: u32) -> bool {
        let mut writer = self.writer[slot];
        for _ in 0..=self.waiting.len() {
            let Some(&(_, next)) = self.waiting.iter().find(|waiter| waiter.0 == writer) else { return false };
            writer = self.writer[next];
            if writer == me {
                return true;
            }
        }
        false
    }
}

/// A number for the calling thread that no other has: never zero.
pub(crate) fn this_thread() -> u32 {
    static NEXT: std::sync::atomic::AtomicU32 = std::sync::atomic::AtomicU32::new(1);
    thread_local!(static MINE: u32 = NEXT.fetch_add(1, std::sync::atomic::Ordering::Relaxed));
    MINE.with(|mine| *mine)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::sync::atomic::{AtomicBool, AtomicU32, Ordering::SeqCst};
    use std::sync::Arc;
    use std::time::{Duration, Instant};

    fn until(what: &str, ready: impl Fn() -> bool) {
        let start = Instant::now();
        while !ready() {
            assert!(start.elapsed() < Duration::from_secs(20), "{what}");
            std::thread::yield_now();
        }
    }

    #[test]
    fn one_thread_does_a_slots_work_and_the_others_find_it_done() {
        let slots: Arc<OneWriter<4>> = Arc::new(OneWriter::new());
        let (written, works) = (Arc::new(AtomicBool::new(false)), Arc::new(AtomicU32::new(0)));
        let threads: Vec<_> = (0..8)
            .map(|_| {
                let (slots, written, works) = (slots.clone(), written.clone(), works.clone());
                std::thread::spawn(move || {
                    if slots.claim(2, this_thread(), || written.load(SeqCst), || {}) == Claim::Mine {
                        works.fetch_add(1, SeqCst);
                        std::thread::sleep(Duration::from_millis(20));
                        written.store(true, SeqCst);
                        slots.done(2);
                    }
                    assert!(written.load(SeqCst), "a thread went on before the work was done");
                })
            })
            .collect();
        threads.into_iter().for_each(|t| t.join().unwrap());
        assert_eq!(works.load(SeqCst), 1);
        assert!(slots.state().waiting.is_empty());
        assert_eq!(slots.state().writer, [0; 4]);
    }

    #[test]
    fn different_slots_do_not_wait_for_each_other() {
        let slots: OneWriter<4> = OneWriter::new();
        assert_eq!(slots.claim(0, 1, || false, || panic!("waited")), Claim::Mine);
        assert_eq!(slots.claim(1, 2, || false, || panic!("waited")), Claim::Mine);
        assert_eq!(slots.claim(0, 1, || false, || panic!("waited")), Claim::Inside);
        slots.done(0);
        assert_eq!(slots.claim(0, 2, || false, || panic!("waited")), Claim::Mine);
        assert_eq!(slots.claim(3, 2, || true, || panic!("waited")), Claim::Done);
    }

    #[test]
    fn a_slot_left_undone_goes_to_one_of_those_that_waited() {
        let slots: Arc<OneWriter<2>> = Arc::new(OneWriter::new());
        assert_eq!(slots.claim(0, 1, || false, || {}), Claim::Mine);
        let other = slots.clone();
        let waiter = std::thread::spawn(move || other.claim(0, 2, || false, || {}));
        until("the other thread waits", || slots.state().waiting.len() == 1);
        slots.done(0);
        assert_eq!(waiter.join().unwrap(), Claim::Mine);
    }

    #[test]
    fn a_circle_of_two_and_of_three_threads_is_seen_and_not_waited_in() {
        for length in [2u32, 3] {
            let slots: Arc<OneWriter<3>> = Arc::new(OneWriter::new());
            for me in 1..=length {
                assert_eq!(slots.claim(me as usize - 1, me, || false, || {}), Claim::Mine);
            }
            // Every thread but the last asks for the slot of the next one.
            let waiters: Vec<_> = (1..length)
                .map(|me| {
                    let slots = slots.clone();
                    std::thread::spawn(move || {
                        let claim = slots.claim(me as usize, me, || false, || {});
                        if claim == Claim::Mine {
                            slots.done(me as usize);
                        }
                        slots.done(me as usize - 1);
                        claim
                    })
                })
                .collect();
            until("the others wait", || slots.state().waiting.len() == length as usize - 1);
            assert_eq!(slots.claim(0, length, || false, || panic!("waited in a circle")), Claim::Circle);
            slots.done(length as usize - 1);
            for waiter in waiters {
                assert_eq!(waiter.join().unwrap(), Claim::Mine);
            }
        }
    }
}
