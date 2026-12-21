//! The small host copies of `crate::shadow` packed into heaps they share.
//!
//! A copy of memory the GPU owns and a buffer object's copy (`Shadow`'s
//! `owned_copy` and `uploaded_copy`) are buffers of their bytes on 64 KiB,
//! most of them 64 KiB. Made committed, each takes an allocation of its own
//! on an AMD card of at least [`SLAB`] bytes: a Radeon Memory Visualizer
//! trace of a 6-minute drive (RX 6600 XT, 8 GB, driver 26.11.2) had 5,770
//! such copies alive in 256 KiB allocations each, 1.4 GB of the card's
//! memory for 361 MB of copies. Their pool counts them at 64 KiB
//! (`crate::hostmem`), so the rest was memory nothing named.
//!
//! Here a copy of up to [`MOST`] bytes is placed in a heap of [`SLAB`]
//! bytes of the card's memory, buffers only, from the heap's first byte up:
//! four copies of 64 KiB to a heap. A place is used once. The heap is new
//! and made zeroed, so a copy placed in it is zeroed as a committed one is,
//! with no clear. A heap a copy no longer fits into is let go here; each
//! copy placed in it holds it (private data), so it goes with the last of
//! them, and the pool counts it whole until then.
//!
//! Copies come and go by the thousand a minute, and a heap stays as long as
//! any of its copies: replaying the trace's copies, heaps of 256 KiB held
//! 421 MB at its end, of 1 MiB 530, of 16 MiB 1,264 (1,488 committed).
//!
//! Packing saves memory and nothing else, so it is for a card short of it
//! (`crate::cardmem::pack_copies`); elsewhere every copy is made committed
//! as before. A copy that cannot be placed is made committed too.
//!
//! Lock order: [`FILLING`] is taken with no lock of `crate::shadow`'s held,
//! and under it only the host device is called, to make a heap.

use std::sync::Mutex;
use std::sync::atomic::{AtomicU64, Ordering::Relaxed};

use windows::Win32::Graphics::Direct3D12::{ID3D12Heap, ID3D12Resource};

use crate::hostmem::Pool;

/// A heap's bytes: what an AMD driver gives a committed buffer of 64 KiB.
pub(crate) const SLAB: u64 = 256 << 10;
/// The largest copy packed. One of a whole heap's bytes saves nothing.
pub(crate) const MOST: u64 = SLAB - STEP;
/// The step a buffer is placed on in a heap
/// (`D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT`).
const STEP: u64 = 64 << 10;

/// Where the next copy goes in the heap being filled.
#[derive(Debug, Default)]
struct Cutter {
    used: u64,
}

impl Cutter {
    /// The offset of a copy of `size` bytes in the heap, from where the
    /// last copy ended; `None` where it does not fit (a new heap is due).
    fn cut(&mut self, size: u64) -> Option<u64> {
        // Bounded before rounding: a size near `u64::MAX` would overflow.
        if size > MOST {
            return None;
        }
        let size = size.max(1).next_multiple_of(STEP);
        let at = self.used;
        if at + size > SLAB {
            return None;
        }
        self.used = at + size;
        Some(at)
    }
}

/// Whether a copy of `size` bytes is one to pack. `MOST` is on a step, so a
/// size up to it stays up to it once rounded; nothing is rounded here, so a
/// size near `u64::MAX` cannot overflow.
fn packed(size: u64) -> bool {
    size <= MOST
}
const _: () = assert!(MOST % STEP == 0);

/// The heap being filled.
struct Filling {
    heap: ID3D12Heap,
    cutter: Cutter,
}

static FILLING: Mutex<Option<Filling>> = Mutex::new(None);

/// Copies placed in heaps here, heaps made, and copies made committed for a
/// place refused.
static PLACED: AtomicU64 = AtomicU64::new(0);
static HEAPS: AtomicU64 = AtomicU64::new(0);
static REFUSED: AtomicU64 = AtomicU64::new(0);

/// A place for a copy of `size` bytes: a heap and the offset in it. A new
/// heap where the one being filled has no room.
fn place(size: u64) -> Option<(ID3D12Heap, u64)> {
    let mut filling = FILLING.lock().unwrap_or_else(|e| e.into_inner());
    if let Some(f) = filling.as_mut()
        && let Some(offset) = f.cutter.cut(size)
    {
        return Some((f.heap.clone(), offset));
    }
    let heap = crate::host::host()?.buffer_heap(Pool::Copies, SLAB)?;
    crate::host::name(&heap, || "small host copies, a heap of them".to_owned());
    if HEAPS.fetch_add(1, Relaxed) == 0 {
        tracing::info!(
            slab = SLAB,
            most = MOST,
            "host copies: copies of up to {} KiB packed into heaps of {} KiB of the card's memory they share \
             (an AMD card with a budget under {} GiB on Windows, or LARP_PACK_COPIES=1)",
            MOST >> 10,
            SLAB >> 10,
            crate::cardmem::SHARE_UNDER >> 30,
        );
    }
    let mut cutter = Cutter::default();
    let offset = cutter.cut(size)?;
    *filling = Some(Filling { heap: heap.clone(), cutter });
    Some((heap, offset))
}

/// The buffer of a copy of `size` bytes, placed by `make` in a heap shared
/// with other copies at the offset given, where copies are packed
/// (`crate::cardmem::pack_copies`) and it is small enough. `None` where it
/// is not packed: the caller makes it committed.
pub(crate) fn buffer(size: u64, make: impl FnOnce(&ID3D12Heap, u64) -> Option<ID3D12Resource>) -> Option<ID3D12Resource> {
    if !packed(size) || !crate::cardmem::pack_copies() {
        return None;
    }
    let placed = place(size).and_then(|(heap, offset)| make(&heap, offset).filter(|buffer| hold(buffer, &heap)));
    match placed {
        Some(_) => PLACED.fetch_add(1, Relaxed),
        None => REFUSED.fetch_add(1, Relaxed),
    };
    placed
}

// Uploads of a single page can arrive by the dozen on a recording thread.
// The channel holds only new committed buffers, each handed out once, never
// a resource retired from GPU use. At most 4 MiB including the producer.
const FRESH_PAGES: usize = 64;

enum NewPage<T> {
    Ready(T),
    BudgetPause,
    Fatal,
}

struct Pages<T> {
    ready: Mutex<std::sync::mpsc::Receiver<T>>,
    // The producer can also notice a disconnect when it has no page to send.
    _live: std::sync::Arc<()>,
}

fn has_page_budget(last: Option<crate::cardmem::Figures>, paused: bool) -> bool {
    match last {
        // Keep initial allocation behaviour. After an observed shortage,
        // contention on the figures lock is not evidence that room returned.
        None => !paused,
        Some(f) => f.budget.saturating_sub(f.used) >= FRESH_PAGES as u64 * STEP,
    }
}

static BUDGET_PAUSES: AtomicU64 = AtomicU64::new(0);

fn fresh_pages<T: Send + 'static>(
    mut make: impl FnMut(bool) -> NewPage<T> + Send + 'static,
) -> Option<Pages<T>> {
    let (tx, rx) = std::sync::mpsc::sync_channel(FRESH_PAGES - 1);
    let live = std::sync::Arc::new(());
    let owner = std::sync::Arc::downgrade(&live);
    std::thread::Builder::new()
        .name("larp-copy-pages".into())
        .spawn(move || {
            let mut paused = false;
            loop {
                match make(paused) {
                    NewPage::Ready(page) => {
                        paused = false;
                        if tx.send(page).is_err() {
                            break;
                        }
                    }
                    NewPage::BudgetPause => {
                        if !paused && BUDGET_PAUSES.fetch_add(1, Relaxed) == 0 {
                            tracing::info!("host copies: pausing fresh pages at the card budget, will retry");
                        }
                        paused = true;
                        std::thread::sleep(std::time::Duration::from_millis(250));
                        if owner.strong_count() == 0 {
                            break;
                        }
                    }
                    NewPage::Fatal => break,
                }
            }
        })
        .ok()?;
    Some(Pages { ready: Mutex::new(rx), _live: live })
}

/// A ready page for an uploaded copy. The ordinary committed allocation
/// remains the fallback for a miss, contention or a stopped producer.
pub(crate) fn fresh_upload(size: u64) -> Option<ID3D12Resource> {
    if size != STEP {
        return None;
    }
    static PAGES: std::sync::OnceLock<Option<Pages<ID3D12Resource>>> = std::sync::OnceLock::new();
    let pages = PAGES.get_or_init(|| {
        let host = crate::host::host_if_initialized()?;
        if !host.is_discrete_nvidia() || crate::host::on_wine() || crate::cardmem::pack_copies() {
            return None;
        }
        fresh_pages(move |paused| {
            if !has_page_budget(crate::cardmem::last_figures(), paused) {
                return NewPage::BudgetPause;
            }
            host.uav_buffer(Pool::Copies, STEP).map_or(NewPage::Fatal, NewPage::Ready)
        })
    });
    pages.as_ref()?.ready.try_lock().ok()?.try_recv().ok()
}

/// Copies placed, heaps made, places refused and budget pauses (for the
/// copies' lines).
#[cfg_attr(not(feature = "diagnostics"), allow(dead_code))]
pub(crate) fn counts() -> [u64; 4] {
    [PLACED.load(Relaxed), HEAPS.load(Relaxed), REFUSED.load(Relaxed), BUDGET_PAUSES.load(Relaxed)]
}

/// `buffer`, placed in `heap`, holds it until the host destroys it.
/// `false` where it cannot be made to (said once): the caller lets the
/// buffer go and makes the copy committed.
fn hold(buffer: &ID3D12Resource, heap: &ID3D12Heap) -> bool {
    // {3C7B1E52-9A40-4F0D-8B6E-2D5A91C0F7A3}
    const KEY: windows::core::GUID = windows::core::GUID::from_u128(0x3c7b1e52_9a40_4f0d_8b6e_2d5a91c0f7a3);
    // SAFETY: a plain call on a live object; the host takes a reference of
    // its own to the heap and releases it when it destroys the buffer.
    match unsafe { buffer.SetPrivateDataInterface(&KEY, heap) } {
        Ok(()) => true,
        Err(e) => {
            static SAID: std::sync::Once = std::sync::Once::new();
            SAID.call_once(|| {
                tracing::warn!(error = %e, "host copies: a copy placed in a shared heap could not be made to hold it: made committed (said once)")
            });
            false
        }
    }
}

#[cfg(test)]
mod tests {
    use super::{Cutter, MOST, SLAB, packed};

    const K64: u64 = 64 << 10;

    #[test]
    fn paused_pages_require_confirmed_room_for_the_entire_queue() {
        use super::{FRESH_PAGES, STEP, has_page_budget};
        let room = FRESH_PAGES as u64 * STEP;
        let figures = |used| Some(crate::cardmem::Figures { used, budget: room + 1, system: 2 * room });
        assert!(has_page_budget(None, false));
        assert!(!has_page_budget(None, true));
        assert!(!has_page_budget(figures(2), false));
        assert!(!has_page_budget(figures(u64::MAX), true));
        assert!(has_page_budget(figures(1), true));
    }

    #[test]
    fn budget_pause_resumes_without_replacing_the_receiver() {
        use super::NewPage::*;
        use std::time::Duration;
        let mut steps = [(false, Ready(1)), (false, BudgetPause), (true, Ready(2)), (false, Fatal)].into_iter();
        let pages = super::fresh_pages(move |paused| {
            let (expected, step) = steps.next().unwrap();
            assert_eq!(paused, expected);
            step
        }).unwrap();
        let rx = pages.ready.lock().unwrap();
        for n in [1, 2] {
            assert_eq!(rx.recv_timeout(Duration::from_secs(5)), Ok(n));
        }
        assert_eq!(rx.recv_timeout(Duration::from_secs(5)), Err(std::sync::mpsc::RecvTimeoutError::Disconnected));
    }

    #[test]
    fn budget_pause_exits_when_receiver_is_gone() {
        use std::sync::mpsc::{channel, RecvTimeoutError};
        use std::time::Duration;
        let (entered, observed) = channel();
        let (release, proceed) = channel();
        let pages = super::fresh_pages(move |_| {
            let _ = entered.send(());
            let _ = proceed.recv();
            super::NewPage::<()>::BudgetPause
        }).unwrap();
        observed.recv_timeout(Duration::from_secs(5)).unwrap();
        drop(pages);
        release.send(()).unwrap();
        assert_eq!(observed.recv_timeout(Duration::from_secs(5)), Err(RecvTimeoutError::Disconnected));
    }

    #[test]
    fn fresh_pages_are_single_use_and_a_failed_factory_stops() {
        let (go, begin) = std::sync::mpsc::channel();
        let mut ids = 0..3;
        let pages = super::fresh_pages(move |_| {
            if begin.recv().is_err() {
                return super::NewPage::Fatal;
            }
            ids.next().map_or(super::NewPage::Fatal, super::NewPage::Ready)
        })
        .unwrap();
        let rx = pages.ready.lock().unwrap();
        assert!(matches!(rx.try_recv(), Err(std::sync::mpsc::TryRecvError::Empty)));
        for _ in 0..4 {
            go.send(()).unwrap();
        }
        assert_eq!(rx.iter().collect::<Vec<_>>(), [0, 1, 2]);
        assert!(matches!(rx.try_recv(), Err(std::sync::mpsc::TryRecvError::Disconnected)));
        assert!(super::fresh_upload(2 * K64).is_none());
    }

    #[test]
    fn four_copies_of_64_kib_fill_a_heap_and_a_fifth_needs_another() {
        let mut c = Cutter::default();
        assert_eq!(c.cut(K64), Some(0));
        assert_eq!(c.cut(K64), Some(K64));
        assert_eq!(c.cut(K64), Some(2 * K64));
        assert_eq!(c.cut(K64), Some(3 * K64));
        assert_eq!(c.cut(K64), None);
    }

    #[test]
    fn copies_are_placed_on_64_kib_and_never_past_the_heap() {
        let mut c = Cutter::default();
        // A copy's size is on 64 KiB; anything less takes a whole step.
        assert_eq!(c.cut(1), Some(0));
        assert_eq!(c.cut(K64 + 1), Some(K64));
        assert_eq!(c.cut(K64), Some(3 * K64));
        assert_eq!(c.cut(1), None);

        let mut c = Cutter::default();
        assert_eq!(c.cut(3 * K64), Some(0));
        assert_eq!(c.cut(2 * K64), None, "no room left: a new heap");
        assert_eq!(c.cut(K64), Some(3 * K64), "what fits still goes in");
        assert_eq!(c.cut(K64), None);
    }

    #[test]
    fn only_copies_smaller_than_a_heap_are_packed() {
        assert!(packed(0));
        assert!(packed(K64));
        assert!(packed(MOST));
        assert!(!packed(MOST + 1));
        assert!(!packed(SLAB));
        assert!(!packed(16 << 20));
        assert_eq!(Cutter::default().cut(SLAB), None);
    }

    #[test]
    fn sizes_near_the_largest_u64_are_refused_without_overflow() {
        // Rounding these up to 64 KiB would overflow (the second is the
        // first that does; the third is the last step below it).
        for size in [u64::MAX, u64::MAX - K64 + 2, u64::MAX - K64 + 1] {
            assert!(!packed(size), "{size:#x}");
            assert_eq!(Cutter::default().cut(size), None, "{size:#x}");
            let mut c = Cutter::default();
            assert_eq!(c.cut(K64), Some(0));
            assert_eq!(c.cut(size), None, "{size:#x}");
            assert_eq!(c.cut(K64), Some(K64), "a refused size leaves the heap as it was");
        }
    }
}
