//! The title's write-combined heap, committed as it is used.
//!
//! The title commits the whole heap at start (`xmem_init_memtype_heaps`,
//! the console's size for it) and its allocator hands out ranges of it;
//! an allocation that finds no room stops the title at a break. The
//! allocator keeps its books beside the heap, not in it, and takes and
//! frees through two entries of its class (`xmem_extheap_alloc_vfn`,
//! `xmem_extheap_free_vfn`).
//! Nothing of the title's needs a byte of the heap
//! outside a live allocation, and none relies on an allocation's memory
//! being cleared.
//!
//! So the heap is only reserved here ([`on_demand`], asked by
//! `XMemVirtualAlloc`), at a size no quality option reaches, and the two
//! entries are detoured: an allocation's pages are committed when the
//! allocator hands it out ([`allocated`]), and when it is freed the pages
//! no neighbour shares are given back ([`freeing`]). The process then
//! holds what the title has allocated, not the console's worst case.
//!
//! The pages are given back before the allocator hears of the free: until
//! then no other allocation can be handed their range, and one handed a
//! neighbouring range meanwhile commits its own pages again before its
//! caller has the address.
//!
//! On the console a freed range stays readable. A read or write of the
//! heap outside a live allocation (the title's after a free, or one of
//! ours of a buffer just released) faults here; the handler commits the
//! page and has the instruction run again, and the count is in the memory
//! line ([`figures`]).

use std::collections::BTreeMap;
use std::sync::{Mutex, OnceLock};
use std::sync::atomic::{AtomicU64, AtomicUsize, Ordering::Relaxed};

use windows_sys::Win32::System::Memory::{MEM_COMMIT, MEM_DECOMMIT, VirtualAlloc, VirtualFree};

/// Bounded committed-page cache for the write-combined heap: keeps freed page
/// ranges committed (32 MiB on >=24 GiB RAM, 16 MiB on smaller systems, or 0
/// when `LARP_ARENA_KEEP=0`) so transient WC allocations reuse committed pages
/// without `VirtualFree` TLB shootdowns or `VirtualAlloc` syscalls under `LIVE`.
fn wc_keep_cap_bytes() -> usize {
    static CAP: OnceLock<usize> = OnceLock::new();
    *CAP.get_or_init(|| {
        if crate::pager::arena_keep_pages() == 0 {
            return 0;
        }
        if crate::pager::host_total_ram_bytes() >= 24 << 30 {
            32 << 20
        } else {
            16 << 20
        }
    })
}

/// Disjoint, coalesced committed-but-unlive page intervals `[start, end)`.
#[derive(Default)]
struct KeptRanges {
    ranges: BTreeMap<usize, usize>,
    bytes: usize,
}

impl KeptRanges {
    /// Removes `[from, to)` from the cached committed intervals and returns the
    /// maximal sub-ranges within `[from, to)` that were NOT already cached and
    /// therefore require `VirtualAlloc(MEM_COMMIT)`.
    fn take_missing(&mut self, from: usize, to: usize) -> Vec<(usize, usize)> {
        if from >= to {
            return Vec::new();
        }
        let mut missing = Vec::new();
        let mut cur = from;
        // Collect all intervals overlapping `[from, to)`.
        let start_key = self
            .ranges
            .range(..=from)
            .next_back()
            .filter(|&(_, &e)| e > from)
            .map(|(&s, _)| s)
            .unwrap_or(from);
        let overlapping: Vec<(usize, usize)> = self
            .ranges
            .range(start_key..to)
            .map(|(&s, &e)| (s, e))
            .collect();
        for (s, e) in overlapping {
            self.ranges.remove(&s);
            self.bytes -= e - s;
            let cov_s = s.max(from);
            let cov_e = e.min(to);
            if cov_s > cur {
                missing.push((cur, cov_s));
            }
            if cov_e > cur {
                cur = cov_e;
            }
            if s < from {
                self.ranges.insert(s, from);
                self.bytes += from - s;
            }
            if e > to {
                self.ranges.insert(to, e);
                self.bytes += e - to;
            }
        }
        if cur < to {
            missing.push((cur, to));
        }
        missing
    }

    /// Inserts `[from, to)` (merging adjacent/overlapping cached ranges) and
    /// returns any evicted ranges to decommit when total bytes exceed `cap`.
    fn insert_and_evict(&mut self, from: usize, to: usize, cap: usize) -> Vec<(usize, usize)> {
        if from >= to {
            return Vec::new();
        }
        if cap == 0 {
            return vec![(from, to)];
        }
        let mut ns = from;
        let mut ne = to;
        let start_key = self
            .ranges
            .range(..=from)
            .next_back()
            .filter(|&(_, &e)| e >= from)
            .map(|(&s, _)| s)
            .unwrap_or(from);
        let merge: Vec<(usize, usize)> = self
            .ranges
            .range(start_key..=to)
            .map(|(&s, &e)| (s, e))
            .collect();
        for (s, e) in merge {
            self.ranges.remove(&s);
            self.bytes -= e - s;
            ns = ns.min(s);
            ne = ne.max(e);
        }
        self.ranges.insert(ns, ne);
        self.bytes += ne - ns;

        let mut evicted = Vec::new();
        let target = (cap * 3) / 4;
        while self.bytes > cap && self.bytes > target {
            let Some((&s, &e)) = self.ranges.iter().next() else {
                break;
            };
            self.ranges.remove(&s);
            let len = e - s;
            self.bytes -= len;
            let excess = self.bytes + len - target;
            if len > excess && excess >= PAGE {
                let cut = (s + excess) & !(PAGE - 1);
                if cut > s && cut < e {
                    self.ranges.insert(cut, e);
                    self.bytes += e - cut;
                    evicted.push((s, cut));
                    continue;
                }
            }
            evicted.push((s, e));
        }
        evicted
    }
}

struct LiveState {
    live: BTreeMap<usize, usize>,
    kept: KeptRanges,
}

impl LiveState {
    const fn new() -> Self {
        Self {
            live: BTreeMap::new(),
            kept: KeptRanges { ranges: BTreeMap::new(), bytes: 0 },
        }
    }
}

/// The host's page.
const PAGE: usize = 4096;

/// The title's allocator object for the heap, 0 until [`arm`].
static ALLOCATOR: AtomicUsize = AtomicUsize::new(0);
/// The heap's reservation and the protection its pages are committed with,
/// zeros until [`reserved`].
static RANGE: [AtomicUsize; 2] = [const { AtomicUsize::new(0) }; 2];
static PROTECT: AtomicUsize = AtomicUsize::new(0);
/// Live allocations by address and cached committed-but-free page ranges.
static LIVE: Mutex<LiveState> = Mutex::new(LiveState::new());
/// Bytes committed now and at most, pages committed by the handler, and
/// commits the host refused; then, since [`figures`] last took them, the
/// commits of [`allocated`], nanoseconds in them, the decommits of
/// [`freeing`] and nanoseconds in them (each under the live allocations'
/// lock, in every build).
static COUNTS: [AtomicU64; 8] = [const { AtomicU64::new(0) }; 8];
const COMMITS: usize = 4;
const COMMIT_NS: usize = 5;
const DECOMMITS: usize = 6;
const DECOMMIT_NS: usize = 7;
/// Frames presented when [`figures`] last took the per-frame counts.
static FIGURES_FRAME: AtomicU64 = AtomicU64::new(0);

/// The detours on the allocator's entries are in place for the allocator
/// object at `allocator`: from now on the heap's reservation is not
/// committed. Call before the title runs.
pub fn arm(allocator: usize) {
    ALLOCATOR.store(allocator, Relaxed);
}

/// Whether a reservation with these arguments of `XMemVirtualAlloc` is the
/// heap's and is to be made without its commit.
pub fn on_demand(kind: u32, flags: u64, protect: u32) -> bool {
    ALLOCATOR.load(Relaxed) != 0 && crate::regions::is_wc_heap(kind, flags, protect)
}

/// The heap was reserved at `[base, base + len)`, its pages to be
/// committed with the host protection `protect`.
pub fn reserved(base: usize, len: usize, protect: u32) {
    PROTECT.store(protect as usize, Relaxed);
    RANGE[1].store(base + len, Relaxed);
    RANGE[0].store(base, Relaxed);
    install();
}

fn in_range(at: usize) -> bool {
    let base = RANGE[0].load(Relaxed);
    base != 0 && base <= at && at < RANGE[1].load(Relaxed)
}

fn live() -> std::sync::MutexGuard<'static, LiveState> {
    LIVE.lock().unwrap_or_else(|e| e.into_inner())
}

/// The allocator object `allocator` handed out `[at, at + len)`: its pages
/// are committed before the caller has the address.
pub fn allocated(allocator: usize, at: usize, len: usize) {
    if at == 0 || allocator != ALLOCATOR.load(Relaxed) || !in_range(at) {
        return;
    }
    let len = len.max(1);
    let (from, to) = (at & !(PAGE - 1), (at + len).next_multiple_of(PAGE));
    let mut state = live();
    state.live.insert(at, len);
    let missing = state.kept.take_missing(from, to);
    let prot = PROTECT.load(Relaxed) as u32;
    for (ms, me) in missing {
        let started = std::time::Instant::now();
        // SAFETY: pages of the heap's reservation; committing a committed page
        // leaves it as it is.
        let done = unsafe { VirtualAlloc(ms as *const _, me - ms, MEM_COMMIT, prot) };
        COUNTS[COMMIT_NS].fetch_add(started.elapsed().as_nanos() as u64, Relaxed);
        COUNTS[COMMITS].fetch_add(1, Relaxed);
        if done.is_null() {
            let error = std::io::Error::last_os_error();
            COUNTS[3].fetch_add(1, Relaxed);
            tracing::error!(at = format_args!("{at:#x}"), len, %error, "write-combined heap: an allocation's pages could not be committed");
            return;
        }
    }
    let now = COUNTS[0].fetch_add((to - from) as u64, Relaxed) + (to - from) as u64;
    COUNTS[1].fetch_max(now, Relaxed);
}

/// The allocator object `allocator` is about to free the allocation at
/// `at`: the pages no live neighbour shares are retained in the committed
/// cache up to [`wc_keep_cap_bytes`] or given back.
pub fn freeing(allocator: usize, at: usize) {
    if at == 0 || allocator != ALLOCATOR.load(Relaxed) || !in_range(at) {
        return;
    }
    let mut state = live();
    let Some(len) = state.live.remove(&at) else {
        return;
    };
    let below = state.live.range(..at).next_back().map_or(0, |(&a, &n)| a + n);
    let above = state.live.range(at..).next().map_or(usize::MAX, |(&a, _)| a);
    let from = (at & !(PAGE - 1)).max(below.next_multiple_of(PAGE));
    let to = (at + len).next_multiple_of(PAGE).min(above & !(PAGE - 1));
    // What the commit counted and this does not give back stays counted
    // with the neighbours that share it: the figure is pages, not bytes
    // asked for, and a page two allocations share was counted by each.
    COUNTS[0].fetch_sub(((at + len).next_multiple_of(PAGE) - (at & !(PAGE - 1))) as u64, Relaxed);
    if from < to {
        let evicted = state.kept.insert_and_evict(from, to, wc_keep_cap_bytes());
        for (es, ee) in evicted {
            let started = std::time::Instant::now();
            // SAFETY: whole pages of the heap's reservation that no live
            // allocation reaches; held under `LIVE` until decommit finishes.
            unsafe { VirtualFree(es as *mut _, ee - es, MEM_DECOMMIT) };
            COUNTS[DECOMMIT_NS].fetch_add(started.elapsed().as_nanos() as u64, Relaxed);
            COUNTS[DECOMMITS].fetch_add(1, Relaxed);
        }
    }
}

/// Bytes of the heap committed for live allocations now and at most (a
/// page two allocations share counted for each), pages the handler
/// committed for an access outside a live allocation, and commits the host
/// refused; then per frame since the last call, commits, milliseconds in
/// them, decommits and milliseconds in them. `None` while the heap is the
/// title's own commit.
pub(crate) fn figures() -> Option<([u64; 4], [f64; 4])> {
    if RANGE[0].load(Relaxed) == 0 {
        return None;
    }
    let now = crate::queue::presented();
    let frames = now.saturating_sub(FIGURES_FRAME.swap(now, Relaxed)).max(1) as f64;
    let per_frame = [COMMITS, COMMIT_NS, DECOMMITS, DECOMMIT_NS].map(|i| {
        let n = COUNTS[i].swap(0, Relaxed) as f64 / frames;
        if i == COMMIT_NS || i == DECOMMIT_NS { n / 1e6 } else { n }
    });
    Some((std::array::from_fn(|i| COUNTS[i].load(Relaxed)), per_frame))
}

/// Installs the handler for an access of the heap outside a live
/// allocation, once.
fn install() {
    use windows_sys::Win32::Foundation::{EXCEPTION_ACCESS_VIOLATION, NTSTATUS};
    use windows_sys::Win32::System::Diagnostics::Debug::{
        AddVectoredExceptionHandler, EXCEPTION_CONTINUE_EXECUTION, EXCEPTION_CONTINUE_SEARCH, EXCEPTION_POINTERS,
    };
    unsafe extern "system" fn outside(info: *mut EXCEPTION_POINTERS) -> i32 {
        // SAFETY: the system passes the exception being dispatched.
        let r = unsafe { &*(*info).ExceptionRecord };
        if r.ExceptionCode != EXCEPTION_ACCESS_VIOLATION as NTSTATUS || r.NumberParameters < 2 {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        let (what, at) = (r.ExceptionInformation[0], r.ExceptionInformation[1]);
        if what > 1 || !in_range(at) {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        let page = at & !(PAGE - 1);
        // SAFETY: a page of the heap's reservation. No lock is taken: a
        // free giving the same page back at this moment leaves it to fault
        // once more.
        if unsafe { VirtualAlloc(page as *const _, PAGE, MEM_COMMIT, PROTECT.load(Relaxed) as u32) }.is_null() {
            return EXCEPTION_CONTINUE_SEARCH;
        }
        if COUNTS[2].fetch_add(1, Relaxed) < 8 {
            tracing::warn!(
                at = format_args!("{at:#x}"),
                code = format_args!("{:#x}", r.ExceptionAddress as usize),
                write = what == 1,
                "write-combined heap: an access outside a live allocation, its page committed"
            );
        }
        EXCEPTION_CONTINUE_EXECUTION
    }
    static ONCE: std::sync::Once = std::sync::Once::new();
    // SAFETY: a handler that reads the record it is given and commits
    // memory of ours.
    ONCE.call_once(|| unsafe {
        AddVectoredExceptionHandler(1, Some(outside));
    });
}

#[cfg(test)]
mod tests {
    use super::{KeptRanges, PAGE};

    #[test]
    fn kept_ranges_coalesces_splits_and_evicts_cleanly() {
        let mut kept = KeptRanges::default();
        let cap = 8 * PAGE;
        // Adjacent frees coalesce into a single committed interval.
        assert!(kept.insert_and_evict(0x1000, 0x3000, cap).is_empty());
        assert!(kept.insert_and_evict(0x3000, 0x5000, cap).is_empty());
        assert_eq!(kept.bytes, 4 * PAGE);
        assert_eq!(kept.ranges.len(), 1);

        // Partial allocation splits the cached interval and reports zero missing pages.
        assert!(kept.take_missing(0x2000, 0x4000).is_empty());
        assert_eq!(kept.bytes, 2 * PAGE);
        assert_eq!(kept.ranges.get(&0x1000), Some(&0x2000));
        assert_eq!(kept.ranges.get(&0x4000), Some(&0x5000));

        // Allocation spanning cached + uncached reports only the uncached gaps.
        let missing = kept.take_missing(0x0000, 0x6000);
        assert_eq!(missing, vec![(0x0000, 0x1000), (0x2000, 0x4000), (0x5000, 0x6000)]);
        assert_eq!(kept.bytes, 0);
        assert!(kept.ranges.is_empty());

        // Exceeding cap trims down to 75% (6 pages) in page-aligned chunks.
        assert!(kept.insert_and_evict(0x10000, 0x16000, cap).is_empty()); // 6 pages
        let evicted = kept.insert_and_evict(0x20000, 0x24000, cap); // +4 -> 10 > 8 -> evict 4
        let evicted_bytes: usize = evicted.iter().map(|&(s, e)| e - s).sum();
        assert_eq!(evicted_bytes, 4 * PAGE);
        assert_eq!(kept.bytes, 6 * PAGE);
        assert!(evicted.iter().all(|&(s, e)| s % PAGE == 0 && e % PAGE == 0 && s < e));

        // Zero cap immediately returns the freed range without retaining it.
        let imm = kept.insert_and_evict(0x50000, 0x52000, 0);
        assert_eq!(imm, vec![(0x50000, 0x52000)]);
        assert_eq!(kept.bytes, 6 * PAGE);
    }
}
