// Warm arena pool adapted from fixafail/Razor c4adfb5 + 4684b4b and skuza-oss/vodka v0.7.5 (GPL-3.0-or-later).
// Memory management adapted from fixafail/Razor 63abc93 and 20084a9 (GPL-3.0-or-later). See CREDITS.md.
//! The layer's allocator of streamed memory, in place of the title's pager.
//!
//! **What it replaces.** The title's pager hands streamed resources
//! address ranges in two windows (A for the CPU, B for the GPU) and
//! maps pool pages under them with page-mapping calls on its own copy
//! queue. Here the windows are one
//! arena of ordinary title memory, write-watched like any plain reservation
//! (`crate::watch`), and nothing is mapped or unmapped in it: the
//! front end replaces the pager's entry points whole (`apps/larp`
//! `hooks::stream_pager`) and they call this module. `xmem_pager_init`
//! publishes the arena as both windows, so every address the title derives
//! from them (window B to A and back) is the arena address itself; the
//! title's own windows stay reserved and idle.
//!
//! **The arena.** A reservation of the window's size in the title's own
//! window's address range, made by the runtime as the title's plain
//! reservations are (`larp_hle` xmem `XMemVirtualAlloc`, registered in
//! `crate::regions`). Its pages are committed where the title's pager
//! mapped pool pages. A block commits just the prefix covering its chunk,
//! rounded to 64 KiB. Empty small pages and returned blocks can stay
//! committed in a bounded per-order warm pool until reused or evicted.
//! An evicted block rejoins the buddy allocator only after its off-lock
//! decommit completes. A stale access can see old or reused bytes. The
//! layer's own reads of title memory at an address it holds from before a
//! release go through the kernel and can fail there (`crate::safecopy`). Two
//! of its accesses come after the recording. The rectangle expansion
//! (`crate::draw`) reads its vertices at the submission: a streamed
//! buffer's only where a pipeline got no rectangle stage and its vertex
//! buffer is a piece (the pieces' line counts those reads). It reads a
//! piece's system copy with a copy that fails instead of faulting
//! (`crate::safecopy` `copy_known`): a page decommitted by then leaves the
//! rectangles zeroed and not drawn (counted in the pieces' line), and one
//! handed out again holds the next owner's bytes, as on the console. A
//! read-back's rows (`crate::host` `read_backs`) are written to the
//! address of the title's buffer object, which for a streamed buffer is
//! its piece's and no memory at all (`crate::pieces`).
//!
//! **The shapes.** As the title's pager hands them out:
//! - A chunk of over 61441 bytes gets a block of its own: 64 KiB pages, a
//!   power of two of them, aligned to the block's size, from a buddy
//!   allocator over the arena's pages ([`Buddy`]). Prefer the newest warm
//!   block of that order, then the lowest free address that fits.
//! - A smaller chunk gets 4 KiB slots in a small page (one 64 KiB page of 16
//!   slots); a chunk of the CPU (a resource map's virtual chunk) and one of
//!   the GPU (a physical chunk) never share a page. The first run of free
//!   slots that fits is taken, in the lowest page that has one.
//! - A map with a page count (`small_pages`, the trim of its last virtual
//!   chunk) gives back all of that chunk but its first slots: its page
//!   becomes a small page whose first `small_pages` slots stay handed out.
//!
//! **The budget.** The title's counter `g_mem_stream_pool_used` is kept as
//! the title's pager keeps it, under the title's own lock
//! (`g_xmem_pager_lock`, through the title's lock functions): a block adds
//! its chunk's size rounded to 64 KiB at the map's success, a new small
//! page adds 64 KiB, a small page emptied takes it back. A map whose
//! estimate does not fit under `g_mem_stream_pool_budget` is refused and
//! sets `g_mem_stream_starved`; a new small page is refused when the
//! counter stands at the budget. The peak is kept. This module keeps its
//! own count from what it holds, for the frame line beside the title's.
//!
//! **The GPU side.** Nothing of the arena is on the card: a buffer whose
//! memory lies in it has a piece of the layer's buffers (`crate::pieces`),
//! made from its bytes there and released when the memory comes back here
//! (a block, a small page's slots), and the ray-tracing structures named
//! in that memory end with it (`crate::rt::released`). Mip levels hold no
//! range of the arena: they are held under handles (`crate::mips`). A
//! loaded texture's bytes come with its chunk and go to the card under a
//! handle at the place; the pages that hold nothing else stay handed out
//! and committed, their content given up (`crate::streamed::placed`). Where
//! the title's pager would have unmapped pages of window B, the texture
//! events hear it (`crate::texevents::unmapped`).
//!
//! **Reads in flight.** The title's pager counts a block's users: a storage
//! read into a block holds it from its enqueue to its batch's poll, so a
//! block released meanwhile is not handed out again until the read is done.
//! Here a block or an emptied small page that a read the layer serves still
//! writes ([`install`]'s question, answered by the storage queue) rests
//! until it does not, and is looked at again before the next block is taken.
//! The slots given back of a small page that keeps others rest the same way,
//! within their page, and are looked at again before the next slots are
//! taken. The title's count leaves at the release, as the title's does.
//!
//! **Checks.** A wrong hand-out corrupts memory silently. Every hand-out is
//! taken from free space only, so two live ones cannot overlap; every
//! release is checked against what is live there (a block of that shape, or
//! slots all handed out), and one that does not match is refused and said
//! loudly ([`breach`]).

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::sync::atomic::{AtomicBool, AtomicU64, AtomicU8, AtomicUsize, Ordering::{self, Relaxed}};
use std::sync::{Condvar, Mutex, OnceLock};
use std::time::Duration;

/// The pager's page and a small page's slot.
pub const PAGE: usize = 64 << 10;
const SLOT: usize = 4 << 10;
/// The smallest chunk that gets a block of its own (the title's
/// `xmem_pager_alloc_resource_map`: a chunk of 0 to 61441 bytes gets slots).
const BIG: u64 = 61442;
/// Orders of the buddy allocator: blocks of 1 to 2^MAX_ORDER pages.
const MAX_ORDER: usize = 20;

// Adapted from ExzoTikStyle's larpcity/larp#6758 and skuza-oss/vodka v0.7.5.
// Replaces the bitmap committed-page cache with a bounded per-order LIFO
// warm pool and strictly off-lock `VirtualFree(MEM_DECOMMIT)` while preserving
// Razor's RAM-tiered cap (64 MiB <=16 GiB, 256 MiB >=24 GiB) and headroom floor.
/// Reference ceiling for the warm LIFO pool on >=24 GiB hosts (scaled by RAM tier).
#[cfg(test)]
const WARM_CAP_NORMAL: u64 = 256 << 20;
/// Reduced warm pool cap ceiling when system headroom drops below [`HEADROOM_LOW`].
const WARM_CAP_LOW: u64 = 128 << 20;
/// Warm pool cap when system headroom drops below [`HEADROOM_CRITICAL`].
const WARM_CAP_CRITICAL: u64 = 0;
const HEADROOM_LOW: u64 = 6 << 30;
const HEADROOM_CRITICAL: u64 = 3 << 30;
const HEADROOM_REFRESH: Duration = Duration::from_millis(250);
const MAX_RECLAIM_RETRIES: usize = 2;

static ARENA_GEN: AtomicU64 = AtomicU64::new(0);
static ARENA_LIFECYCLE: Mutex<()> = Mutex::new(());
// Absolute committed pages that outlived their arena (storage writes or
// failed decommits). Only an overlapping reservation can adopt them.
static RETIRED_PAGES: Mutex<BTreeSet<usize>> = Mutex::new(BTreeSet::new());
static ACTIVE_DECOMMITS: AtomicUsize = AtomicUsize::new(0);
static DECOMMIT_WAIT: Mutex<()> = Mutex::new(());
static DECOMMIT_CV: Condvar = Condvar::new();
static WARM_CAP_CACHE: Mutex<Option<std::time::Instant>> = Mutex::new(None);
static LAST_WARM_CAP: AtomicU64 = AtomicU64::new(u64::MAX);

#[cfg(test)]
static TEST_HEADROOM: AtomicU64 = AtomicU64::new(u64::MAX);

fn warm_cap_for_headroom(headroom: Option<u64>, limit: u64) -> u64 {
    match headroom {
        None => limit,
        Some(h) if h < HEADROOM_CRITICAL => WARM_CAP_CRITICAL,
        Some(h) if h < HEADROOM_LOW => (limit / 2).min(WARM_CAP_LOW),
        Some(_) => limit,
    }
}

fn configured_warm_cap() -> u64 {
    u64::from(arena_keep_pages()) * PAGE as u64
}

/// Sample before acquiring either pager lock. Contenders reuse the last
/// sample instead of waiting on a system query.
fn cached_warm_cap() -> u64 {
    let limit = configured_warm_cap();
    #[cfg(test)]
    {
        let headroom = TEST_HEADROOM.load(Relaxed);
        if headroom != u64::MAX {
            return warm_cap_for_headroom(Some(headroom), limit.max(WARM_CAP_NORMAL));
        }
    }
    if limit == 0 {
        return 0;
    }
    if let Ok(mut checked) = WARM_CAP_CACHE.try_lock() {
        let now = std::time::Instant::now();
        if checked.is_none_or(|last| now.saturating_duration_since(last) >= HEADROOM_REFRESH) {
            let headroom = avail_memory_headroom().map(|(pf, phys)| pf.min(phys));
            let cap = warm_cap_for_headroom(headroom, limit);
            LAST_WARM_CAP.store(cap, Relaxed);
            *checked = Some(now);
        }
    }
    LAST_WARM_CAP.load(Relaxed).min(limit)
}

#[derive(Clone, Copy, Debug)]
struct PendingDecommit {
    page: u32,
    order: Option<usize>,
    committed: u32,
}

fn retire_pages(base: usize, page: u32, committed: u32) {
    let start = base + page as usize * PAGE;
    let mut retired = RETIRED_PAGES.lock().unwrap_or_else(|e| e.into_inner());
    retired.extend((0..committed).map(|i| start + i as usize * PAGE));
}

struct DecommitGuard;

impl DecommitGuard {
    fn acquire() -> Self {
        ACTIVE_DECOMMITS.fetch_add(1, Ordering::AcqRel);
        Self
    }
}

impl Drop for DecommitGuard {
    fn drop(&mut self) {
        if ACTIVE_DECOMMITS.fetch_sub(1, Ordering::AcqRel) == 1 {
            let _guard = DECOMMIT_WAIT.lock().unwrap_or_else(|e| e.into_inner());
            DECOMMIT_CV.notify_all();
        }
    }
}

fn wait_pending_decommits() {
    if ACTIVE_DECOMMITS.load(Ordering::Acquire) == 0 {
        return;
    }
    let mut guard = DECOMMIT_WAIT.lock().unwrap_or_else(|e| e.into_inner());
    while ACTIVE_DECOMMITS.load(Ordering::Acquire) != 0 {
        guard = DECOMMIT_CV.wait(guard).unwrap_or_else(|e| e.into_inner());
    }
}

struct PendingBatch {
    base: usize,
    arena_gen: u64,
    items: Vec<PendingDecommit>,
    _guard: DecommitGuard,
}

#[derive(Default)]
struct WarmPool {
    by_order: [VecDeque<WarmBlock>; MAX_ORDER + 1],
    next_age: u64,
    bytes: u64,
}

struct WarmBlock {
    page: u32,
    committed: u32,
    age: u64,
}

impl WarmPool {
    fn push(&mut self, page: u32, order: usize, committed: u32) {
        debug_assert!((1..=1 << order).contains(&committed));
        self.by_order[order].push_back(WarmBlock {
            page,
            committed,
            age: self.next_age,
        });
        self.next_age += 1;
        self.bytes += u64::from(committed) * PAGE as u64;
    }

    fn pop_for(&mut self, order: usize) -> Option<WarmBlock> {
        let block = self.by_order[order].pop_back()?;
        self.bytes -= u64::from(block.committed) * PAGE as u64;
        Some(block)
    }

    fn evict_oldest(&mut self, pending: &mut Vec<PendingDecommit>) -> bool {
        // Only the 21 queue heads can be oldest, independent of pool size.
        let Some((_, order)) = self
            .by_order
            .iter()
            .enumerate()
            .filter_map(|(order, q)| Some((q.front()?.age, order)))
            .min()
        else {
            return false;
        };
        let block = self.by_order[order].pop_front().unwrap();
        self.bytes -= u64::from(block.committed) * PAGE as u64;
        pending.push(PendingDecommit {
            page: block.page,
            order: Some(order),
            committed: block.committed,
        });
        add(WARM_EVICTED, 1);
        true
    }

    fn evict_over(&mut self, cap: u64, pending: &mut Vec<PendingDecommit>) {
        while self.bytes > cap {
            if !self.evict_oldest(pending) {
                break;
            }
        }
    }
}

/// Decommits pending blocks outside both `STATE` and `Locked`, then briefly locks `STATE` to
/// return buddy-owned blocks if the same arena generation is still open. Keeping `_guard` alive
/// until all `VirtualFree` calls finish blocks `clear_arena`/`open` from reusing the range.
fn finish_decommits(batch: Option<PendingBatch>) {
    let Some(mut batch) = batch else {
        return;
    };
    // Record the remaining committed prefix in place. Only a successful
    // whole-block decommit can transfer ownership back to the buddy.
    for item in &mut batch.items {
        if State::decommit_at(batch.base, item.page, item.committed) {
            item.committed = 0;
        }
    }
    let mut g = state();
    let Some(st) = g
        .as_mut()
        .filter(|s| s.arena_gen == batch.arena_gen && s.base == batch.base)
    else {
        drop(g);
        for item in batch.items {
            if item.committed != 0 {
                retire_pages(batch.base, item.page, item.committed);
            }
        }
        return;
    };
    for item in batch.items {
        if let Some(order) = item.order {
            if item.committed == 0 {
                st.buddy.give(item.page, order);
                continue;
            }
        } else if let Some((page, order, prefix)) = st.trimming.remove(&item.page).flatten() {
            // The prefix was freed during an off-lock retry. Reunite it
            // with any tail still committed before making it reusable.
            st.give(page, order, prefix + item.committed);
            // The freeing thread already enforced its cap without this
            // block. Use the current cap and leave eviction I/O off-lock.
            st.warm.evict_over(st.warm_cap, &mut st.pending_decommits);
            continue;
        }
        if item.committed != 0 {
            st.pending_decommits.push(item);
        }
    }
}

/// Where the title keeps what the allocator works with: offsets resolved to
/// addresses in its image.
#[derive(Clone, Copy, Debug)]
pub struct Title {
    /// `g_xmem_pager_lock` and the title's functions that take and give
    /// it (`fn(&lock)`).
    pub lock: usize,
    pub lock_fn: usize,
    pub unlock_fn: usize,
    /// `g_mem_stream_pool_used`, `g_mem_stream_pool_budget` (eight bytes
    /// each), `g_mem_stream_starved` (a byte) and the peak of the used
    /// count (eight bytes).
    pub used: usize,
    pub budget: usize,
    pub starved: usize,
    pub peak: usize,
    /// `g_mem_stream_category_budgets`: [`CATEGORIES`] budgets of eight
    /// bytes each.
    pub categories: usize,
}

/// The title's streaming categories, each with a budget of its own.
const CATEGORIES: usize = 10;

/// Where the title keeps the allocator's lock and counters ([`install`]).
static TITLE: OnceLock<Title> = OnceLock::new();
/// The pool budget the launch asked for, in bytes; 0 for the title's own
/// ([`install`], [`lower_budget`]).
static ASKED: AtomicU64 = AtomicU64::new(0);

// Legend[FAC] (FiXaFAiL): chosen once before title startup, also on arena reopen.
static TITLE_STREAMING: std::sync::atomic::AtomicBool = std::sync::atomic::AtomicBool::new(false);

pub fn use_title_streaming(original: bool) {
    TITLE_STREAMING.store(original, Relaxed);
}

fn stream_policy(original: bool, asked: u64, process: u64, physical: u64) -> (u64, bool) {
    if original {
        return (0, false);
    }
    let small = (1..(10u64 << 30)).contains(&physical);
    (auto_stream_budget(asked, process, physical), small)
}

/// Whether a storage read the layer serves, not finished, writes `[at, at +
/// len)` (`larp_hle` dstorage `destination_in_flight`).
static IN_FLIGHT: OnceLock<fn(usize, usize) -> bool> = OnceLock::new();
/// Writers hold `ARENA_LIFECYCLE`. Keep the odd interval to two stores so
/// readers never spin on a lock, storage request or host memory operation.
struct ArenaPublication {
    sequence: AtomicU64,
    base: AtomicUsize,
    reserved: AtomicUsize,
}

impl ArenaPublication {
    const fn new() -> Self {
        Self {
            sequence: AtomicU64::new(0),
            base: AtomicUsize::new(0),
            reserved: AtomicUsize::new(0),
        }
    }

    fn publish(&self, base: usize, reserved: usize) {
        self.sequence.fetch_add(1, Ordering::Relaxed);
        std::sync::atomic::fence(Ordering::Release);
        self.base.store(base, Relaxed);
        self.reserved.store(reserved, Relaxed);
        self.sequence.fetch_add(1, Ordering::Release);
    }

    fn window(&self) -> (usize, usize) {
        loop {
            let before = self.sequence.load(Ordering::Acquire);
            if before & 1 == 0 {
                let base = self.base.load(Relaxed);
                let reserved = self.reserved.load(Relaxed);
                std::sync::atomic::fence(Ordering::Acquire);
                if before == self.sequence.load(Relaxed) {
                    return (base, reserved);
                }
            }
            std::hint::spin_loop();
        }
    }

    fn arena(&self) -> (usize, usize) {
        let (base, reserved) = self.window();
        (base, reserved / PAGE * PAGE)
    }
}

static ARENA: ArenaPublication = ArenaPublication::new();

/// Whether any of `[at, at + len)` lies in the address range of streamed memory: the
/// reservation published as the pager's windows, `[base, base + its size)` as the title tests
/// an address against them (false before [`open`]). No buffer of `crate::rt` that holds
/// ray-tracing structures has a card range that meets it, so a structure's card address is
/// never a prebuilt structure's title address, nor an address the title would rebase as one
/// of its windows'.
pub(crate) fn meets_window(at: u64, len: u64) -> bool {
    let (base, size) = ARENA.window();
    let (base, size) = (base as u64, size as u64);
    size != 0 && at < base + size && base < at.saturating_add(len.max(1))
}

/// Whether `[at, at + len)` lies in the arena (none before [`open`]).
pub(crate) fn in_arena(at: usize, len: usize) -> bool {
    let (base, size) = ARENA.arena();
    size != 0 && at >= base && at.checked_add(len).is_some_and(|end| end <= base + size)
}

/// The front end replaced the pager's entry points; `title` is where the
/// title keeps its lock and counters, `in_flight` whether a storage read
/// still writes a range, `budget` the pool budget the launch asked for in
/// place of the title's ([`lower_budget`]). Call before the title runs.
pub fn install(title: Title, in_flight: fn(usize, usize) -> bool, budget: Option<u64>) {
    let _ = TITLE.set(title);
    let _ = IN_FLIGHT.set(in_flight);
    ASKED.store(budget.unwrap_or(0), Relaxed);
}

/// The pool budget to lower the title's to: the launch's own where it asked
/// for one, else — on a card whose dedicated memory is under 10 GiB — a
/// third of the smaller of that and the process's current card budget,
/// else none (the title's stands). The classification is by the adapter's
/// physical memory, not the process budget (which moves with other
/// processes and `--card-budget`): a large card under pressure is not a
/// small card. The title's budgets are sized for a console's memory and
/// it asks the system nothing, so on an 8 GB card the unasked-for budget
/// streams past what the card can hold beside the title's other memory
/// and the layer's own heaps; a third leaves that memory its room while
/// staying near the 2500 MB the setup guide recommends there.
///
/// The third is held at [`AUTO_FLOOR`] at least: on a 6 GB card (a process
/// budget of about 5.1 GB) it is about 1.7 GB, and the title cannot fit
/// what it must show in that. It retries the refused loads without end
/// (50 to 125 million refusals a minute on an RTX 3060 Laptop 6 GB, #3080),
/// which burns the CPU and leaves roads, faces and lights unloaded, and
/// the run then ends at `larp-image+0x2279daa`. The same card at 2200 and
/// 2500 MB ran 14 and 31 minutes without that crash, with the card's use
/// past its budget by some hundreds of MB, which the system places in the
/// PC's memory. Only the automatic policy uses this estimate.
fn auto_stream_budget(asked: u64, process_budget: u64, physical: u64) -> u64 {
    if asked != 0 {
        return asked;
    }
    if physical == 0 || physical >= (10 << 30) {
        return 0;
    }
    let third = (process_budget.min(physical) / 3) & !0xFFFF;
    if third == 0 {
        return 0;
    }
    third.max(AUTO_FLOOR)
}

/// The least pool budget [`auto_stream_budget`] lowers the title's to
/// (a multiple of 64 KiB).
const AUTO_FLOOR: u64 = 2400 << 20;

/// Where the title's pool budget came from: [`BUDGET_TITLES`] until
/// [`lower_budget`] lowers it.
static BUDGET_FROM: AtomicU8 = AtomicU8::new(BUDGET_TITLES);
const BUDGET_TITLES: u8 = 0;
const BUDGET_ASKED: u8 = 1;
const BUDGET_AUTO: u8 = 2;

/// [`BUDGET_FROM`] in words, for the refusal line.
fn budget_from(from: u8) -> &'static str {
    match from {
        BUDGET_ASKED => "asked for at launch",
        BUDGET_AUTO => "automatic for this card's memory",
        _ => "the title's own",
    }
}

/// Scales the title's `CATEGORIES` budgets when lowering the pool from `own_pool`
/// to `new_pool`, protecting non-texture categories (`1..CATEGORIES`: geometry,
/// vehicles, buildings, animations, map) at `>= 85%` of their title budgets
/// while capping non-texture categories at `<= 55%` of `total_target` so
/// Category `0` (textures) keeps at least `45%` of `total_target` and the sum
/// stays within the uniform `total_target` envelope, 64 KiB aligned.
pub(crate) fn scale_category_budgets(
    own_pool: u64,
    new_pool: u64,
    own_cats: [u64; CATEGORIES],
) -> [u64; CATEGORIES] {
    if new_pool >= own_pool || own_pool == 0 {
        return own_cats;
    }
    let mut uniform = [0u64; CATEGORIES];
    for (dst, &src) in uniform.iter_mut().zip(&own_cats) {
        *dst = ((u128::from(src) * u128::from(new_pool) / u128::from(own_pool)) as u64) & !0xFFFF;
    }
    let total_target: u64 = uniform.iter().copied().fold(0u64, u64::saturating_add);

    let mut desired = [0u64; CATEGORIES];
    for i in 1..CATEGORIES {
        let floor = ((u128::from(own_cats[i]) * 85 / 100) as u64) & !0xFFFF;
        desired[i] = uniform[i].max(floor).min(own_cats[i] & !0xFFFF);
    }
    let non_tex_sum: u64 = desired[1..].iter().copied().fold(0u64, u64::saturating_add);
    let non_tex_cap = ((u128::from(total_target) * 55 / 100) as u64) & !0xFFFF;

    let mut out = [0u64; CATEGORIES];
    if non_tex_sum > non_tex_cap && non_tex_sum > 0 {
        for i in 1..CATEGORIES {
            out[i] = (((u128::from(desired[i]) * u128::from(non_tex_cap)) / u128::from(non_tex_sum))
                as u64)
                & !0xFFFF;
        }
    } else {
        out[1..].copy_from_slice(&desired[1..]);
    }

    let final_non_tex_sum: u64 = out[1..].iter().copied().fold(0u64, u64::saturating_add);
    out[0] = total_target
        .saturating_sub(final_non_tex_sum)
        .min(own_cats[0])
        & !0xFFFF;
    out
}

/// The budget the launch asked for (`larp run --stream-budget`) takes
/// the place of the title's, with the category budgets lowered in its
/// ratio. Where the launch asked for none and the adapter's dedicated
/// memory is under 10 GiB, a third of the smaller of that and the
/// process's card budget is asked for instead ([`auto_stream_budget`]).
///
/// The title's budgets are constants its graphics init sets by the console
/// it sees (`xmem_set_stream_budgets`: the pool's and one for each
/// category), sized for a console's memory; it asks the system nothing.
/// The card's memory the layer takes for streamed textures and buffers
/// follows what the title streams, so a card with less memory than the
/// console needs the title to stream less, and the budgets are the title's
/// own means for that: its fit lowers the level caps of the lowest
/// priority owners of a category that is over its budget, and a hand-out
/// past the pool's is refused. Lowering the pool's alone would refuse
/// loads without telling the fit what to thin, hence the categories.
///
/// Called from [`open`]: the title's init calls the pager's init right
/// after it has set the budgets and has read the pool's for nothing but
/// that call's arguments, and no hand-out comes before it. A budget is a
/// multiple of 64 KiB, as the title counts its use (a small page is
/// refused where the use equals the budget). Only lower: one at or above
/// the title's leaves the title's.
fn lower_budget() {
    let physical = crate::host::host().map_or(0, |h| h.adapter_memory());
    let process = crate::cardmem::figures().map_or(0, |f| f.budget);
    let requested = ASKED.load(Relaxed) & !0xFFFF;
    let (asked, protect) = stream_policy(TITLE_STREAMING.load(Relaxed), requested, process, physical);
    crate::cardmem::protect_small_card(protect);
    tracing::info!(
        physical_mib = physical >> 20, limit_mib = asked >> 20, adaptive_mips = protect,
        "streaming policy"
    );
    let (from, source) = if requested == 0 {
        (BUDGET_AUTO, "auto for this card's memory")
    } else {
        (BUDGET_ASKED, "--stream-budget")
    };
    if asked == 0 {
        return;
    }
    let t = title();
    // SAFETY: the title's pool budget, eight bytes in its mapped image.
    let own = unsafe { (t.budget as *const u64).read_volatile() };
    if own == 0 || asked >= own {
        tracing::warn!(
            asked_mb = asked >> 20,
            title_mb = own >> 20,
            "streamed memory: the budget asked for ({}) is not below the title's, which stays",
            source
        );
        return;
    }
    let mut own_cats = [0u64; CATEGORIES];
    for (i, slot) in own_cats.iter_mut().enumerate() {
        let at = (t.categories + i * 8) as *const u64;
        // SAFETY: the title's ten budgets, eight bytes each, in its mapped
        // image; its init thread is in the pager's init and nothing reads
        // them before a hand-out.
        *slot = unsafe { at.read_volatile() };
    }
    let scaled_cats = scale_category_budgets(own, asked, own_cats);
    for (i, &budget) in scaled_cats.iter().enumerate() {
        let at = (t.categories + i * 8) as *mut u64;
        // SAFETY: as above.
        unsafe { at.write_volatile(budget) };
    }
    // SAFETY: the title's pool budget, as above.
    unsafe { (t.budget as *mut u64).write_volatile(asked) };
    BUDGET_FROM.store(from, Relaxed);
    let mb = |cats: &[u64; CATEGORIES]| {
        cats.iter().map(|&c| format!("{:.1}", c as f64 / 1048576.0)).collect::<Vec<_>>().join(", ")
    };
    tracing::info!(
        "streamed memory: the title's pool budget lowered from {} MB to {} MB ({}), its category budgets from {} MB to {} MB",
        own >> 20,
        asked >> 20,
        source,
        mb(&own_cats),
        mb(&scaled_cats)
    );
}

/// Whole 64 KiB pages for a non-empty arena reservation that fits `u32` page indices.
fn arena_pages(len: usize) -> Option<u32> {
    let pages = u32::try_from(len / PAGE).ok()?;
    (pages > 0).then_some(pages)
}

fn close_current_arena_locked(_lifecycle: &std::sync::MutexGuard<'_, ()>) {
    let prev = {
        let mut g = state();
        ARENA.publish(0, 0);
        g.take()
    };
    drop(prev);
    wait_pending_decommits();
}

fn clear_arena() {
    let lifecycle = ARENA_LIFECYCLE.lock().unwrap_or_else(|e| e.into_inner());
    close_current_arena_locked(&lifecycle);
}

/// The arena `[base, base + len)` was reserved (in place of
/// `xmem_pager_init`): hand-outs come from it from now on.
pub fn open(base: usize, len: usize) {
    let Some(pages) = base.checked_add(len).and_then(|_| arena_pages(len)) else {
        tracing::error!(
            base = format_args!("{base:#x}"),
            len = format_args!("{len:#x}"),
            "streamed memory: the pager arena is empty, exceeds the address space, or exceeds the page limit; it stays closed"
        );
        clear_arena();
        return;
    };
    let cap = configured_warm_cap();
    let lifecycle = ARENA_LIFECYCLE.lock().unwrap_or_else(|e| e.into_inner());
    close_current_arena_locked(&lifecycle);
    {
        let mut g = state();
        *g = Some(State::new(base, pages, cap));
    }
    lower_budget();
    // Publish the final, immutable budget and arena window together.
    ARENA.publish(base, len);
    drop(lifecycle);
    tracing::info!(
        keep_mib = cap >> 20,
        "streamed memory: arena warm LIFO pool active (LARP_ARENA_KEEP=0 disables)"
    );
    tracing::debug!(
        base = format_args!("{base:#x}"),
        len = format_args!("{:#x}", pages as usize * PAGE),
        "streamed memory: the layer's allocator serves the pager's hand-outs from this arena (both of the pager's \
         windows)"
    );
    // A structure buffer made before the range was known may meet it (counted).
    crate::rt::window_opened(base as u64, len as u64);
}

/// The arena of `len` bytes could not be reserved: the pager's windows
/// stay unset (said).
pub fn not_reserved(len: usize) {
    clear_arena();
    tracing::error!(
        len = format_args!("{len:#x}"),
        "streamed memory: the arena could not be reserved; the pager's windows stay unset"
    );
}

fn title() -> &'static Title {
    TITLE.get().expect("the allocator is installed before the title runs")
}

/// The title's lock, held while this lives.
struct Locked<'a>(&'a Title);

impl Locked<'static> {
    fn take() -> Self {
        let t = title();
        // SAFETY: the title's lock function on its lock, as its pager calls it.
        let lock: extern "system" fn(usize) = unsafe { std::mem::transmute(t.lock_fn) };
        lock(t.lock);
        Locked(t)
    }
}

impl Drop for Locked<'_> {
    fn drop(&mut self) {
        // SAFETY: as above.
        let unlock: extern "system" fn(usize) = unsafe { std::mem::transmute(self.0.unlock_fn) };
        unlock(self.0.lock);
    }
}

impl Locked<'_> {
    fn used(&self) -> u64 {
        // SAFETY: the title's counter, eight bytes in its image; written
        // under the lock this holds.
        unsafe { (self.0.used as *const u64).read_volatile() }
    }
    fn set_used(&self, v: u64) {
        // SAFETY: as above.
        unsafe { (self.0.used as *mut u64).write_volatile(v) }
    }
    // Adapted from borxR's #1689. A bad counter must never turn a release into
    // a near-u64::MAX charge.
    fn release_used(&self, bytes: u64) {
        let used = self.used();
        if bytes > used {
            breach(format_args!("release of {bytes} bytes exceeds the {used} bytes charged"));
        }
        self.set_used(used.saturating_sub(bytes));
    }
    fn budget(&self) -> u64 {
        // SAFETY: as above.
        unsafe { (self.0.budget as *const u64).read_volatile() }
    }
    /// Checks additional committed bytes, not space reused in an existing small page (#1689).
    fn allows(&self, bytes: u64) -> bool {
        if self.used().checked_add(bytes).is_some_and(|used| used <= self.budget()) {
            return true;
        }
        self.starve();
        refuse(REFUSED_BUDGET, bytes);
        false
    }
    fn starve(&self) {
        // SAFETY: the title's flag, a byte in its image.
        unsafe { (self.0.starved as *mut u8).write_volatile(1) }
    }
    fn peak(&self) {
        let used = self.used();
        // SAFETY: the title's peak, eight bytes in its image.
        unsafe {
            let peak = self.0.peak as *mut u64;
            if peak.read_volatile() < used {
                peak.write_volatile(used);
            }
        }
    }
}

/// What a block was handed out for.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Kind {
    /// A resource map's virtual chunk: the CPU's.
    Cpu,
    /// A physical chunk: the GPU's.
    Gpu,
}

#[derive(Clone, Copy, Debug)]
struct Block {
    order: u8,
    kind: Kind,
    /// Its first pages that are committed: its chunk's.
    committed: u32,
}

/// A small page: whether it holds GPU chunks, which of its 16 slots are
/// handed out, and which were given back while a storage read still wrote
/// them (never both).
#[derive(Clone, Copy, Debug)]
struct Small {
    gpu: bool,
    used: u16,
    resting: u16,
}

impl Small {
    /// The slots a hand-out must leave alone.
    fn taken(self) -> u16 {
        self.used | self.resting
    }
}

/// The longest run of free slots in a small page's bitmap: its start and
/// length.
fn longest_free(used: u16) -> (u32, u32) {
    let (mut best, mut at, mut run) = ((0, 0), 0, 0);
    for slot in 0..16 {
        if used >> slot & 1 == 0 {
            if run == 0 {
                at = slot;
            }
            run += 1;
            if run > best.1 {
                best = (at, run);
            }
        } else {
            run = 0;
        }
    }
    best
}

/// The first run of `n` free slots in a small page's bitmap.
fn first_fit(used: u16, n: u32) -> Option<u32> {
    let mask = ((1u32 << n) - 1) as u16;
    (0..=16 - n).find(|&slot| used & (mask << slot) == 0)
}

/// The buddy allocator over the arena's pages: free blocks by order, each
/// at a page aligned to its size.
struct Buddy {
    free: Vec<BTreeSet<u32>>,
}

impl Buddy {
    fn new(pages: u32, reserved: impl Iterator<Item = u32>) -> Buddy {
        let mut free = vec![BTreeSet::new(); MAX_ORDER + 1];
        let mut at = 0u32;
        // Cover each free interval between the sorted, already committed pages.
        for end in reserved.chain(std::iter::once(pages)) {
            while at < end {
                let order = at.trailing_zeros().min((end - at).ilog2()).min(MAX_ORDER as u32);
                free[order as usize].insert(at);
                at += 1 << order;
            }
            at = end.saturating_add(1);
        }
        Buddy { free }
    }

    /// A block of 2^`order` pages: the lowest free one that fits.
    fn take(&mut self, order: usize) -> Option<u32> {
        let (mut k, at) =
            (order..=MAX_ORDER).filter_map(|k| Some((k, *self.free[k].first()?))).min_by_key(|&(_, at)| at)?;
        self.free[k].remove(&at);
        while k > order {
            k -= 1;
            self.free[k].insert(at + (1 << k));
        }
        Some(at)
    }

    fn give(&mut self, mut at: u32, mut order: usize) {
        while order < MAX_ORDER {
            let buddy = at ^ (1 << order);
            if !self.free[order].remove(&buddy) {
                break;
            }
            at = at.min(buddy);
            order += 1;
        }
        self.free[order].insert(at);
    }
}

/// The order of the block for `bytes`: the power of two of pages that holds
/// them.
fn order_for(bytes: u64) -> usize {
    let pages = bytes.div_ceil(PAGE as u64).max(1);
    pages.next_power_of_two().trailing_zeros() as usize
}

fn round64k(bytes: u64) -> u64 {
    bytes.wrapping_add(0xFFFF) & !0xFFFF
}

/// Default committed-page cache budget (in 64 KiB arena pages) scaled by host
/// physical RAM: keeps freed arena pages committed up to this limit so hot
/// streaming churn reuses pages without `VirtualFree(MEM_DECOMMIT)` TLB
/// shootdowns or `VirtualAlloc(MEM_COMMIT)` kernel faults.
fn default_arena_keep_pages(total_ram_bytes: u64) -> u32 {
    let mib: u64 = if total_ram_bytes >= 24 << 30 {
        256
    } else {
        64
    };
    ((mib << 20) / PAGE as u64) as u32
}

/// Parses `LARP_ARENA_KEEP` (MiB, or `0`/`off`/`false` to disable) with a
/// RAM-tiered default.
fn parse_arena_keep_pages(env: Option<&str>, total_ram_bytes: u64) -> u32 {
    let Some(raw) = env.map(str::trim).filter(|s| !s.is_empty()) else {
        return default_arena_keep_pages(total_ram_bytes);
    };
    if matches!(raw.to_ascii_lowercase().as_str(), "0" | "off" | "false" | "no") {
        return 0;
    }
    if let Ok(mib) = raw.parse::<u64>() {
        return ((mib.min(2048) << 20) / PAGE as u64) as u32;
    }
    default_arena_keep_pages(total_ram_bytes)
}

pub(crate) fn host_total_ram_bytes() -> u64 {
    use windows_sys::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};
    // SAFETY: zeroed `MEMORYSTATUSEX` with `dwLength` set as required by Win32.
    let mut st: MEMORYSTATUSEX = unsafe { std::mem::zeroed() };
    st.dwLength = std::mem::size_of::<MEMORYSTATUSEX>() as u32;
    if unsafe { GlobalMemoryStatusEx(&mut st) } != 0 {
        st.ullTotalPhys
    } else {
        16 << 30
    }
}

/// Returns `(avail_page_file, avail_phys)` bytes from Windows `GlobalMemoryStatusEx`,
/// or `None` if the query fails.
pub(crate) fn avail_memory_headroom() -> Option<(u64, u64)> {
    use windows_sys::Win32::System::SystemInformation::{GlobalMemoryStatusEx, MEMORYSTATUSEX};
    // SAFETY: zeroed `MEMORYSTATUSEX` with `dwLength` set as required by Win32.
    let mut st: MEMORYSTATUSEX = unsafe { std::mem::zeroed() };
    st.dwLength = std::mem::size_of::<MEMORYSTATUSEX>() as u32;
    (unsafe { GlobalMemoryStatusEx(&mut st) } != 0).then_some((st.ullAvailPageFile, st.ullAvailPhys))
}

pub(crate) fn arena_keep_pages() -> u32 {
    static KEEP: OnceLock<u32> = OnceLock::new();
    *KEEP.get_or_init(|| {
        let env = std::env::var("LARP_ARENA_KEEP").ok();
        parse_arena_keep_pages(env.as_deref(), host_total_ram_bytes())
    })
}

/// Skip a busy pager on the host's low-RAM sweep and stage at most 16 calls
/// off-lock (`RZ-MEM-02`, larpcity/larp#6758).
pub(crate) fn reclaim_kept() {
    let pending = {
        let Ok(mut guard) = STATE.try_lock() else { return };
        let Some(st) = guard.as_mut() else { return };
        st.settle_inherited(16);
        for _ in st.pending_decommits.len()..16 {
            if !st.warm.evict_oldest(&mut st.pending_decommits) {
                break;
            }
        }
        st.take_pending_up_to(16)
    };
    finish_decommits(pending);
}

/// GPU/texture release notifications collected under `STATE` and dispatched
/// immediately after dropping `STATE` (while `Locked` still prevents address reuse).
#[derive(Default)]
struct DeferredNotify {
    released: Vec<(usize, usize)>,
    unmapped: Vec<(usize, usize)>,
}

impl DeferredNotify {
    fn flush(self) {
        for (addr, len) in self.released {
            crate::pieces::released(addr, len);
            crate::rt::released(addr, len);
        }
        for (addr, len) in self.unmapped {
            crate::texevents::unmapped(addr, len);
        }
    }
}

struct State {
    base: usize,
    pages: u32,
    buddy: Buddy,
    /// Live blocks by first page.
    blocks: BTreeMap<u32, Block>,
    /// Small pages by page, and per class (CPU 0, GPU 1) and longest free
    /// run (1 to 16) the pages that have it.
    small: BTreeMap<u32, Small>,
    runs: [[BTreeSet<u32>; 17]; 2],
    /// Blocks given back while a storage read still wrote them (first
    /// page, order and committed pages): free again once it does not
    /// ([`State::settle_for_take`]).
    resting: Vec<(u32, usize, u32)>,
    /// The small pages with slots that rest ([`Small::resting`],
    /// [`State::settle_slots`]).
    resting_slots: BTreeSet<u32>,
    /// Pages inherited from earlier reservations. Drain through decommit
    /// before reuse, since a fresh reservation can have the same address.
    inherited: Vec<u32>,
    /// What is handed out, by the allocator's own count: blocks of chunks
    /// (their chunks' bytes rounded to 64 KiB), small pages (64 KiB each).
    counted: u64,
    arena_gen: u64,
    warm: WarmPool,
    /// Sampled outside both locks at the start of each map operation.
    warm_cap: u64,
    pending_decommits: Vec<PendingDecommit>,
    /// Tail start -> prefix returned while its trim was outside STATE.
    trimming: BTreeMap<u32, Option<(u32, usize, u32)>>,
}

#[derive(Default)]
struct Attempt {
    allow_reclaim: bool,
    used_warm: bool,
}

#[derive(Debug)]
enum TakeError {
    Budget,
    NoRoom,
    ReclaimAndRetry,
}

/// Settles resting blocks in place, keeping the vector's allocation for later waits.
fn settle_resting(
    resting: &mut Vec<(u32, usize, u32)>,
    mut written: impl FnMut(u32, usize) -> bool,
    mut release: impl FnMut(u32, usize, u32),
) {
    let mut i = 0;
    while i < resting.len() {
        let (page, order, committed) = resting[i];
        if written(page, order) {
            i += 1;
        } else {
            // Resting ranges are independent; their order does not affect release.
            resting.swap_remove(i);
            release(page, order, committed);
        }
    }
}

static STATE: Mutex<Option<State>> = Mutex::new(None);

fn state() -> std::sync::MutexGuard<'static, Option<State>> {
    STATE.lock().unwrap_or_else(|e| e.into_inner())
}

impl Drop for State {
    fn drop(&mut self) {
        // The lifecycle lock excludes a reopen. The old state has already
        // been detached from STATE and needs no buddy returns.
        self.resting.extend(self.trimming.values().flatten().copied());
        self.resting
            .extend(self.inherited.drain(..).map(|page| (page, 0, 1)));
        for (page, order, committed) in self.resting.drain(..) {
            if Self::written_at(self.base, page, order) {
                retire_pages(self.base, page, committed);
            } else {
                self.pending_decommits.push(PendingDecommit {
                    page,
                    order: Some(order),
                    committed,
                });
            }
        }
        self.warm.evict_over(0, &mut self.pending_decommits);
        for item in self.pending_decommits.drain(..) {
            if !Self::decommit_at(self.base, item.page, item.committed) {
                retire_pages(self.base, item.page, item.committed);
            }
        }
    }
}

impl State {
    fn new(base: usize, pages: u32, warm_cap: u64) -> State {
        // Reservations are PAGE-aligned. Split at page granularity so even
        // a shifted or smaller window inherits exactly its overlapping pages.
        let mut retired = RETIRED_PAGES.lock().unwrap_or_else(|e| e.into_inner());
        let inherited: Vec<_> = retired
            .range(base..base + pages as usize * PAGE)
            .map(|&at| ((at - base) / PAGE) as u32)
            .collect();
        for &page in &inherited {
            retired.remove(&(base + page as usize * PAGE));
        }
        drop(retired);
        State {
            base,
            pages,
            buddy: Buddy::new(pages, inherited.iter().copied()),
            blocks: BTreeMap::new(),
            small: BTreeMap::new(),
            runs: std::array::from_fn(|_| std::array::from_fn(|_| BTreeSet::new())),
            resting: Vec::new(),
            resting_slots: BTreeSet::new(),
            inherited,
            counted: 0,
            arena_gen: ARENA_GEN.fetch_add(1, Ordering::AcqRel),
            warm: WarmPool::default(),
            warm_cap,
            pending_decommits: Vec::new(),
            trimming: BTreeMap::new(),
        }
    }

    fn take_pending(&mut self) -> Option<PendingBatch> {
        self.take_pending_up_to(usize::MAX)
    }

    fn take_pending_up_to(&mut self, limit: usize) -> Option<PendingBatch> {
        if self.pending_decommits.is_empty() {
            return None;
        }
        let items = if self.pending_decommits.len() <= limit {
            std::mem::take(&mut self.pending_decommits)
        } else {
            self.pending_decommits.drain(..limit).collect()
        };
        for item in &items {
            if item.order.is_none() {
                self.trimming.insert(item.page, None);
            }
        }
        Some(PendingBatch {
            base: self.base,
            arena_gen: self.arena_gen,
            items,
            _guard: DecommitGuard::acquire(),
        })
    }

    /// Absorb an unstarted trim on rollback or a failed trim on release.
    fn absorb_pending_tail(&mut self, page: u32, order: usize, committed: u32) -> u32 {
        if committed == 1 << order {
            return committed;
        }
        let Some(tail_start) = page.checked_add(committed) else {
            return committed;
        };
        let block_end = page.saturating_add(1u32 << order);
        let Some(idx) = self.pending_decommits.iter().position(|item| {
            item.order.is_none()
                && item.page == tail_start
                && item
                    .page
                    .checked_add(item.committed)
                    .is_some_and(|end| end <= block_end)
        }) else {
            return committed;
        };
        let tail = self.pending_decommits.swap_remove(idx);
        committed.saturating_add(tail.committed)
    }

    fn address(&self, page: u32) -> usize {
        self.base + page as usize * PAGE
    }

    /// The arena page of `address`, if it lies in the arena.
    fn page_of(&self, address: usize) -> Option<u32> {
        let off = address.checked_sub(self.base)?;
        let page = u32::try_from(off / PAGE).ok()?;
        (page < self.pages).then_some(page)
    }

    /// Whether a storage read still writes the block of 2^`order` pages at
    /// `page`. Asks the scheduler's destination index with the allocator's
    /// lock held: counted, with its time.
    fn written(&self, page: u32, order: usize) -> bool {
        Self::written_at(self.base, page, order)
    }

    fn written_at(base: usize, page: u32, order: usize) -> bool {
        Self::range_written(base + page as usize * PAGE, PAGE << order)
    }

    /// As [`State::written`], for the `len` bytes at `at`.
    fn range_written(at: usize, len: usize) -> bool {
        let Some(f) = IN_FLIGHT.get() else { return false };
        let started = std::time::Instant::now();
        let written = f(at, len);
        add(IN_FLIGHT_ASKS, 1);
        add(IN_FLIGHT_NS, started.elapsed().as_nanos() as u64);
        written
    }

    /// Never cache, decommit or recycle a destination while storage writes it.
    fn give(&mut self, page: u32, order: usize, committed: u32) {
        // A failed trim can be retried while the map's owner is freeing it.
        // Never let a growing reuse race VirtualFree on that same tail.
        if committed < 1 << order
            && let Some(prefix) = self.trimming.get_mut(&(page + committed))
        {
            *prefix = Some((page, order, committed));
            return;
        }
        let committed = self.absorb_pending_tail(page, order, committed);
        if self.written(page, order) {
            self.resting.push((page, order, committed));
            add(RESTED, 1);
        } else if u64::from(committed) * PAGE as u64 > self.warm_cap {
            self.pending_decommits.push(PendingDecommit {
                page,
                order: Some(order),
                committed,
            });
        } else {
            self.warm.push(page, order, committed);
        }
    }

    fn settle_inherited(&mut self, limit: usize) {
        self.inherited.retain(|&page| {
            if self.pending_decommits.len() >= limit || Self::written_at(self.base, page, 0) {
                return true;
            }
            self.pending_decommits.push(PendingDecommit {
                page,
                order: Some(0),
                committed: 1,
            });
            false
        });
    }

    fn settle_for_take(&mut self) {
        self.settle_inherited(usize::MAX);
        let base = self.base;
        settle_resting(
            &mut self.resting,
            |page, order| Self::written_at(base, page, order),
            |page, order, committed| self.warm.push(page, order, committed),
        );
    }

    /// Frees the resting slots no storage read writes any more.
    fn settle_slots(&mut self) {
        if self.resting_slots.is_empty() {
            return;
        }
        let mut pages = std::mem::take(&mut self.resting_slots);
        pages.retain(|&page| {
            let mut s = self.small[&page];
            let at = self.address(page);
            for slot in 0..16 {
                if s.resting >> slot & 1 != 0 && !Self::range_written(at + slot * SLOT, SLOT) {
                    s.resting &= !(1 << slot);
                }
            }
            self.set_small(page, s);
            s.resting != 0
        });
        self.resting_slots = pages;
    }

    fn take_pages(&mut self, order: usize, needed: u32, attempt: &mut Attempt) -> Result<u32, TakeError> {
        // A matching block can be reused immediately even on a cap step-down.
        self.settle_for_take();
        let hit = self.warm.pop_for(order);
        self.warm.evict_over(self.warm_cap, &mut self.pending_decommits);
        if let Some(WarmBlock { page, committed, .. }) = hit {
            add(WARM_HITS, 1);
            attempt.used_warm = true;
            if committed < needed {
                if !self.commit(page + committed, needed - committed) {
                    self.pending_decommits.push(PendingDecommit {
                        page,
                        order: Some(order),
                        committed,
                    });
                    return Err(TakeError::NoRoom);
                }
            } else if committed > needed {
                // Only the tail is decommitted. The buddy still belongs to
                // the live prefix, unless rollback absorbs the trim first.
                self.pending_decommits.push(PendingDecommit {
                    page: page + needed,
                    order: None,
                    committed: committed - needed,
                });
            }
            return Ok(page);
        }
        add(WARM_MISSES, 1);
        let Some(page) = self.buddy.take(order) else {
            // An earlier warm hit can itself prevent buddy coalescing.
            if attempt.allow_reclaim
                && (1u32 << order) <= self.pages
                && (attempt.used_warm
                    || self.warm.bytes != 0
                    || self.pending_decommits.iter().any(|p| p.order.is_some()))
            {
                return Err(TakeError::ReclaimAndRetry);
            }
            return Err(TakeError::NoRoom);
        };
        if !self.commit(page, needed) {
            self.buddy.give(page, order);
            return Err(TakeError::NoRoom);
        }
        Ok(page)
    }

    /// Only called for uncommitted pages, including the tail of a growing block.
    fn commit(&self, page: u32, pages: u32) -> bool {
        use windows_sys::Win32::System::Memory::{MEM_COMMIT, PAGE_READWRITE, VirtualAlloc};
        let _zone = larp_tracy::zone_fine!("streamed: arena pages committed");
        let started = std::time::Instant::now();
        let (at, len) = (self.base + page as usize * PAGE, pages as usize * PAGE);
        // SAFETY: inside the arena's reservation, which is ours.
        let done = unsafe { VirtualAlloc(at as *const _, len, MEM_COMMIT, PAGE_READWRITE) };
        add(SYSTEM_NS, started.elapsed().as_nanos() as u64);
        if done.is_null() {
            tracing::error!(
                at = format_args!("{at:#x}"),
                len = format_args!("{len:#x}"),
                error = std::io::Error::last_os_error().to_string(),
                "streamed memory: the host refused to commit pages of the arena; the hand-out is refused"
            );
            return false;
        }
        add(COMMITS, 1);
        COMMITTED.fetch_add(len as u64, Relaxed);
        true
    }

    fn decommit_at(base: usize, page: u32, pages: u32) -> bool {
        use windows_sys::Win32::System::Memory::{MEM_DECOMMIT, VirtualFree};
        #[cfg(test)]
        if tests::FAIL_DECOMMIT.swap(false, Relaxed) {
            return false;
        }
        let _zone = larp_tracy::zone_fine!("streamed: arena pages decommitted");
        let started = std::time::Instant::now();
        let (at, len) = (base + page as usize * PAGE, pages as usize * PAGE);
        // SAFETY: pages of the arena's reservation that nothing is handed
        // out in and no storage read writes (`give`, `settle_for_take`).
        let done = unsafe { VirtualFree(at as *mut _, len, MEM_DECOMMIT) } != 0;
        add(SYSTEM_NS, started.elapsed().as_nanos() as u64);
        if !done {
            tracing::error!(
                at = format_args!("{at:#x}"),
                len = format_args!("{len:#x}"),
                error = std::io::Error::last_os_error().to_string(),
                "streamed memory: the host refused to decommit pages of the arena; they stay committed"
            );
            return false;
        }
        add(DECOMMITS, 1);
        COMMITTED.fetch_sub(len as u64, Relaxed);
        true
    }

    /// The buddy reserves a power of two, but only whole pages covering
    /// the chunk are committed and charged.
    fn block(&mut self, bytes: u64, kind: Kind, attempt: &mut Attempt) -> Result<usize, TakeError> {
        let order = order_for(bytes);
        if order > MAX_ORDER {
            return Err(TakeError::NoRoom);
        }
        let committed = bytes.div_ceil(PAGE as u64) as u32;
        let page = self.take_pages(order, committed, attempt)?;
        self.blocks.insert(page, Block { order: order as u8, kind, committed });
        self.counted += u64::from(committed) * PAGE as u64;
        Ok(self.address(page))
    }

    /// Gives back the block at `address` that was handed out as `kind` for
    /// `bytes`: its bytes counted, or None (said) if no such block is live.
    fn unblock(
        &mut self,
        address: usize,
        bytes: u64,
        kind: Kind,
        what: &str,
        notify: &mut DeferredNotify,
    ) -> Option<Block> {
        let page = self.page_of(address).filter(|&p| self.address(p) == address);
        let Some((page, b)) = page.and_then(|p| Some((p, *self.blocks.get(&p)?))) else {
            breach(format_args!("{what}: {address:#x}+{bytes:#x} is no block handed out; nothing is given back"));
            return None;
        };
        if b.kind != kind || (PAGE << b.order) < round64k(bytes) as usize {
            breach(format_args!(
                "{what}: {address:#x}+{bytes:#x} does not match the block handed out there ({:?}, {:#x} bytes); \
                 nothing is given back",
                b.kind,
                PAGE << b.order
            ));
            return None;
        }
        self.blocks.remove(&page);
        self.give(page, b.order as usize, b.committed);
        self.counted = self.counted.saturating_sub(round64k(bytes));
        // Dispatched after `STATE` drops (while `Locked` still protects address reuse).
        notify.released.push((address, PAGE << b.order));
        Some(b)
    }

    fn index(&mut self, page: u32, s: Small, on: bool) {
        let run = longest_free(s.taken()).1 as usize;
        if run == 0 {
            return;
        }
        let set = &mut self.runs[usize::from(s.gpu)][run];
        if on {
            set.insert(page);
        } else {
            set.remove(&page);
        }
    }

    fn set_small(&mut self, page: u32, s: Small) {
        if let Some(old) = self.small.insert(page, s) {
            self.index(page, old, false);
        }
        self.index(page, s, true);
    }

    /// `n` slots (1 to 16) in a small page of the class, from an existing
    /// page if one has them; a new page adds 64 KiB to the title's count,
    /// unless it stands at the budget.
    fn slots(&mut self, t: &Locked, n: u32, gpu: bool, attempt: &mut Attempt) -> Result<usize, TakeError> {
        if n <= 15 {
            self.settle_slots();
            let found = (n as usize..=16)
                .filter_map(|run| self.runs[usize::from(gpu)][run].first().copied())
                .min();
            if let Some(page) = found {
                let mut s = self.small[&page];
                let slot = first_fit(s.taken(), n).expect("a page indexed by its longest free run has it");
                s.used |= (((1u32 << n) - 1) as u16) << slot;
                self.set_small(page, s);
                return Ok(self.address(page) + slot as usize * SLOT);
            }
        }
        if !t.allows(PAGE as u64) {
            return Err(TakeError::Budget);
        }
        let page = self.take_pages(0, 1, attempt)?;
        t.set_used(t.used() + PAGE as u64);
        self.counted += PAGE as u64;
        self.set_small(page, Small { gpu, used: ((1u32 << n) - 1) as u16, resting: 0 });
        add(SMALL_PAGES, 1);
        Ok(self.address(page))
    }

    /// Gives back `n` slots from `address` (the title's
    /// `xmem_pager_free_small`): a page handed out as a one-page block
    /// becomes a small page first, all of its slots handed out; a small page
    /// emptied goes back, and takes 64 KiB from the title's count. Slots a
    /// storage read still writes rest first. Returns the resulting contiguous
    /// free slot run on the touched small-page class.
    fn unslot(&mut self, t: &Locked, address: usize, n: u32, what: &str, notify: &mut DeferredNotify) -> FreedSlots {
        let Some(page) = self.page_of(address) else {
            breach(format_args!("{what}: {address:#x} is outside the arena; nothing is given back"));
            return FreedSlots::default();
        };
        let slot = ((address - self.address(page)) / SLOT) as u32;
        if n == 0 || slot + n > 16 || address % SLOT != 0 {
            breach(format_args!(
                "{what}: {n} slots from {address:#x} do not lie in one small page; nothing is given back"
            ));
            return FreedSlots::default();
        }
        if !self.small.contains_key(&page) {
            match self.blocks.get(&page) {
                Some(b) if b.order == 0 => {
                    let gpu = b.kind == Kind::Gpu;
                    self.blocks.remove(&page);
                    // Its 64 KiB stay counted, as the small page's.
                    self.set_small(page, Small { gpu, used: u16::MAX, resting: 0 });
                    add(MADE_SMALL, 1);
                }
                _ => {
                    breach(format_args!(
                        "{what}: {n} slots from {address:#x}, a page that is no small page; nothing is given back"
                    ));
                    return FreedSlots::default();
                }
            }
        }
        let mut s = self.small[&page];
        let mask = (((1u32 << n) - 1) as u16) << slot;
        if s.used & mask != mask {
            breach(format_args!(
                "{what}: {n} slots from {address:#x}, of which some were not handed out (page {:#06x}); nothing is \
                 given back",
                s.used
            ));
            return FreedSlots::default();
        }
        s.used &= !mask;
        // Dispatched after `STATE` drops (while `Locked` still protects address reuse).
        notify.released.push((address, (n as usize) << 12));
        if s.used != 0 {
            if Self::range_written(address, n as usize * SLOT) {
                s.resting |= mask;
                self.resting_slots.insert(page);
                add(RESTED_SLOTS, 1);
            }
            self.set_small(page, s);
            return FreedSlots::single(s.gpu, longest_free(s.taken()).1);
        }
        // The page rests whole if a read still writes any of its slots.
        self.index(page, self.small[&page], false);
        self.small.remove(&page);
        self.resting_slots.remove(&page);
        self.give(page, 0, 1);
        t.release_used(PAGE as u64);
        self.counted = self.counted.saturating_sub(PAGE as u64);
        add(SMALL_EMPTIED, 1);
        // The title's pager unmaps it for both processors.
        let at = self.address(page);
        notify.unmapped.push((at, PAGE));
        FreedSlots::single(s.gpu, MAX_REUSABLE_SLOTS as u32)
    }
}

/// Maximum contiguous slot run that can fit inside an already-charged small
/// page. A 16-slot request (`61441` bytes) always needs a fresh 64 KiB page
/// and therefore waits on [`BUDGET_FREE`] rather than slot releases.
const MAX_REUSABLE_SLOTS: usize = 15;
const REFUSAL_KINDS: usize = 1 + 2 * MAX_REUSABLE_SLOTS;

/// Largest contiguous free slot run left in a small page touched by
/// [`free_map`], split by CPU (`gpu = false`) and GPU (`gpu = true`) class.
#[derive(Clone, Copy, Default)]
struct FreedSlots {
    cpu_run: u32,
    gpu_run: u32,
}

impl FreedSlots {
    fn single(gpu: bool, run: u32) -> Self {
        if gpu {
            Self { cpu_run: 0, gpu_run: run }
        } else {
            Self { cpu_run: run, gpu_run: 0 }
        }
    }

    fn merge(&mut self, other: Self) {
        self.cpu_run = self.cpu_run.max(other.cpu_run);
        self.gpu_run = self.gpu_run.max(other.gpu_run);
    }
}

/// Generation and condvar family woken by [`free_map`] after releasing the
/// title's pager lock (`larpcity/larp#3746`).
struct FreeSignal<const N: usize> {
    generations: [AtomicU64; N],
    waiters: [AtomicUsize; N],
    wait: (Mutex<u64>, Condvar),
}

impl<const N: usize> FreeSignal<N> {
    const fn new() -> Self {
        Self {
            generations: [const { AtomicU64::new(0) }; N],
            waiters: [const { AtomicUsize::new(0) }; N],
            wait: (Mutex::new(0), Condvar::new()),
        }
    }

    fn epoch(&self, idx: usize) -> u64 {
        self.generations[idx].load(Ordering::Acquire)
    }

    fn notify_up_to(&self, count: usize) {
        let limit = count.min(N);
        if limit == 0 {
            return;
        }
        let mut last = 0u64;
        for g in &self.generations[..limit] {
            last = g.fetch_add(1, Ordering::SeqCst).wrapping_add(1);
        }
        if self.waiters[..limit].iter().any(|w| w.load(Ordering::SeqCst) != 0) {
            let mut guard = self.wait.0.lock().unwrap_or_else(|e| e.into_inner());
            *guard = last;
            self.wait.1.notify_all();
        }
    }

    fn wait_timeout_with_hook(
        &self,
        idx: usize,
        epoch: u64,
        backoff: Duration,
        on_enter_wait: impl FnOnce(),
    ) {
        let guard = self.wait.0.lock().unwrap_or_else(|e| e.into_inner());
        let waiter = WaiterGuard::enter(&self.waiters[idx]);
        if self.generations[idx].load(Ordering::SeqCst) == epoch {
            on_enter_wait();
            let (guard, _) = self
                .wait
                .1
                .wait_timeout_while(guard, backoff, |_| self.generations[idx].load(Ordering::Acquire) == epoch)
                .unwrap_or_else(|e| e.into_inner());
            drop(waiter);
            drop(guard);
        } else {
            drop(waiter);
            drop(guard);
        }
    }
}

static BUDGET_FREE: FreeSignal<1> = FreeSignal::new();
static CPU_SLOT_FREE: FreeSignal<MAX_REUSABLE_SLOTS> = FreeSignal::new();
static GPU_SLOT_FREE: FreeSignal<MAX_REUSABLE_SLOTS> = FreeSignal::new();

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum RefusalKind {
    Budget,
    CpuSlots(u32),
    GpuSlots(u32),
}

impl RefusalKind {
    fn for_failed_chunk(size: u64, gpu: bool) -> Self {
        if size >= BIG {
            return Self::Budget;
        }
        let slots = slots_for(size);
        if slots > MAX_REUSABLE_SLOTS as u32 {
            return Self::Budget;
        }
        if gpu { Self::GpuSlots(slots) } else { Self::CpuSlots(slots) }
    }

    fn slot_index(n: u32) -> usize {
        (n as usize).saturating_sub(1).min(MAX_REUSABLE_SLOTS - 1)
    }

    fn spin_index(self) -> usize {
        match self {
            Self::Budget => 0,
            Self::CpuSlots(n) => 1 + Self::slot_index(n),
            Self::GpuSlots(n) => 1 + MAX_REUSABLE_SLOTS + Self::slot_index(n),
        }
    }

    fn epoch(self) -> u64 {
        match self {
            Self::Budget => BUDGET_FREE.epoch(0),
            Self::CpuSlots(n) => CPU_SLOT_FREE.epoch(Self::slot_index(n)),
            Self::GpuSlots(n) => GPU_SLOT_FREE.epoch(Self::slot_index(n)),
        }
    }

    fn wait_timeout_with_hook(self, epoch: u64, backoff: Duration, on_enter_wait: impl FnOnce()) {
        match self {
            Self::Budget => BUDGET_FREE.wait_timeout_with_hook(0, epoch, backoff, on_enter_wait),
            Self::CpuSlots(n) => {
                CPU_SLOT_FREE.wait_timeout_with_hook(Self::slot_index(n), epoch, backoff, on_enter_wait)
            }
            Self::GpuSlots(n) => {
                GPU_SLOT_FREE.wait_timeout_with_hook(Self::slot_index(n), epoch, backoff, on_enter_wait)
            }
        }
    }
}

const REFUSAL_SPIN_THRESHOLD: u32 = 16;
/// Streaks in `(REFUSAL_SPIN_THRESHOLD..=REFUSAL_YIELD_LIMIT]` yield cleanly
/// (`larpcity/larp#6659`) without parking the title thread for a 1 ms timer
/// tick; sustained refusal storms past this bound still park on `FreeSignal`
/// (`#3746`) so tight 8 GB loops do not peg a CPU core.
const REFUSAL_YIELD_LIMIT: u32 = 256;
const REFUSAL_BACKOFF: Duration = Duration::from_millis(1);

fn notify_freed(freed_budget: bool, freed_slots: FreedSlots) {
    if freed_budget {
        BUDGET_FREE.notify_up_to(1);
        CPU_SLOT_FREE.notify_up_to(MAX_REUSABLE_SLOTS);
        GPU_SLOT_FREE.notify_up_to(MAX_REUSABLE_SLOTS);
    } else {
        CPU_SLOT_FREE.notify_up_to(freed_slots.cpu_run as usize);
        GPU_SLOT_FREE.notify_up_to(freed_slots.gpu_run as usize);
    }
}

#[derive(Clone, Copy, Default)]
struct RefusalSpin {
    epoch: u64,
    streak: u32,
}

thread_local! {
    static REFUSAL_SPIN: std::cell::RefCell<[RefusalSpin; REFUSAL_KINDS]> = const {
        std::cell::RefCell::new([RefusalSpin { epoch: 0, streak: 0 }; REFUSAL_KINDS])
    };
    static REFUSAL_SPIN_ACTIVE: std::cell::Cell<bool> = const { std::cell::Cell::new(false) };
}

fn reset_refusal_spin() {
    if REFUSAL_SPIN_ACTIVE.replace(false) {
        REFUSAL_SPIN.with(|cell| {
            for spin in cell.borrow_mut().iter_mut() {
                spin.streak = 0;
            }
        });
    }
}

struct WaiterGuard<'a>(&'a AtomicUsize);

impl<'a> WaiterGuard<'a> {
    fn enter(waiters: &'a AtomicUsize) -> Self {
        waiters.fetch_add(1, Ordering::SeqCst);
        Self(waiters)
    }
}

impl Drop for WaiterGuard<'_> {
    fn drop(&mut self) {
        self.0.fetch_sub(1, Ordering::Release);
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum RefusalAction {
    None,
    Yield,
    Park,
}

/// Counts one refusal of `kind` against this thread's streak at `epoch` and
/// returns the backoff action (`1..=16` none, `17..=256` yield, `>256` park).
fn note_refusal(kind: RefusalKind, epoch: u64) -> RefusalAction {
    let idx = kind.spin_index();
    let streak = REFUSAL_SPIN.with(|cell| {
        let mut spins = cell.borrow_mut();
        let spin = &mut spins[idx];
        if spin.streak == 0 || spin.epoch != epoch {
            spin.epoch = epoch;
            spin.streak = 1;
        } else {
            spin.streak = spin.streak.saturating_add(1);
        }
        spin.streak
    });
    REFUSAL_SPIN_ACTIVE.set(true);
    if streak <= REFUSAL_SPIN_THRESHOLD {
        RefusalAction::None
    } else if streak <= REFUSAL_YIELD_LIMIT {
        RefusalAction::Yield
    } else {
        RefusalAction::Park
    }
}

/// Throttles tight title streaming spin-loops that hammer [`alloc_map`] after
/// the pool budget or arena room is exhausted (`larpcity/larp#3746` / `#6659`).
/// Must be called strictly AFTER releasing both `STATE` and `Locked`.
#[cfg(test)]
fn backoff_refusal_with_hook(kind: RefusalKind, epoch: u64, backoff: Duration, on_enter_wait: impl FnOnce()) {
    if backoff.is_zero() {
        return;
    }
    if note_refusal(kind, epoch) == RefusalAction::Park {
        kind.wait_timeout_with_hook(epoch, backoff, on_enter_wait);
    }
}

#[cfg(test)]
fn backoff_refusal_with(kind: RefusalKind, backoff: Duration) {
    backoff_refusal_with_hook(kind, kind.epoch(), backoff, || {});
}

fn backoff_refusal(kind: RefusalKind, epoch: u64) {
    match note_refusal(kind, epoch) {
        RefusalAction::None => {}
        RefusalAction::Yield => std::thread::yield_now(),
        RefusalAction::Park => kind.wait_timeout_with_hook(epoch, REFUSAL_BACKOFF, || {}),
    }
}

enum Handed {
    Done,
    ReclaimAndRetry,
    Refused(RefusalKind),
}

/// A chunk of a resource map, 24 bytes from +16: `{source, destination,
/// size}`; the virtual chunks first.
///
/// # Safety
/// `map` is a live resource map with at least `i + 1` chunks.
unsafe fn chunk(map: *mut u8, i: usize) -> *mut u64 {
    // SAFETY: by the contract.
    unsafe { map.add(16 + 24 * i).cast::<u64>() }
}

/// In place of `xmem_pager_alloc_resource_map(cmds, map)`: every chunk of
/// the map gets its memory (the destination of each written in the map,
/// the map's base the first chunk's), or none does. True if they did.
///
/// # Safety
/// `map` is the title's resource map (`virtual_count` at +0,
/// `physical_count` at +1, the base at +8, the chunks from +16), alive and
/// the caller's for the call.
pub unsafe fn alloc_map(map: *mut u8) -> bool {
    for attempt in 0..=MAX_RECLAIM_RETRIES {
        let cap = cached_warm_cap();
        let t = Locked::take();
        let mut g = state();
        let Some(st) = g.as_mut() else {
            breach(format_args!("a resource map's hand-out before the arena was opened; it is refused"));
            return false;
        };
        st.warm_cap = cap;
        let mut notify = DeferredNotify::default();
        // SAFETY: the caller's map, with the title's lock held.
        let result = unsafe {
            alloc_map_locked_inner(&t, st, map, attempt < MAX_RECLAIM_RETRIES, &mut notify)
        };
        // Observe the generation while free_map is still excluded.
        // Decommit work after unlocking must not swallow a wake.
        let refused = match &result {
            Handed::Refused(kind) => Some((*kind, kind.epoch())),
            _ => None,
        };
        let limit = if matches!(result, Handed::ReclaimAndRetry) {
            0
        } else {
            cap
        };
        st.warm.evict_over(limit, &mut st.pending_decommits);
        let pending = st.take_pending();
        drop(g);
        notify.flush();
        drop(t);
        finish_decommits(pending);
        match result {
            Handed::Done => {
                reset_refusal_spin();
                return true;
            }
            Handed::ReclaimAndRetry => continue,
            Handed::Refused(_) => {
                if let Some((kind, epoch)) = refused {
                    backoff_refusal(kind, epoch);
                }
                return false;
            }
        }
    }
    unreachable!("the final attempt cannot request reclaim")
}

/// Allocates a resource map while the title's lock and allocator state are held,
/// reserving only big-block committed bytes upfront (#1689) so small chunks can
/// reuse already-committed 4 KiB slots even when the pool stands at its budget.
///
/// # Safety
/// As [`alloc_map`].
unsafe fn alloc_map_locked_inner(
    t: &Locked,
    st: &mut State,
    map: *mut u8,
    allow_reclaim: bool,
    notify: &mut DeferredNotify,
) -> Handed {
    // SAFETY: the map's header and chunks, by the contract.
    let (virtuals, physicals) = unsafe { (usize::from(map.read()), usize::from(map.add(1).read())) };
    let count = virtuals + physicals;
    // SAFETY: as above.
    let size = |i: usize| unsafe { chunk(map, i).add(2).read_unaligned() };
    let mut blocks = 0u64;
    for i in 0..count {
        let s = size(i);
        if s >= BIG {
            let Some(total) = s
                .checked_add(0xFFFF)
                .and_then(|rounded| blocks.checked_add(rounded & !0xFFFF))
            else {
                t.starve();
                refuse(REFUSED_BUDGET, u64::MAX);
                return Handed::Refused(RefusalKind::Budget);
            };
            blocks = total;
        }
    }
    if !t.allows(blocks) {
        return Handed::Refused(RefusalKind::Budget);
    }
    t.set_used(t.used() + blocks);
    let mut attempt = Attempt {
        allow_reclaim,
        used_warm: false,
    };
    let mut done = 0;
    let mut failure = None;
    for i in 0..count {
        let s = size(i);
        let gpu = i >= virtuals;
        let at = if s < BIG {
            st.slots(t, slots_for(s), gpu, &mut attempt)
        } else {
            st.block(s, if gpu { Kind::Gpu } else { Kind::Cpu }, &mut attempt)
        };
        let at = match at {
            Ok(at) => at,
            Err(err) => {
                failure = Some(err);
                break;
            }
        };
        // SAFETY: as above.
        unsafe { chunk(map, i).add(1).write_unaligned(at as u64) };
        done += 1;
    }
    if let Some(error) = failure {
        let failed_size = size(done);
        let refusal_kind = RefusalKind::for_failed_chunk(failed_size, done >= virtuals);
        // What was handed out goes back, the last first; the title's count
        // keeps only what its small pages did.
        for i in (0..done).rev() {
            let s = size(i);
            // SAFETY: as above.
            let at = unsafe { chunk(map, i).add(1).read_unaligned() } as usize;
            if s < BIG {
                let _ = st.unslot(t, at, slots_for(s), "a refused map's hand-out back", notify);
            } else {
                let kind = if i >= virtuals { Kind::Gpu } else { Kind::Cpu };
                let _ = st.unblock(at, round64k(s), kind, "a refused map's hand-out back", notify);
            }
        }
        // Release the upfront big-block reservation (saturating).
        t.release_used(blocks);
        match error {
            TakeError::ReclaimAndRetry => return Handed::ReclaimAndRetry,
            TakeError::NoRoom => {
                let asked = if failed_size < BIG {
                    u64::from(slots_for(failed_size)) * SLOT as u64
                } else {
                    round64k(failed_size)
                };
                refuse(REFUSED_ROOM, asked);
            }
            TakeError::Budget => {}
        }
        add(REFUSED_MAPS, 1);
        TOTAL_REFUSED_MAPS.fetch_add(1, Relaxed);
        return Handed::Refused(refusal_kind);
    }
    for i in 0..count {
        let s = size(i);
        let gpu = i >= virtuals;
        if s >= BIG {
            add(if gpu { BLOCKS_GPU } else { BLOCKS_CPU }, 1);
        } else {
            add(if gpu { SLOTS_GPU } else { SLOTS_CPU }, 1);
        }
    }
    t.peak();
    // SAFETY: as above; the title's map takes its first chunk's address as
    // its base (whatever +24 holds when the map is empty).
    unsafe { map.add(8).cast::<u64>().write_unaligned(map.add(24).cast::<u64>().read_unaligned()) };
    Handed::Done
}

/// The slots of a small chunk of `size` bytes; a chunk of no bytes takes
/// one, so that its address is its own.
fn slots_for(size: u64) -> u32 {
    (size.wrapping_add(4095) >> 12).clamp(1, 16) as u32
}

/// In place of `xmem_pager_free_resource_map(cmds, map)`: the map's chunks
/// go back, but with a page count at +2 (`small_pages`) the last virtual
/// chunk keeps its first `small_pages` slots (as a small page), and the
/// title's loop then walks one chunk fewer from the first.
///
/// # Safety
/// As [`alloc_map`].
pub unsafe fn free_map(map: *mut u8) {
    let cap = cached_warm_cap();
    let t = Locked::take();
    // SAFETY: the map's header, by the contract.
    let (mut virtuals, physicals, kept) =
        unsafe { (usize::from(map.read()), usize::from(map.add(1).read()), map.add(2).cast::<u16>().read_unaligned()) };
    // SAFETY: the map's chunks.
    let field = |i: usize, f: usize| unsafe { chunk(map, i).add(f).read_unaligned() };
    let mut g = state();
    let Some(st) = g.as_mut() else {
        breach(format_args!("a resource map's release before the arena was opened; nothing is given back"));
        return;
    };
    st.warm_cap = cap;
    let used_before = t.used();
    let mut freed_slots = FreedSlots::default();
    let mut notify = DeferredNotify::default();
    // The first physical chunk, as the header says.
    let first_physical = virtuals;
    if kept != 0 && virtuals != 0 {
        let i = virtuals - 1;
        let (at, size) = (field(i, 1) as usize, field(i, 2));
        freed_slots.merge(trim(st, &t, at, size, kept, &mut notify));
        virtuals -= 1;
    } else if kept != 0 {
        breach(format_args!("a map with a page count and no virtual chunk; the count is not read"));
    }
    if kept != 0 && physicals != 0 {
        breach(format_args!(
            "a map with a page count and {physicals} physical chunks: the title's release walks its chunks from the \
             first to one before the last, as here"
        ));
    }
    for i in 0..virtuals + physicals {
        let (at, size) = (field(i, 1) as usize, field(i, 2));
        let gpu = i >= first_physical;
        if size < BIG {
            freed_slots.merge(st.unslot(&t, at, slots_for(size), "a map's small chunk", &mut notify));
            add(if gpu { FREED_SLOTS_GPU } else { FREED_SLOTS_CPU }, 1);
            continue;
        }
        let bytes = round64k(size);
        if st.unblock(at, bytes, if gpu { Kind::Gpu } else { Kind::Cpu }, "a map's chunk", &mut notify).is_none() {
            continue;
        }
        t.release_used(bytes);
        add(if gpu { FREED_GPU } else { FREED_CPU }, 1);
        if gpu {
            notify.unmapped.push((at, bytes as usize));
        }
    }
    let freed_budget = t.used() < used_before;
    st.warm.evict_over(cap, &mut st.pending_decommits);
    let pending = st.take_pending();
    // Drop `STATE` before running GPU/texture release callbacks (while `t` still
    // holds `g_xmem_pager_lock`, preventing arena address reuse), drop `t`
    // before running off-lock `VirtualFree(MEM_DECOMMIT)`, then wake waiters.
    drop(g);
    notify.flush();
    drop(t);
    finish_decommits(pending);
    notify_freed(freed_budget, freed_slots);
}

/// The trim of the chunk at `at`, `size` bytes, to its first `kept` slots
/// (the title's release of a map with a page count): the 64 KiB pages past
/// the kept slots' go back (and leave the title's count), and the kept
/// slots' last page becomes a small page whose slots past them go back.
fn trim(st: &mut State, t: &Locked, at: usize, size: u64, kept: u16, notify: &mut DeferredNotify) -> FreedSlots {
    add(TRIMS, 1);
    let keep = (u64::from(kept) << 12).wrapping_add(0xFFFF) & 0x1FFF_0000;
    let gone = (size.wrapping_add(4095) & !0xFFFF).wrapping_sub(keep);
    if size >= BIG {
        let Some(page) = st.page_of(at).filter(|&p| st.address(p) == at) else {
            breach(format_args!("a trim of {at:#x}+{size:#x}, which is no block; nothing is given back"));
            return FreedSlots::default();
        };
        let Some(b) = st.blocks.get(&page).copied() else {
            breach(format_args!("a trim of {at:#x}+{size:#x}, which is no block; nothing is given back"));
            return FreedSlots::default();
        };
        if b.order != 0 || gone != 0 {
            // The title's trim writer trims chunks of at most 64 KiB, which
            // are one page.
            breach(format_args!(
                "a trim of {at:#x}+{size:#x} to {kept} slots, a block of {} pages: not a shape the title makes; the \
                 chunk is kept whole",
                1u32 << b.order
            ));
            return FreedSlots::default();
        }
        if kept & 0xF != 0 {
            return st.unslot(t, at + (usize::from(kept) << 12), 16 - u32::from(kept & 0xF), "a trim", notify);
        }
        return FreedSlots::default();
    }
    // A chunk of slots: the slots past the kept ones go back. Under 61441
    // bytes the title's own arithmetic would also give back a range of
    // pages that is not there (its 64 KiB rounding of the size is 0 and of
    // the kept slots is not).
    if gone != 0 {
        breach(format_args!(
            "a trim of the small chunk {at:#x}+{size:#x} to {kept} slots, which the title's release would mishandle; \
             its slots past those go back"
        ));
    }
    let n = slots_for(size);
    if u32::from(kept) < n {
        return st.unslot(t, at + (usize::from(kept) << 12), n - u32::from(kept), "a trim of a small chunk", notify);
    }
    FreedSlots::default()
}

/// Something the allocator was asked that does not match what it holds:
/// said loudly (the first [`SAID`] of them), counted for the report.
fn breach(what: std::fmt::Arguments) {
    const SAID: u64 = 64;
    let n = BREACHES.fetch_add(1, Relaxed);
    if n < SAID {
        tracing::error!("streamed memory: {what} (an invariant of the allocator broken; {} so far)", n + 1);
    } else if n == SAID {
        tracing::error!("streamed memory: further broken invariants are counted in the report only");
    }
}

// Per-frame counts.
const BLOCKS_CPU: usize = 0;
const BLOCKS_GPU: usize = 1;
const SLOTS_CPU: usize = 2;
const SLOTS_GPU: usize = 3;
const FREED_CPU: usize = 5;
const FREED_GPU: usize = 6;
const FREED_SLOTS_CPU: usize = 7;
const FREED_SLOTS_GPU: usize = 8;
const SMALL_PAGES: usize = 10;
const SMALL_EMPTIED: usize = 11;
const MADE_SMALL: usize = 12;
const TRIMS: usize = 13;
const REFUSED_BUDGET: usize = 14;
const REFUSED_MAPS: usize = 15;
const REFUSED_ROOM: usize = 16;
const RESTED: usize = 21;
const COMMITS: usize = 22;
const DECOMMITS: usize = 23;
/// Nanoseconds in the system's commits and decommits.
const SYSTEM_NS: usize = 24;
/// Asks whether a storage read writes a block ([`State::written`]), and
/// the nanoseconds in them.
const IN_FLIGHT_ASKS: usize = 25;
const IN_FLIGHT_NS: usize = 26;
/// The bytes asked for by the hand-outs refused for the budget and for room
/// (a refused map's estimate; a refused chunk's blocks or slots).
const REFUSED_BUDGET_BYTES: usize = 27;
const REFUSED_ROOM_BYTES: usize = 28;
const WARM_HITS: usize = 29;
const WARM_MISSES: usize = 30;
const WARM_EVICTED: usize = 31;
/// Slot runs given back while a storage read still wrote them.
const RESTED_SLOTS: usize = 32;
const COUNTS: usize = 33;

static FRAME: [AtomicU64; COUNTS] = [const { AtomicU64::new(0) }; COUNTS];
static TOTAL_REFUSED_BUDGET: AtomicU64 = AtomicU64::new(0);
static TOTAL_REFUSED_ROOM: AtomicU64 = AtomicU64::new(0);
static TOTAL_REFUSED_MAPS: AtomicU64 = AtomicU64::new(0);
static BREACHES: AtomicU64 = AtomicU64::new(0);
/// Bytes of the arena committed now.
static COMMITTED: AtomicU64 = AtomicU64::new(0);

fn add(i: usize, n: u64) {
    FRAME[i].fetch_add(n, Relaxed);
}

/// A hand-out of `bytes` refused for the reason `i` ([`REFUSED_BUDGET`] or
/// [`REFUSED_ROOM`]): counted, and its bytes summed.
fn refuse(i: usize, bytes: u64) {
    add(i, 1);
    if i == REFUSED_BUDGET {
        TOTAL_REFUSED_BUDGET.fetch_add(1, Relaxed);
        PRESSURE_BUDGET.fetch_add(1, Relaxed);
        add(REFUSED_BUDGET_BYTES, bytes);
    } else {
        TOTAL_REFUSED_ROOM.fetch_add(1, Relaxed);
        PRESSURE_ROOM.fetch_add(1, Relaxed);
        add(REFUSED_ROOM_BYTES, bytes);
    }
}

/// Monotonic stream-pool refusal totals since startup: `(budget, room, maps)`.
pub(crate) fn refusal_totals() -> (u64, u64, u64) {
    (
        TOTAL_REFUSED_BUDGET.load(Relaxed),
        TOTAL_REFUSED_ROOM.load(Relaxed),
        TOTAL_REFUSED_MAPS.load(Relaxed),
    )
}

// Separate from the log counters, drained only when the pressure actually steps.
static PRESSURE_BUDGET: AtomicU64 = AtomicU64::new(0);
static PRESSURE_ROOM: AtomicU64 = AtomicU64::new(0);

pub(crate) struct PressureSample {
    pub(crate) budget_refusals: u64,
    pub(crate) room_refusals: u64,
    pub(crate) automatic: bool,
    pub(crate) used: u64,
    pub(crate) budget: u64,
}

/// Takes refusals since the last step and reads the title's pool use and
/// budget in bytes. Before the arena opens the counters are not known yet.
pub(crate) fn pressure_sample() -> Option<PressureSample> {
    // Leave both refusal counts pending if the snapshot is unavailable.
    let (used, budget) = title_use()?;
    Some(PressureSample {
        budget_refusals: PRESSURE_BUDGET.swap(0, Relaxed),
        room_refusals: PRESSURE_ROOM.swap(0, Relaxed),
        automatic: BUDGET_FROM.load(Relaxed) == BUDGET_AUTO,
        used,
        budget,
    })
}

/// The shortest time between two INFO lines of refused hand-outs.
const REFUSALS_EVERY: std::time::Duration = std::time::Duration::from_secs(60);

/// Hand-outs refused for the title's budget and for room in the arena: how
/// many, and the bytes they asked for.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
struct Refused {
    budget: u64,
    budget_bytes: u64,
    room: u64,
    room_bytes: u64,
}

/// Hand-outs refused since the last INFO line about them, so a pool held at
/// its budget shows in the log of every build (the frame line below is DEBUG
/// only) without a line each frame (#375).
struct Refusals {
    /// When the last line was said; `None` before the first.
    said: Option<std::time::Instant>,
    sum: Refused,
}

impl Refusals {
    const fn new() -> Self {
        Self {
            said: None,
            sum: Refused { budget: 0, budget_bytes: 0, room: 0, room_bytes: 0 },
        }
    }

    /// Adds the refusals of one report. Returns the refusals to say now and
    /// the time since the last line (`None` for the first), at most once a
    /// [`REFUSALS_EVERY`]; the sums start again from zero once said.
    fn note(
        &mut self,
        now: std::time::Instant,
        r: Refused,
    ) -> Option<(Refused, Option<std::time::Duration>)> {
        let sum = &mut self.sum;
        // Saturating: a garbage estimate must not panic a debug build.
        sum.budget = sum.budget.saturating_add(r.budget);
        sum.budget_bytes = sum.budget_bytes.saturating_add(r.budget_bytes);
        sum.room = sum.room.saturating_add(r.room);
        sum.room_bytes = sum.room_bytes.saturating_add(r.room_bytes);
        if sum.budget == 0 && sum.room == 0 {
            return None;
        }
        let since = self.said.map(|s| now.saturating_duration_since(s));
        if since.is_some_and(|d| d < REFUSALS_EVERY) {
            return None;
        }
        self.said = Some(now);
        Some((std::mem::take(&mut self.sum), since))
    }

    /// Whether refusals are summed but not said yet.
    fn held(&self) -> bool {
        self.sum != Refused::default()
    }
}

/// Whether a report must take [`REFUSALS`]' lock: it has refusals (or their
/// bytes) to add, or some are held for a later line.
fn must_note(r: Refused, held: bool) -> bool {
    held || r != Refused::default()
}

/// The INFO line of the refusals `r` said `since` the last (`None`: since
/// the start), with the title's pool's use and budget in bytes and where
/// the budget came from ([`budget_from`]).
fn refusals_line(
    r: Refused,
    since: Option<std::time::Duration>,
    used: u64,
    budget: u64,
    from: &str,
) -> String {
    let mb = |b: u64| b as f64 / (1 << 20) as f64;
    let since = since.map_or_else(
        || "since the start".to_owned(),
        |d| format!("in the last {} s", d.as_secs()),
    );
    let refusals = if r.budget == 1 { "refusal" } else { "refusals" };
    format!(
        "streamed memory: {} {refusals} of {:.1} MB in all for the title's budget and {} of {:.1} MB \
         for room in the arena {since} (in use {:.1} MB of a {:.1} MB budget, {from}); while \
         refused, the title may show lower-detail or missing streamed models and textures",
        r.budget,
        mb(r.budget_bytes),
        r.room,
        mb(r.room_bytes),
        mb(used),
        mb(budget),
    )
}

/// Refusals for the title's budget in one line's period (at least
/// [`REFUSALS_EVERY`]) from which a budget asked for at launch is said to
/// keep the pool full; start-up blips are a few.
const STARVED_REFUSALS: u64 = 10_000;

/// Whether the refusals `r` of one line show the budget asked for at launch
/// ([`BUDGET_ASKED`]) keeping the pool full. Not from the use: a period of
/// millions had more than a MB free. A budget the user did not set never is.
fn starved_by_asked_budget(r: Refused, from: u8) -> bool {
    from == BUDGET_ASKED && r.budget >= STARVED_REFUSALS
}

/// The WARN line, said once, of the refusals `r` said `since` the last under
/// a `budget` (bytes) asked for at launch ([`starved_by_asked_budget`]).
fn starved_line(r: Refused, since: Option<std::time::Duration>, budget: u64) -> String {
    let since = since.map_or_else(
        || "since the start".to_owned(),
        |d| format!("in the last {} s", d.as_secs()),
    );
    format!(
        "streamed memory: the title's budget of {} MB was asked for at launch, and {} streamed loads were \
         refused for it {since}; the title asks for them again, so streamed models and textures stay \
         lower-detail or missing. If the card has the memory, raise the Streaming budget (stream_budget \
         in the settings menu, or --stream-budget) or leave it at default",
        budget >> 20,
        r.budget,
    )
}

/// Whether [`starved_line`] was said.
static STARVED_SAID: AtomicBool = AtomicBool::new(false);

static REFUSALS: Mutex<Refusals> = Mutex::new(Refusals::new());
/// [`Refusals::held`] as of the last report, so a report with nothing
/// refused and nothing held skips the lock.
static REFUSALS_HELD: AtomicBool = AtomicBool::new(false);

/// The title's streamed pool's use and budget, in bytes.
fn title_use() -> Option<(u64, u64)> {
    if ARENA.arena().1 == 0 {
        return None;
    }
    let t = title();
    // The title also accounts non-map allocations under its lock. An
    // allocator-only mirror would miss them. Never wait for the lock here.
    let used = crate::host::sample_counter(t.used)?;
    // SAFETY: the title initializes the budget before open, which lowers
    // it once before publishing the arena. There are no later writers.
    let budget = unsafe { (t.budget as *const u64).read_volatile() };
    Some((used, budget))
}

/// The allocator's frame line, in every build, beside the line of changes
/// of title memory's mapping (`crate::host`).
pub(crate) fn line(frames: f64) {
    let (base, size) = ARENA.arena();
    if size == 0 {
        return;
    }
    let n: [u64; COUNTS] = std::array::from_fn(|i| FRAME[i].swap(0, Relaxed));
    let c: [f64; COUNTS] = n.map(|n| n as f64 / frames);
    let mb = |b: u64| b as f64 / (1 << 20) as f64;
    let refused = Refused {
        budget: n[REFUSED_BUDGET],
        budget_bytes: n[REFUSED_BUDGET_BYTES],
        room: n[REFUSED_ROOM],
        room_bytes: n[REFUSED_ROOM_BYTES],
    };
    let said = if must_note(refused, REFUSALS_HELD.load(Relaxed)) {
        let mut r = REFUSALS.lock().unwrap_or_else(|e| e.into_inner());
        let said = r.note(std::time::Instant::now(), refused);
        REFUSALS_HELD.store(r.held(), Relaxed);
        said
    } else {
        None
    };
    if let Some((r, since)) = said {
        let Some((used, budget)) = title_use() else { return };
        let from = BUDGET_FROM.load(Relaxed);
        let words = budget_from(from);
        tracing::info!("{}", refusals_line(r, since, used, budget, words));
        if starved_by_asked_budget(r, from) && !STARVED_SAID.swap(true, Relaxed) {
            tracing::warn!("{}", starved_line(r, since, budget));
        }
    }
    // The registry walk and allocator lock below are only for the debug
    // line. Do not stop a title present or streaming worker for a hidden line.
    if !tracing::enabled!(tracing::Level::DEBUG) { return; }
    let (budget_total, room_total, maps_total) = refusal_totals();
    tracing::debug!(budget_total, room_total, maps_total, "streamed memory: cumulative refusals");
    let (counted, resting, resting_slots, warm) = state().as_ref().map_or((0, 0, 0, 0), |s| {
        (s.counted, s.resting.len() + s.inherited.len(), s.resting_slots.len(), s.warm.bytes)
    });
    let Some((used, budget)) = title_use() else { return };
    let (textures, texture_bytes, texture_pages) =
        crate::texevents::placed_in(base as u64, size as u64);
    tracing::debug!(
        "streamed memory per frame (the layer's allocator): handed out {:.1} CPU blocks, {:.1} GPU blocks, {:.1} CPU \
         slot runs, {:.1} GPU slot runs ({:.1} new small pages); given back {:.1} CPU blocks, {:.1} GPU blocks, \
         {:.1} CPU slot runs, {:.1} GPU slot runs ({:.1} small pages emptied, {:.2} trims, {:.2} blocks made small \
         pages); refused {:.2} for the budget, {:.2} maps undone, {:.2} for room in the arena; blocks given back \
         under a read {:.2} (resting now {}), slot runs {:.2} (in {} small pages now); now in use {:.1} MB by its \
         count, {:.1} MB by the title's \
         (g_mem_stream_pool_used, budget {:.1} MB), arena committed {:.1} MB ({:.1} commits and {:.1} decommits a \
         frame, {:.3} ms in them); warm pool {:.1} MB ({:.1} hits, {:.1} misses, {:.1} evicted); {:.1} asks whether \
         a storage read writes a block, {:.3} ms in them; textures placed in it now {} of \
         {:.1} MB, {:.1} MB of that on pages that hold nothing else; loaded textures' pages given up to the system \
         since the start {:.1} MB; broken invariants since the start {}",
        c[BLOCKS_CPU],
        c[BLOCKS_GPU],
        c[SLOTS_CPU],
        c[SLOTS_GPU],
        c[SMALL_PAGES],
        c[FREED_CPU],
        c[FREED_GPU],
        c[FREED_SLOTS_CPU],
        c[FREED_SLOTS_GPU],
        c[SMALL_EMPTIED],
        c[TRIMS],
        c[MADE_SMALL],
        c[REFUSED_BUDGET],
        c[REFUSED_MAPS],
        c[REFUSED_ROOM],
        c[RESTED],
        resting,
        c[RESTED_SLOTS],
        resting_slots,
        mb(counted),
        mb(used),
        mb(budget),
        mb(COMMITTED.load(Relaxed)),
        c[COMMITS],
        c[DECOMMITS],
        c[SYSTEM_NS] / 1e6,
        mb(warm),
        c[WARM_HITS],
        c[WARM_MISSES],
        c[WARM_EVICTED],
        c[IN_FLIGHT_ASKS],
        c[IN_FLIGHT_NS] / 1e6,
        textures,
        mb(texture_bytes),
        mb(texture_pages),
        mb(crate::mips::given_up_bytes()),
        BREACHES.load(Relaxed),
    );
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn pressure_counter_distinguishes_zero_from_unavailable() {
        for value in [0u64, 2400 << 20, u64::MAX] {
            assert_eq!(crate::host::sample_counter((&raw const value) as usize), Some(value));
        }
        assert_eq!(crate::host::sample_counter(0), None);
    }
    use std::time::{Duration, Instant};

    #[test]
    fn original_pool_and_mips_are_one_choice() {
        for gb in [0, 6, 8, 9, 10, 12, 16] {
            for requested in [0, 1800 << 20] {
                assert_eq!(stream_policy(true, requested, 7 << 30, gb << 30), (0, false));
                let (limit, adapt) = stream_policy(false, requested, 7 << 30, gb << 30);
                assert_eq!(adapt, (1..10).contains(&gb));
                assert_eq!(limit, auto_stream_budget(requested, 7 << 30, gb << 30));
            }
        }
        assert!(stream_policy(false, 0, 7 << 30, (10 << 30) - 1).1);
    }

    #[test]
    fn auto_stream_budget_only_lowers_small_cards_without_an_asked_budget() {
        const MIB: u64 = 1 << 20;
        // An asked-for budget always stands, whatever the card.
        assert_eq!(auto_stream_budget(2000 * MIB, 8 << 30, 8 << 30), 2000 * MIB);
        assert_eq!(auto_stream_budget(2000 * MIB, 16 << 30, 16 << 30), 2000 * MIB);
        // No ask: a third of the smaller of process budget and the adapter's
        // physical memory, gated on the physical size being under 10 GiB.
        assert_eq!(auto_stream_budget(0, 8 << 30, 8 << 30), ((8 << 30) / 3) & !0xFFFF);
        // A third under the floor is raised to it: a 6 GB card's process
        // budget (5226 MB) would give 1742 MB, which the title cannot fit
        // in (#3080); an asked-for budget under it still stands.
        assert_eq!(auto_stream_budget(0, 6 << 30, 8 << 30), AUTO_FLOOR);
        assert_eq!(auto_stream_budget(0, 5226 * MIB, 6 << 30), AUTO_FLOOR);
        assert_eq!(auto_stream_budget(1500 * MIB, 5226 * MIB, 6 << 30), 1500 * MIB);
        assert_eq!(AUTO_FLOOR & 0xFFFF, 0);
        // A larger adapter whose process budget currently sits below the
        // gate (pressure, or a low --card-budget) is not a small card.
        assert_eq!(auto_stream_budget(0, 8 << 30, 16 << 30), 0);
        assert_eq!(auto_stream_budget(0, 4 << 30, 16 << 30), 0);
        // At and above the physical gate, and with either figure unknown,
        // nothing is asked for.
        assert_eq!(auto_stream_budget(0, 10 << 30, 10 << 30), 0);
        assert_eq!(auto_stream_budget(0, 16 << 30, 16 << 30), 0);
        assert_eq!(auto_stream_budget(0, 0, 0), 0);
        assert_eq!(auto_stream_budget(0, 8 << 30, 0), 0);
    }

    fn refused(budget: u64, budget_bytes: u64, room: u64, room_bytes: u64) -> Refused {
        Refused { budget, budget_bytes, room, room_bytes }
    }

    #[test]
    fn settling_resting_entries_reuses_capacity_while_reads_remain_in_flight() {
        let mut resting = Vec::with_capacity(8);
        resting.extend([(1u32, 0usize, 1u32), (2, 0, 1), (3, 0, 1), (4, 0, 1)]);
        let capacity = resting.capacity();
        let mut released = [0u32; 2];
        let mut released_count = 0;

        settle_resting(
            &mut resting,
            |page, _| page % 2 == 0,
            |page, _, _| {
                released[released_count] = page;
                released_count += 1;
            },
        );

        released.sort_unstable();
        assert_eq!(released, [1, 3]);
        assert_eq!(resting.len(), 2);
        assert!(resting.iter().all(|(page, _, _)| page % 2 == 0));
        assert_eq!(resting.capacity(), capacity);

        for _ in 0..32 {
            settle_resting(
                &mut resting,
                |_, _| true,
                |_, _, _| panic!("in-flight entries must remain"),
            );
            assert_eq!(resting.capacity(), capacity);
        }
    }

    #[test]
    fn refusals_quiet_until_a_hand_out_is_refused() {
        let mut r = Refusals::new();
        let t0 = Instant::now();
        assert_eq!(r.note(t0, Refused::default()), None);
        assert_eq!(r.note(t0 + Duration::from_secs(600), Refused::default()), None);
    }

    #[test]
    fn first_refusal_said_at_once_then_at_most_once_a_period() {
        let mut r = Refusals::new();
        let t0 = Instant::now();
        assert_eq!(
            r.note(t0, refused(3, 3 << 20, 1, 64 << 10)),
            Some((refused(3, 3 << 20, 1, 64 << 10), None))
        );
        // Within the period: counted and summed, not said.
        assert_eq!(
            r.note(t0 + Duration::from_secs(1), refused(5, 5 << 20, 0, 0)),
            None
        );
        assert_eq!(
            r.note(
                t0 + REFUSALS_EVERY - Duration::from_millis(1),
                refused(2, 8 << 10, 4, 4 << 20)
            ),
            None
        );
        // At the period: the sums since the last line, per reason, and the time since it.
        assert_eq!(
            r.note(t0 + REFUSALS_EVERY, Refused::default()),
            Some((refused(7, (5 << 20) + (8 << 10), 4, 4 << 20), Some(REFUSALS_EVERY)))
        );
        // Counts and bytes start again from zero.
        assert_eq!(r.note(t0 + 3 * REFUSALS_EVERY, Refused::default()), None);
        assert_eq!(
            r.note(t0 + 3 * REFUSALS_EVERY, refused(0, 0, 2, 128 << 10)),
            Some((refused(0, 0, 2, 128 << 10), Some(2 * REFUSALS_EVERY)))
        );
    }

    #[test]
    fn refusals_line_says_the_bytes_refused_per_reason() {
        let line = refusals_line(
            refused(12, 48 << 20, 3, 1_258_291),
            Some(REFUSALS_EVERY),
            1998 << 20,
            2000 << 20,
            budget_from(BUDGET_AUTO),
        );
        assert_eq!(
            line,
            "streamed memory: 12 refusals of 48.0 MB in all for the title's budget and 3 of 1.2 MB \
             for room in the arena in the last 60 s (in use 1998.0 MB of a 2000.0 MB budget, \
             automatic for this card's memory); while refused, the title may show lower-detail or \
             missing streamed models and textures"
        );
        let first = refusals_line(
            refused(1, 64 << 10, 0, 0),
            None,
            0,
            0,
            budget_from(BUDGET_TITLES),
        );
        assert!(first.contains(
            "1 refusal of 0.1 MB in all for the title's budget and 0 of 0.0 MB for room in the \
             arena since the start (in use 0.0 MB of a 0.0 MB budget, the title's own)"
        ));
        assert_eq!(budget_from(BUDGET_ASKED), "asked for at launch");
    }

    #[test]
    fn only_an_asked_budget_refusing_thousands_a_period_warns() {
        // The reporter's period (#4320): 28,034,417 refusals under 2600 MB
        // asked for at launch.
        let storm = refused(28_034_417, 4_842_576_000_000, 0, 0);
        assert!(starved_by_asked_budget(storm, BUDGET_ASKED));
        // The user set nothing: the title's own budget, or the automatic one.
        assert!(!starved_by_asked_budget(storm, BUDGET_AUTO));
        assert!(!starved_by_asked_budget(storm, BUDGET_TITLES));
        // A start-up blip, and the boundary.
        for (n, warns) in [(4, false), (9_999, false), (10_000, true)] {
            let r = refused(n, n << 16, 0, 0);
            assert_eq!(starved_by_asked_budget(r, BUDGET_ASKED), warns, "{n}");
        }
        // Refusals for room in the arena are not the budget's.
        let room = refused(0, 0, 1_000_000, 0);
        assert!(!starved_by_asked_budget(room, BUDGET_ASKED));

        let line = starved_line(storm, Some(Duration::from_secs(60)), 2600 << 20);
        assert!(line.contains("2600 MB"), "{line}");
        assert!(line.contains("28034417 streamed loads"), "{line}");
        assert!(line.contains("in the last 60 s"), "{line}");
        assert!(line.contains("stream_budget"), "{line}");
        assert!(line.contains("--stream-budget"), "{line}");
    }

    #[test]
    fn the_lock_is_taken_only_with_refusals_new_or_held() {
        assert!(!must_note(Refused::default(), false));
        assert!(must_note(Refused::default(), true));
        assert!(must_note(refused(0, 0, 1, 0), false));
        // Bytes swapped in the report after their count still go in.
        assert!(must_note(refused(0, 64 << 10, 0, 0), false));
        let mut r = Refusals::new();
        let t0 = Instant::now();
        assert!(!r.held());
        assert!(r.note(t0, refused(1, 1, 0, 0)).is_some());
        assert!(!r.held());
        assert_eq!(r.note(t0, refused(0, 0, 1, 1)), None);
        assert!(r.held());
        assert!(r.note(t0 + REFUSALS_EVERY, Refused::default()).is_some());
        assert!(!r.held());
    }

    #[test]
    fn scale_category_budgets_protects_non_texture_categories_under_tight_vram() {
        const MIB: u64 = 1 << 20;
        let own_pool = 6236 * MIB;
        // Representative console category split: Category 0 dominates (textures),
        // Categories 1..9 hold geometry, vehicles, buildings, animations, and map.
        let own_cats: [u64; CATEGORIES] = [
            4600 * MIB,
            400 * MIB,
            300 * MIB,
            250 * MIB,
            200 * MIB,
            150 * MIB,
            120 * MIB,
            100 * MIB,
            66 * MIB,
            50 * MIB,
        ];
        assert_eq!(own_cats.iter().sum::<u64>(), own_pool);

        // Full, larger, or zero pool budgets leave the title's budgets untouched.
        assert_eq!(scale_category_budgets(own_pool, own_pool, own_cats), own_cats);
        assert_eq!(scale_category_budgets(own_pool, own_pool + 512 * MIB, own_cats), own_cats);
        assert_eq!(scale_category_budgets(0, 2000 * MIB, own_cats), own_cats);

        // Mild reduction (90% > 85% floor): scales proportionally without distorting ratios.
        let mild_pool = 5612 * MIB;
        let mild = scale_category_budgets(own_pool, mild_pool, own_cats);
        for i in 1..CATEGORIES {
            let uniform = ((u128::from(own_cats[i]) * u128::from(mild_pool) / u128::from(own_pool)) as u64) & !0xFFFF;
            assert_eq!(mild[i], uniform, "mild reduction should match uniform for cat {i}");
        }
        assert!(mild.iter().all(|&b| b & 0xFFFF == 0));

        // Tight 8 GB card budget (~2730 MiB): every non-texture category keeps >= 85%
        // of its console budget while textures absorb the remaining reduction cleanly.
        let tight_8gb = ((8u64 << 30) / 3) & !0xFFFF;
        let scaled_8gb = scale_category_budgets(own_pool, tight_8gb, own_cats);
        let uniform_sum_8gb: u64 = own_cats
            .iter()
            .map(|&c| ((u128::from(c) * u128::from(tight_8gb) / u128::from(own_pool)) as u64) & !0xFFFF)
            .sum();
        assert!(scaled_8gb.iter().all(|&b| b & 0xFFFF == 0), "all budgets must be 64 KiB aligned");
        assert!(scaled_8gb.iter().sum::<u64>() <= uniform_sum_8gb);
        for i in 1..CATEGORIES {
            let floor = ((u128::from(own_cats[i]) * 85 / 100) as u64) & !0xFFFF;
            assert_eq!(scaled_8gb[i], floor, "cat {i} should be protected at 85% floor under 8 GB budget");
        }
        assert!(
            scaled_8gb[0] >= ((u128::from(uniform_sum_8gb) * 45 / 100) as u64) & !0xFFFF,
            "textures (cat 0) must keep at least 45% of total_target"
        );

        // Extreme budget cap (1600 MiB): desired 85% non-texture floor (~1390 MiB) exceeds
        // the 55% ceiling (~880 MiB), so non-textures rescale proportionally to <= 55%
        // while Cat 0 still keeps >= 45% and non-textures still beat uniform scaling.
        let extreme_pool = 1600 * MIB;
        let scaled_ext = scale_category_budgets(own_pool, extreme_pool, own_cats);
        let uniform_sum_ext: u64 = own_cats
            .iter()
            .map(|&c| ((u128::from(c) * u128::from(extreme_pool) / u128::from(own_pool)) as u64) & !0xFFFF)
            .sum();
        let non_tex_ext: u64 = scaled_ext[1..].iter().sum();
        let cap_55 = ((u128::from(uniform_sum_ext) * 55 / 100) as u64) & !0xFFFF;
        assert!(scaled_ext.iter().all(|&b| b & 0xFFFF == 0));
        assert!(scaled_ext.iter().sum::<u64>() <= uniform_sum_ext);
        assert!(non_tex_ext <= cap_55, "non-texture categories must not exceed 55% cap");
        assert!(
            scaled_ext[0] >= ((u128::from(uniform_sum_ext) * 45 / 100) as u64) & !0xFFFF,
            "textures must retain at least 45% under extreme cap"
        );
        for i in 1..CATEGORIES {
            let uniform = ((u128::from(own_cats[i]) * u128::from(extreme_pool) / u128::from(own_pool)) as u64) & !0xFFFF;
            assert!(scaled_ext[i] > uniform, "cat {i} should still exceed naive uniform scaling");
        }

        // Edge case: zero non-texture categories stay zero and textures take the scaled budget.
        let mut tex_only = [0u64; CATEGORIES];
        tex_only[0] = 4096 * MIB;
        let scaled_tex = scale_category_budgets(4096 * MIB, 2048 * MIB, tex_only);
        assert_eq!(scaled_tex[0], 2048 * MIB);
        assert!(scaled_tex[1..].iter().all(|&b| b == 0));
    }

    #[test]
    fn refusal_sums_saturate() {
        let mut r = Refusals::new();
        let t0 = Instant::now();
        assert!(r.note(t0, refused(1, 1, 0, 0)).is_some());
        assert_eq!(r.note(t0, refused(1, u64::MAX, 0, 0)), None);
        assert_eq!(
            r.note(t0 + REFUSALS_EVERY, Refused::default()),
            Some((refused(1, u64::MAX, 0, 0), Some(REFUSALS_EVERY)))
        );
    }

    #[test]
    fn arena_keep_pages_scales_with_ram_and_honors_env_override() {
        assert_eq!(parse_arena_keep_pages(None, 32 << 30), 256 * 16);
        assert_eq!(parse_arena_keep_pages(None, 16 << 30), 64 * 16);
        assert_eq!(parse_arena_keep_pages(None, 8 << 30), 64 * 16);
        assert_eq!(parse_arena_keep_pages(Some("0"), 32 << 30), 0);
        assert_eq!(parse_arena_keep_pages(Some("off"), 32 << 30), 0);
        assert_eq!(parse_arena_keep_pages(Some("512"), 16 << 30), 512 * 16);
        assert_eq!(parse_arena_keep_pages(Some("99999"), 32 << 30), 2048 * 16);
    }

    #[test]
    fn exact_page_charges_reuse_rollback_and_big_threshold() {
        use windows_sys::Win32::System::Memory::{VirtualAlloc, VirtualFree, MEM_RESERVE, MEM_RELEASE, PAGE_READWRITE};
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        struct Arena(*mut std::ffi::c_void);
        impl Drop for Arena {
            fn drop(&mut self) {
                // SAFETY: this test owns the entire reservation.
                assert_ne!(unsafe { VirtualFree(self.0, 0, MEM_RELEASE) }, 0);
            }
        }
        extern "system" fn release(_: usize) {}
        // SAFETY: reserve a private, initially uncommitted range as the real pager does.
        let arena = Arena(unsafe { VirtualAlloc(std::ptr::null(), 8 * PAGE, MEM_RESERVE, PAGE_READWRITE) });
        assert!(!arena.0.is_null());
        let mut st = State::new(arena.0 as usize, 8, 8 * PAGE as u64);
        let mut used = 0u64;
        let mut peak = 0u64;
        let mut budget = PAGE as u64;
        let mut starved = 0u8;
        let title = Title {
            lock: 0, lock_fn: 0, unlock_fn: release as *const () as usize, categories: 0,
            used: (&raw mut used) as usize, peak: (&raw mut peak) as usize,
            budget: (&raw mut budget) as usize, starved: (&raw mut starved) as usize,
        };
        let t = Locked(&title);
        let mut notify = DeferredNotify::default();
        let allocate = |st: &mut State, note: &mut DeferredNotify, virtuals: usize, sizes: &[u64]| {
            let mut map = vec![0u64; 2 + sizes.len() * 3];
            map[0] = (virtuals | ((sizes.len() - virtuals) << 8)) as u64;
            for (i, &size) in sizes.iter().enumerate() {
                map[4 + i * 3] = size;
            }
            // SAFETY: separate local counters and 24 bytes per chunk for this call.
            match unsafe { alloc_map_locked_inner(&t, st, map.as_mut_ptr().cast(), false, note) } {
                Handed::Done => {}
                Handed::Refused(kind) => return Err(kind),
                Handed::ReclaimAndRetry => panic!("reclaim disabled"),
            }
            assert_eq!(map[1], map[3]);
            Ok::<_, RefusalKind>(map[1] as usize)
        };
        let first = allocate(&mut st, &mut notify, 1, &[1]).unwrap();
        assert_eq!(t.used(), PAGE as u64);
        // No more budget, no matching GPU page. The first CPU hand-out must roll back.
        assert_eq!(allocate(&mut st, &mut notify, 1, &[1, 1]), Err(RefusalKind::GpuSlots(1)));
        assert_eq!(st.small[&0].used, 1);
        assert_eq!(starved, 1);
        assert_eq!(allocate(&mut st, &mut notify, 1, &[61440]), Ok(first + SLOT));
        assert_eq!(t.used(), PAGE as u64);
        st.unslot(&t, first, 16, "test", &mut notify);
        assert_eq!(t.used(), 0);
        let small = allocate(&mut st, &mut notify, 1, &[BIG - 1]).unwrap();
        assert_eq!(st.small.len(), 1);
        st.unslot(&t, small, 16, "test", &mut notify);
        // Reserve a big block up front. A small page cannot spend that same budget.
        for sizes in [[BIG, 0], [1, BIG], [BIG, u64::MAX]] {
            assert!(allocate(&mut st, &mut notify, 2, &sizes).is_err());
            assert!(st.blocks.is_empty() && st.small.is_empty());
            assert_eq!((st.counted, t.used()), (0, 0));
        }
        let block = allocate(&mut st, &mut notify, 0, &[BIG]).unwrap();
        assert_eq!(st.blocks.len(), 1);
        assert_eq!((t.used(), st.counted, peak), (PAGE as u64, PAGE as u64, PAGE as u64));
        assert!(st.unblock(block, PAGE as u64, Kind::Gpu, "test", &mut notify).is_some());
        t.release_used(PAGE as u64);
        assert_eq!((st.counted, t.used()), (0, 0));
    }

    pub(super) static FAIL_DECOMMIT: AtomicBool = AtomicBool::new(false);
    static TEST_SERIAL: Mutex<()> = Mutex::new(());
    static TEST_TITLE_LOCK: AtomicBool = AtomicBool::new(false);
    static TEST_WRITING: AtomicUsize = AtomicUsize::new(0);
    static TEST_USED: AtomicU64 = AtomicU64::new(0);
    static TEST_BUDGET: AtomicU64 = AtomicU64::new(0);
    static TEST_STARVED: AtomicU8 = AtomicU8::new(0);
    static TEST_PEAK: AtomicU64 = AtomicU64::new(0);
    static TEST_CATEGORIES: [AtomicU64; CATEGORIES] = [const { AtomicU64::new(0) }; CATEGORIES];
    const WAIT_READY_TIMEOUT: Duration = Duration::from_secs(5);

    extern "system" fn test_lock(_: usize) {
        while TEST_TITLE_LOCK
            .compare_exchange(false, true, Ordering::Acquire, Relaxed)
            .is_err()
        {
            std::thread::yield_now();
        }
    }

    extern "system" fn test_unlock(_: usize) {
        TEST_TITLE_LOCK.store(false, Ordering::Release);
    }

    struct TestArena {
        base: usize,
    }

    impl TestArena {
        fn open(pages: usize, budget: u64) -> Self {
            use windows_sys::Win32::System::Memory::{MEM_RESERVE, PAGE_NOACCESS, VirtualAlloc};
            TEST_HEADROOM.store(8 << 30, Relaxed);
            TEST_TITLE_LOCK.store(false, Ordering::Release);
            TEST_WRITING.store(0, Relaxed);
            TEST_USED.store(0, Relaxed);
            TEST_BUDGET.store(budget, Relaxed);
            TEST_STARVED.store(0, Relaxed);
            TEST_PEAK.store(0, Relaxed);
            install(
                Title {
                    lock: 0,
                    lock_fn: test_lock as *const () as usize,
                    unlock_fn: test_unlock as *const () as usize,
                    used: TEST_USED.as_ptr() as usize,
                    budget: TEST_BUDGET.as_ptr() as usize,
                    starved: TEST_STARVED.as_ptr() as usize,
                    peak: TEST_PEAK.as_ptr() as usize,
                    categories: TEST_CATEGORIES[0].as_ptr() as usize,
                },
                |at, len| (at..at + len).contains(&TEST_WRITING.load(Relaxed)),
                None,
            );
            let len = pages * PAGE;
            // SAFETY: reserving an isolated test arena of `len` bytes.
            let base = unsafe { VirtualAlloc(std::ptr::null(), len, MEM_RESERVE, PAGE_NOACCESS) } as usize;
            assert_ne!(base, 0, "VirtualAlloc reserve failed");
            open(base, len);
            Self { base }
        }
    }

    impl Drop for TestArena {
        fn drop(&mut self) {
            use windows_sys::Win32::System::Memory::{MEM_RELEASE, VirtualFree};
            FAIL_DECOMMIT.store(false, Relaxed);
            TEST_WRITING.store(0, Relaxed);
            clear_arena();
            TEST_HEADROOM.store(u64::MAX, Relaxed);
            // SAFETY: clear_arena drained all batches before release.
            let ok = unsafe { VirtualFree(self.base as *mut _, 0, MEM_RELEASE) };
            assert_ne!(ok, 0, "VirtualFree release failed");
        }
    }

    fn resource_map(virtuals: u8, sizes: &[u64]) -> Vec<u64> {
        let mut map = vec![0u64; 2 + 3 * sizes.len()];
        let header = map.as_mut_ptr().cast::<u8>();
        // SAFETY: `map` has at least 16 bytes for the header.
        unsafe {
            header.write(virtuals);
            header.add(1).write((sizes.len() - usize::from(virtuals)) as u8);
        }
        for (i, &size) in sizes.iter().enumerate() {
            map[2 + 3 * i + 2] = size;
        }
        map
    }

    fn single_virtual_map(size: u64) -> Vec<u8> {
        let words = resource_map(1, &[size]);
        let mut bytes = Vec::with_capacity(words.len() * 8);
        for w in words {
            bytes.extend_from_slice(&w.to_ne_bytes());
        }
        bytes
    }

    fn map_dest(map: &[u8]) -> usize {
        u64::from_ne_bytes(map[24..32].try_into().unwrap()) as usize
    }

    fn query_page_state(addr: usize) -> u32 {
        use windows_sys::Win32::System::Memory::{MEMORY_BASIC_INFORMATION, VirtualQuery};
        let mut mbi = std::mem::MaybeUninit::<MEMORY_BASIC_INFORMATION>::uninit();
        // SAFETY: `mbi` is writable for `size_of::<MEMORY_BASIC_INFORMATION>()`.
        let queried = unsafe {
            VirtualQuery(
                addr as *const _,
                mbi.as_mut_ptr(),
                std::mem::size_of::<MEMORY_BASIC_INFORMATION>(),
            )
        };
        assert_ne!(queried, 0, "VirtualQuery failed");
        // SAFETY: initialized by `VirtualQuery`.
        unsafe { mbi.assume_init() }.State
    }

    #[test]
    fn warm_cap_scales_with_ram_tier_and_system_headroom() {
        let cap_32g = 256 << 20;
        let cap_16g = 64 << 20;
        assert_eq!(warm_cap_for_headroom(None, cap_32g), cap_32g);
        assert_eq!(warm_cap_for_headroom(Some(HEADROOM_LOW), cap_32g), cap_32g);
        assert_eq!(warm_cap_for_headroom(Some(HEADROOM_LOW - 1), cap_32g), 128 << 20);
        assert_eq!(warm_cap_for_headroom(Some(HEADROOM_CRITICAL), cap_32g), 128 << 20);
        assert_eq!(warm_cap_for_headroom(Some(HEADROOM_CRITICAL - 1), cap_32g), 0);
        // On a 16 GiB host (Fixi), warm cap stays <= 64 MiB healthy, 32 MiB low, 0 critical.
        assert_eq!(warm_cap_for_headroom(Some(HEADROOM_LOW), cap_16g), 64 << 20);
        assert_eq!(warm_cap_for_headroom(Some(HEADROOM_LOW - 1), cap_16g), 32 << 20);
        assert_eq!(warm_cap_for_headroom(Some(HEADROOM_CRITICAL - 1), cap_16g), 0);
    }

    #[test]
    fn warm_pool_reuses_lifo_within_order_and_evicts_oldest_globally() {
        let mut pool = WarmPool::default();
        assert_eq!(pool.bytes, 0);
        pool.push(1, 0, 1);
        pool.push(2, 1, 2);
        pool.push(5, 0, 1);
        assert_eq!(pool.bytes, 4 * PAGE as u64);

        // LIFO within order 0 pops page 5 before page 1.
        assert_eq!(pool.pop_for(0).map(|b| (b.page, b.committed)), Some((5, 1)));
        assert_eq!(pool.bytes, 3 * PAGE as u64);

        // New push at order 2 gets seq 3; global oldest is order 0 (page 1), then order 1 (page 2).
        pool.push(8, 2, 4);
        assert_eq!(pool.bytes, 7 * PAGE as u64);
        let mut pending = Vec::new();
        assert!(pool.evict_oldest(&mut pending));
        assert!(pool.evict_oldest(&mut pending));
        assert_eq!(
            pending.iter().map(|p| (p.page, p.order, p.committed)).collect::<Vec<_>>(),
            vec![(1, Some(0), 1), (2, Some(1), 2)]
        );
        assert_eq!(pool.bytes, 4 * PAGE as u64);

        pool.evict_over(0, &mut pending);
        assert_eq!(pool.bytes, 0);
        assert_eq!(pending.len(), 3);
    }

    #[test]
    fn warm_pool_reuses_real_arena_blocks_and_small_pages_without_commit_churn() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let _arena = TestArena::open(8, 16 * PAGE as u64);

        let commits0 = FRAME[COMMITS].load(Relaxed);
        let decommits0 = FRAME[DECOMMITS].load(Relaxed);
        let hits0 = FRAME[WARM_HITS].load(Relaxed);
        let misses0 = FRAME[WARM_MISSES].load(Relaxed);
        let committed0 = COMMITTED.load(Relaxed);

        let mut map = resource_map(2, &[2 * PAGE as u64, SLOT as u64]);
        // SAFETY: valid test map header and chunk array.
        assert!(unsafe { alloc_map(map.as_mut_ptr().cast()) });
        let first_block = map[3];
        let first_small = map[6];
        assert_eq!(FRAME[WARM_MISSES].load(Relaxed), misses0 + 2);
        assert_eq!(FRAME[COMMITS].load(Relaxed), commits0 + 2);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 3 * PAGE as u64);

        // SAFETY: map holds the live allocations from above.
        unsafe { free_map(map.as_mut_ptr().cast()) };
        assert_eq!(FRAME[DECOMMITS].load(Relaxed), decommits0);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 3 * PAGE as u64);

        // Re-allocating must hit LIFO warm entries with zero commit/decommit syscalls.
        let mut map2 = resource_map(2, &[2 * PAGE as u64, SLOT as u64]);
        // SAFETY: valid test map.
        assert!(unsafe { alloc_map(map2.as_mut_ptr().cast()) });
        assert_eq!(map2[3], first_block);
        assert_eq!(map2[6], first_small);
        assert_eq!(FRAME[WARM_HITS].load(Relaxed), hits0 + 2);
        assert_eq!(FRAME[COMMITS].load(Relaxed), commits0 + 2);
        assert_eq!(FRAME[DECOMMITS].load(Relaxed), decommits0);

        // SAFETY: map2 is live.
        unsafe { free_map(map2.as_mut_ptr().cast()) };
    }

    /// The slot a small page's read still writes is free to its owner, not to
    /// the next one, while a neighbour keeps the page handed out.
    #[test]
    fn a_slot_a_read_still_writes_is_not_handed_out_again() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let arena = TestArena::open(4, 4 * PAGE as u64);
        let slot = |map: &[u8]| (map_dest(map) - arena.base) / SLOT;
        let mut neighbour = single_virtual_map(SLOT as u64);
        let mut first = single_virtual_map(2 * SLOT as u64);
        // SAFETY: valid test maps, here and below; each is live when freed.
        assert!(unsafe { alloc_map(neighbour.as_mut_ptr()) && alloc_map(first.as_mut_ptr()) });
        assert_eq!((slot(&neighbour), slot(&first)), (0, 1));

        // The read writes the second of the two slots given back.
        TEST_WRITING.store(map_dest(&first) + SLOT, Relaxed);
        unsafe { free_map(first.as_mut_ptr()) };
        assert_eq!(TEST_USED.load(Relaxed), PAGE as u64);
        let mut second = single_virtual_map(2 * SLOT as u64);
        assert!(unsafe { alloc_map(second.as_mut_ptr()) });
        assert_eq!(slot(&second), 3, "slots a read still writes were handed out again");

        // The read is done: the slots are the lowest free ones again.
        TEST_WRITING.store(0, Relaxed);
        let mut third = single_virtual_map(2 * SLOT as u64);
        assert!(unsafe { alloc_map(third.as_mut_ptr()) });
        assert_eq!(slot(&third), 1);
        for map in [&mut neighbour, &mut second, &mut third] {
            unsafe { free_map(map.as_mut_ptr()) };
        }
        assert_eq!(TEST_USED.load(Relaxed), 0);
    }

    /// The same for the slots a trim gives back.
    #[test]
    fn a_trimmed_tail_a_read_still_writes_is_not_handed_out_again() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let arena = TestArena::open(4, 4 * PAGE as u64);
        let mut block = single_virtual_map(PAGE as u64);
        // SAFETY: valid test maps, here and below; each is live when freed.
        assert!(unsafe { alloc_map(block.as_mut_ptr()) });
        assert_eq!(map_dest(&block), arena.base);
        TEST_WRITING.store(arena.base + 10 * SLOT, Relaxed);
        block[2..4].copy_from_slice(&4u16.to_ne_bytes());
        unsafe { free_map(block.as_mut_ptr()) };
        let mut next = single_virtual_map(12 * SLOT as u64);
        assert!(unsafe { alloc_map(next.as_mut_ptr()) });
        let at = map_dest(&next);
        assert!(
            !(at..at + 12 * SLOT).contains(&TEST_WRITING.load(Relaxed)),
            "the hand-out at {at:#x} holds the slot a read still writes"
        );
    }

    /// A small page emptied while a read still writes slots given back before
    /// rests whole, and comes back with none of its slots resting.
    #[test]
    fn an_emptied_small_page_rests_for_the_slots_given_back_before() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let arena = TestArena::open(2, 4 * PAGE as u64);
        let mut neighbour = single_virtual_map(SLOT as u64);
        let mut first = single_virtual_map(SLOT as u64);
        // SAFETY: valid test maps, here and below; each is live when freed.
        assert!(unsafe { alloc_map(neighbour.as_mut_ptr()) && alloc_map(first.as_mut_ptr()) });
        TEST_WRITING.store(map_dest(&first), Relaxed);
        unsafe { free_map(first.as_mut_ptr()) };
        assert_eq!(state().as_ref().unwrap().resting_slots.len(), 1);
        unsafe { free_map(neighbour.as_mut_ptr()) };
        assert_eq!(TEST_USED.load(Relaxed), 0);
        {
            let g = state();
            let st = g.as_ref().unwrap();
            assert!(st.small.is_empty() && st.resting_slots.is_empty());
            assert_eq!(st.resting, [(0, 0, 1)]);
            assert!(st.runs.iter().flatten().all(BTreeSet::is_empty));
        }
        let mut other = single_virtual_map(SLOT as u64);
        assert!(unsafe { alloc_map(other.as_mut_ptr()) });
        assert_eq!(map_dest(&other), arena.base + PAGE);

        // The read is done. The other page is filled first, then the rested
        // one serves again, from its first slot.
        TEST_WRITING.store(0, Relaxed);
        let mut fill = single_virtual_map(15 * SLOT as u64);
        let mut again = single_virtual_map(15 * SLOT as u64);
        assert!(unsafe { alloc_map(fill.as_mut_ptr()) && alloc_map(again.as_mut_ptr()) });
        assert_eq!(map_dest(&fill), arena.base + PAGE + SLOT);
        assert_eq!(map_dest(&again), arena.base);
        for map in [&mut other, &mut fill, &mut again] {
            unsafe { free_map(map.as_mut_ptr()) };
        }
        assert_eq!(TEST_USED.load(Relaxed), 0);
    }

    /// Resting slots are no free run to wake a refused hand-out for, they are
    /// not their former owner's to give back again, and a read of one slot
    /// does not hold the others beyond the next look.
    #[test]
    fn resting_slots_are_neither_free_nor_handed_out() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let arena = TestArena::open(1, PAGE as u64);
        let mut neighbour = single_virtual_map(SLOT as u64);
        let mut rest = single_virtual_map(15 * SLOT as u64);
        // SAFETY: valid test maps, here and below; each is live when freed.
        assert!(unsafe { alloc_map(neighbour.as_mut_ptr()) && alloc_map(rest.as_mut_ptr()) });
        TEST_WRITING.store(arena.base + 5 * SLOT, Relaxed);
        {
            let t = Locked::take();
            let mut g = state();
            let st = g.as_mut().unwrap();
            let mut notify = DeferredNotify::default();
            let freed = st.unslot(&t, map_dest(&rest), 15, "test", &mut notify);
            assert_eq!((freed.cpu_run, freed.gpu_run), (0, 0));
            assert_eq!((st.small[&0].used, st.small[&0].resting), (1, 0xFFFE));
            assert!(st.runs.iter().flatten().all(BTreeSet::is_empty));

            let breaches = BREACHES.load(Relaxed);
            st.unslot(&t, map_dest(&rest), 15, "test", &mut notify);
            assert_eq!(BREACHES.load(Relaxed), breaches + 1);
            assert_eq!((st.small[&0].used, st.small[&0].resting), (1, 0xFFFE));

            st.settle_slots();
            assert_eq!((st.small[&0].used, st.small[&0].resting), (1, 1 << 5));
            assert!(st.runs[0][10].contains(&0));
            TEST_WRITING.store(0, Relaxed);
            st.settle_slots();
            assert_eq!((st.small[&0].used, st.small[&0].resting), (1, 0));
            assert!(st.runs[0][15].contains(&0) && st.resting_slots.is_empty());
        }
        unsafe { free_map(neighbour.as_mut_ptr()) };
        assert_eq!(TEST_USED.load(Relaxed), 0);
    }

    /// Hand-outs and releases in a fixed random order, some of the releases
    /// under a read: no hand-out overlaps a live one or holds the byte a read
    /// writes, and the pages' index names each page's longest free run.
    #[test]
    fn hand_outs_meet_neither_live_chunks_nor_reads() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let _arena = TestArena::open(64, 64 * PAGE as u64);
        let mut seed = 0x9E37_79B9_7F4A_7C15_u64;
        let mut random = move |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        let rested = FRAME[RESTED_SLOTS].load(Relaxed);
        let mut live: Vec<(usize, usize, Vec<u64>)> = Vec::new();
        for _ in 0..20_000 {
            if live.len() < 40 || (live.len() < 160 && random(2) == 0) {
                let slots = 1 + random(17) as usize;
                let mut map = resource_map(random(2) as u8, &[(slots * SLOT) as u64]);
                // SAFETY: a valid test map; freed once, while live, below.
                if !unsafe { alloc_map(map.as_mut_ptr().cast()) } {
                    continue;
                }
                let (at, end) = (map[3] as usize, map[3] as usize + slots * SLOT);
                assert!(!(at..end).contains(&TEST_WRITING.load(Relaxed)), "a hand-out under a read");
                assert!(live.iter().all(|&(a, e, _)| end <= a || e <= at), "two live hand-outs overlap");
                live.push((at, end, map));
            } else {
                let (at, end, mut map) = live.swap_remove(random(live.len() as u64) as usize);
                if random(4) == 0 {
                    TEST_WRITING.store(at + random((end - at) as u64) as usize, Relaxed);
                }
                // SAFETY: as above.
                unsafe { free_map(map.as_mut_ptr().cast()) };
            }
            let g = state();
            let st = g.as_ref().unwrap();
            for (&page, s) in &st.small {
                assert_eq!(s.used & s.resting, 0);
                assert_eq!(s.resting != 0, st.resting_slots.contains(&page));
                let run = longest_free(s.taken()).1 as usize;
                let indexed = |r: usize| st.runs[usize::from(s.gpu)][r].contains(&page);
                assert!((1..=16).all(|r| indexed(r) == (r == run)));
            }
            assert_eq!(st.counted, TEST_USED.load(Relaxed));
        }
        assert!(FRAME[RESTED_SLOTS].load(Relaxed) > rested + 100);
        TEST_WRITING.store(0, Relaxed);
        for (_, _, mut map) in live {
            // SAFETY: as above.
            unsafe { free_map(map.as_mut_ptr().cast()) };
        }
        assert_eq!(TEST_USED.load(Relaxed), 0);
    }

    #[test]
    fn warm_pool_handles_partial_tail_commit_and_shrinking_reuse() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let _arena = TestArena::open(8, 16 * PAGE as u64);

        let commits0 = FRAME[COMMITS].load(Relaxed);
        let decommits0 = FRAME[DECOMMITS].load(Relaxed);
        let hits0 = FRAME[WARM_HITS].load(Relaxed);
        let committed0 = COMMITTED.load(Relaxed);

        let mut grow_map = resource_map(1, &[3 * PAGE as u64]);
        // SAFETY: valid test map.
        assert!(unsafe { alloc_map(grow_map.as_mut_ptr().cast()) });
        let base_addr = grow_map[3];
        // SAFETY: live map.
        unsafe { free_map(grow_map.as_mut_ptr().cast()) };
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 3 * PAGE as u64);

        // Growing from 3 pages to 4 pages in order 2 hits warm and commits only the 4th page.
        let mut full_map = resource_map(1, &[4 * PAGE as u64]);
        // SAFETY: valid test map.
        assert!(unsafe { alloc_map(full_map.as_mut_ptr().cast()) });
        assert_eq!(full_map[3], base_addr);
        assert_eq!(FRAME[WARM_HITS].load(Relaxed), hits0 + 1);
        assert_eq!(FRAME[COMMITS].load(Relaxed), commits0 + 2);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 4 * PAGE as u64);
        // SAFETY: live map.
        unsafe { free_map(full_map.as_mut_ptr().cast()) };

        // Shrinking from 4 pages back to 3 pages in order 2 hits warm and trims the 4th page.
        let mut shrink_map = resource_map(1, &[3 * PAGE as u64]);
        // SAFETY: valid test map.
        assert!(unsafe { alloc_map(shrink_map.as_mut_ptr().cast()) });
        assert_eq!(shrink_map[3], base_addr);
        assert_eq!(FRAME[WARM_HITS].load(Relaxed), hits0 + 2);
        assert_eq!(FRAME[DECOMMITS].load(Relaxed), decommits0 + 1);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 3 * PAGE as u64);

        // SAFETY: live map.
        unsafe { free_map(shrink_map.as_mut_ptr().cast()) };
        assert_eq!(state().as_ref().expect("open").counted, 0);
    }

    #[test]
    fn warm_pool_evicts_on_critical_headroom_and_drains_on_buddy_miss_and_drop() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let arena = TestArena::open(4, 16 * PAGE as u64);
        let committed0 = COMMITTED.load(Relaxed);

        let mut four_ones = resource_map(4, &[PAGE as u64, PAGE as u64, PAGE as u64, PAGE as u64]);
        // SAFETY: valid test map.
        assert!(unsafe { alloc_map(four_ones.as_mut_ptr().cast()) });
        // SAFETY: live map.
        unsafe { free_map(four_ones.as_mut_ptr().cast()) };
        assert_eq!(state().as_ref().expect("open").warm.bytes, 4 * PAGE as u64);

        // Allocating one 4-page block (order 2) stages warm reclaim and retries without refusal.
        let decommits_before_drain = FRAME[DECOMMITS].load(Relaxed);
        let refused_room0 = FRAME[REFUSED_ROOM].load(Relaxed);
        let refused_total0 = TOTAL_REFUSED_ROOM.load(Relaxed);
        let mut whole = resource_map(1, &[4 * PAGE as u64]);
        // SAFETY: valid test map.
        assert!(unsafe { alloc_map(whole.as_mut_ptr().cast()) });
        assert_eq!(FRAME[DECOMMITS].load(Relaxed), decommits_before_drain + 4);
        assert_eq!(FRAME[REFUSED_ROOM].load(Relaxed), refused_room0);
        assert_eq!(TOTAL_REFUSED_ROOM.load(Relaxed), refused_total0);
        assert_eq!(state().as_ref().expect("open").warm.bytes, 0);

        // Under critical headroom (< 3 GiB), free_map stages deferred decommit outside locks.
        TEST_HEADROOM.store(HEADROOM_CRITICAL - 1, Relaxed);
        let decommits_before_crit = FRAME[DECOMMITS].load(Relaxed);
        // SAFETY: live map.
        unsafe { free_map(whole.as_mut_ptr().cast()) };
        assert_eq!(FRAME[DECOMMITS].load(Relaxed), decommits_before_crit + 1);
        assert_eq!(COMMITTED.load(Relaxed), committed0);

        // Re-warm under healthy headroom, then verify Drop decommits cleanly before MEM_RELEASE.
        TEST_HEADROOM.store(8 << 30, Relaxed);
        let mut rewarm = resource_map(1, &[2 * PAGE as u64]);
        // SAFETY: valid test map.
        assert!(unsafe { alloc_map(rewarm.as_mut_ptr().cast()) });
        // SAFETY: live map.
        unsafe { free_map(rewarm.as_mut_ptr().cast()) };
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 2 * PAGE as u64);

        drop(arena);
        assert_eq!(COMMITTED.load(Relaxed), committed0);
    }

    #[test]
    fn shrinking_reuse_rollback_absorbs_pending_tail_and_success_trims_outside_locks() {
        use windows_sys::Win32::System::Memory::{MEM_COMMIT, MEM_RESERVE};

        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let _arena = TestArena::open(8, 16 * PAGE as u64);
        let committed0 = COMMITTED.load(Relaxed);

        let mut four = resource_map(1, &[4 * PAGE as u64]);
        assert!(unsafe { alloc_map(four.as_mut_ptr().cast()) });
        let base_addr = four[3] as usize;
        unsafe { free_map(four.as_mut_ptr().cast()) };

        // Map fails on second chunk after chunk 0 shrinks 4->3; rollback must absorb the tail.
        let decommits0 = FRAME[DECOMMITS].load(Relaxed);
        let mut fail_after_shrink = resource_map(2, &[3 * PAGE as u64, 10 * PAGE as u64]);
        assert!(!unsafe { alloc_map(fail_after_shrink.as_mut_ptr().cast()) });
        assert_eq!(FRAME[DECOMMITS].load(Relaxed), decommits0);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 4 * PAGE as u64);
        assert_eq!(state().as_ref().expect("open").warm.bytes, 4 * PAGE as u64);

        // Successful shrinking reuse trims the 4th page outside locks before returning.
        let mut three = resource_map(1, &[3 * PAGE as u64]);
        assert!(unsafe { alloc_map(three.as_mut_ptr().cast()) });
        assert_eq!(three[3] as usize, base_addr);
        assert_eq!(FRAME[DECOMMITS].load(Relaxed), decommits0 + 1);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 3 * PAGE as u64);
        for p in 0..3 {
            assert_eq!(query_page_state(base_addr + p * PAGE), MEM_COMMIT);
        }
        assert_eq!(query_page_state(base_addr + 3 * PAGE), MEM_RESERVE);
        unsafe { free_map(three.as_mut_ptr().cast()) };
    }

    #[test]
    fn publication_keeps_window_and_whole_page_lengths_with_their_base() {
        let publication = ArenaPublication::new();
        let start = std::sync::Barrier::new(2);
        std::thread::scope(|scope| {
            scope.spawn(|| {
                start.wait();
                for _ in 0..10_000 {
                    publication.publish(PAGE, PAGE + 1);
                    publication.publish(0, 0);
                    publication.publish(4 * PAGE, 2 * PAGE + 3);
                }
            });
            start.wait();
            for _ in 0..10_000 {
                assert!([(0, 0), (PAGE, PAGE + 1), (4 * PAGE, 2 * PAGE + 3)].contains(&publication.window()));
                assert!([(0, 0), (PAGE, PAGE), (4 * PAGE, 2 * PAGE)].contains(&publication.arena()));
            }
        });
        assert_eq!(publication.window(), (4 * PAGE, 2 * PAGE + 3));
        assert_eq!(publication.arena(), (4 * PAGE, 2 * PAGE));
    }

    #[test]
    fn reclaim_is_bounded_and_only_decommits_returned_pages() {
        use windows_sys::Win32::System::Memory::{MEM_COMMIT, MEM_RESERVE};
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let _arena = TestArena::open(32, 32 * PAGE as u64);
        let mut pinned = single_virtual_map(PAGE as u64);
        let mut returned = resource_map(20, &[PAGE as u64; 20]);
        assert!(unsafe { alloc_map(pinned.as_mut_ptr()) });
        assert!(unsafe { alloc_map(returned.as_mut_ptr().cast()) });
        unsafe { free_map(returned.as_mut_ptr().cast()) };
        reclaim_kept();
        assert_eq!(state().as_ref().unwrap().warm.bytes, 4 * PAGE as u64);
        reclaim_kept();
        assert_eq!(state().as_ref().unwrap().warm.bytes, 0);
        for i in 0..20 {
            assert_eq!(query_page_state(returned[3 + 3 * i] as usize), MEM_RESERVE);
        }
        assert_eq!(query_page_state(map_dest(&pinned)), MEM_COMMIT);
        unsafe { free_map(pinned.as_mut_ptr()) };
    }

    #[test]
    fn failed_decommits_keep_whole_blocks_and_shrinking_tails_until_retry() {
        use windows_sys::Win32::System::Memory::{MEM_COMMIT, MEM_RESERVE};
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let arena = TestArena::open(4, 4 * PAGE as u64);
        let committed0 = COMMITTED.load(Relaxed);
        let mut four = single_virtual_map(4 * PAGE as u64);
        assert!(unsafe { alloc_map(four.as_mut_ptr()) });
        unsafe { free_map(four.as_mut_ptr()) };
        let mut three = single_virtual_map(3 * PAGE as u64);
        FAIL_DECOMMIT.store(true, Relaxed);
        assert!(unsafe { alloc_map(three.as_mut_ptr()) });
        let tail = arena.base + 3 * PAGE;
        assert_eq!(query_page_state(tail), MEM_COMMIT);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 4 * PAGE as u64);
        reclaim_kept();
        assert_eq!(query_page_state(tail), MEM_RESERVE);
        assert_eq!(query_page_state(arena.base), MEM_COMMIT);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 3 * PAGE as u64);

        TEST_HEADROOM.store(0, Relaxed);
        FAIL_DECOMMIT.store(true, Relaxed);
        unsafe { free_map(three.as_mut_ptr()) };
        assert_eq!(query_page_state(arena.base), MEM_COMMIT);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 3 * PAGE as u64);
        assert!(state().as_ref().unwrap().buddy.free.iter().all(BTreeSet::is_empty));
        assert!(unsafe { alloc_map(four.as_mut_ptr()) });
        assert_eq!(COMMITTED.load(Relaxed), committed0 + 4 * PAGE as u64);
        unsafe { free_map(four.as_mut_ptr()) };
        assert_eq!(COMMITTED.load(Relaxed), committed0);
    }

    #[test]
    fn reopening_same_base_waits_for_in_flight_decommit_batch() {
        for fail in [false, true] {
            reopen_during_decommit(fail);
        }
    }

    fn reopen_during_decommit(fail: bool) {
        use windows_sys::Win32::System::Memory::MEM_COMMIT;
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        let arena = TestArena::open(1, PAGE as u64);
        let committed0 = COMMITTED.load(Relaxed);
        let base = arena.base;
        let mut first = single_virtual_map(PAGE as u64);
        assert!(unsafe { alloc_map(first.as_mut_ptr()) });
        unsafe { free_map(first.as_mut_ptr()) };
        let batch = {
            let mut g = state();
            let st = g.as_mut().unwrap();
            st.warm.evict_over(0, &mut st.pending_decommits);
            st.take_pending().unwrap()
        };
        assert_eq!(ACTIVE_DECOMMITS.load(Ordering::Acquire), 1);
        let old_gen = batch.arena_gen;
        let worker = std::thread::spawn(move || open(base, PAGE));
        let deadline = std::time::Instant::now() + WAIT_READY_TIMEOUT;
        while state().is_some() {
            assert!(std::time::Instant::now() < deadline);
            std::thread::yield_now();
        }
        assert!(!worker.is_finished());
        assert_eq!(query_page_state(base), MEM_COMMIT);
        FAIL_DECOMMIT.store(fail, Relaxed);
        finish_decommits(Some(batch));
        worker.join().unwrap();
        assert_eq!(ACTIVE_DECOMMITS.load(Ordering::Acquire), 0);
        assert_ne!(state().as_ref().unwrap().arena_gen, old_gen);
        assert!(unsafe { alloc_map(first.as_mut_ptr()) });
        assert_eq!(map_dest(&first), base);
        assert_eq!(query_page_state(base), MEM_COMMIT);
        assert_eq!(COMMITTED.load(Relaxed), committed0 + PAGE as u64);
        unsafe { free_map(first.as_mut_ptr()) };
        drop(arena);
        assert_eq!(COMMITTED.load(Relaxed), committed0);
    }

    #[test]
    fn refusal_streak_yields_in_mid_band_then_parks_above_yield_limit() {
        reset_refusal_spin();
        let kind = RefusalKind::CpuSlots(2);
        for _ in 0..REFUSAL_SPIN_THRESHOLD {
            assert_eq!(note_refusal(kind, 4), RefusalAction::None);
        }
        for _ in REFUSAL_SPIN_THRESHOLD..REFUSAL_YIELD_LIMIT {
            assert_eq!(note_refusal(kind, 4), RefusalAction::Yield);
        }
        assert_eq!(note_refusal(kind, 4), RefusalAction::Park);
        // Epoch change resets streak immediately.
        assert_eq!(note_refusal(kind, 5), RefusalAction::None);
        reset_refusal_spin();
    }

    #[test]
    fn refusal_backoff_skips_short_bursts_and_wakes_on_matching_free() {
        let _serial = TEST_SERIAL.lock().unwrap_or_else(|e| e.into_inner());
        reset_refusal_spin();
        // First REFUSAL_SPIN_THRESHOLD refusals return immediately without sleeping.
        let t0 = std::time::Instant::now();
        for _ in 0..REFUSAL_SPIN_THRESHOLD {
            backoff_refusal_with(RefusalKind::Budget, Duration::from_millis(200));
        }
        assert!(t0.elapsed() < Duration::from_millis(100), "short burst must not sleep");

        for _ in REFUSAL_SPIN_THRESHOLD..REFUSAL_YIELD_LIMIT {
            backoff_refusal_with(RefusalKind::Budget, Duration::from_millis(40));
        }
        // Only a refusal after the yield band parks if no page was freed.
        let t1 = std::time::Instant::now();
        backoff_refusal_with(RefusalKind::Budget, Duration::from_millis(40));
        assert!(t1.elapsed() >= Duration::from_millis(20), "timeout path must park");

        // Parked Budget waiter wakes promptly when budget is freed, not on slot-only free.
        let entered = std::sync::Arc::new((Mutex::new(false), Condvar::new()));
        let entered2 = entered.clone();
        let handle = std::thread::spawn(move || {
            reset_refusal_spin();
            for _ in 0..REFUSAL_YIELD_LIMIT {
                backoff_refusal_with(RefusalKind::Budget, Duration::from_secs(2));
            }
            let start = std::time::Instant::now();
            backoff_refusal_with_hook(RefusalKind::Budget, RefusalKind::Budget.epoch(), Duration::from_secs(2), || {
                *entered2.0.lock().unwrap() = true;
                entered2.1.notify_all();
            });
            start.elapsed()
        });
        {
            let mut g = entered.0.lock().unwrap();
            while !*g {
                g = entered.1.wait(g).unwrap();
            }
        }
        // Slot-only free must not wake Budget waiter.
        notify_freed(false, FreedSlots::single(false, 4));
        std::thread::sleep(Duration::from_millis(15));
        assert!(!handle.is_finished(), "slot-only free must not wake Budget waiter");
        // Budget free wakes it immediately.
        notify_freed(true, FreedSlots::default());
        let elapsed = handle.join().unwrap();
        assert!(elapsed < Duration::from_millis(500), "budget free must wake parked waiter promptly (took {elapsed:?})");
        reset_refusal_spin();
    }
}
