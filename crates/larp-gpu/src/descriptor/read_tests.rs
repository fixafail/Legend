// Adapted from fixafail/Razor 882a65e and 4684b4b, skuza-oss/vodka (GPL-3.0-or-later). See CREDITS.md.
use std::cell::{Cell, RefCell};
use std::sync::atomic::AtomicU64;
use std::sync::mpsc::{Sender, channel};
use std::time::Duration;

#[derive(Debug, PartialEq)]
enum Step {
    Yielded { spins: u32 },
    Parked { spins: u32 },
    Copied,
}

thread_local! {
    static SPINS: Cell<u32> = const { Cell::new(0) };
    static STEPS: RefCell<Option<Sender<(Step, Sender<()>)>>> = const { RefCell::new(None) };
}

// Only the instrumented reader pauses. Dropping the reply lets it continue.
fn pause_at(step: Step) {
    STEPS.with_borrow(|steps| {
        if let Some(steps) = steps {
            let (resume, wait) = channel();
            if steps.send((step, resume)).is_ok() {
                let _ = wait.recv();
            }
        }
    });
}

pub(super) fn spin_loop() {
    std::hint::spin_loop();
    SPINS.set(SPINS.get().saturating_add(1));
}

pub(super) fn yield_now() {
    std::thread::yield_now();
    pause_at(Step::Yielded {
        spins: SPINS.get().saturating_add(1),
    });
    SPINS.set(SPINS.get().saturating_add(1));
}

pub(super) fn wait_for_writer(stripe: &AtomicU64, observed: u64) {
    pause_at(Step::Parked {
        spins: SPINS.replace(0),
    });
    super::wait_for_writer(stripe, observed);
}

pub(super) fn read_words<const N: usize>(handle: u64) -> [u32; N] {
    let words = super::read_words(handle);
    pause_at(Step::Copied);
    words
}

#[test]
fn contended_reader_yields_parks_on_address_and_retries_until_published() {
    #[repr(align(32))]
    struct Slot([u32; 8]);
    let mut slot = Slot([0; 8]);
    let record = &raw mut slot.0;
    let handle = record as u64;
    let first = [1; 8];
    let last = [2; 8];

    std::thread::scope(|scope| {
        let (steps, events) = channel();
        let next = || {
            events
                .recv_timeout(Duration::from_secs(10))
                .expect("reader did not reach checkpoint")
        };
        let writer = super::writing(handle);
        // SAFETY: this aligned slot outlives the reader; it has not started yet.
        unsafe { (*record)[0] = first[0] };
        let reader = scope.spawn(move || {
            STEPS.set(Some(steps));
            super::read_record::<8>(handle)
        });

        let (step, resume) = next();
        assert_eq!(step, Step::Yielded { spins: super::READ_RECORD_YIELD });
        drop(resume);

        let (step, resume) = next();
        assert_eq!(step, Step::Parked { spins: super::READ_RECORD_SPINS });
        // SAFETY: the reader is paused right before parking in WaitOnAddress.
        // Finish the partial record and release the stripe so WaitOnAddress
        // returns immediately (or wakes via WakeByAddressAll).
        unsafe { record.write(first) };
        drop(writer);
        drop(resume);

        // Other tests may briefly write a different slot in the same stripe.
        let resume = loop {
            let (step, resume) = next();
            if step == Step::Copied {
                break resume;
            }
        };
        let writer = super::writing(handle);
        // SAFETY: the reader copied the first record and is paused before validation.
        unsafe { record.write(last) };
        drop(writer);
        drop(events);
        drop(resume);
        assert_eq!(reader.join().unwrap(), last);
    });
}

#[test]
fn the_last_writer_clears_the_park_bit_and_both_publish() {
    use std::sync::atomic::Ordering;
    static COUNTER: AtomicU64 = AtomicU64::new(super::STRIPE_PARKED | 2);
    drop(super::Writing(&COUNTER));
    assert_eq!(COUNTER.load(Ordering::Acquire), super::STRIPE_DONE | super::STRIPE_PARKED | 1);
    drop(super::Writing(&COUNTER));
    assert_eq!(COUNTER.load(Ordering::Acquire), 2 * super::STRIPE_DONE);
}

#[test]
fn view_handles_2k_apart_use_distinct_stripes() {
    for base in [0x10000, 0x7fff_ff10_0020, 0xe000_0000] {
        assert!(!std::ptr::eq(super::stripe(base), super::stripe(base + 2048)));
        assert!(std::ptr::eq(super::stripe(base), super::stripe(base + 16)));
    }
}
