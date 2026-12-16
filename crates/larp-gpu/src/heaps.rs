// Adapted from fixafail/Razor 3591259 + 4684b4b and skuza-oss/vodka v0.7.4–v0.7.5 (GPL-3.0-or-later).
// Memory management adapted from fixafail/Razor 20084a9 (GPL-3.0-or-later). See CREDITS.md.
//! Host buffers cut from heaps of ours, for the buffers a frame makes and
//! lets go.
//!
//! A committed buffer is an allocation of the graphics kernel's on
//! Microsoft's runtime (`crate::made`): made and freed every frame by the
//! hundred, they keep the card at paging work. A placed buffer is a piece of
//! a heap that stays: making one maps nothing, and letting it go gives its
//! piece back for the next. vkd3d-proton cuts its buffers so by itself.
//!
//! A piece is whole multiples of 64 KiB, the alignment D3D12 places a
//! buffer on; it is given back when the host destroys the buffer, by a
//! private-data object of the buffer's that the host releases then (as
//! `crate::host`'s `Gone`). The layer lets a buffer go only once the
//! submissions that name it have finished (`crate::host::retire`, a list's
//! reset), so a piece is never taken again while the card may use it.
//!
//! What a piece holds when it is taken again is what the buffer before it
//! held: a committed buffer starts zeroed, a placed one does not. So only
//! buffers whose taker writes every byte it reads later are cut here: upload
//! memory the CPU fills, read-back buffers a copy fills, ray tracing's
//! structures, scratch, decoded inputs, instance arrays and compacted sizes
//! (zeroed by their maker), and a list's indirect arguments. Host copies of
//! title memory, which are read where nothing was written, stay committed
//! (the fed graphics heap's is placed over a heap of its own, new and
//! zeroed: `Host::uav_buffer_in_heap`).
//!
//! A piece may also be taken with no buffer in it ([`Tiles`]): the memory
//! that tiles of a reserved buffer are mapped to, ray tracing's structure
//! memory and positions' pool (`crate::sparse`), whose takers write every
//! byte before it is read too.
//!
//! **Heaps go back.** A piece is taken from the fullest heap that has room
//! for it, so that pieces gather in few heaps and the others empty. A heap
//! with every piece free is released, but for one spare of each kind kept
//! empty for the next buffers: made and let go every frame, they would
//! otherwise make and release a heap at the boundary, also while the card's
//! use is past the layer's target, where it stays on a small card. So
//! memory the reserved buffers give back is the card's again, but for one
//! heap. A heap's number stays its own while it lives (pieces name it); a released
//! one's number is taken by the next heap made. Releasing is safe once every
//! piece is free: a buffer's piece is given back when the host destroys the
//! buffer, and a [`Tiles`] only once no tile is mapped to it and no
//! submission may use it.
//!
//! **Locks.** Each pool kind protects its own heaps and free pieces.
//! The driver call that makes a heap is made outside POOLS. The heap is
//! installed under the lock afterwards, its number looked for again there
//! ([`take`]). A heap is released after the lock is let go ([`put_back`]).

use std::collections::BTreeMap;
use std::ffi::c_void;
use std::sync::Mutex;
use std::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use std::time::{Duration, Instant};

use windows::Win32::Graphics::Direct3D12::*;
use windows::Win32::Graphics::Dxgi::Common::DXGI_SAMPLE_DESC;
use windows::core::{GUID, HRESULT, IUnknown, Interface};

/// A heap's size, and the largest buffer cut from one (larger ones are
/// committed, as before).
const HEAP: u64 = 128 << 20;
const MOST: u64 = 32 << 20;
/// Heap size for cards with under [`SMALL_CARD`] dedicated VRAM: halves spare
/// heap footprint on 6-8 GB cards (LarpCity #5691).
const SMALL_CARD_HEAP: u64 = 64 << 20;
const SMALL_CARD: u64 = 10 << 30;
/// Fixed 4 MiB heap size for [`Kind::CardTilesFixed`] (RT structure tiles and
/// positions pool in `crate::sparse`), avoiding pinning 64/128 MiB general card
/// heaps with long-lived sparse tiles (LarpCity #5692).
const FIXED_TILE_HEAP: u64 = 4 << 20;
/// Cold idle threshold before releasing the last empty card spare when above
/// target on tight-budget cards (5s) or past budget on any card (1s).
const SPARE_IDLE: Duration = Duration::from_secs(5);
const OVER_BUDGET_IDLE: Duration = Duration::from_secs(1);

/// The piece a buffer of `size` bytes takes (whole 64 KiB steps); `None`
/// where it is larger than [`MOST`] (the caller commits it).
fn piece_len(size: u64) -> Option<u64> {
    let len = size.max(1).next_multiple_of(STEP);
    (len <= MOST).then_some(len)
}
/// What a buffer is placed on (`D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT`).
const STEP: u64 = 64 << 10;

/// Where a buffer's memory is and how it is reached.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
#[repr(usize)]
pub(crate) enum Kind {
    /// The card's memory; shaders may write it.
    Card = 0,
    /// Upload memory, mapped for writing.
    Upload = 1,
    /// Read-back memory.
    ReadBack = 2,
    /// System memory the CPU maps (write-back) and shaders read and write
    /// (`Host::shared_buffer`'s).
    Shared = 3,
    /// Card memory for long-lived [`Tiles`] (`crate::sparse`: RT structures
    /// and positions pool), isolated in [`FIXED_TILE_HEAP`] (4 MiB) heaps.
    CardTilesFixed = 4,
}

const KINDS: usize = 5;
const CARD_KINDS: [Kind; 2] = [Kind::Card, Kind::CardTilesFixed];

fn heap_size_for(dedicated: u64) -> u64 {
    if dedicated != 0 && dedicated < SMALL_CARD {
        SMALL_CARD_HEAP
    } else {
        HEAP
    }
}

fn heap_size() -> u64 {
    static SIZE: std::sync::OnceLock<u64> = std::sync::OnceLock::new();
    if let Some(&size) = SIZE.get() {
        return size;
    }
    let Some(host) = crate::host::host_if_initialized() else {
        return HEAP;
    };
    *SIZE.get_or_init(|| heap_size_for(host.adapter_memory()))
}

fn heap_size_of(kind: Kind) -> u64 {
    match kind {
        Kind::CardTilesFixed => FIXED_TILE_HEAP,
        Kind::Card | Kind::Upload | Kind::ReadBack | Kind::Shared => heap_size(),
    }
}

impl Kind {
    /// Where its heaps lie, for `crate::hostmem`.
    fn place(self) -> crate::hostmem::Place {
        if self.on_card() {
            crate::hostmem::Place::Card
        } else {
            crate::hostmem::Place::Pc
        }
    }

    /// Whether its heaps are in the card's own memory.
    fn on_card(self) -> bool {
        matches!(self, Kind::Card | Kind::CardTilesFixed)
    }
}

struct Heap {
    heap: ID3D12Heap,
    /// Size of this heap in bytes (`heap_size_of(kind)` at creation).
    size: u64,
    free: Free,
    /// When this heap last became completely empty (used for cooldown hysteresis
    /// so transient buffer turnover does not destroy and recreate heaps
    /// back-to-back on the frame path).
    emptied_at: Option<Instant>,
}

/// Minimum idle duration before a second empty heap is returned to D3D12
/// (unless 3+ empty heaps accumulate or VRAM/RAM pressure triggered a refusal).
const EMPTY_HOLD: Duration = Duration::from_secs(15);
const MAX_EMPTY_SPARES: usize = 2;

impl Heap {
    fn empty(&self) -> bool {
        self.free.empty(self.size)
    }
}

/// A heap's free pieces, apart from the heap (no device needed to test them).
struct Free {
    /// Offset to length, none touching another.
    pieces: BTreeMap<u64, u64>,
    /// Their bytes.
    bytes: u64,
}

impl Free {
    /// A new heap of `size` bytes whose first piece, `len` bytes at 0, is taken.
    fn first_taken(size: u64, len: u64) -> Free {
        let mut pieces = BTreeMap::new();
        if size > len {
            pieces.insert(len, size - len);
        }
        Free {
            pieces,
            bytes: size - len,
        }
    }

    /// The first free piece at least `len` long: its offset and length.
    fn fit(&self, len: u64) -> Option<(u64, u64)> {
        self.pieces
            .iter()
            .find(|&(_, &n)| n >= len)
            .map(|(&at, &n)| (at, n))
    }

    /// `len` bytes taken from the front of the free piece of `n` at `at` ([`Free::fit`]'s).
    fn take(&mut self, at: u64, n: u64, len: u64) {
        self.pieces.remove(&at);
        if n > len {
            self.pieces.insert(at + len, n - len);
        }
        self.bytes -= len;
    }

    /// A piece free again: joined with the free pieces beside it.
    fn give_back(&mut self, mut at: u64, mut len: u64) {
        self.bytes += len;
        if let Some((&before, &n)) = self.pieces.range(..at).next_back()
            && before + n == at
        {
            self.pieces.remove(&before);
            at = before;
            len += n;
        }
        if let Some(&n) = self.pieces.get(&(at + len)) {
            self.pieces.remove(&(at + len));
            len += n;
        }
        self.pieces.insert(at, len);
    }

    /// Every piece of a heap of `size` bytes is free.
    fn empty(&self, size: u64) -> bool {
        self.bytes == size
    }
}

/// Back-off after a failed 128 MiB `CreateHeap`, so transient VRAM/RAM
/// pressure temporarily falls back to committed buffers without permanently
/// disabling placed-buffer pooling for the rest of the session.
const REFUSE_COOLDOWN: Duration = Duration::from_secs(5);

/// Cooldown state after a `CreateHeap` failure.
#[derive(Default)]
struct Refusal {
    at: Option<Instant>,
    warned: bool,
}

impl Refusal {
    const fn new() -> Self {
        Self { at: None, warned: false }
    }

    /// Whether new `CreateHeap` attempts are suppressed at `now`.
    fn active(&self, now: Instant) -> bool {
        self.at.is_some_and(|at| now.saturating_duration_since(at) < REFUSE_COOLDOWN)
    }

    /// Records a `CreateHeap` failure at `now`; returns `true` only on the
    /// first refusal of this pool (for a one-time warning).
    fn record(&mut self, now: Instant) -> bool {
        self.at = Some(now);
        !std::mem::replace(&mut self.warned, true)
    }

    /// Clears the cooldown (after a successful `CreateHeap` or immediately
    /// after releasing a heap back to the host).
    fn reset(&mut self) {
        self.at = None;
    }
}

#[derive(Default)]
struct Pool {
    /// By number; `None`: released, the number free for the next heap made.
    heaps: Vec<Option<Heap>>,
    /// Cooldown after a failed `CreateHeap` (transient OOM).
    refusal: Refusal,
}

impl Pool {
    fn refusal_active(&self, now: Instant) -> bool {
        self.refusal.active(now)
    }

    fn record_refusal(&mut self, now: Instant) -> bool {
        self.refusal.record(now)
    }

    fn clear_refusal(&mut self) {
        self.refusal.reset();
    }
}
// SAFETY: D3D12 heaps are free-threaded.
unsafe impl Send for Pool {}

static POOLS: [Mutex<Pool>; KINDS] = [
    Mutex::new(Pool { heaps: Vec::new(), refusal: Refusal::new() }),
    Mutex::new(Pool { heaps: Vec::new(), refusal: Refusal::new() }),
    Mutex::new(Pool { heaps: Vec::new(), refusal: Refusal::new() }),
    Mutex::new(Pool { heaps: Vec::new(), refusal: Refusal::new() }),
    Mutex::new(Pool { heaps: Vec::new(), refusal: Refusal::new() }),
];

/// Per-kind single-flight growth locks so concurrent misses on recording
/// threads never race redundant 64/128 MiB `CreateHeap` calls into the driver.
static GROWTH: [crate::refill::Refill; KINDS] = [const { crate::refill::Refill::new() }; KINDS];
const GROWTH_WAIT: Duration = Duration::from_secs(2);
static LOW_RAM: AtomicBool = AtomicBool::new(false);

/// Buffers placed, buffers given back, pieces lost (a buffer that took no
/// private data), heaps released.
static COUNT: [AtomicU64; 4] = [const { AtomicU64::new(0) }; 4];

fn pool(kind: Kind) -> std::sync::MutexGuard<'static, Pool> {
    pool_index(kind as usize)
}

fn pool_index(kind: usize) -> std::sync::MutexGuard<'static, Pool> {
    POOLS[kind].lock().unwrap_or_else(|e| e.into_inner())
}

/// Hysteresis for host RAM/commit pressure: triggers below 2 GiB headroom,
/// recovers only once both commit and physical RAM exceed 3 GiB.
fn ram_pressure(previous: bool, headroom: Option<(u64, u64)>) -> bool {
    let Some((commit, physical)) = headroom else {
        return previous;
    };
    commit.min(physical) < if previous { 3 << 30 } else { 2 << 30 }
}

/// Returns whether deferred reaper offloading should be bypassed in favor of
/// immediate inline `ID3D12Heap::Release` under active VRAM or host RAM pressure.
fn should_bypass_reaper(low_ram: bool, card: Option<crate::cardmem::Figures>) -> bool {
    low_ram || card.is_some_and(|f| f.budget != 0 && f.used >= f.target())
}

fn card_spare_idle_duration(f: crate::cardmem::Figures, tight: bool) -> Option<Duration> {
    if f.over_budget() {
        Some(OVER_BUDGET_IDLE)
    } else if tight && f.budget != 0 && f.used >= f.target() {
        Some(SPARE_IDLE)
    } else {
        None
    }
}

/// Periodic 1-second maintenance hook (`Host::report_second`): tracks host RAM
/// pressure, reclaims cached pager pages when RAM is tight, and releases cold
/// empty DEFAULT card spares under VRAM pressure (`RZ-MEM-02`).
pub(crate) fn second() {
    let ram = ram_pressure(LOW_RAM.load(Ordering::Relaxed), crate::pager::avail_memory_headroom());
    LOW_RAM.store(ram, Ordering::Relaxed);
    if ram {
        crate::pager::reclaim_kept();
    }
    trim_idle_card_spare();
}

/// Releases cold, fully empty DEFAULT card heaps (`Kind::Card` and
/// `Kind::CardTilesFixed`) under local VRAM pressure: after 1s when over
/// budget on any card, or after 5s when at/above target on tight-budget cards.
pub(crate) fn trim_idle_card_spare() {
    let Some(f) = crate::cardmem::last_figures() else {
        return;
    };
    let Some(idle_dur) = card_spare_idle_duration(f, f.budget != 0 && f.budget < SMALL_CARD) else {
        return;
    };
    let now = Instant::now();
    let released = CARD_KINDS.map(|kind| {
        let mut pool = pool(kind);
        if pool.refusal_active(now) {
            return (kind, None);
        }
        let spare = pool
            .heaps
            .iter_mut()
            .find(|slot| {
                slot.as_ref().is_some_and(|h| {
                    h.empty()
                        && h.emptied_at
                            .is_some_and(|t| now.saturating_duration_since(t) >= idle_dur)
                })
            })
            .and_then(Option::take);
        (kind, spare)
    });
    for (kind, spare) in released {
        if let Some(h) = spare {
            crate::hostmem::heap_of_pieces_gone(kind.place(), h.size);
            COUNT[3].fetch_add(1, Ordering::Relaxed);
            // Under VRAM pressure, release inline instead of deferring to reaper.
            drop(h);
            pool(kind).clear_refusal();
        }
    }
}

/// Creates a zero-initialized buffer-only heap (`D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS`).
///
/// Must NOT use `CREATE_NOT_ZEROED`: on `< 14 GiB` GPUs (e.g. 8–12 GB cards),
/// `heaps::tiles` backs reserved sparse geometry buffers (`crate::sparse` /
/// `crate::pieces`), which read up to 256-byte / 1-MiB tail padding past
/// uploaded pieces and rely on zeroed initial pages for 100% bit-exact output.
fn create_buffer_heap_with<T>(
    mut make: impl FnMut(D3D12_HEAP_FLAGS) -> windows::core::Result<T>,
) -> windows::core::Result<T> {
    make(D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS)
}

/// A piece of `len` bytes of a heap of `kind`: the heap, its number and the
/// offset. Taken from the fullest heap with a free piece that long (module
/// comment, "Heaps go back"), first fit within it; a heap is made when none
/// has room.
///
/// `POOLS` protects the table only: the heap is made outside that lock, so
/// that a creation (a driver call of 128 MiB) never holds up the buffers the
/// host gives back ([`put_back`]) or another take that finds room. The made
/// heap is then installed under the lock, in a free number looked for again
/// (one may have been released meanwhile), with its first piece cut from it.
/// A heap is in `POOLS` only once installed, so nothing cuts from it or
/// releases it before. A concurrent miss rechecks the pool after waiting for growth.
#[track_caller]
fn take(device: &ID3D12Device, kind: Kind, len: u64) -> Option<(ID3D12Heap, usize, u64)> {
    // Some(None) = refusal cooldown active; None = miss, grow a heap.
    let available = || {
        let mut pool = pool(kind);
        let fullest = pool
            .heaps
            .iter()
            .enumerate()
            .filter_map(|(i, h)| {
                let h = h.as_ref()?;
                let (at, n) = h.free.fit(len)?;
                Some((h.free.bytes, i, at, n))
            })
            .min_by_key(|&(free, ..)| free);
        if let Some((_, i, at, n)) = fullest
            && let Some(h) = pool.heaps[i].as_mut()
        {
            h.free.take(at, n, len);
            h.emptied_at = None;
            return Some(Some((h.heap.clone(), i, at)));
        }
        pool.refusal_active(Instant::now()).then_some(None)
    };
    let make = || grow(device, kind, len);
    if kind == Kind::Upload {
        GROWTH[kind as usize].get_or_grow(GROWTH_WAIT, available, make)
    } else {
        available().unwrap_or_else(|| {
            // Sparse tile requests cannot fall back to committed buffers.
            // Re-entry or timeout retains the original independent growth path.
            let _growth = GROWTH[kind as usize].begin(GROWTH_WAIT);
            available().unwrap_or_else(make)
        })
    }
}

#[track_caller]
fn grow(device: &ID3D12Device, kind: Kind, len: u64) -> Option<(ID3D12Heap, usize, u64)> {
    let size = heap_size_of(kind);
    if len > size {
        return None;
    }
    let base_desc = D3D12_HEAP_DESC {
        SizeInBytes: size,
        Properties: match kind {
            Kind::Card | Kind::CardTilesFixed => {
                D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_DEFAULT, ..Default::default() }
            }
            Kind::Upload => D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_UPLOAD, ..Default::default() },
            Kind::ReadBack => D3D12_HEAP_PROPERTIES { Type: D3D12_HEAP_TYPE_READBACK, ..Default::default() },
            Kind::Shared => D3D12_HEAP_PROPERTIES {
                Type: D3D12_HEAP_TYPE_CUSTOM,
                CPUPageProperty: D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                MemoryPoolPreference: D3D12_MEMORY_POOL_L0,
                ..Default::default()
            },
        },
        Alignment: 0,
        Flags: D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS,
    };
    let made = create_buffer_heap_with(|flags| {
        let desc = D3D12_HEAP_DESC { Flags: flags, ..base_desc };
        let mut heap: Option<ID3D12Heap> = None;
        // SAFETY: plain creation.
        unsafe { device.CreateHeap(&desc, &mut heap) }.map(|()| heap)
    });
    if let Err(ref e) = made {
        crate::host::note_device_removed_err("heaps::take(CreateHeap)", e);
    }
    let Some(heap) = made.ok().flatten() else {
        let mut pool = pool(kind);
        if pool.record_refusal(Instant::now()) {
            tracing::warn!(
                kind = kind as usize,
                size_mb = size >> 20,
                cooldown_s = REFUSE_COOLDOWN.as_secs(),
                "no heap for placed buffers: committing buffers temporarily until cooldown expires or a heap is released"
            );
        }
        return None;
    };
    crate::made::at("heap of placed buffers", size);
    crate::hostmem::heap_of_pieces(kind.place(), size);
    crate::residency::set_heap(
        device,
        &heap,
        if kind.on_card() { crate::residency::Priority::Critical } else { crate::residency::Priority::Low },
    );
    crate::host::name(&heap, || format!("a heap of placed buffers ({kind:?} {} MiB)", size >> 20));
    let made = Heap {
        heap: heap.clone(),
        size,
        free: Free::first_taken(size, len),
        emptied_at: None,
    };
    let mut pool = pool(kind);
    pool.clear_refusal();
    let number = match pool.heaps.iter().position(Option::is_none) {
        Some(i) => {
            pool.heaps[i] = Some(made);
            i
        }
        None => {
            pool.heaps.push(Some(made));
            pool.heaps.len() - 1
        }
    };
    Some((heap, number, 0))
}

/// Gives a placed buffer's piece back ([`put_back`]), counted.
fn give(kind: usize, heap: usize, at: u64, len: u64) {
    put_back(kind, heap, at, len);
    COUNT[1].fetch_add(1, Ordering::Relaxed);
}

/// Picks an empty heap to evict, enforcing [`MAX_EMPTY_SPARES`] and [`EMPTY_HOLD`]
/// hysteresis so transient 128 MiB working-set oscillation never thrashes
/// `CreateHeap` / `ID3D12Heap::Release` back-to-back.
fn choose_empty_eviction(
    empty_indices: &[(usize, Instant)],
    now: Instant,
    under_pressure: bool,
) -> Option<usize> {
    if empty_indices.len() > MAX_EMPTY_SPARES
        || (under_pressure && empty_indices.len() > 1)
    {
        // Release the oldest empty heap first.
        empty_indices.iter().min_by_key(|&&(_, t)| t).map(|&(i, _)| i)
    } else if empty_indices.len() > 1 {
        // Only release a spare empty heap once it has sat unused for `EMPTY_HOLD`.
        empty_indices
            .iter()
            .filter(|&&(_, t)| now.saturating_duration_since(t) >= EMPTY_HOLD)
            .min_by_key(|&&(_, t)| t)
            .map(|&(i, _)| i)
    } else {
        None
    }
}

/// A piece free again: joined with the free pieces beside it. A heap it
/// leaves empty is released unless it is its kind's spare (module comment,
/// "Heaps go back").
fn put_back(kind: usize, heap: usize, at: u64, len: u64) {
    let released = {
        let now = Instant::now();
        let mut pool = pool_index(kind);
        let Some(Some(h)) = pool.heaps.get_mut(heap) else { return };
        h.free.give_back(at, len);
        if h.empty() {
            h.emptied_at.get_or_insert(now);
            let under_pressure = pool.refusal_active(now);
            let empty_indices: Vec<(usize, Instant)> = pool
                .heaps
                .iter()
                .enumerate()
                .filter_map(|(i, slot)| {
                    let item = slot.as_ref()?;
                    item.empty().then_some((i, item.emptied_at.unwrap_or(now)))
                })
                .collect();
            choose_empty_eviction(&empty_indices, now, under_pressure)
                .and_then(|i| pool.heaps[i].take())
        } else {
            None
        }
    };
    // Dropped outside the lock: under active VRAM or host RAM pressure, drop
    // inline so freed memory returns to the OS/driver immediately instead of
    // queueing behind `larp-reaper` (`RZ-MEM-02`); otherwise offload to reaper.
    if let Some(h) = released {
        let size = h.size;
        let on_card = kind == Kind::Card as usize || kind == Kind::CardTilesFixed as usize;
        let place = if on_card { crate::hostmem::Place::Card } else { crate::hostmem::Place::Pc };
        crate::hostmem::heap_of_pieces_gone(place, size);
        COUNT[3].fetch_add(1, Ordering::Relaxed);
        if should_bypass_reaper(LOW_RAM.load(Ordering::Relaxed), crate::cardmem::last_figures()) {
            drop(h);
        } else {
            crate::host::reap_now(size as usize, h);
        }
        // Memory is being returned to the host: lift any OOM cooldown immediately.
        pool_index(kind).clear_refusal();
    }
}

/// The piece a placed buffer lies in, given back when the host destroys the
/// buffer: private data of the buffer, a minimal COM object (its first
/// field the table of `IUnknown`'s three methods). Its bytes are counted in
/// `pool` (`crate::hostmem`) while it is taken.
#[repr(C)]
struct Piece {
    methods: &'static Methods,
    refs: AtomicU32,
    pool: crate::hostmem::Pool,
    kind: Kind,
    heap: usize,
    at: u64,
    len: u64,
}

#[repr(C)]
struct Methods {
    query: unsafe extern "system" fn(*mut c_void, *const GUID, *mut *mut c_void) -> HRESULT,
    add_ref: unsafe extern "system" fn(*mut c_void) -> u32,
    release: unsafe extern "system" fn(*mut c_void) -> u32,
}

static METHODS: Methods = Methods { query: Piece::query, add_ref: Piece::add_ref, release: Piece::release };

/// The key of a [`Piece`] in a buffer's private data.
const KEY: GUID = GUID::from_u128(0x8f3a_2c51_6d0b_4e7a_9c14_5b2e_71d8_a6f3);

impl Piece {
    unsafe extern "system" fn query(this: *mut c_void, iid: *const GUID, out: *mut *mut c_void) -> HRESULT {
        if out.is_null() {
            return windows::Win32::Foundation::E_POINTER;
        }
        // SAFETY: the caller's pointers; `this` is a live `Piece`.
        unsafe {
            if !iid.is_null() && *iid == IUnknown::IID {
                Piece::add_ref(this);
                *out = this;
                return windows::Win32::Foundation::S_OK;
            }
            *out = std::ptr::null_mut();
        }
        windows::Win32::Foundation::E_NOINTERFACE
    }

    unsafe extern "system" fn add_ref(this: *mut c_void) -> u32 {
        // SAFETY: a live `Piece`.
        unsafe { &*this.cast::<Piece>() }.refs.fetch_add(1, Ordering::Relaxed) + 1
    }

    unsafe extern "system" fn release(this: *mut c_void) -> u32 {
        // SAFETY: a live `Piece`.
        let left = unsafe { &*this.cast::<Piece>() }.refs.fetch_sub(1, Ordering::AcqRel) - 1;
        if left == 0 {
            // SAFETY: the last reference: made by `Box::into_raw` in `buffer`.
            let piece = unsafe { Box::from_raw(this.cast::<Piece>()) };
            crate::hostmem::piece_back(piece.pool, piece.kind.place(), piece.len);
            give(piece.kind as usize, piece.heap, piece.at, piece.len);
        }
        left
    }
}

/// A buffer of `size` bytes of `kind` for `pool`, placed in a heap of ours,
/// starting in `state` with `flags`; `None` where it is too large for one
/// or no heap can be made (the caller makes a committed one, as before).
/// Its bytes are not zeroed.
#[track_caller]
pub(crate) fn buffer(
    device: &ID3D12Device,
    kind: Kind,
    pool: crate::hostmem::Pool,
    size: u64,
    state: D3D12_RESOURCE_STATES,
    flags: D3D12_RESOURCE_FLAGS,
) -> Option<ID3D12Resource> {
    let len = piece_len(size)?;
    let (heap, number, at) = take(device, kind, len)?;
    let desc = D3D12_RESOURCE_DESC {
        Dimension: D3D12_RESOURCE_DIMENSION_BUFFER,
        Width: size.max(1),
        Height: 1,
        DepthOrArraySize: 1,
        MipLevels: 1,
        SampleDesc: DXGI_SAMPLE_DESC { Count: 1, Quality: 0 },
        Layout: D3D12_TEXTURE_LAYOUT_ROW_MAJOR,
        Flags: flags,
        ..Default::default()
    };
    let mut made: Option<ID3D12Resource> = None;
    // SAFETY: a heap of ours and a piece of it nothing else lies in.
    let placed = unsafe { device.CreatePlacedResource(&heap, at, &desc, state, None, &mut made) };
    let Some(buffer) = placed.as_ref().ok().and(made) else {
        if let Err(ref e) = placed {
            crate::host::note_device_removed_err("heaps::buffer(CreatePlacedResource)", e);
        }
        give(kind as usize, number, at, len);
        static SAID: std::sync::Once = std::sync::Once::new();
        SAID.call_once(|| {
            tracing::warn!(
                error = ?placed.err(),
                size,
                kind = kind as usize,
                "a buffer could not be placed in a heap of ours: committed instead (said once)"
            );
        });
        return None;
    };
    let piece = Box::into_raw(Box::new(Piece {
        methods: &METHODS,
        refs: AtomicU32::new(1),
        pool,
        kind,
        heap: number,
        at,
        len,
    }));
    // SAFETY: a COM object of ours, its first field its method table; the
    // `IUnknown` made here owns the reference it was made with.
    let unknown = unsafe { IUnknown::from_raw(piece.cast()) };
    // SAFETY: a plain call on a live buffer; the host takes a reference of
    // its own, and releases it when it destroys the buffer.
    if unsafe { buffer.SetPrivateDataInterface(&KEY, &unknown) }.is_err() {
        // The piece is given back when `unknown` goes, right here: keep it
        // out of the heap instead, so that nothing else is placed in it
        // while this buffer lives.
        std::mem::forget(unknown);
        COUNT[2].fetch_add(1, Ordering::Relaxed);
    }
    // Counted while taken; a lost piece stays counted, as it stays taken.
    crate::hostmem::piece(pool, kind.place(), len);
    COUNT[0].fetch_add(1, Ordering::Relaxed);
    Some(buffer)
}

/// A piece of a heap of ours with no buffer placed in it: memory that tiles of a reserved
/// resource are mapped to (`crate::sparse`). Counted in its pool (`crate::hostmem`) while it is
/// held, and given back when it is dropped: its holder drops it only once no tile is mapped to
/// it and no submission that may use it is running, so a piece is never another buffer's while
/// the card may reach it through a mapping.
/// A piece that was one buffer's is another's only in a later submission: D3D12 needs no
/// aliasing barrier there ("the synchronization definition of ExecuteCommandLists is equivalent
/// to an aliasing barrier", `CreatePlacedResource`), and a buffer needs no initialization.
pub(crate) struct Tiles {
    heap: ID3D12Heap,
    number: usize,
    at: u64,
    len: u64,
    kind: Kind,
    pool: crate::hostmem::Pool,
}

// SAFETY: D3D12 heaps are free-threaded.
unsafe impl Send for Tiles {}
// SAFETY: as above.
unsafe impl Sync for Tiles {}

impl Tiles {
    /// The heap it lies in.
    pub(crate) fn heap(&self) -> &ID3D12Heap {
        &self.heap
    }

    /// Its offset in the heap, in bytes (on 64 KiB, a tile's size).
    pub(crate) fn at(&self) -> u64 {
        self.at
    }
}

impl Drop for Tiles {
    fn drop(&mut self) {
        crate::hostmem::piece_back(self.pool, self.kind.place(), self.len);
        put_back(self.kind as usize, self.number, self.at, self.len);
    }
}

/// A piece of `len` bytes (whole 64 KiB tiles, at most the largest piece a buffer is cut from)
/// of a heap of `kind` for `pool`, with no buffer in it; `None` where it is larger or no heap
/// has room and none can be made.
pub(crate) fn tiles(device: &ID3D12Device, kind: Kind, pool: crate::hostmem::Pool, len: u64) -> Option<Tiles> {
    if len == 0 || !len.is_multiple_of(STEP) || len > MOST {
        return None;
    }
    // Isolate long-lived sparse card tiles (64 KiB RT blocks, 1 MiB position
    // pool chunks) in 4 MiB CardTilesFixed heaps so they never pin 64/128 MiB
    // general card heaps (LarpCity #5692).
    let actual_kind = if kind == Kind::Card && len <= FIXED_TILE_HEAP {
        Kind::CardTilesFixed
    } else {
        kind
    };
    let (heap, number, at) = take(device, actual_kind, len)?;
    crate::hostmem::piece(pool, actual_kind.place(), len);
    Some(Tiles { heap, number, at, len, kind: actual_kind, pool })
}

/// For the line of `crate::made`: buffers placed and given back since the
/// start, pieces lost, heaps held, heaps released since the start.
pub(crate) fn counts() -> [u64; 5] {
    let heaps = POOLS
        .iter()
        .map(|p| p.lock().unwrap_or_else(|e| e.into_inner()).heaps.iter().flatten().count() as u64)
        .sum();
    [
        COUNT[0].load(Ordering::Relaxed),
        COUNT[1].load(Ordering::Relaxed),
        COUNT[2].load(Ordering::Relaxed),
        heaps,
        COUNT[3].load(Ordering::Relaxed),
    ]
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_piece_is_whole_steps_up_to_the_largest() {
        assert_eq!(piece_len(0), Some(STEP));
        assert_eq!(piece_len(STEP + 1), Some(2 * STEP));
        assert_eq!(piece_len(MOST - 1), Some(MOST));
        assert_eq!(piece_len(MOST), Some(MOST));
        // Larger buffers are committed, not placed.
        assert_eq!(piece_len(MOST + 1), None);
    }

    /// A heap as large as its largest piece: that piece fills it and
    /// leaves no free piece behind.
    #[test]
    fn a_heap_filled_by_one_piece_is_empty_once_it_is_back() {
        let mut free = Free::first_taken(MOST, MOST);
        assert!(free.pieces.is_empty());
        assert!(!free.empty(MOST));
        assert_eq!(free.fit(STEP), None);
        free.give_back(0, MOST);
        assert!(free.empty(MOST));
        assert_eq!(free.pieces.iter().collect::<Vec<_>>(), [(&0, &MOST)]);
    }

    #[test]
    fn a_heap_is_empty_only_after_its_last_piece_is_back() {
        let mut free = Free::first_taken(HEAP, STEP);
        let mut taken = vec![(0, STEP)];
        for len in [3 * STEP, 8 * STEP, 100 * STEP] {
            let (at, n) = free.fit(len).expect("room");
            free.take(at, n, len);
            taken.push((at, len));
        }
        // The rest of the heap, so that no byte is free.
        let (at, n) = free.fit(STEP).expect("room");
        free.take(at, n, n);
        taken.push((at, n));
        assert_eq!(free.bytes, 0);
        // Back out of order, the last one between two free pieces.
        for &i in &[0, 2, 4, 1] {
            let (at, len) = taken[i];
            free.give_back(at, len);
            assert!(!free.empty(HEAP));
        }
        let (at, len) = taken[3];
        free.give_back(at, len);
        assert!(free.empty(HEAP));
        assert_eq!(free.pieces.iter().collect::<Vec<_>>(), [(&0, &HEAP)]);
    }

    #[test]
    fn oom_refusal_cools_down_and_resets_immediately_when_a_heap_is_released() {
        let mut pool = Pool::default();
        let t0 = Instant::now();
        assert!(!pool.refusal_active(t0));

        // First CreateHeap failure triggers the cooldown and warns once.
        assert!(pool.record_refusal(t0));
        assert!(pool.refusal_active(t0));
        assert!(pool.refusal_active(t0 + REFUSE_COOLDOWN - Duration::from_millis(1)));

        // Once the cooldown elapses, CreateHeap may be retried.
        let t1 = t0 + REFUSE_COOLDOWN;
        assert!(!pool.refusal_active(t1));

        // A second failure re-arms the cooldown without repeating the one-time warning.
        assert!(!pool.record_refusal(t1));
        assert!(pool.refusal_active(t1 + Duration::from_millis(100)));

        // Releasing a heap clears the cooldown immediately without waiting out the window.
        pool.clear_refusal();
        assert!(!pool.refusal_active(t1 + Duration::from_millis(100)));
    }

    #[test]
    fn create_buffer_heap_always_requests_zeroed_buffer_only_heap() {
        use windows::Win32::Foundation::E_OUTOFMEMORY;

        let mut seen = Vec::new();
        let ok = create_buffer_heap_with(|flags| {
            seen.push(flags);
            Ok(42u32)
        });
        assert_eq!(ok.unwrap(), 42);
        assert_eq!(seen, vec![D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS]);
        assert!(!seen[0].contains(D3D12_HEAP_FLAG_CREATE_NOT_ZEROED));

        let mut seen = Vec::new();
        let oom: windows::core::Result<u32> = create_buffer_heap_with(|flags| {
            seen.push(flags);
            Err(windows::core::Error::from(E_OUTOFMEMORY))
        });
        assert_eq!(oom.unwrap_err().code(), E_OUTOFMEMORY);
        assert_eq!(seen, vec![D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS]);
    }

    #[test]
    fn empty_heap_eviction_respects_hold_cap_and_pressure() {
        let t0 = Instant::now();
        // Single empty heap is always retained as spare.
        assert_eq!(choose_empty_eviction(&[(0, t0)], t0 + EMPTY_HOLD + Duration::from_secs(5), false), None);
        assert_eq!(choose_empty_eviction(&[(0, t0)], t0, true), None);

        // Two empty heaps within EMPTY_HOLD are both kept when not under pressure.
        let t1 = t0 + Duration::from_secs(5);
        assert_eq!(choose_empty_eviction(&[(1, t1), (0, t0)], t1, false), None);

        // Under OOM pressure, the oldest of 2 empty heaps is released immediately.
        assert_eq!(choose_empty_eviction(&[(1, t1), (0, t0)], t1, true), Some(0));

        // Once the oldest spare exceeds EMPTY_HOLD, it is released even without pressure.
        let t_expired = t0 + EMPTY_HOLD;
        assert_eq!(choose_empty_eviction(&[(1, t1), (0, t0)], t_expired, false), Some(0));

        // Exceeding MAX_EMPTY_SPARES releases the oldest immediately.
        let t2 = t0 + Duration::from_secs(6);
        assert_eq!(choose_empty_eviction(&[(2, t2), (0, t0), (1, t1)], t2, false), Some(0));
    }

    #[test]
    fn heap_sizing_and_pressure_policies_match_card_and_ram_tiers() {
        use crate::cardmem::Figures;

        // 6-8 GB cards get 64 MiB heaps; 12-16 GB cards keep 128 MiB; unknown defaults 128 MiB.
        assert_eq!(heap_size_for(6 << 30), SMALL_CARD_HEAP);
        assert_eq!(heap_size_for(8 << 30), SMALL_CARD_HEAP);
        assert_eq!(heap_size_for(12 << 30), HEAP);
        assert_eq!(heap_size_for(16 << 30), HEAP);
        assert_eq!(heap_size_for(0), HEAP);
        assert_eq!(heap_size_of(Kind::CardTilesFixed), FIXED_TILE_HEAP);

        // RAM pressure hysteresis: enters below 2 GiB, stays active until >= 3 GiB on both.
        let gib = 1 << 30;
        assert!(ram_pressure(false, Some((gib, 8 * gib))));
        assert!(ram_pressure(false, Some((8 * gib, gib))));
        assert!(!ram_pressure(false, Some((2 * gib, 2 * gib))));
        assert!(ram_pressure(true, Some((2 * gib, 8 * gib))));
        assert!(!ram_pressure(true, Some((3 * gib, 3 * gib))));

        // Idle card spare trim: 1s over budget on any card, 5s above target on tight cards.
        let f = Figures { budget: 8 << 30, system: 8 << 30, used: 0 };
        assert_eq!(card_spare_idle_duration(Figures { used: f.target() - 1, ..f }, true), None);
        assert_eq!(card_spare_idle_duration(Figures { used: f.target(), ..f }, false), None);
        assert_eq!(card_spare_idle_duration(Figures { used: f.target(), ..f }, true), Some(SPARE_IDLE));
        assert_eq!(card_spare_idle_duration(Figures { used: f.budget + 1, ..f }, false), Some(OVER_BUDGET_IDLE));

        // Reaper bypass activates under low RAM or VRAM at/above target.
        assert!(!should_bypass_reaper(false, Some(Figures { used: f.target() - 1, ..f })));
        assert!(should_bypass_reaper(true, Some(Figures { used: 0, ..f })));
        assert!(should_bypass_reaper(false, Some(Figures { used: f.target(), ..f })));
    }

    #[test]
    fn kinds_lock_independently() {
        let kinds = [Kind::Card, Kind::Upload, Kind::ReadBack, Kind::Shared, Kind::CardTilesFixed];
        let guards: Vec<_> = kinds
            .iter()
            .map(|&kind| POOLS[kind as usize].try_lock().expect("independent pool mutex"))
            .collect();
        assert_eq!(guards.len(), KINDS);
    }
}
